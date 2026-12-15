

#include "jit_runtime.h"
#include "fastmem.h"
#include "timing.h"
#include "interp_memory.h"
#include "interp_branch.h"
#include "interp_pair.h"
#include "interp_fpu_move.h"
#include "interp_poll.h"
#include "interp_thread_poll.h"
#ifdef HAVE_N64EMUJIT
#include "jit/n64emujit.h"
#endif
#include "core/log.h"
#include "core/types.h"
#ifdef N64EMU_USF
#include "usf/internal.h"
#endif

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#elif defined(__ARM_NEON)
#include <arm_neon.h>
#endif


#if defined(_MSC_VER) && defined(_M_X64)
#include <intrin.h>
#endif

#include "device/r4300/idec.h"
#include "device/r4300/cpu_ops.h"
#include "device/r4300/r4300_core.h"
#include "device/r4300/tlb.h"

#if defined(__GNUC__) || defined(__clang__)
#define CI_LIKELY(x) __builtin_expect(!!(x), 1)
#define CI_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define CI_FORCE_INLINE inline __attribute__((always_inline))
#define CI_COLD_NOINLINE __attribute__((cold, noinline))
#elif defined(_MSC_VER)
#define CI_LIKELY(x) (x)
#define CI_UNLIKELY(x) (x)
#define CI_FORCE_INLINE __forceinline
#define CI_COLD_NOINLINE __declspec(noinline)
#else
#define CI_LIKELY(x) (x)
#define CI_UNLIKELY(x) (x)
#define CI_FORCE_INLINE inline
#define CI_COLD_NOINLINE
#endif


#ifndef CI_CACHED_SET_COUNT
#if UINTPTR_MAX > UINT32_MAX
#define CI_CACHED_SET_COUNT 65536
#else
#define CI_CACHED_SET_COUNT 32768
#endif
#endif

enum
{
    CI_PAGE_SHIFT = 12,
    CI_PAGE_SIZE = 1 << CI_PAGE_SHIFT,
    CI_PHYS_SIZE = 0x20000000,
    CI_PHYS_PAGE_COUNT = CI_PHYS_SIZE >> CI_PAGE_SHIFT,
    CI_BLOCK_INSTRUCTIONS = 32,
    /* Retain 131,072 decoded blocks on 64-bit hosts; keep the smaller
     * footprint on 32-bit hosts. More sets also reduce conflict eviction. */
    CI_SET_COUNT = CI_CACHED_SET_COUNT,
    CI_WAYS = 2,
    CI_RECENT_COUNT = CI_SET_COUNT
};

enum
{
    CI_FLAG_MAY_INVALIDATE = 1u << 0,
    CI_FLAG_RAM_MEMORY = 1u << 1,
    CI_META_FAST_SHIFT = 2
};


enum ci_fast_op
{
    CI_FAST_NONE = 0,
    CI_FAST_NOP,
    CI_FAST_ADDIU,
    CI_FAST_ADDU,
    CI_FAST_AND,
    CI_FAST_ANDI,
    CI_FAST_DADDIU,
    CI_FAST_DADDU,
    CI_FAST_DSUBU,
    CI_FAST_LUI,
    CI_FAST_MFHI,
    CI_FAST_MFLO,
    CI_FAST_MTHI,
    CI_FAST_MTLO,
    CI_FAST_MULT,
    CI_FAST_MULTU,
    CI_FAST_DIV,
    CI_FAST_DIVU,
    CI_FAST_DDIV,
    CI_FAST_DDIVU,
    CI_FAST_DMULT,
    CI_FAST_DMULTU,
    CI_FAST_NOR,
    CI_FAST_OR,
    CI_FAST_ORI,
    CI_FAST_SLL,
    CI_FAST_SLLV,
    CI_FAST_SLT,
    CI_FAST_SLTI,
    CI_FAST_SLTIU,
    CI_FAST_SLTU,
    CI_FAST_SRA,
    CI_FAST_SRAV,
    CI_FAST_SRL,
    CI_FAST_SRLV,
    CI_FAST_SUBU,
    CI_FAST_XOR,
    CI_FAST_XORI,
    CI_FAST_DSLL,
    CI_FAST_DSLL32,
    CI_FAST_DSLLV,
    CI_FAST_DSRA,
    CI_FAST_DSRA32,
    CI_FAST_DSRAV,
    CI_FAST_DSRL,
    CI_FAST_DSRL32,
    CI_FAST_DSRLV,
    CI_FAST_LUI_PAIR
};

struct cached_instruction
{
    uint32_t op;
    uint8_t meta, cycles, direct_kind, ram_kind;
};

struct cached_block
{
    /* Lookup validity, successors and execution descriptors are hot in both
     * engines. Keep source verification and native-link publication data
     * after them rather than fetching several cold cache lines per edge. */
    uint32_t virtual_pc;
    uint32_t physical_page;
    uint32_t page_generation;
    uint32_t epoch;
    struct cached_block* successors[2];
    uint8_t count;
    uint8_t valid;
    uint8_t next_successor;
    uint8_t delay_fast_op;
    uint8_t has_delay;
    uint8_t idle_end;
    uint8_t ram_poll;
    uint32_t delay_op;
    r4300_op_handler delay_handler;
    /* Execution reads one compact descriptor. Handler pointers stay cold
     * for arithmetic, guarded RAM and direct COP1 dispatch. */
    struct cached_instruction instructions[CI_BLOCK_INSTRUCTIONS];
    r4300_op_handler handlers[CI_BLOCK_INSTRUCTIONS];
#ifdef HAVE_N64EMUJIT
    n64emujit_entry native_entry, native_one_entry, native_chain_entry;
    uint64_t native_generation, native_one_generation;
    uint8_t native_link_replace;
    struct n64emujit_link_cache native_links[2];
#endif
    union {struct interp_ram_poll poll;struct interp_simple_poll simple_poll;};
    uint32_t source_words[CI_BLOCK_INSTRUCTIONS + 2];
    uint8_t source_count;
#ifdef N64EMUJIT_PROFILE
    uint64_t profile_entries;
#endif
};

struct cached_set
{
    struct cached_block ways[CI_WAYS];
    uint8_t next_replace;
};

struct r4300_jit_state
{
    struct r4300_fastmem* fastmem;
#ifdef HAVE_N64EMUJIT
    struct n64emujit* jit;
    /* Linked entries are derived from direct/indirect edge counts, so a hot
     * native tail updates one counter instead of three. Public totals agree. */
    uint64_t jit_dispatch_entries;
    uint64_t jit_fast_commits, jit_indirect_links;
    uint64_t jit_direct_links;
    uint64_t fetch_generation;
    struct n64emujit_fetch_cache fetch_cache[32];
    struct n64emujit_fetch_cache data_cache[64];
    uint64_t jit_compile_misses[2], jit_verifications[2], jit_replacements;
#ifdef N64EMUJIT_PROFILE
    uint64_t profile_slow[64], profile_special[64], profile_cop1[64];
    uint64_t profile_regions[33], profile_fpu[64];
#endif
#endif
    struct cached_set* sets;
    uint64_t decoded_blocks, restored_blocks;
    uint32_t set_mask;
    uint32_t page_generation[CI_PHYS_PAGE_COUNT];
    uint64_t page_cached[(CI_PHYS_PAGE_COUNT + 63) / 64];
    r4300_op_handler pending_delay_handler;
    uint32_t pending_delay_op;
    uint32_t pending_delay_pc;
    uint8_t pending_delay_fast_op;
    uint8_t pending_delay_valid;
    uint32_t epoch;
    struct cached_block** recent_blocks;
    struct cached_block* previous_block;
};

static void fastmem_unprotect_page(struct r4300_fastmem*, uint32_t page);
static CI_FORCE_INLINE int ci_page_is_cached(const struct r4300_jit_state* state, uint32_t page)
{
    return (int)((state->page_cached[page >> 6] >> (page & 63)) & UINT64_C(1));
}

static CI_FORCE_INLINE void ci_page_set_cached(struct r4300_jit_state* state, uint32_t page)
{
    state->page_cached[page >> 6] |= UINT64_C(1) << (page & 63);
    if (state->fastmem && page < 2048) state->fastmem->physical_write[page] = state->fastmem->guard;
}

static CI_FORCE_INLINE void ci_page_clear_cached(struct r4300_jit_state* state, uint32_t page)
{
    state->page_cached[page >> 6] &= ~(UINT64_C(1) << (page & 63));
    if (state->fastmem && ((size_t)page + 1) * 4096 <= state->fastmem->ram_size)
        fastmem_unprotect_page(state->fastmem, page);
}

static CI_FORCE_INLINE uint32_t ci_hash_pc(uint32_t pc)
{
    uint32_t x = pc >> 2;
    x ^= x >> 11;
    x ^= x >> 22;
    return x;
}

static CI_FORCE_INLINE int ci_translate_exec_page(struct r4300_core* r4300, uint32_t address, uint32_t* physical_page)
{
    uint32_t physical;

    if ((address & UINT32_C(0xc0000000)) == UINT32_C(0x80000000))
    {
        physical = address & UINT32_C(0x1fffffff);
    }
    else
    {
        const uint32_t mapped = r4300->cp0.tlb.LUT_r[address >> CI_PAGE_SHIFT];
        if (CI_UNLIKELY(mapped == 0))
        {
            if (fast_mem_access(r4300, address) == NULL)
                return 0;

            physical = r4300->cp0.tlb.LUT_r[address >> CI_PAGE_SHIFT] & UINT32_C(0x1fffffff);
        }
        else
        {
            physical = mapped & UINT32_C(0x1fffffff);
        }
    }

    *physical_page = physical >> CI_PAGE_SHIFT;
    return 1;
}

static int ci_is_relative_idle(uint32_t op, uint32_t next_op)
{
    return (int16_t)op == -1 && next_op == 0;
}

static int ci_is_absolute_idle(uint32_t pc, uint32_t op, uint32_t next_op)
{
    return (op & UINT32_C(0x03ffffff)) == ((pc & UINT32_C(0x0fffffff)) >> 2) &&
           (pc & UINT32_C(0x0fffffff)) != UINT32_C(0x0ffffffc) &&
           next_op == 0;
}

