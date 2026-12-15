

#ifndef N64EMU_DEVICE_R4300_R4300_CORE_H
#define N64EMU_DEVICE_R4300_R4300_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(PROFILE_R4300)
#include <stdio.h>
#endif

#include "cp0.h"
#include "cp1.h"

#include <stddef.h>
#include <stdint.h>

struct precomp_instr
{
    void (*ops)(void);
    union
    {
        struct
        {
            int64_t *rs;
            int64_t *rt;
            int16_t immediate;
        } i;
        struct
        {
            uint32_t inst_index;
        } j;
        struct
        {
            int64_t *rs;
            int64_t *rt;
            int64_t *rd;
            unsigned char sa;
            unsigned char nrd;
        } r;
        struct
        {
            unsigned char base;
            unsigned char ft;
            short offset;
        } lf;
        struct
        {
            unsigned char ft;
            unsigned char fs;
            unsigned char fd;
        } cf;
    } f;
    uint32_t addr; /* word-aligned instruction address in r4300 address space */
};

#include "osal/preproc.h"

struct memory;
struct mi_controller;
struct pi_controller;
struct vi_controller;
struct rdram;

struct jump_table;
struct r4300_jit_state;


enum {
    EMUMODE_INTERPRETER      = 0,
    EMUMODE_DYNAREC          = 2,
};

enum {
    R4300_STARTUP_INIT = 1,
    R4300_STARTUP_CACHED_BOOT = 2,
    R4300_STARTUP_RESTORE_RELAXED_FP = 4,
};

struct r4300_core
{
    int64_t regs[32];
    int64_t hi;
    int64_t lo;

    unsigned int llbit;

    struct precomp_instr* pc;

    unsigned int delay_slot;
    uint32_t skip_jump;
	/* New dynarec uses a different memory layout */
    int stop;
    int startup; /* R4300_STARTUP_* flags; inactive after boot. */

    /* When reset_hard_job is set, next interrupt will cause hard reset */
    int reset_hard_job;

    /* Current instruction cursor and native block-cache runtime. */
    struct precomp_instr instruction_pc;
    /* Noncanonical PC: high word plus a low-bit presence flag. Zero keeps
     * the compatibility JIT cursor sign extended without extra hot stores. */
    uint64_t pc_extension;
    void (*execute_one)(struct r4300_core* r4300);
    struct r4300_jit_state* jit;
    uint64_t* cached_code_pages;

    unsigned int emumode;

    struct cp0 cp0;

    struct cp1 cp1;

    struct memory* mem;
    struct mi_controller* mi;
    struct rdram* rdram;

    uint32_t randomize_interrupt;

    uint32_t start_address;

    /* Virtual-indexed caches. DMA observes RAM, not dirty D-cache words. */
    uint32_t icache_tags[512];
    uint32_t dcache_tags[512];
    unsigned int cache_timing; /* 0: off, 1: write-back contents and timing */
    /* Compatibility issue envelope, enabled on every power-on. */
    unsigned int compat_issue_clock; /* R4300_ISSUE_*; selected at content load. */
    /* Instruction-boundary approximation of the VR4300 pipeline hazards.
     * The interpreter commits architecturally one instruction at a time, so
     * only state which survives to the following issue boundary is kept here.
     */
    uint64_t pipeline_load_mask;
    uint64_t pipeline_fpu_result_mask;
    unsigned int pipeline_fpu_cc;
    unsigned int pipeline_cached_store;
    /* The real VR4300 has a fully-associative two-entry instruction micro-TLB.
     * Store the 4 KiB virtual page together with the current LUT translation;
     * matching the translation makes JTLB rewrites self-invalidating here. */
    uint32_t pipeline_itlb_vpn[2];
    uint32_t pipeline_itlb_map[2];
    unsigned int pipeline_itlb_valid;
    unsigned int pipeline_itlb_lru;
    uint32_t dcache_words[512][4];
    uint64_t cp2_latch;
    /* Copy-on-write I-cache contents. Untouched lines still equal backing
     * memory; only code writes/CACHE operations materialize their old bytes. */
    uint32_t icache_shadow_tags[512];
    uint32_t icache_shadow_words[512][8];
    uint32_t *code_page_generation;
    /* Native uncached RAM writes retire into the four-entry external FIFO.
     * Deadlines use CPU clocks, independently of software writes to COUNT. */
    uint64_t write_buffer_end[4];
    struct r4300_buffered_write {
        uint32_t address;
        uint32_t data[2];
        uint32_t mask[2];
    } write_buffer_data[4];
    unsigned int write_buffer_count;
    unsigned int write_buffer_pending;
    uint64_t count_write_clock;
    uint32_t count_write_value,count_write_valid;
    uint32_t prefetch_pc,prefetch_op,prefetch_valid;
    uint64_t retired_ops,random_epoch,random_wired_deadline[2];
    uint32_t random_value,random_bound,random_wired_value[2],random_wired_count;
    /* Transient branch pipeline context, unwound before an issue boundary. */
    uint64_t branch_target;
    uint32_t branch_sequence;
    uint64_t irq_writeback_deadline;
    uint32_t irq_writeback_pending;
    bool mmio_changed_gpr;
    uint64_t icache_fill_end;
    uint32_t icache_fill_index; /* Cache index plus one; zero means no fill. */
    unsigned fast_memory_timing; /* R4300_RAM_* sampled at the start of a CPU slice. */
    struct vi_controller* vi;
};