static int ci_can_use_idle_handler(enum r4300_opcode opcode, uint32_t pc, uint32_t op, uint32_t next_op)
{
    switch (opcode)
    {
    case R4300_OP_J:
    case R4300_OP_JAL:
        return ci_is_absolute_idle(pc, op, next_op);

    case R4300_OP_BC1F:
    case R4300_OP_BC1FL:
    case R4300_OP_BC1T:
    case R4300_OP_BC1TL:
    case R4300_OP_BEQ:
    case R4300_OP_BEQL:
    case R4300_OP_BGEZ:
    case R4300_OP_BGEZAL:
    case R4300_OP_BGEZALL:
    case R4300_OP_BGEZL:
    case R4300_OP_BGTZ:
    case R4300_OP_BGTZL:
    case R4300_OP_BLEZ:
    case R4300_OP_BLEZL:
    case R4300_OP_BLTZ:
    case R4300_OP_BLTZAL:
    case R4300_OP_BLTZALL:
    case R4300_OP_BLTZL:
    case R4300_OP_BNE:
    case R4300_OP_BNEL:
        return ci_is_relative_idle(op, next_op);

    default:
        return 0;
    }
}

static int ci_has_delay_slot(enum r4300_opcode opcode)
{
    switch (opcode)
    {
    case R4300_OP_BC1F:
    case R4300_OP_BC1FL:
    case R4300_OP_BC1T:
    case R4300_OP_BC1TL:
    case R4300_OP_BEQ:
    case R4300_OP_BEQL:
    case R4300_OP_BGEZ:
    case R4300_OP_BGEZAL:
    case R4300_OP_BGEZALL:
    case R4300_OP_BGEZL:
    case R4300_OP_BGTZ:
    case R4300_OP_BGTZL:
    case R4300_OP_BLEZ:
    case R4300_OP_BLEZL:
    case R4300_OP_BLTZ:
    case R4300_OP_BLTZAL:
    case R4300_OP_BLTZALL:
    case R4300_OP_BLTZL:
    case R4300_OP_BNE:
    case R4300_OP_BNEL:
    case R4300_OP_J:
    case R4300_OP_JAL:
    case R4300_OP_JALR:
    case R4300_OP_JR:
        return 1;

    default:
        return 0;
    }
}

static int ci_is_block_end_opcode(enum r4300_opcode opcode)
{
    switch (opcode)
    {
    case R4300_OP_RESERVED:
    case R4300_OP_BC1F:
    case R4300_OP_BC1FL:
    case R4300_OP_BC1T:
    case R4300_OP_BC1TL:
    case R4300_OP_BEQ:
    case R4300_OP_BEQL:
    case R4300_OP_BGEZ:
    case R4300_OP_BGEZAL:
    case R4300_OP_BGEZALL:
    case R4300_OP_BGEZL:
    case R4300_OP_BGTZ:
    case R4300_OP_BGTZL:
    case R4300_OP_BLEZ:
    case R4300_OP_BLEZL:
    case R4300_OP_BLTZ:
    case R4300_OP_BLTZAL:
    case R4300_OP_BLTZALL:
    case R4300_OP_BLTZL:
    case R4300_OP_BNE:
    case R4300_OP_BNEL:
    case R4300_OP_BREAK:
    case R4300_OP_ERET:
    case R4300_OP_J:
    case R4300_OP_JAL:
    case R4300_OP_JALR:
    case R4300_OP_JR:
    case R4300_OP_SYSCALL:
    case R4300_OP_TLBWI:
    case R4300_OP_TLBWR:
    case R4300_OP_TEQ:
    case R4300_OP_TEQI:
    case R4300_OP_TGE:
    case R4300_OP_TGEI:
    case R4300_OP_TGEIU:
    case R4300_OP_TGEU:
    case R4300_OP_TLT:
    case R4300_OP_TLTI:
    case R4300_OP_TLTIU:
    case R4300_OP_TLTU:
    case R4300_OP_TNE:
    case R4300_OP_TNEI:
        return 1;

    default:
        return 0;
    }
}

static int ci_may_invalidate_code_opcode(enum r4300_opcode opcode)
{
    switch (opcode)
    {
    case R4300_OP_SB:
    case R4300_OP_SC:
    case R4300_OP_SCD:
    case R4300_OP_SD:
    case R4300_OP_SDC1:
    case R4300_OP_SDL:
    case R4300_OP_SDR:
    case R4300_OP_SH:
    case R4300_OP_SW:
    case R4300_OP_SWC1:
    case R4300_OP_SWL:
    case R4300_OP_SWR:
        return 1;

    default:
        return 0;
    }
}

static int ci_is_ram_memory_opcode(enum r4300_opcode opcode)
{
    switch (opcode) {
    case R4300_OP_LB: case R4300_OP_LBU: case R4300_OP_LH: case R4300_OP_LHU:
    case R4300_OP_LW: case R4300_OP_LWU: case R4300_OP_LD:
    case R4300_OP_SB: case R4300_OP_SH: case R4300_OP_SW: case R4300_OP_SD:
    case R4300_OP_LWC1: case R4300_OP_LDC1: case R4300_OP_SWC1: case R4300_OP_SDC1:
        return 1;
    default: return 0;
    }
}

static uint8_t ci_classify_direct(uint32_t op)
{
    if ((op & UINT32_C(0xffc0f800)) == UINT32_C(0x40004800)) return 4; /* MFC0/DMFC0 Count */
    if ((op >> 26) != 17) return 0;
    unsigned fmt = (op >> 21) & 31, fn = op & 63;
    if (fmt == 16 || fmt == 17) {
        if (fn == 6) return 3;
    if (fn >= 48) return 2;
        if (fn < 16 || fn == 36 || fn == 37 || fn == (fmt == 16 ? 33u : 32u)) return 1;
    } else if ((fmt == 20 || fmt == 21) && (fn == 32 || fn == 33)) return 1;
    return 0;
}

/* Width is encoded as log2(bytes), with write/unsigned/COP1 flags. */
static uint8_t ci_classify_ram(enum r4300_opcode opcode)
{
    switch (opcode) {
    case R4300_OP_LB: return 0;
    case R4300_OP_LH: return 1;
    case R4300_OP_LW: return 2;
    case R4300_OP_LD: return 3 | 8;
    case R4300_OP_LBU: return 0 | 8;
    case R4300_OP_LHU: return 1 | 8;
    case R4300_OP_LWU: return 2 | 8;
    case R4300_OP_SB: return 0 | 4;
    case R4300_OP_SH: return 1 | 4;
    case R4300_OP_SW: return 2 | 4;
    case R4300_OP_SD: return 3 | 4;
    case R4300_OP_LWC1: return 2 | 16;
    case R4300_OP_LDC1: return 3 | 16;
    case R4300_OP_SWC1: return 2 | 4 | 16;
    case R4300_OP_SDC1: return 3 | 4 | 16;
    default: return 0;
    }
}

static uint8_t ci_classify_fast_op(enum r4300_opcode opcode, uint32_t op)
{
    const unsigned int rd = (op >> 11) & 31;
    const unsigned int rt = (op >> 16) & 31;

#define CI_FAST_RD(name) return rd != 0 ? CI_FAST_##name : CI_FAST_NOP
#define CI_FAST_RT(name) return rt != 0 ? CI_FAST_##name : CI_FAST_NOP

    switch (opcode)
    {
    case R4300_OP_NOP:
    case R4300_OP_SYNC:
        return CI_FAST_NOP;
    case R4300_OP_ADDIU: CI_FAST_RT(ADDIU);
    case R4300_OP_ADDU: CI_FAST_RD(ADDU);
    case R4300_OP_AND: CI_FAST_RD(AND);
    case R4300_OP_ANDI: CI_FAST_RT(ANDI);
    case R4300_OP_DADDIU: CI_FAST_RT(DADDIU);
    case R4300_OP_DADDU: CI_FAST_RD(DADDU);
    case R4300_OP_DSUBU: CI_FAST_RD(DSUBU);
    case R4300_OP_LUI: CI_FAST_RT(LUI);
    case R4300_OP_MFHI: CI_FAST_RD(MFHI);
    case R4300_OP_MFLO: CI_FAST_RD(MFLO);
    case R4300_OP_MTHI: return CI_FAST_MTHI;
    case R4300_OP_MTLO: return CI_FAST_MTLO;
    case R4300_OP_MULT: return CI_FAST_MULT;
    case R4300_OP_MULTU: return CI_FAST_MULTU;
    case R4300_OP_DIV: return CI_FAST_DIV;
    case R4300_OP_DIVU: return CI_FAST_DIVU;
    case R4300_OP_DDIV: return CI_FAST_DDIV;
    case R4300_OP_DDIVU: return CI_FAST_DDIVU;
#if defined(__SIZEOF_INT128__) || (defined(_MSC_VER) && defined(_M_X64))
    case R4300_OP_DMULT: return CI_FAST_DMULT;
    case R4300_OP_DMULTU: return CI_FAST_DMULTU;
#endif
    case R4300_OP_NOR: CI_FAST_RD(NOR);
    case R4300_OP_OR: CI_FAST_RD(OR);
    case R4300_OP_ORI: CI_FAST_RT(ORI);
    case R4300_OP_SLL: CI_FAST_RD(SLL);
    case R4300_OP_SLLV: CI_FAST_RD(SLLV);
    case R4300_OP_SLT: CI_FAST_RD(SLT);
    case R4300_OP_SLTI: CI_FAST_RT(SLTI);
    case R4300_OP_SLTIU: CI_FAST_RT(SLTIU);
    case R4300_OP_SLTU: CI_FAST_RD(SLTU);
    case R4300_OP_SRA: CI_FAST_RD(SRA);
    case R4300_OP_SRAV: CI_FAST_RD(SRAV);
    case R4300_OP_SRL: CI_FAST_RD(SRL);
    case R4300_OP_SRLV: CI_FAST_RD(SRLV);
    case R4300_OP_SUBU: CI_FAST_RD(SUBU);
    case R4300_OP_XOR: CI_FAST_RD(XOR);
    case R4300_OP_XORI: CI_FAST_RT(XORI);
    case R4300_OP_DSLL: CI_FAST_RD(DSLL);
    case R4300_OP_DSLL32: CI_FAST_RD(DSLL32);
    case R4300_OP_DSLLV: CI_FAST_RD(DSLLV);
    case R4300_OP_DSRA: CI_FAST_RD(DSRA);
    case R4300_OP_DSRA32: CI_FAST_RD(DSRA32);
    case R4300_OP_DSRAV: CI_FAST_RD(DSRAV);
    case R4300_OP_DSRL: CI_FAST_RD(DSRL);
    case R4300_OP_DSRL32: CI_FAST_RD(DSRL32);
    case R4300_OP_DSRLV: CI_FAST_RD(DSRLV);
    default:
        return CI_FAST_NONE;
    }

#undef CI_FAST_RD
#undef CI_FAST_RT
}

static CI_FORCE_INLINE int64_t ci_se32(uint32_t value)
{
    return (int64_t)(int32_t)value;
}

static CI_COLD_NOINLINE void ci_execute_fast_op(struct r4300_core* r4300, uint8_t fast_op, uint32_t op)
{
    if (fast_op == CI_FAST_NOP)
        return;

    int64_t* const regs = r4300->regs;
    const unsigned int rs = (op >> 21) & 31;
    const unsigned int rt = (op >> 16) & 31;
    const unsigned int rd = (op >> 11) & 31;
    const unsigned int sa = (op >> 6) & 31;
    const int32_t simm = (int16_t)op;

    switch ((enum ci_fast_op)fast_op)
    {
    case CI_FAST_NOP:
        break;
    case CI_FAST_ADDIU:
        regs[rt] = ci_se32((uint32_t)regs[rs] + (uint32_t)simm);
        break;
    case CI_FAST_ADDU:
        regs[rd] = ci_se32((uint32_t)regs[rs] + (uint32_t)regs[rt]);
        break;
    case CI_FAST_AND:
        regs[rd] = regs[rs] & regs[rt];
        break;
    case CI_FAST_ANDI:
        regs[rt] = regs[rs] & (uint16_t)op;
        break;
    case CI_FAST_DADDIU:
        regs[rt] = (int64_t)((uint64_t)regs[rs] + (uint64_t)(int64_t)simm);
        break;
    case CI_FAST_DADDU:
        regs[rd] = (int64_t)((uint64_t)regs[rs] + (uint64_t)regs[rt]);
        break;
    case CI_FAST_DSUBU:
        regs[rd] = (int64_t)((uint64_t)regs[rs] - (uint64_t)regs[rt]);
        break;
    case CI_FAST_LUI:
    case CI_FAST_LUI_PAIR:
        regs[rt] = ci_se32((uint32_t)simm << 16);
        break;
    case CI_FAST_MFHI:
        regs[rd] = r4300->hi;
        break;
    case CI_FAST_MFLO:
        regs[rd] = r4300->lo;
        break;
    case CI_FAST_MTHI:
        r4300->hi = regs[rs];
        break;
    case CI_FAST_MTLO:
        r4300->lo = regs[rs];
        break;
    case CI_FAST_MULT:
    {
        const int64_t rhs = (int64_t)((uint64_t)regs[rt] << 29) >> 29;
        const uint64_t product = (uint64_t)regs[rs] * (uint64_t)rhs;
        r4300->hi = (int64_t)(int32_t)(uint32_t)((uint64_t)product >> 32);
        r4300->lo = ci_se32((uint32_t)product);
        break;
    }
    case CI_FAST_MULTU:
    {
        const uint64_t product = (uint32_t)regs[rs] * (uint64_t)(uint32_t)regs[rt];
        r4300->hi = (int64_t)(int32_t)(uint32_t)(product >> 32);
        r4300->lo = ci_se32((uint32_t)product);
        break;
    }
    case CI_FAST_DIV:
    {
        const int64_t lhs = (int32_t)(uint32_t)regs[rs];
        const int64_t rhs = regs[rt];
        if (rhs != 0)
        {
            if (lhs == INT32_MIN && rhs == -1)
            {
                r4300->lo = ci_se32((uint32_t)lhs);
                r4300->hi = 0;
            }
            else
            {
                r4300->lo = ci_se32((uint32_t)(lhs / rhs));
                r4300->hi = ci_se32((uint32_t)(lhs % rhs));
            }
        }
        else
        {
            r4300->lo = lhs < 0 ? 1 : -1;
            r4300->hi = ci_se32((uint32_t)lhs);
        }
        break;
    }
    case CI_FAST_DIVU:
    {
        const uint32_t lhs = (uint32_t)regs[rs];
        const uint32_t rhs = (uint32_t)regs[rt];
        if (rhs != 0)
        {
            r4300->lo = ci_se32(lhs / rhs);
            r4300->hi = ci_se32(lhs % rhs);
        }
        else
        {
            r4300->lo = -1;
            r4300->hi = ci_se32(lhs);
        }
        break;
    }
    case CI_FAST_DDIV:
    {
        const int64_t lhs = regs[rs];
        const int64_t rhs = regs[rt];
        if (rhs != 0)
        {
            if (lhs == INT64_MIN && rhs == -1)
            {
                r4300->lo = lhs;
                r4300->hi = 0;
            }
            else
            {
                r4300->lo = lhs / rhs;
                r4300->hi = lhs % rhs;
            }
        }
        else
        {
            r4300->lo = lhs < 0 ? 1 : -1;
            r4300->hi = lhs;
        }
        break;
    }
    case CI_FAST_DDIVU:
    {
        const uint64_t lhs = (uint64_t)regs[rs];
        const uint64_t rhs = (uint64_t)regs[rt];
        if (rhs != 0)
        {
            r4300->lo = (int64_t)(lhs / rhs);
            r4300->hi = (int64_t)(lhs % rhs);
        }
        else
        {
            r4300->lo = -1;
            r4300->hi = (int64_t)lhs;
        }
        break;
    }
    case CI_FAST_DMULT:
    {
#if defined(__SIZEOF_INT128__)
        const __int128 product = (__int128)regs[rs] * (__int128)regs[rt];
        const unsigned __int128 bits = (unsigned __int128)product;
        r4300->lo = (int64_t)(uint64_t)bits;
        r4300->hi = (int64_t)(uint64_t)(bits >> 64);
#elif defined(_MSC_VER) && defined(_M_X64)
        __int64 high;
        r4300->lo = (int64_t)_mul128((__int64)regs[rs], (__int64)regs[rt], &high);
        r4300->hi = (int64_t)high;
#endif
        break;
    }
    case CI_FAST_DMULTU:
    {
#if defined(__SIZEOF_INT128__)
        const unsigned __int128 product = (unsigned __int128)(uint64_t)regs[rs] *
                                          (unsigned __int128)(uint64_t)regs[rt];
        r4300->lo = (int64_t)(uint64_t)product;
        r4300->hi = (int64_t)(uint64_t)(product >> 64);
#elif defined(_MSC_VER) && defined(_M_X64)
        unsigned __int64 high;
        r4300->lo = (int64_t)_umul128((unsigned __int64)regs[rs],
                                      (unsigned __int64)regs[rt], &high);
        r4300->hi = (int64_t)high;
#endif
        break;
    }
    case CI_FAST_NOR:
        regs[rd] = ~(regs[rs] | regs[rt]);
        break;
    case CI_FAST_OR:
        regs[rd] = regs[rs] | regs[rt];
        break;
    case CI_FAST_ORI:
        regs[rt] = regs[rs] | (uint16_t)op;
        break;
    case CI_FAST_SLL:
        regs[rd] = ci_se32((uint32_t)regs[rt] << sa);
        break;
    case CI_FAST_SLLV:
        regs[rd] = ci_se32((uint32_t)regs[rt] << ((uint32_t)regs[rs] & 31));
        break;
    case CI_FAST_SLT:
        regs[rd] = (int64_t)(regs[rs] < regs[rt]);
        break;
    case CI_FAST_SLTI:
        regs[rt] = (int64_t)(regs[rs] < (int64_t)simm);
        break;
    case CI_FAST_SLTIU:
        regs[rt] = (int64_t)((uint64_t)regs[rs] < (uint64_t)(int64_t)simm);
        break;
    case CI_FAST_SLTU:
        regs[rd] = (int64_t)((uint64_t)regs[rs] < (uint64_t)regs[rt]);
        break;
    case CI_FAST_SRA:
        regs[rd] = ci_se32((uint32_t)(regs[rt] >> sa));
        break;
    case CI_FAST_SRAV:
        regs[rd] = ci_se32((uint32_t)(regs[rt] >> ((uint32_t)regs[rs] & 31)));
        break;
    case CI_FAST_SRL:
        regs[rd] = ci_se32((uint32_t)regs[rt] >> sa);
        break;
    case CI_FAST_SRLV:
        regs[rd] = ci_se32((uint32_t)regs[rt] >> ((uint32_t)regs[rs] & 31));
        break;
    case CI_FAST_SUBU:
        regs[rd] = ci_se32((uint32_t)regs[rs] - (uint32_t)regs[rt]);
        break;
    case CI_FAST_XOR:
        regs[rd] = regs[rs] ^ regs[rt];
        break;
    case CI_FAST_XORI:
        regs[rt] = regs[rs] ^ (uint16_t)op;
        break;
    case CI_FAST_DSLL:
        regs[rd] = (int64_t)((uint64_t)regs[rt] << sa);
        break;
    case CI_FAST_DSLL32:
        regs[rd] = (int64_t)((uint64_t)regs[rt] << (32 + sa));
        break;
    case CI_FAST_DSLLV:
        regs[rd] = (int64_t)((uint64_t)regs[rt] << ((uint32_t)regs[rs] & 63));
        break;
    case CI_FAST_DSRA:
        regs[rd] = regs[rt] >> sa;
        break;
    case CI_FAST_DSRA32:
        regs[rd] = regs[rt] >> (32 + sa);
        break;
    case CI_FAST_DSRAV:
        regs[rd] = regs[rt] >> ((uint32_t)regs[rs] & 63);
        break;
    case CI_FAST_DSRL:
        regs[rd] = (int64_t)((uint64_t)regs[rt] >> sa);
        break;
    case CI_FAST_DSRL32:
        regs[rd] = (int64_t)((uint64_t)regs[rt] >> (32 + sa));
        break;
    case CI_FAST_DSRLV:
        regs[rd] = (int64_t)((uint64_t)regs[rt] >> ((uint32_t)regs[rs] & 63));
        break;
    case CI_FAST_NONE:
    default:
        break;
    }
}

/* Decode a complete page image when any of its I-cache lines have diverged
 * from RAM. This also keeps cross-line lookahead and polling recognition safe. */
static const uint32_t *ci_instruction_source(struct r4300_core *r,uint32_t pc,
    uint32_t physical_page,uint32_t image[1024])
{
    const uint32_t *ram=mem_base_u32(r->mem->base,physical_page<<12);
    unsigned copied=0;
    if(r->cache_timing && r4300_access_cached(r,pc)) {
        unsigned first=((pc>>12)&3)*128;
        uint32_t key=(physical_page<<12)|1;
        for(unsigned i=first;i<first+128;i++)
            if(r->icache_tags[i]==key && r->icache_shadow_tags[i]==key) {
                if(!copied){memcpy(image,ram,4096);copied=1;}
                memcpy(image+(i&127)*8,r->icache_shadow_words[i],32);
            }
    }
    return (copied?image:ram)+((pc&4095)>>2);
}

/* Verification needs the body and decode lookahead, not a reconstructed
 * 4 KiB page. Select the same resident I-cache shadow independently for each
 * covered line, including partial first/last lines and virtual aliases. */