static osal_force_inline void r4300_pipeline_reset(struct r4300_core* r)
{
    r->pipeline_load_mask = 0;
    r->pipeline_fpu_result_mask = 0;
    r->pipeline_fpu_cc = 0;
    r->pipeline_cached_store = 0;
}

static osal_force_inline void r4300_itlb_reset(struct r4300_core* r)
{
    r->pipeline_itlb_vpn[0] = r->pipeline_itlb_vpn[1] = 0;
    r->pipeline_itlb_map[0] = r->pipeline_itlb_map[1] = 0;
    r->pipeline_itlb_valid = 0;
    r->pipeline_itlb_lru = 0;
}

#define R4300_KSEG0 UINT32_C(0x80000000)
#define R4300_KSEG1 UINT32_C(0xa0000000)


#define R4300_REGS_OFFSET \
    offsetof(struct r4300_core, regs)


void init_r4300(struct r4300_core* r4300, struct memory* mem, struct mi_controller* mi, struct rdram* rdram, const struct interrupt_handler* interrupt_handlers, unsigned int emumode, int no_compiled_jump, int randomize_interrupt, uint32_t start_address);
void poweron_r4300(struct r4300_core* r4300);
void r4300_set_cached_boot(struct r4300_core* r4300, bool enabled);



int64_t* r4300_regs(struct r4300_core* r4300);
int64_t* r4300_mult_hi(struct r4300_core* r4300);
int64_t* r4300_mult_lo(struct r4300_core* r4300);
unsigned int* r4300_llbit(struct r4300_core* r4300);
uint32_t* r4300_pc(struct r4300_core* r4300);
struct precomp_instr** r4300_pc_struct(struct r4300_core* r4300);
int* r4300_stop(struct r4300_core* r4300);
void run_r4300(struct r4300_core* r4300, const struct pi_controller* pi);
unsigned int get_r4300_emumode(struct r4300_core* r4300);

/* Returns a pointer to a block of contiguous memory
 * Can access RDRAM, SP_DMEM, SP_IMEM and ROM, using TLB if necessary
 * Useful for getting fast access to a zone with executable code. */
uint32_t *fast_mem_access(struct r4300_core* r4300, uint32_t address);

void r4300_write_buffer_post(struct r4300_core* r, unsigned cycles,
    uint32_t address, uint64_t value, uint64_t mask);
void r4300_write_buffer_retire(struct r4300_core* r, uint64_t deadline);
void r4300_write_buffer_reschedule(struct r4300_core* r);
void r4300_write_buffer_wait(struct r4300_core* r);
int r4300_read_aligned_word(struct r4300_core* r4300, uint32_t address, uint32_t* value);
int r4300_read_aligned_dword(struct r4300_core* r4300, uint32_t address, uint64_t* value);
int r4300_write_aligned_word(struct r4300_core* r4300, uint32_t address, uint32_t value, uint32_t mask);
int r4300_write_aligned_dword(struct r4300_core* r4300, uint32_t address, uint64_t value, uint64_t mask);

/* Allow cached/dynarec r4300 implementations to invalidate
 * their cached code at [address, address+size]
 *
 * If size == 0, r4300 implementation should invalidate
 * all cached code.
 */
void invalidate_r4300_cached_code(struct r4300_core* r4300, uint32_t address, size_t size);

/* Jump to the given address. This works for all r4300 emulator, but is slower.
 * Use this for common code which can be executed from any r4300 emulator. */
void generic_jump_to(struct r4300_core* r4300, unsigned int address);
void generic_jump_to64(struct r4300_core* r4300, uint64_t address);
static osal_force_inline uint64_t r4300_pc64(const struct r4300_core* r)
{
    return r->pc_extension ? (r->pc_extension & UINT64_C(0xffffffff00000000)) | r->instruction_pc.addr
                           : (uint64_t)(int64_t)(int32_t)r->instruction_pc.addr;
}

void savestates_load_set_pc(struct r4300_core* r4300, uint32_t pc);

#endif