static int ci_instruction_matches(struct r4300_core* r, uint32_t pc,
    uint32_t physical_page, const uint32_t* expected, unsigned count)
{
    const uint32_t* ram = mem_base_u32(r->mem->base, physical_page << CI_PAGE_SHIFT);
    if (!r->cache_timing || !r4300_access_cached(r, pc))
        return memcmp(ram + ((pc & 4095) >> 2), expected, count * sizeof(uint32_t)) == 0;
    const uint32_t key = (physical_page << CI_PAGE_SHIFT) | 1;
    while (count) {
        const unsigned line = (pc >> 5) & 511, word = (pc >> 2) & 7;
        unsigned words = 8 - word;
        if (words > count) words = count;
        const uint32_t* source = r->icache_tags[line] == key && r->icache_shadow_tags[line] == key ?
            r->icache_shadow_words[line] + word : ram + ((pc & 4095) >> 2);
        if (memcmp(source, expected, words * sizeof(uint32_t))) return 0;
        pc += words * 4; expected += words; count -= words;
    }
    return 1;
}

static void ci_snapshot_icache_page(struct r4300_core* r, uint32_t physical_page)
{
    const uint32_t key = (physical_page << CI_PAGE_SHIFT) | 1;
    for (unsigned first = 0; first < 512; first += 4) {
#if defined(__SSE2__) || defined(_M_X64)
        /* Most groups contain no matching line, or already have a shadow.
         * Filter four tags together before visiting the uncommon copies. */
        const __m128i keys = _mm_set1_epi32((int)key);
        const __m128i tags = _mm_loadu_si128((const __m128i*)(r->icache_tags + first));
        const __m128i shadows = _mm_loadu_si128((const __m128i*)(r->icache_shadow_tags + first));
        const unsigned mask = (unsigned)_mm_movemask_ps(_mm_castsi128_ps(
            _mm_andnot_si128(_mm_cmpeq_epi32(shadows,keys), _mm_cmpeq_epi32(tags,keys))));
        if (!mask) continue;
#elif defined(__ARM_NEON)
        const uint32x4_t keys = vdupq_n_u32(key);
        const uint32x4_t tags = vld1q_u32(r->icache_tags + first);
        const uint32x4_t shadows = vld1q_u32(r->icache_shadow_tags + first);
        const uint32x4_t matches = vbicq_u32(vceqq_u32(tags,keys),vceqq_u32(shadows,keys));
        const uint32x2_t any = vorr_u32(vget_low_u32(matches),vget_high_u32(matches));
        if (!(vget_lane_u32(any,0) | vget_lane_u32(any,1))) continue;
        const unsigned mask = 15;
#else
        const unsigned mask = 15;
#endif
        for (unsigned lane = 0; lane < 4; ++lane) {
            const unsigned i = first + lane;
            if ((mask & (1u << lane)) && r->icache_tags[i] == key && r->icache_shadow_tags[i] != key) {
                const uint32_t* source = mem_base_u32(r->mem->base,(physical_page << CI_PAGE_SHIFT) | ((i & 127) * 32));
                memcpy(r->icache_shadow_words[i], source, 32);
                r->icache_shadow_tags[i] = key;
            }
        }
    }
}
static CI_COLD_NOINLINE struct cached_block* ci_build_block(struct r4300_core* r4300, uint32_t pc, uint32_t physical_page)
{
    struct r4300_jit_state* state = r4300->jit;
    struct cached_set* set = &state->sets[ci_hash_pc(pc) & state->set_mask];
    struct cached_block* block = &set->ways[set->next_replace];
    const uint32_t* op_ptr;
    uint32_t instruction_image[1024];
    unsigned int max_count, page_count;
    unsigned int i;



    set->next_replace ^= 1;
#ifdef HAVE_N64EMUJIT
    if (state->jit && block->valid && block->virtual_pc != pc) ++state->jit_replacements;
#endif
    block->valid = 0;
#ifdef HAVE_N64EMUJIT
    block->native_entry = block->native_one_entry = NULL;
    block->native_link_replace = 0;
    memset(block->native_links,0,sizeof(block->native_links));
#ifdef N64EMUJIT_PROFILE
    block->profile_entries = 0;
#endif
#endif
    block->count = 0;
    block->has_delay = 0;
    block->idle_end = 0;
    block->ram_poll = 0;
    block->successors[0] = block->successors[1] = NULL;
    block->next_successor = 0;

    op_ptr = fast_mem_access(r4300, pc);
    if (CI_UNLIKELY(op_ptr == NULL))
        return NULL;
    op_ptr=ci_instruction_source(r4300,pc,physical_page,instruction_image);

    page_count = (CI_PAGE_SIZE - (pc & (CI_PAGE_SIZE - 1))) >> 2;
    max_count = page_count;
    if (max_count > CI_BLOCK_INSTRUCTIONS)
        max_count = CI_BLOCK_INSTRUCTIONS;

    for (i = 0; i < max_count; ++i)
    {
        const uint32_t instruction_pc = pc + (i << 2);
        const uint32_t op = op_ptr[i];
        /* Idle-loop recognition must not depend on the decoded block size. */
        const uint32_t next_op = (i + 1 < page_count) ? op_ptr[i + 1] : UINT32_C(0xffffffff);
        const enum r4300_opcode opcode = r4300_get_idec(op)->opcode;
        const int idle = ci_can_use_idle_handler(opcode, instruction_pc, op, next_op);
        r4300_op_handler handler = r4300_ops_decode(op, idle);

        if (handler == NULL)
        {
            if (i == 0)
                return NULL;
            break;
        }

        block->handlers[i] = handler;
        block->instructions[i].op = op;
        /* COP1 charges its extra latency in the handler after commit. All
         * other base latencies depend only on the encoded instruction. */
        block->instructions[i].cycles = (uint8_t)((op >> 26) == 17 ? 1 : r4300_base_cycles(op, 0));
        block->instructions[i].direct_kind = ci_classify_direct(op);
        block->instructions[i].ram_kind = ci_classify_ram(opcode);
        block->instructions[i].meta = (uint8_t)(
            (ci_classify_fast_op(opcode, op) << CI_META_FAST_SHIFT) |
            (ci_is_ram_memory_opcode(opcode) ? CI_FLAG_RAM_MEMORY : 0) |
            (ci_may_invalidate_code_opcode(opcode) ? CI_FLAG_MAY_INVALIDATE : 0));
        block->count = (uint8_t)(i + 1);

        if (ci_is_block_end_opcode(opcode))
        {
            block->idle_end = idle;
            if (ci_has_delay_slot(opcode) && i + 1 < max_count)
            {
                const uint32_t delay_op = op_ptr[i + 1];
                const uint32_t delay_pc = instruction_pc + 4;
                const uint32_t delay_next_op =
                    (i + 2 < max_count) ? op_ptr[i + 2] : UINT32_C(0xffffffff);
                const enum r4300_opcode delay_opcode = r4300_get_idec(delay_op)->opcode;
                const int delay_idle =
                    ci_can_use_idle_handler(delay_opcode, delay_pc, delay_op, delay_next_op);
                r4300_op_handler delay_handler = r4300_ops_decode(delay_op, delay_idle);

                if (delay_handler != NULL)
                {
                    block->delay_handler = delay_handler;
                    block->delay_op = delay_op;
                    block->delay_fast_op = ci_classify_fast_op(delay_opcode, delay_op);
                    block->has_delay = 1;
                }
            }
            break;
        }
    }

    if (block->count == 0)
        return NULL;

    for (i = 0; i + 1 < block->count; ++i) {
        if ((block->instructions[i].op >> 26) == 15 &&
            interp_lui_pair(block->instructions[i].op, block->instructions[i + 1].op))
            block->instructions[i].meta = (uint8_t)(CI_FAST_LUI_PAIR << CI_META_FAST_SHIFT);
    }
    /* Keep recognition out of the dispatch loop. Both halves must share
     * this tracked code page, so normal invalidation covers the whole plan. */
    if (block->count == 5 && block->has_delay && block->delay_op == 0 &&
        (op_ptr[0] >> 26) == 15 && (op_ptr[4] >> 26) == 4) {
        uint32_t target = pc + 20 + (int32_t)(int16_t)op_ptr[4] * 4;
        if ((pc >> 12) == (target >> 12) && (target & 4095) <= 4096 - 16 &&
            (pc & UINT32_C(0xe0000000)) == UINT32_C(0x80000000)) {
            const uint32_t* second = op_ptr + ((int32_t)(target & 4095) - (int32_t)(pc & 4095)) / 4;
            block->ram_poll = interp_ram_poll_decode(&block->poll, pc, op_ptr, target, second);
        }
    }
    if (!r4300->cache_timing && block->count == 1 && block->has_delay && page_count >= 5 &&
        interp_thread_poll_shape(pc, op_ptr) &&
        interp_thread_poll_getter(r4300, pc, op_ptr)) block->ram_poll = 2;
    if(!block->ram_poll && block->has_delay && (block->count==2 || block->count==3) && page_count>block->count &&
        interp_simple_poll_decode(&block->simple_poll,pc,op_ptr,block->count+1))block->ram_poll=3;
    block->virtual_pc = pc;
    /* Keep the lookahead used by idle/delay decoding as well as the body.
     * Dirty code is reusable only after comparing every dependent word. */
    block->source_count = (uint8_t)(block->count + 2 < page_count ? block->count + 2 : page_count);
    memcpy(block->source_words, op_ptr, block->source_count * sizeof(uint32_t));
    block->physical_page = physical_page;
    block->page_generation = state->page_generation[physical_page];
    block->epoch = state->epoch;
    block->valid = 1;
    ++state->decoded_blocks;
    ci_page_set_cached(state, physical_page);
    return block;
}

static CI_FORCE_INLINE int ci_block_matches(const struct cached_block* block,
                                                  const struct r4300_jit_state* state,
                                                  uint32_t pc,
                                                  uint32_t physical_page)
{
    return block->valid &&
           block->virtual_pc == pc &&
           block->physical_page == physical_page &&
           block->epoch == state->epoch &&
           block->page_generation == state->page_generation[physical_page];
}

static CI_FORCE_INLINE int ci_mapping_matches(struct r4300_core* r4300, const struct cached_block* block)
{
    if ((block->virtual_pc & UINT32_C(0xc0000000)) == UINT32_C(0x80000000)) return 1;
    uint32_t mapped = r4300->cp0.tlb.LUT_r[block->virtual_pc >> CI_PAGE_SHIFT];
    return mapped != 0 && ((mapped & UINT32_C(0x1fffffff)) >> CI_PAGE_SHIFT) == block->physical_page;
}

static CI_COLD_NOINLINE int ci_verify_dirty_block(struct r4300_core* r, struct cached_block* block,
    uint32_t pc, uint32_t physical_page)
{
    if (!block->valid || block->ram_poll ||
        block->virtual_pc != pc || block->physical_page != physical_page) return 0;
    if (block->epoch == r->jit->epoch &&
        block->page_generation == r->jit->page_generation[physical_page]) return 1;
    const uint32_t* source = fast_mem_access(r, pc);
    if (!source || !ci_instruction_matches(r, pc, physical_page, block->source_words, block->source_count)) {
#ifdef HAVE_N64EMUJIT
        ++r->jit->jit_verifications[1];
#endif
        return 0;
    }
    if (block->epoch != r->jit->epoch || block->page_generation != r->jit->page_generation[physical_page]) {
        ++r->jit->restored_blocks;
#ifdef HAVE_N64EMUJIT
        ++r->jit->jit_verifications[0];
#endif
    }
    /* A data write elsewhere on the page or an unchanged TLB mapping does
     * not change the compiled instructions. Retain code and hotness, but
     * restore write tracking before any native execution resumes. */
    block->epoch = r->jit->epoch;
    block->page_generation = r->jit->page_generation[physical_page];
    ci_page_set_cached(r->jit, physical_page);
    return 1;
}

static struct cached_block* ci_lookup_block(struct r4300_core* r4300, uint32_t pc)
{
    struct r4300_jit_state* state = r4300->jit;
    struct cached_set* set;
    struct cached_block* block;
    uint32_t physical_page;
    const unsigned int recent_index = ci_hash_pc(pc) & state->set_mask;
    struct cached_block* previous = state->previous_block;

    /* Most block edges have one or two destinations. Validate linked blocks
     * just like recent hits: slots may be replaced, and writes/TLB changes
     * must never let a link bypass page generations or the mapping epoch. */
    if (previous != NULL) {
        for (unsigned edge = 0; edge < 2; ++edge) {
            block = previous->successors[edge];
            if (block != NULL && block->valid && block->virtual_pc == pc &&
                block->epoch == state->epoch &&
                block->page_generation == state->page_generation[block->physical_page] &&
                ci_mapping_matches(r4300, block)) {
                state->previous_block = block;
                return block;
            }
        }
    }

    block = state->recent_blocks[recent_index];
    if (CI_LIKELY(block != NULL &&
                  block->valid &&
                  block->virtual_pc == pc &&
                  block->epoch == state->epoch &&
                  block->page_generation == state->page_generation[block->physical_page] &&
                  ci_mapping_matches(r4300, block)))
        goto found;

    if (CI_UNLIKELY(!ci_translate_exec_page(r4300, pc, &physical_page)))
        return NULL;

    set = &state->sets[ci_hash_pc(pc) & state->set_mask];

    for (unsigned way = 0; way < CI_WAYS; ++way) {
        block = &set->ways[way];
        if (ci_verify_dirty_block(r4300, block, pc, physical_page)) {
            set->next_replace = way ^ 1;
            state->recent_blocks[recent_index] = block;
            goto found;
        }
    }

    block = &set->ways[0];
    if (CI_LIKELY(ci_block_matches(block, state, pc, physical_page)))
    {
        set->next_replace = 1;
        state->recent_blocks[recent_index] = block;
        goto found;
    }

    block = &set->ways[1];
    if (CI_LIKELY(ci_block_matches(block, state, pc, physical_page)))
    {
        set->next_replace = 0;
        state->recent_blocks[recent_index] = block;
        goto found;
    }

    block = ci_build_block(r4300, pc, physical_page);
    if (block != NULL)
        state->recent_blocks[recent_index] = block;
found:
    if (block != NULL) {
        if (previous != NULL) {
            previous->successors[previous->next_successor] = block;
            previous->next_successor ^= 1;
        }
        state->previous_block = block;
    }
    return block;
}

static void ci_bump_page(struct r4300_jit_state* state, uint32_t physical_page)
{
    if (!ci_page_is_cached(state, physical_page))
        return;

    ci_page_clear_cached(state, physical_page);
    if (++state->page_generation[physical_page] == 0)
    {
        memset(state->sets, 0, (state->set_mask + 1) * sizeof(*state->sets));
        memset(state->page_generation, 0, sizeof(state->page_generation));
        memset(state->page_cached, 0, sizeof(state->page_cached));
        if (state->fastmem) r4300_fastmem_refresh(state->fastmem);
        ++state->epoch;
        if (state->epoch == 0)
            state->epoch = 1;
    }
}

static int ci_virtual_to_physical_page_noexcept(struct r4300_core* r4300, uint32_t address, uint32_t* physical_page)
{
    uint32_t physical;

    if ((address & UINT32_C(0xc0000000)) == UINT32_C(0x80000000))
    {
        physical = address & UINT32_C(0x1fffffff);
    }
    else if (address < UINT32_C(0x20000000))
    {
        physical = address;
    }
    else
    {
        uint32_t mapped = r4300->cp0.tlb.LUT_w[address >> CI_PAGE_SHIFT];
        if (mapped == 0)
            mapped = r4300->cp0.tlb.LUT_r[address >> CI_PAGE_SHIFT];
        if (mapped == 0)
            return 0;
        physical = mapped & UINT32_C(0x1fffffff);
    }

    *physical_page = physical >> CI_PAGE_SHIFT;
    return 1;
}

static int fastmem_ram_page(struct r4300_fastmem* f, uint32_t physical, int write)
{
    if ((uint64_t)physical + 4096 > f->ram_size) return 0;
    const struct memory* mem = f->owner->mem;
    const struct mem_handler* h = &mem->handlers[physical >> 16];
    if (h->opaque == f->owner->rdram &&
        (write ? h->write32 == write_rdram_dram : h->read32 == read_rdram_dram)) return 1;
    const struct mem_handler* notification = &mem->cpu_notification;
    return mem->cpu_notification_query && h->opaque == notification->opaque &&
        (write ? h->write32 == notification->write32 : h->read32 == notification->read32) &&
        mem->cpu_notification_query(notification->opaque, physical,
            write ? MEMORY_NOTIFICATION_FAST_WRITE_PAGE : MEMORY_NOTIFICATION_FAST_READ_PAGE);
}
static void fastmem_unprotect_page(struct r4300_fastmem* f, uint32_t page)
{
    f->physical_write[page] = fastmem_ram_page(f, page << 12, 1) ? f->ram + (uintptr_t)page * 4096 : f->guard;
}
static void fastmem_refresh_physical_page(struct r4300_fastmem* f, unsigned page)
{
    uint32_t physical = page << 12;
    f->physical_read[page] = fastmem_ram_page(f, physical, 0) ? f->ram + physical : f->guard;
    f->physical_write[page] = fastmem_ram_page(f, physical, 1) &&
        !(f->owner->cached_code_pages && ((f->owner->cached_code_pages[page >> 6] >> (page & 63)) & 1)) ?
        f->ram + physical : f->guard;
}
void r4300_fastmem_notification_changed(struct memory* mem, uint32_t address, uint32_t bytes)
{
    if (!mem) return;
    struct r4300_fastmem* f = mem->cpu_fastmem;
    if (!f || !bytes || address >= f->ram_size) return;
    uint64_t end = (uint64_t)address + bytes;
    if (end > f->ram_size) end = f->ram_size;
    for (unsigned page = address >> 12; page <= (unsigned)((end - 1) >> 12); ++page)
        fastmem_refresh_physical_page(f, page);
}
void r4300_fastmem_region_changed(struct memory* mem, uint16_t region)
{
    struct r4300_fastmem* f = mem->cpu_fastmem;
    if (!f || region >= 128) return;
    for (unsigned page = (unsigned)region * 16; page < ((unsigned)region + 1) * 16; ++page)
        fastmem_refresh_physical_page(f, page);
}

void r4300_fastmem_tlb_page(struct tlb* tlb, uint32_t page)
{
    struct r4300_fastmem* f = tlb->fastmem;
    uint32_t address = page << 12;
    int direct = (address & UINT32_C(0xc0000000)) == UINT32_C(0x80000000);
    uint32_t r = direct ? address : tlb->LUT_r[page];
    uint32_t w = direct ? address : tlb->LUT_w[page];
    uint32_t rp = r & UINT32_C(0x1ffff000), wp = w & UINT32_C(0x1ffff000);
    f->read[page] = r && (uint64_t)rp + 4096 <= f->ram_size ? &f->physical_read[rp >> 12] : &f->guard;
    f->write[page] = w && (uint64_t)wp + 4096 <= f->ram_size ? &f->physical_write[wp >> 12] : &f->guard;
}

void r4300_fastmem_refresh(struct r4300_fastmem* f)
{
    for (unsigned region = 0; region < 128; ++region) r4300_fastmem_region_changed(f->owner->mem, region);
    for (unsigned p = 0; p < 0x100000; ++p) r4300_fastmem_tlb_page(&f->owner->cp0.tlb, p);
}

struct r4300_fastmem* r4300_fastmem_create(struct r4300_core* r, void* guard)
{
    if (!guard || !r->rdram || !r->rdram->dram || r->rdram->dram_size > 8 * 1024 * 1024) return NULL;
    struct r4300_fastmem* f = calloc(1, sizeof(*f));
    if (!f) return NULL;
    f->owner = r; f->guard = (uintptr_t)guard;
    f->ram = (uintptr_t)r->rdram->dram; f->ram_size = r->rdram->dram_size;
    r->cp0.tlb.fastmem = f;
    r->mem->cpu_fastmem = f;
    r4300_fastmem_refresh(f);
    return f;
}
void r4300_fastmem_destroy(struct r4300_fastmem* f)
{
    if (f) {
        f->owner->cp0.tlb.fastmem = NULL;
        if (f->owner->mem->cpu_fastmem == f) f->owner->mem->cpu_fastmem = NULL;
    }
    free(f);
}

int r4300_jit_init(struct r4300_core* r4300)
{
#ifndef HAVE_N64EMUJIT
    (void)r4300;
    return 1;
#else
    if (r4300->jit != NULL)
        return 1;

    r4300->jit = (struct r4300_jit_state*)calloc(1, sizeof(*r4300->jit));
    if (r4300->jit == NULL)
        return 0;
    unsigned set_count = CI_SET_COUNT;
#ifdef HAVE_N64EMUJIT
#ifndef CI_JIT_SET_COUNT
#define CI_JIT_SET_COUNT CI_CACHED_SET_COUNT
#endif
    if (r4300->emumode == EMUMODE_DYNAREC) set_count = CI_JIT_SET_COUNT;
#endif
    r4300->jit->set_mask = set_count - 1;
    r4300->jit->sets = calloc(set_count, sizeof(*r4300->jit->sets));
    if (!r4300->jit->sets) { r4300_jit_destroy(r4300); return 0; }
    r4300->jit->recent_blocks = calloc(set_count, sizeof(*r4300->jit->recent_blocks));
    if (!r4300->jit->recent_blocks) { r4300_jit_destroy(r4300); return 0; }

    r4300->jit->epoch = 1;
    r4300->cached_code_pages = r4300->jit->page_cached;
    r4300->code_page_generation = r4300->jit->page_generation;
#ifdef HAVE_N64EMUJIT
    if (r4300->emumode == EMUMODE_DYNAREC) {
        r4300->jit->jit = n64emujit_create();
        if (!r4300->jit->jit) {
            r4300_jit_destroy(r4300);
            return 0;
        }
        if (!r4300->cp0.overclock_shift)
            r4300->jit->fastmem = r4300_fastmem_create(r4300, n64emujit_fault_guard(r4300->jit->jit));
    }
#endif
    return 1;
#endif
}

void r4300_jit_destroy(struct r4300_core* r4300)
{
    if (r4300->jit) r4300_fastmem_destroy(r4300->jit->fastmem);
#ifdef HAVE_N64EMUJIT
    if (r4300->jit) n64emujit_destroy(r4300->jit->jit);
#endif
    if (r4300->jit) free(r4300->jit->sets);
    if (r4300->jit) free(r4300->jit->recent_blocks);
    free(r4300->jit);
    r4300->jit = NULL;
    r4300->cached_code_pages = NULL;
    r4300->code_page_generation = NULL;
    r4300->execute_one = NULL;
}
void r4300_jit_cache_stats(struct r4300_core* r, uint64_t stats[2])
{
    stats[0] = r->jit ? r->jit->decoded_blocks : 0;
    stats[1] = r->jit ? r->jit->restored_blocks : 0;
}
void r4300_jit_host_fault_stats(struct r4300_core* r, uint64_t stats[2])
{
    stats[0] = r->jit && r->jit->fastmem != NULL;
#ifdef HAVE_N64EMUJIT
    stats[1] = r->jit ? n64emujit_fault_count(r->jit->jit) : 0;
#else
    stats[1] = 0;
#endif
}

void r4300_jit_tlb_changed(struct r4300_core* r4300)
{
#ifdef HAVE_N64EMUJIT
    struct r4300_jit_state* state=r4300->jit;
    if(state && ++state->fetch_generation==0) {
        state->fetch_generation=1;
        memset(state->fetch_cache,0,sizeof(state->fetch_cache));
        memset(state->data_cache,0,sizeof(state->data_cache));
    }
#else
    (void)r4300;
#endif
}
int r4300_jit_mapped_cached(struct r4300_core* r, uint32_t address)
{
#ifdef HAVE_N64EMUJIT
    struct r4300_jit_state* s=r->jit;
    if(s) {
        struct n64emujit_fetch_cache* slot=&s->data_cache[(address>>12)&63];
        uint32_t tag=UINT32_C(0x80000000)|((address>>12)<<8)|(r->cp0.regs[CP0_ENTRYHI_REG]&255);
        if(slot->tag==tag && slot->generation==s->fetch_generation)return slot->cached;
        slot->cached=r4300_mapped_access_cached_scan(r,address);
        slot->tag=tag;slot->generation=s->fetch_generation;
        return slot->cached;
    }
#endif
    return r4300_mapped_access_cached_scan(r,address);
}
void r4300_jit_invalidate(struct r4300_core* r4300, uint32_t address, size_t size)
{
    struct r4300_jit_state* state = r4300->jit;
    uint64_t first;
    uint64_t last;
    uint64_t page_address;

    if (state == NULL)
        return;

    if (size == 0)
    {
        r4300_jit_tlb_changed(r4300);
        ++state->epoch;
        memset(state->page_cached, 0, sizeof(state->page_cached));
        if (state->fastmem) r4300_fastmem_refresh(state->fastmem);
        if (state->epoch == 0)
        {
            memset(state->sets, 0, (state->set_mask + 1) * sizeof(*state->sets));
            memset(state->recent_blocks, 0, (state->set_mask + 1) * sizeof(*state->recent_blocks));
            memset(state->page_generation, 0, sizeof(state->page_generation));
            state->previous_block = NULL;
            state->pending_delay_valid = 0;
            state->epoch = 1;
        }
        return;
    }

    first = address & ~(uint64_t)(CI_PAGE_SIZE - 1);
    last = ((uint64_t)address + size - 1) & ~(uint64_t)(CI_PAGE_SIZE - 1);

    for (page_address = first; page_address <= last; page_address += CI_PAGE_SIZE)
    {
        uint32_t physical_page;
        if (ci_virtual_to_physical_page_noexcept(r4300, (uint32_t)page_address, &physical_page)) {
            if(r4300->cache_timing && ci_page_is_cached(state,physical_page)) {
                ci_snapshot_icache_page(r4300,physical_page);
            }
            ci_bump_page(state, physical_page);
        }

        if (page_address + CI_PAGE_SIZE > UINT32_MAX)
            break;
    }
}

static CI_FORCE_INLINE int ci_execute_hot_fast_op(struct r4300_core* r4300, uint8_t fast_op, uint32_t op)
{
    int64_t* const regs = r4300->regs;

    if (CI_LIKELY(fast_op == CI_FAST_ADDIU))
    {
        const unsigned int rs = (op >> 21) & 31;
        const unsigned int rt = (op >> 16) & 31;
        regs[rt] = ci_se32((uint32_t)regs[rs] + (uint32_t)(int32_t)(int16_t)op);
        return 1;
    }

    if (CI_LIKELY(fast_op == CI_FAST_ADDU))
    {
        const unsigned int rs = (op >> 21) & 31;
        const unsigned int rt = (op >> 16) & 31;
        const unsigned int rd = (op >> 11) & 31;
        regs[rd] = ci_se32((uint32_t)regs[rs] + (uint32_t)regs[rt]);
        return 1;
    }

    const unsigned int rs = (op >> 21) & 31, rt = (op >> 16) & 31;
    const unsigned int rd = (op >> 11) & 31, sa = (op >> 6) & 31;
    switch (fast_op) {
    case CI_FAST_NOP: break;
    case CI_FAST_AND: regs[rd] = regs[rs] & regs[rt]; break;
    case CI_FAST_ANDI: regs[rt] = regs[rs] & (uint16_t)op; break;
    case CI_FAST_OR: regs[rd] = regs[rs] | regs[rt]; break;
    case CI_FAST_ORI: regs[rt] = regs[rs] | (uint16_t)op; break;
    case CI_FAST_XOR: regs[rd] = regs[rs] ^ regs[rt]; break;
    case CI_FAST_XORI: regs[rt] = regs[rs] ^ (uint16_t)op; break;
    case CI_FAST_NOR: regs[rd] = ~(regs[rs] | regs[rt]); break;
    case CI_FAST_SUBU: regs[rd] = ci_se32((uint32_t)regs[rs] - (uint32_t)regs[rt]); break;
    case CI_FAST_LUI_PAIR:
    case CI_FAST_LUI: regs[rt] = ci_se32((uint32_t)(uint16_t)op << 16); break;
    case CI_FAST_SLL: regs[rd] = ci_se32((uint32_t)regs[rt] << sa); break;
    case CI_FAST_SRL: regs[rd] = ci_se32((uint32_t)regs[rt] >> sa); break;
    case CI_FAST_SRA: regs[rd] = ci_se32((uint32_t)(regs[rt] >> sa)); break;
    case CI_FAST_SLLV: regs[rd] = ci_se32((uint32_t)regs[rt] << (regs[rs] & 31)); break;
    case CI_FAST_SRLV: regs[rd] = ci_se32((uint32_t)regs[rt] >> (regs[rs] & 31)); break;
    case CI_FAST_SRAV: regs[rd] = ci_se32((uint32_t)(regs[rt] >> (regs[rs] & 31))); break;
    case CI_FAST_SLT: regs[rd] = regs[rs] < regs[rt]; break;
    case CI_FAST_SLTU: regs[rd] = (uint64_t)regs[rs] < (uint64_t)regs[rt]; break;
    case CI_FAST_SLTI: regs[rt] = regs[rs] < (int64_t)(int16_t)op; break;
    case CI_FAST_SLTIU: regs[rt] = (uint64_t)regs[rs] < (uint64_t)(int64_t)(int16_t)op; break;
    default: return 0;
    }
    return 1;
}

static CI_FORCE_INLINE void ci_execute_cached_instruction(struct r4300_core* r4300,
                                                          r4300_op_handler handler,
                                                          uint32_t op,
                                                          uint8_t fast_op,
                                                          uint32_t pc)
{
    ++r4300->retired_ops;
    if (!r4300_begin_instruction(r4300, op, pc)) return;
    if (CI_LIKELY(fast_op != CI_FAST_NONE))
    {
        if (!ci_execute_hot_fast_op(r4300, fast_op, op)) ci_execute_fast_op(r4300, fast_op, op);
        r4300->instruction_pc.addr = pc + 4;
    }
    else
    {
        if (!interp_word_memory(r4300, op)) handler(r4300, op);
    }
    r4300->regs[0] = 0;
    if (!r4300->delay_slot && r4300->cp0.cycle_count >= 0)
        gen_interrupt(r4300);
}

static CI_FORCE_INLINE void ci_execute_one(struct r4300_core* r4300)
{
    if (r4300->instruction_pc.addr & 3) { r4300_ops_execute_one(r4300); return; }
    struct r4300_jit_state* state = r4300->jit;
    const uint32_t pc = r4300->instruction_pc.addr;

    if (CI_LIKELY(state != NULL && state->pending_delay_valid && state->pending_delay_pc == pc))
    {
        r4300_op_handler handler = state->pending_delay_handler;
        const uint32_t op = state->pending_delay_op;
        const uint8_t fast_op = state->pending_delay_fast_op;
        state->pending_delay_valid = 0;
        ci_execute_cached_instruction(r4300, handler, op, fast_op, pc);
        return;
    }

    r4300_ops_execute_one(r4300);

}

#ifdef HAVE_N64EMUJIT
static CI_FORCE_INLINE int ci_jit_step_finished(struct r4300_core* r, struct cached_block* block, uint32_t pc)
{
    struct r4300_jit_state* state = r->jit;
    r->regs[0] = 0;
    r4300_finish_irq_writeback(r);
    const bool mmio_changed_gpr = r->mmio_changed_gpr;
    r->mmio_changed_gpr = false;
    if (!r->delay_slot && r->cp0.cycle_count >= 0) {
        gen_interrupt(r);
        return 0;
    }
    if (mmio_changed_gpr || breakloop || r->prefetch_valid || r->irq_writeback_pending ||
        r->write_buffer_pending || r->instruction_pc.addr != pc + 4) return 0;
    return block->epoch == state->epoch &&
           block->page_generation == state->page_generation[block->physical_page] &&
           ci_mapping_matches(r, block);
}

static CI_FORCE_INLINE int ci_jit_nop_step(struct r4300_core* r, struct cached_block* block, unsigned i)
{
    struct r4300_jit_state* state = r->jit;
    const uint32_t pc = block->virtual_pc + i * 4;
    if (state->fastmem) n64emujit_fault_resolve(state->jit, r, 0);
#ifdef N64EMUJIT_PROFILE
    ++state->profile_slow[0]; ++state->profile_special[0];
#endif
    /* DMA polling replays long NOP prefixes. Specialize the constant opcode
     * and inline this path into region replay, retaining every fetch, clock,
     * interrupt boundary and code/mapping validity check. */
    if (!r4300_begin_instruction_cycles(r, 0, pc, 1, r->cache_timing)) return 0;
    ++r->retired_ops;
    r->instruction_pc.addr = pc + 4;
    state->pending_delay_valid = 0;
    return ci_jit_step_finished(r, block, pc);
}

/* Precise stubs retain the shared instruction ordering and delay-slot rules.
 * Native guards/timing commit in machine code. A memory stub writes back its
 * prefix before calling here, and reloads its allocation before resuming. */
#include <assert.h>
#include "jit/alu_region.h"

static int ci_jit_step(struct r4300_core* r, void* opaque, unsigned i, unsigned phase)
{
    struct cached_block* block = opaque;
    struct r4300_jit_state* state = r->jit;
    uint32_t pc = block->virtual_pc + i * 4;
    if (state->fastmem) n64emujit_fault_resolve(state->jit, r, i < block->count ? block->instructions[i].op : 0);

    unsigned count = (phase >> 8) & 63;
    if ((phase & 255) == 12) {
        unsigned base=0;
        for(unsigned n=0;n<count;++n)base+=block->instructions[i+n].cycles;
        if(!ci_alu_region_admitted(r,pc,count,base))
            return ci_jit_step(r,block,i,5|(count<<8))?2:0;
        /* The admission bound prevents events throughout this nontrapping
         * register-only run. Keep the exact fetch, prefetch and hazard order;
         * native arithmetic observes no intermediate timing state. */
        if (r->cache_timing) {
            for (unsigned n=0; n<count; ++n) {
                unsigned index=i+n;
                int ok=r4300_begin_instruction_cycles(r,block->instructions[index].op,
                    pc+n*4,block->instructions[index].cycles,r->cache_timing);
                assert(ok);(void)ok;
            }
        } else {
            r4300_pipeline_reset(r);
            cp0_step_cycles(&r->cp0,base + count * r4300_cached_issue_reservation(r->compat_issue_clock,0));
        }
        state->pending_delay_valid=0;
        r->retired_ops+=count;state->jit_fast_commits+=count;
        r->regs[0]=0;r->instruction_pc.addr=pc+count*4;
        return 1;
    }
    if ((phase & 255) == 5) {
#ifdef N64EMUJIT_PROFILE
        ++state->profile_regions[count];
#endif
        for (unsigned n = 0; n < count; ++n) {
            const unsigned index = i + n;
            if (index < block->count && block->instructions[index].op == 0) {
                if (!ci_jit_nop_step(r, block, index)) return 0;
            } else if (!ci_jit_step(r, block, index, 2)) return 0;
        }
        return 1;
    }

    /* A precise branch may already have executed a sequential slot. */
    if (i >= block->count) { ci_execute_one(r); return 0; }
    uint32_t op = block->instructions[i].op;
    if (phase == 2 && op == 0) return ci_jit_nop_step(r, block, i);
#ifdef N64EMUJIT_PROFILE
    if (phase == 2) {
        ++state->profile_slow[op >> 26];
        if (!(op >> 26)) ++state->profile_special[op & 63];
        if ((op >> 26) == 17) ++state->profile_cop1[(op >> 21) & 31];
    }
#endif
    if (phase != 1) {
        if (!r4300_begin_instruction_cycles(r, op, pc, block->instructions[i].cycles, r->cache_timing)) return 0;
        if (phase == 0) return 1;
        if (phase == 11) {
            r->instruction_pc.addr = pc;
            if (!check_cop1_unusable(r)) return 1;
            r->regs[0] = 0; ++r->retired_ops;
            if (r->cp0.cycle_count >= 0) gen_interrupt(r);
            return 0;
        }
        r->instruction_pc.addr = pc;
        if (block->has_delay && i + 1 == block->count) {
            /* The branch itself precedes the precisely executed slot. */
            state->pending_delay_handler = block->delay_handler;
            state->pending_delay_op = block->delay_op;
            state->pending_delay_fast_op = block->delay_fast_op;
            state->pending_delay_pc = pc + 4;
            state->pending_delay_valid = 1;
        }
        ++r->retired_ops;
        if (block->instructions[i].direct_kind == 1) r4300_ops_fpu_arithmetic(r, op);
        else if (block->instructions[i].direct_kind == 2) r4300_ops_fpu_compare(r, op);
        else if (block->instructions[i].direct_kind == 3) interp_fpu_move(r, op);
        else if (block->instructions[i].direct_kind == 4) {
            uint32_t value = r4300_read_count(r);
            r->regs[(op >> 16) & 31] = (op & (1u << 21)) ? (int64_t)value : (int64_t)(int32_t)value;
            r->instruction_pc.addr += 4;
        }
        else if (!interp_word_memory(r, op) && !interp_equal_branch(r, op, block->idle_end, ci_execute_one))
            block->handlers[i](r, op);
        state->pending_delay_valid = 0;
    } else {++r->retired_ops;r->instruction_pc.addr = pc + 4;}
    return ci_jit_step_finished(r, block, pc);
}

static n64emujit_entry ci_jit_link(struct r4300_core* r)
{
    if (breakloop || r->prefetch_valid || r->irq_writeback_pending || r->delay_slot || r->stop ||
        r->pc_extension || (r->instruction_pc.addr & 3) ||
        ((r->cp0.regs[CP0_STATUS_REG] & CP0_STATUS_MODE_MASK) &&
         !(r->cp0.regs[CP0_STATUS_REG] & (CP0_STATUS_EXL | CP0_STATUS_ERL)))) return NULL;
    struct r4300_jit_state* state = r->jit;
    uint32_t pc = r->instruction_pc.addr;
    /* Do not fetch, compile, run a polling shortcut or recycle an arena from
     * a generated frame. A miss returns to the normal CPU dispatcher. */
    struct cached_block* next = state->recent_blocks[ci_hash_pc(pc) & state->set_mask];
    if (!next || !next->valid || next->virtual_pc != pc || next->ram_poll ||
        next->epoch != state->epoch ||
        next->page_generation != state->page_generation[next->physical_page] ||
        !ci_mapping_matches(r, next) ||
        !n64emujit_entry_valid(state->jit, next->native_entry, next->native_generation)) return NULL;
    struct cached_block* previous = state->previous_block;
    /* Fixed KSEG edges need no mapping load. Mapped edges guard the live LUT
     * entry in assembly; cache attributes remain live in the target body. */
    if (previous) {
        unsigned slot = previous->native_links[0].pc == pc ? 0 : previous->native_links[1].pc == pc ? 1 : previous->native_link_replace++ & 1;
        struct n64emujit_link_cache* cache = &previous->native_links[slot];
        cache->pc = pc; cache->epoch = state->epoch;
        cache->page_generation = state->page_generation[next->physical_page];
        cache->expected_entry = next->native_entry; cache->body = next->native_chain_entry;
        cache->current_entry = &next->native_entry;
        cache->current_page_generation = &state->page_generation[next->physical_page];
        cache->current_mapping = (pc & UINT32_C(0xc0000000)) == UINT32_C(0x80000000) ? NULL : &r->cp0.tlb.LUT_r[pc >> CI_PAGE_SHIFT];
        cache->mapping = cache->current_mapping ? *cache->current_mapping : 0;
        cache->current_segment_generation = n64emujit_entry_generation_ptr(state->jit,next->native_entry);
        cache->segment_generation = next->native_generation;
        cache->target_block = next;
        cache->profile_entries = NULL;
#ifdef N64EMUJIT_PROFILE
        cache->profile_entries = &next->profile_entries;
#endif
    }
    state->previous_block = next;
    ++state->jit_indirect_links;
#ifdef N64EMUJIT_PROFILE
    ++next->profile_entries;
#endif
    return next->native_chain_entry;
}

#ifdef N64EMUJIT_PROFILE
static int ci_jit_fpu_prepare(struct r4300_core* r, uint32_t op, uint64_t inputs[3], uint64_t* commits)
{
    ++r->jit->profile_fpu[op & 63];
    return r4300_ops_jit_fpu_prepare(r,op,inputs,commits);
}
#else
#define ci_jit_fpu_prepare r4300_ops_jit_fpu_prepare
#endif
static int ci_jit_fpu_finish(struct r4300_core* r, uint32_t op, uint64_t bits, unsigned flags)
{
    uint32_t pc = r->instruction_pc.addr;
    if ((op & 63) >= 48) r4300_ops_fpu_compare_finish(r, (int)(bits & 1));
    else r4300_ops_fpu_finish(r, op, bits, flags);
    r->regs[0] = 0;
    ++r->retired_ops;
    ++r->jit->jit_fast_commits;
    if (r->cp0.cycle_count >= 0) { gen_interrupt(r); return 0; }
    return !breakloop && r->instruction_pc.addr == pc + 4;
}

static void ci_execute_jit(struct r4300_core* r, int one)
{
#ifdef N64EMU_USF
    if (n64emu_usf_yield()) { breakloop = true; return; }
#endif
    if(r->prefetch_valid||r->irq_writeback_pending||r->write_buffer_pending||r->pc_extension||
        ((r->cp0.regs[CP0_STATUS_REG]&CP0_STATUS_MODE_MASK)&&
         !(r->cp0.regs[CP0_STATUS_REG]&(CP0_STATUS_EXL|CP0_STATUS_ERL)))){r4300_ops_execute_one(r);return;}
    /* A delay slot remains one precise instruction, never a nested native
     * compilation that could recycle the caller's executable arena. */
    if (r->delay_slot) { ci_execute_one(r); return; }
    if (r->instruction_pc.addr & 3) { r4300_ops_execute_one(r); return; }
    struct r4300_jit_state* state = r->jit;
    uint32_t pc = r->instruction_pc.addr;
    struct cached_block* block = ci_lookup_block(r, pc);
    if (!block) {
        if (r->instruction_pc.addr != pc) {
            cp0_step_cycles(&r->cp0, 1);
            if (r->cp0.cycle_count >= 0) gen_interrupt(r);
        } else r4300_ops_execute_one(r);
        return;
    }
#ifndef WTFN64_DISABLE_RAM_POLL
    if (!one && ((block->ram_poll == 1 && interp_ram_poll_advance(r, &block->poll)) ||
        (block->ram_poll == 2 && interp_thread_poll_advance(r, pc)) ||
        (block->ram_poll == 3 && interp_simple_poll_advance(r,&block->simple_poll)))) return;
#endif
    n64emujit_entry* entry = one ? &block->native_one_entry : &block->native_entry;
    uint64_t* generation = one ? &block->native_one_generation : &block->native_generation;
    if (!n64emujit_entry_valid(state->jit, *entry, *generation)) {
        ++state->jit_compile_misses[*entry != NULL];
        uint32_t ops[CI_BLOCK_INSTRUCTIONS];
        unsigned count = one ? 1 : block->count;
        for (unsigned i = 0; i < count; ++i) ops[i] = block->instructions[i].op;
        struct n64emujit_config config = {block->virtual_pc, block->physical_page, r->cache_timing, one ? NULL : ci_jit_link,
            block->delay_op, !one && block->has_delay, block->idle_end, &r->retired_ops, &state->jit_fast_commits,
            ci_jit_fpu_prepare, ci_jit_fpu_finish, one ? NULL : &block->native_chain_entry};
        config.compat_issue_clock = r->compat_issue_clock;
        config.break_requested = &breakloop;
        config.fast_memory_timing = r->fast_memory_timing;
        config.scaled_clock = r->cp0.overclock_shift != 0;
        config.fastmem = state->fastmem;
        config.links = one ? NULL : block->native_links;
        config.previous_block = &state->previous_block; config.epoch = &state->epoch;
        config.fetch_generation=&state->fetch_generation;
        config.fetch_cache=&state->fetch_cache[(block->virtual_pc>>12)&31];
        config.data_cache=state->data_cache;
        config.alu_regions=1;
        config.entries = NULL; config.linked_entries = NULL; config.direct_links = &state->jit_direct_links;
#ifdef N64EMUJIT_PROFILE
        config.profile = 1;
#endif
        *entry = n64emujit_compile_optimized(state->jit, block, ops, count, ci_jit_step, &config);
        *generation = n64emujit_generation(state->jit);
        if (!*entry) {
            core_log(CORE_LOG_ERROR, "n64emuJIT executable code allocation/protection failed; stopping CPU");
            r->stop = 1;
            breakloop = true;
            return;
        }
    }
    ++state->jit_dispatch_entries;
#ifdef N64EMUJIT_PROFILE
    ++block->profile_entries;
#endif
    if (state->fastmem) {
        void* previous_faults = n64emujit_fault_enter(state->jit);
        (*entry)(r);
        n64emujit_fault_leave(previous_faults);
    } else (*entry)(r);
}

void r4300_jit_execute_one(struct r4300_core* r) { ci_execute_jit(r, 1); }
void r4300_jit_run(struct r4300_core* r) { while (!breakloop) ci_execute_jit(r, 0); }
void r4300_jit_stats(struct r4300_core* r, uint64_t stats[4])
{
    struct r4300_jit_state* s = r->jit;
    n64emujit_stats(s ? s->jit : NULL, &stats[0], &stats[1]);
    stats[2] = s ? s->jit_dispatch_entries + s->jit_indirect_links + s->jit_direct_links : 0;
    stats[3] = s ? r->retired_ops : 0;
    if (s) core_log(CORE_LOG_INFO, "n64emuJIT cache: new=%llu recycled=%llu verified=%llu changed=%llu replaced=%llu",
        (unsigned long long)s->jit_compile_misses[0], (unsigned long long)s->jit_compile_misses[1],
        (unsigned long long)s->jit_verifications[0], (unsigned long long)s->jit_verifications[1], (unsigned long long)s->jit_replacements);
    if (s) core_log(CORE_LOG_INFO,"n64emuJIT links: direct=%llu",(unsigned long long)s->jit_direct_links);
    if (s && s->fastmem) core_log(CORE_LOG_INFO,"n64emuJIT host faults: %llu",(unsigned long long)n64emujit_fault_count(s->jit));
#ifdef N64EMUJIT_PROFILE
    if (s) {
        for (unsigned i = 0; i < 64; ++i)
            if (s->profile_slow[i] || s->profile_special[i] || s->profile_cop1[i] || s->profile_fpu[i])
                core_log(CORE_LOG_INFO,"n64emuJIT profile opcode %u: slow=%llu special=%llu cop1rs=%llu fpu=%llu", i,
                    (unsigned long long)s->profile_slow[i], (unsigned long long)s->profile_special[i],
                    (unsigned long long)s->profile_cop1[i], (unsigned long long)s->profile_fpu[i]);
        for (unsigned i = 1; i <= 32; ++i)
            if (s->profile_regions[i]) core_log(CORE_LOG_INFO,"n64emuJIT profile guard count %u: %llu",i,(unsigned long long)s->profile_regions[i]);
        for (unsigned rank = 0; rank < 24; ++rank) {
            struct cached_block* best = NULL;
            for (unsigned set = 0; set <= s->set_mask; ++set)
                for (unsigned way = 0; way < CI_WAYS; ++way) {
                    struct cached_block* b = &s->sets[set].ways[way];
                    if (b->valid && b->profile_entries && (!best || b->profile_entries > best->profile_entries)) best = b;
                }
            if (!best) break;
            core_log(CORE_LOG_INFO,"n64emuJIT profile block %08x count=%u entries=%llu",best->virtual_pc,best->count,(unsigned long long)best->profile_entries);
            for (unsigned n = 0; n < best->count; ++n)
                core_log(CORE_LOG_INFO,"n64emuJIT profile instruction %08x %08x",best->virtual_pc + 4*n,best->instructions[n].op);
            best->profile_entries = 0;
        }
    }
#endif
}
void r4300_jit_code_stats(struct r4300_core* r, uint64_t stats[3])
{
    n64emujit_code_stats(r->jit ? r->jit->jit : NULL, stats);
}
void r4300_jit_optimization_stats(struct r4300_core* r, uint64_t stats[2])
{
    struct r4300_jit_state* s = r->jit;
    stats[0] = s ? s->jit_fast_commits : 0;
    stats[1] = s ? s->jit_indirect_links + s->jit_direct_links : 0;
}
uint64_t r4300_jit_direct_links(struct r4300_core* r)
{
    return r->jit ? r->jit->jit_direct_links : 0;
}
#endif

void run_r4300(struct r4300_core* r4300, const struct pi_controller* pi)
{
#ifdef OSAL_SSE
    // Save FTZ/DAZ mode.
    unsigned int daz = _MM_GET_DENORMALS_ZERO_MODE();
    unsigned int ftz = _MM_GET_FLUSH_ZERO_MODE();
    _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_OFF);
#endif

    breakloop = false;
    if (r4300->startup & R4300_STARTUP_INIT)
    {
        r4300->stop = 0;
        r4300->pc = &r4300->instruction_pc;
        r4300->instruction_pc.addr = r4300->cp0.last_addr = r4300->start_address;
        if (!r4300_jit_init(r4300)) {
            core_log(CORE_LOG_ERROR,"n64emuJIT initialization failed; stopping CPU");
            r4300->stop=1;
            breakloop=true;
            goto cpu_run_done;
        }
#ifdef HAVE_N64EMUJIT
        if (r4300->cp0.overclock_shift)
            core_log(CORE_LOG_INFO, "CPU dynarec: " N64EMUJIT_BACKEND_NAME " (%ux CPU clock)",
                1u << r4300->cp0.overclock_shift);
        else core_log(CORE_LOG_INFO,"CPU dynarec: " N64EMUJIT_BACKEND_NAME);
#else
        core_log(CORE_LOG_INFO,"CPU backend: portable interpreter");
#endif
        r4300->startup &= ~R4300_STARTUP_INIT;
    }

#ifndef N64EMU_USF
    const struct vi_controller *vi = r4300->vi;
    if (!r4300->cache_timing && r4300->fast_memory_timing != R4300_RAM_DEFAULT && vi && vi->dp) {
        const unsigned status = vi->regs[VI_STATUS_REG];
        const bool interlaced_scanout = (status & 0x40u) && (status & 3u) >= 2 && vi->regs[VI_H_START_REG];
        const unsigned profile = r4300_off_ram_profile(r4300->cp0.count_clock,
            vi->dp->timing.deadline, pi->short_dma_clock, vi->field_ticks, interlaced_scanout);
        if (r4300->fast_memory_timing != profile) {
            r4300->fast_memory_timing = profile;
            /* Native blocks and their event bounds embed the RAM allowance. */
            r4300_jit_invalidate(r4300, 0, 0);
        }
    }
#else
    (void)pi;
#endif

#ifdef HAVE_N64EMUJIT
    r4300->execute_one=r4300_jit_execute_one;
    r4300_jit_run(r4300);
#else
    r4300->execute_one=r4300_ops_execute_one;
    while (!breakloop && !r4300->stop) {
#ifdef N64EMU_USF
        if (!(r4300->retired_ops & 65535) && n64emu_usf_yield()) { breakloop = true; break; }
#endif
        r4300_ops_execute_one(r4300);
    }
#endif
#ifndef N64EMU_USF
    /* A warm reset can leave VI events running while the display is blank.
     * Wait until the guest opens the horizontal display window. */
    if ((r4300->startup & R4300_STARTUP_CACHED_BOOT) && !r4300->stop &&
        r4300->vi && r4300->vi->regs[VI_H_START_REG]) {
        /* Commit boot writes and recompile under the selected Off profile. */
        for (unsigned i = 0; i < 512; ++i)
            if ((r4300->dcache_tags[i] & 3) == 3)
                r4300_dcache_writeback(r4300, R4300_KSEG0 | i * 16);
        r4300_icache_fill_wait(r4300);
        r4300_write_buffer_drain(r4300);
        memset(r4300->icache_tags, 0, sizeof(r4300->icache_tags));
        memset(r4300->icache_shadow_tags, 0, sizeof(r4300->icache_shadow_tags));
        memset(r4300->dcache_tags, 0, sizeof(r4300->dcache_tags));
        r4300_pipeline_reset(r4300);
        r4300_set_cached_boot(r4300, false);
    }
#endif
cpu_run_done: ;

#ifdef OSAL_SSE
    // Restore FTZ/DAZ mode.
    _MM_SET_DENORMALS_ZERO_MODE(daz);
    _MM_SET_FLUSH_ZERO_MODE(ftz);
#endif
}
