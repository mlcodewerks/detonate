#include "core/file.h"


#ifdef USE_SDL
#include <SDL.h>
#include <SDL_thread.h>
#else

#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define N64EMU_CORE_PROTOTYPES 1
#include "core/log.h"
#include "core/types.h"
#include "core/storage.h"
#include "device/device.h"
#include "main/list.h"
#include "main/main.h"
#include "osal/preproc.h"
#include "core/backend.h"
#include "rom.h"
#include "savestates.h"
#include "util.h"
#include "device/rcp/rsp/p_rsp/dpc_bridge.h"
#ifdef __LIBRETRO__
#include "device/rcp/rdp/softrdp/softrdp_video.h"
#endif

enum { GB_CART_FINGERPRINT_SIZE = 0x1c };
enum { GB_CART_FINGERPRINT_OFFSET = 0x134 };

enum { DD_DISK_ID_OFFSET = 0x43670 };

/* The pipeline extension ends at 4080; older states zeroed this word. */
enum { CPU_CACHED_BOOT_STATE_OFFSET = 4080, CPU_OVERCLOCK_STATE_OFFSET = 4084,
       RCP_PHASE_STATE_OFFSET = 4092 };
enum { AI_FIFO_STATE_OFFSET = 3968, AI_FIFO_STATE_TAG = 0x4149464f };
enum { PI_SHORT_DMA_STATE_OFFSET = 3984, PI_SHORT_DMA_STATE_TAG = 0x5049444d };
enum { DMA_STATE_OFFSET = 3996, DMA_STATE_TAG = 0xa0000000u, DMA_STATE_MASK = 0xe0000000u };

_Static_assert(AI_FIFO_STATE_OFFSET + 3 * sizeof(uint32_t) <= PI_SHORT_DMA_STATE_OFFSET,
    "AI FIFO state overlaps PI short DMA state");
_Static_assert(PI_SHORT_DMA_STATE_OFFSET + sizeof(int64_t) + sizeof(uint32_t) <= DMA_STATE_OFFSET &&
    DMA_STATE_OFFSET + sizeof(uint32_t) <= RDP_TIMING_STATE_OFFSET, "DMA state layout overlaps");

_Static_assert(16384 + 4 + PARALLEL_RSP_STATE_WORDS * 4 + 24 <= RDP_RASTER_STATE_OFFSET,
    "RDP raster state overlaps native RSP state");
enum { RDP_SYNC_STATE_OFFSET = RDP_RASTER_STATE_OFFSET + 200, RDP_SYNC_STATE_TAG = 0x52445359 };
enum { AI_PREFETCH_STATE_OFFSET = RDP_SYNC_STATE_OFFSET + 8, AI_PREFETCH_STATE_TAG = 0x41495046 };
enum { SP_DMA_PROGRESS_OFFSET = AI_PREFETCH_STATE_OFFSET + 24, SP_DMA_PROGRESS_TAG = 0x5350444d };
enum { DP_DMA_PROGRESS_OFFSET = SP_DMA_PROGRESS_OFFSET + 36, DP_DMA_PROGRESS_TAG = 0x4450444d };
enum { VI_LINE_STATE_OFFSET = DP_DMA_PROGRESS_OFFSET + 36 + 32 * sizeof(int64_t),
       VI_LINE_STATE_TAG = 0x56494c4e };
_Static_assert(VI_LINE_STATE_OFFSET + 12 <= 20480,
    "RCP state exceeds its reserved area");
enum { RDP_ALPHA_STATE_TAG = 0x5244414cu };

static const char* savestate_magic = "M64+SAVE";
enum { SAVESTATE_HACKS_VERSION = 0x00012500 };

struct savestate_work {
    char *data;
    size_t size;
    void *mempointer;
};

#define GETARRAY(buff, type, count) \
    (to_little_endian_buffer(buff, sizeof(type),count), \
     buff += count*sizeof(type), \
     (type *)(buff-count*sizeof(type)))
#define COPYARRAY(dst, buff, type, count) \
    memcpy(dst, GETARRAY(buff, type, count), sizeof(type)*count)
#define GETDATA(buff, type) *GETARRAY(buff, type, 1)
#define PUTARRAY(src, buff, type, count) \
    memcpy(buff, src, sizeof(type)*count); \
    to_little_endian_buffer(buff, sizeof(type), count); \
    buff += count*sizeof(type);

#define PUTDATA(buff, type, value) \
    do { type x = value; PUTARRAY(&x, buff, type, 1); } while(0)


int core_state_load(struct device* dev, const void *data)
{
    unsigned char header[44];
    unsigned int version;
    int i;
    uint32_t FCR31;
    uint32_t legacy_vi_delay = 0;

    size_t savestateSize;
    unsigned char *savestateData, *curr;
    char queue[1024];
    unsigned char using_tlb_data[4];
    unsigned char data_0001_0200[RDP_EXTRA_STATE_BYTES]; // cache, native RSP and raster state

    uint32_t* cp0_regs = r4300_cp0_regs(&dev->r4300.cp0);

    memcpy(header, data, 44);
    curr = header;
    if(strncmp((char *)curr, savestate_magic, 8)!=0)
    {
        return 0;
    }

    curr += 8;

    version = *curr++;
    version = (version << 8) | *curr++;
    version = (version << 8) | *curr++;
    version = (version << 8) | *curr++;
    if ((version >> 16) != (SAVESTATE_CPU_WRITE_VERSION >> 16) ||
        (version > SAVESTATE_CPU_WRITE_VERSION && version != SAVESTATE_ALECK64_SDRAM_VERSION))
        return 0;
    /* Previous states can contain a partially executed high-level task that
     * has no native instruction continuation. Reject before modifying devices. */
    if (version < 0x00012400) {
        core_log(CORE_LOG_WARNING, "This savestate requires the previous core; native-only RSP states start at version 1.36.");
        return 0;
    }

    if(memcmp((char *)curr, ROM_SETTINGS.MD5, 32))
        return 0;
    curr += 32;
    if (dev->aleck64.sdram && version < SAVESTATE_CPU_WRITE_VERSION) return 0;
    if (!dev->aleck64.sdram && version == SAVESTATE_ALECK64_SDRAM_VERSION) return 0;

    /* CPU-local deadlines are in cycles at the saved multiplier. Check
     * before restoring any device state. Older snapshots used stock speed. */
    uint32_t settings[2] = {0, 0};
    if (version >= SAVESTATE_HACKS_VERSION) {
        memcpy(settings, (const unsigned char*)data + 16788288 + sizeof(queue) +
            sizeof(using_tlb_data) + CPU_OVERCLOCK_STATE_OFFSET, sizeof(settings));
        to_little_endian_buffer(settings, sizeof(settings[0]), 2);
    }
    if (settings[0] != dev->r4300.cp0.overclock_shift) {
        core_log(CORE_LOG_WARNING, "This save state requires a different CPU clock multiplier.");
        return 0;
    }
#ifndef N64EMU_USF
    if (settings[1] != (uint32_t)(dev->rdram.dram_size == RDRAM_BASE_SIZE)) {
        core_log(CORE_LOG_WARNING, "This save state requires a different Expansion Pak setting.");
        return 0;
    }
#endif
    const size_t rdram_words = (settings[1] ? RDRAM_BASE_SIZE : RDRAM_MAX_SIZE) / sizeof(uint32_t);

    /* Read the rest of the savestate */
    savestateSize = 16788244;
    savestateData = curr = (unsigned char *)malloc(savestateSize);
    if (savestateData == NULL)
        return 0;
    if (version == 0x00010000) /* original savestate version */
    {
        memcpy(savestateData, data + 44, savestateSize);
        memcpy(queue, data + 44 + savestateSize, sizeof(queue));
    }
    else if (version == 0x00010100) // saves entire eventqueue plus 4-byte using_tlb flags
    {
        memcpy(savestateData, data + 44, savestateSize);
        memcpy(queue, data + 44 + savestateSize, sizeof(queue));
        memcpy(using_tlb_data, data + 44 + savestateSize + sizeof(queue), sizeof(using_tlb_data));
    }
    else // version >= 0x00010200  saves entire eventqueue, 4-byte using_tlb flags and extra state
    {
        memcpy(savestateData, data + 44, savestateSize);
        memcpy(queue, data + 44 + savestateSize, sizeof(queue));
        memcpy(using_tlb_data, data + 44 + savestateSize + sizeof(queue), sizeof(using_tlb_data));
        memcpy(data_0001_0200, data + 44 + savestateSize + sizeof(queue) + sizeof(using_tlb_data),
            version >= 0x00011a00 ? RDP_EXTRA_STATE_BYTES : version >= 0x00010e00 ? 151552 : version >= 0x00010d00 ? 20480 : version >= 0x00010c00 ? 16384 :
            version >= 0x00010b00 ? 8192 : 4096);
    }

    // Parse savestate
    dev->rdram.regs[0][RDRAM_CONFIG_REG]       = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DEVICE_ID_REG]    = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DELAY_REG]        = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_MODE_REG]         = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_REF_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_REF_ROW_REG]      = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_RAS_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_MIN_INTERVAL_REG] = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_ADDR_SELECT_REG]  = GETDATA(curr, uint32_t);
    dev->rdram.regs[0][RDRAM_DEVICE_MANUF_REG] = GETDATA(curr, uint32_t);

    curr += 4; /* Padding from old implementation */
    dev->mi.regs[MI_INIT_MODE_REG] = GETDATA(curr, uint32_t);
    curr += 4; // Duplicate MI init mode flags from old implementation
    dev->mi.regs[MI_VERSION_REG]   = GETDATA(curr, uint32_t);
    dev->mi.regs[MI_INTR_REG]      = GETDATA(curr, uint32_t);
    dev->mi.regs[MI_INTR_MASK_REG] = GETDATA(curr, uint32_t);
    curr += 4; /* Padding from old implementation */
    curr += 8; // Duplicated MI intr flags and padding from old implementation

    dev->pi.regs[PI_DRAM_ADDR_REG]    = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_CART_ADDR_REG]    = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_RD_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_WR_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_STATUS_REG]       = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_LAT_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_PWD_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_PGS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM1_RLS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_LAT_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_PWD_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_PGS_REG] = GETDATA(curr, uint32_t);
    dev->pi.regs[PI_BSD_DOM2_RLS_REG] = GETDATA(curr, uint32_t);

    dev->sp.regs[SP_MEM_ADDR_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_RD_LEN_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_WR_LEN_REG]    = GETDATA(curr, uint32_t);
    curr += 4; /* Padding from old implementation */
    dev->sp.regs[SP_STATUS_REG]    = GETDATA(curr, uint32_t);
    curr += 16; // Duplicated SP flags and padding from old implementation
    dev->sp.regs[SP_DMA_FULL_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_DMA_BUSY_REG]  = GETDATA(curr, uint32_t);
    dev->sp.regs[SP_SEMAPHORE_REG] = GETDATA(curr, uint32_t);

    dev->sp.regs2[SP_PC_REG]    = GETDATA(curr, uint32_t);
    dev->sp.regs2[SP_IBIST_REG] = GETDATA(curr, uint32_t);

    dev->si.regs[SI_DRAM_ADDR_REG]      = GETDATA(curr, uint32_t);
    dev->si.regs[SI_PIF_ADDR_RD64B_REG] = GETDATA(curr, uint32_t);
    dev->si.regs[SI_PIF_ADDR_WR64B_REG] = GETDATA(curr, uint32_t);
    dev->si.regs[SI_STATUS_REG]         = GETDATA(curr, uint32_t);

    dev->vi.regs[VI_STATUS_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_ORIGIN_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_WIDTH_REG]   = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_INTR_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_CURRENT_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_BURST_REG]   = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_SYNC_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_H_SYNC_REG]  = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_LEAP_REG]    = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_H_START_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_START_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_V_BURST_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_X_SCALE_REG] = GETDATA(curr, uint32_t);
    dev->vi.regs[VI_Y_SCALE_REG] = GETDATA(curr, uint32_t);
    legacy_vi_delay = GETDATA(curr, uint32_t);
    renderer_vi_status_changed();
    renderer_vi_width_changed();

    dev->ri.regs[RI_MODE_REG]         = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_CONFIG_REG]       = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_CURRENT_LOAD_REG] = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_SELECT_REG]       = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_REFRESH_REG]      = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_LATENCY_REG]      = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_ERROR_REG]        = GETDATA(curr, uint32_t);
    dev->ri.regs[RI_WERROR_REG]       = GETDATA(curr, uint32_t);

    dev->ai.regs[AI_DRAM_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_LEN_REG]       = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_CONTROL_REG]   = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_STATUS_REG]    = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_DACRATE_REG]   = GETDATA(curr, uint32_t);
    dev->ai.regs[AI_BITRATE_REG]   = GETDATA(curr, uint32_t);
    dev->ai.fifo[1].duration  = GETDATA(curr, uint32_t);
    dev->ai.fifo[1].length = GETDATA(curr, uint32_t);
    dev->ai.fifo[0].duration  = GETDATA(curr, uint32_t);
    dev->ai.fifo[0].length = GETDATA(curr, uint32_t);
    /* Legacy states save only the last AI address written by the CPU. */
    dev->ai.fifo[0].address = dev->ai.regs[AI_DRAM_ADDR_REG];
    dev->ai.fifo[1].address = dev->ai.regs[AI_DRAM_ADDR_REG];
    dev->ai.samples_format_changed = 1;

    dev->dp.dpc_regs[DPC_START_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_END_REG]      = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_CURRENT_REG]  = GETDATA(curr, uint32_t);
    curr += 4; // Padding from old implementation
    dev->dp.dpc_regs[DPC_STATUS_REG]   = GETDATA(curr, uint32_t);
    curr += 12; // Duplicated DPC flags and padding from old implementation
    dev->dp.dpc_regs[DPC_CLOCK_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_BUFBUSY_REG]  = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_PIPEBUSY_REG] = GETDATA(curr, uint32_t);
    dev->dp.dpc_regs[DPC_TMEM_REG]     = GETDATA(curr, uint32_t);

    dev->dp.dps_regs[DPS_TBIST_REG]        = GETDATA(curr, uint32_t);
    dev->dp.dps_regs[DPS_TEST_MODE_REG]    = GETDATA(curr, uint32_t);
    dev->dp.dps_regs[DPS_BUFTEST_ADDR_REG] = GETDATA(curr, uint32_t);
    dev->dp.dps_regs[DPS_BUFTEST_DATA_REG] = GETDATA(curr, uint32_t);

    COPYARRAY(dev->rdram.dram, curr, uint32_t, rdram_words);
    curr += RDRAM_MAX_SIZE - rdram_words * sizeof(uint32_t);
    COPYARRAY(dev->sp.mem, curr, uint32_t, SP_MEM_SIZE/4);
    COPYARRAY(dev->pif.ram, curr, uint8_t, PIF_RAM_SIZE);

    dev->cart.use_flashram = GETDATA(curr, int32_t);
    curr += 4+8+4+4; /* Here there used to be flashram state */
    /* by default, reset flashram state here and load it later if available */
    poweron_flashram(&dev->cart.flashram);

    COPYARRAY(dev->r4300.cp0.tlb.LUT_r, curr, uint32_t, 0x100000);
    COPYARRAY(dev->r4300.cp0.tlb.LUT_w, curr, uint32_t, 0x100000);

    *r4300_llbit(&dev->r4300) = GETDATA(curr, uint32_t);
    COPYARRAY(r4300_regs(&dev->r4300), curr, int64_t, 32);
    COPYARRAY(cp0_regs, curr, uint32_t, CP0_REGS_COUNT);
    rdp_restore_dpc_clock(&dev->dp, cp0_regs[CP0_COUNT_REG]);
    cp0_reset_extended(&dev->r4300.cp0);
    *r4300_mult_lo(&dev->r4300) = GETDATA(curr, int64_t);
    *r4300_mult_hi(&dev->r4300) = GETDATA(curr, int64_t);
    cp1_reg *cp1_regs = r4300_cp1_regs(&dev->r4300.cp1);
    COPYARRAY(&cp1_regs->dword, curr, int64_t, 32);
    *r4300_cp1_fcr0(&dev->r4300.cp1)  = GETDATA(curr, uint32_t);
    FCR31 = GETDATA(curr, uint32_t);
    *r4300_cp1_fcr31(&dev->r4300.cp1) = FCR31;
    set_fpr_pointers(&dev->r4300.cp1, cp0_regs[CP0_STATUS_REG]);
    update_x86_rounding_mode(&dev->r4300.cp1);

    for (i = 0; i < 32; i++)
    {
        dev->r4300.cp0.tlb.entries[i].mask = GETDATA(curr, int16_t);
        curr += 2;
        dev->r4300.cp0.tlb.entries[i].vpn2 = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].g = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].asid = GETDATA(curr, unsigned char);
        curr += 2;
        dev->r4300.cp0.tlb.entries[i].pfn_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].c_even = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].d_even = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].v_even = GETDATA(curr, char);
        curr++;
        dev->r4300.cp0.tlb.entries[i].pfn_odd = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].c_odd = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].d_odd = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].v_odd = GETDATA(curr, char);
        dev->r4300.cp0.tlb.entries[i].r = GETDATA(curr, char);

        dev->r4300.cp0.tlb.entries[i].start_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].end_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].phys_even = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].start_odd = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].end_odd = GETDATA(curr, uint32_t);
        dev->r4300.cp0.tlb.entries[i].phys_odd = GETDATA(curr, uint32_t);
    }

    savestates_load_set_pc(&dev->r4300, GETDATA(curr, uint32_t));

    *r4300_cp0_next_interrupt(&dev->r4300.cp0) = GETDATA(curr, uint32_t);
    curr += 4; /* here there used to be next_vi */
    dev->vi.field = GETDATA(curr, uint32_t);

    // assert(savestateData+savestateSize == curr)

    to_little_endian_buffer(queue, 4, 256);
    load_eventqueue_infos(&dev->r4300.cp0, queue);
    if (version >= 0x00011400) {
        /* Event reconstruction starts at clock zero. Preserve the monotonic
         * clock's epoch as well: AI's COUNT-to-video conversion depends on
         * its fractional oscillator phase, even before COUNT wraps. */
        curr = data_0001_0200 + 3900;
        int64_t clock = GETDATA(curr, int64_t);
        if (clock < 0 || clock > INT64_MAX / 4 - INT64_C(0x100000000)) {
            free(savestateData); return 0;
        }
        for (struct node* n = dev->r4300.cp0.q.first; n; n = n->next)
            n->data.deadline += clock;
        dev->r4300.cp0.count_clock = clock;
    }
    dev->r4300.cp0.count_phase = 0; /* Older states had no fractional cycle. */
    r4300_pipeline_reset(&dev->r4300);
    r4300_itlb_reset(&dev->r4300);
    memset(dev->r4300.icache_tags, 0, sizeof(dev->r4300.icache_tags));
    memset(dev->r4300.dcache_tags, 0, sizeof(dev->r4300.dcache_tags));
    memset(&dev->dp.timing, 0, sizeof(dev->dp.timing));
    dev->dp.pipe_sync_deadline = 0;
    dev->dp.pipe_sync_overhang = 0;
    if (version >= 0x00012200) {
        curr = data_0001_0200 + 3936;
        dev->r4300.pc_extension = GETDATA(curr, uint64_t);
        dev->dp.pipe_sync_deadline = GETDATA(curr, int64_t);
        if ((dev->r4300.pc_extension & UINT64_C(0xffffffff)) > 1 ||
            dev->dp.pipe_sync_deadline < -1 || dev->dp.pipe_sync_deadline > INT64_MAX / 4) {
            free(savestateData); return 0;
        }
    }
    dev->dp.timing.right = dev->dp.timing.bottom = 4095;

    if (version == 0x00010200)
    {
        union
        {
            uint8_t bytes[8];
            uint64_t force_alignment;
        } aligned;

#define ALIGNED_GETDATA(buff, type) \
    (COPYARRAY(aligned.bytes, buff, uint8_t, sizeof(type)), *(type*)aligned.bytes)

        curr = data_0001_0200;

        /* extra ai state */
        dev->ai.last_read = GETDATA(curr, uint32_t);
        dev->ai.delayed_carry = GETDATA(curr, uint32_t);

        /* extra cart_rom state */
        dev->cart.cart_rom.last_write = GETDATA(curr, uint32_t);
        curr += 4; /* used to be cart_rom.rom_written */

        /* extra sp state */
        curr += 4; /* here there used to be rsp_task_locked */

        /* extra af-rtc state */
        dev->cart.af_rtc.control = GETDATA(curr, uint16_t);
        dev->cart.af_rtc.now = (time_t)ALIGNED_GETDATA(curr, int64_t);
        dev->cart.af_rtc.last_update_rtc = (time_t)ALIGNED_GETDATA(curr, int64_t);

        /* extra controllers state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            restore_game_controller_status(&dev->controllers[i], GETDATA(curr, uint8_t));
        }

        /* extra rpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            uint8_t rpk_state = GETDATA(curr, uint8_t);

            if (dev->controllers[i].ipak == &g_irumblepak) {
                set_rumble_reg(&dev->rumblepaks[i], Controls[i].Present ? rpk_state : 0);
            }
        }

        /* extra tpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            char gb_fingerprint[GB_CART_FINGERPRINT_SIZE];
            uint8_t rtc_regs[MBC3_RTC_REGS_COUNT];
            uint8_t rtc_latched_regs[MBC3_RTC_REGS_COUNT];
            uint8_t cam_regs[POCKET_CAM_REGS_COUNT];
            unsigned int rom_bank = 0;
            unsigned int ram_bank = 0;
            unsigned int ram_enable = 0;
            unsigned int mbc1_mode = 0;
            unsigned int rtc_latch = 0;
            time_t rtc_last_time = 0;

            unsigned int enabled = ALIGNED_GETDATA(curr, uint32_t);
            unsigned int bank = ALIGNED_GETDATA(curr, uint32_t);
            unsigned int access_mode = ALIGNED_GETDATA(curr, uint32_t);
            unsigned int access_mode_changed = ALIGNED_GETDATA(curr, uint32_t);
            COPYARRAY(gb_fingerprint, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);
            if (gb_fingerprint[0] != 0) {
                rom_bank = ALIGNED_GETDATA(curr, uint32_t);
                ram_bank = ALIGNED_GETDATA(curr, uint32_t);
                ram_enable = ALIGNED_GETDATA(curr, uint32_t);
                mbc1_mode = ALIGNED_GETDATA(curr, uint32_t);
                COPYARRAY(rtc_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                rtc_latch = ALIGNED_GETDATA(curr, uint32_t);
                COPYARRAY(rtc_latched_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                rtc_last_time = (time_t)ALIGNED_GETDATA(curr, int64_t);
                COPYARRAY(cam_regs, curr, uint8_t, POCKET_CAM_REGS_COUNT);
            }

            if (ROM_SETTINGS.transferpak && !Controls[i].RawData) {

                /* init transferpak state if enabled and not controlled by input plugin */
                dev->transferpaks[i].enabled = enabled;
                dev->transferpaks[i].bank = bank;
                dev->transferpaks[i].access_mode = access_mode;
                dev->transferpaks[i].access_mode_changed = access_mode_changed;

                /* if it holds a valid cartridge init gbcart */
                if (dev->transferpaks[i].gb_cart != NULL
                 && dev->transferpaks[i].gb_cart->irom_storage != NULL) {
                    const uint8_t* rom = dev->transferpaks[i].gb_cart->irom_storage->data
                                        (dev->transferpaks[i].gb_cart->rom_storage);

                    /* verify that gb cart saved in savestate is the same
                     * as what is currently inserted in transferpak */
                    if (gb_fingerprint[0] != 0
                     && memcmp(gb_fingerprint,
                               rom + GB_CART_FINGERPRINT_OFFSET,
                               GB_CART_FINGERPRINT_SIZE) == 0) {

                        /* init gbcart state */
                        dev->transferpaks[i].gb_cart->rom_bank = rom_bank;
                        dev->transferpaks[i].gb_cart->ram_bank = ram_bank;
                        dev->transferpaks[i].gb_cart->ram_enable = ram_enable;
                        dev->transferpaks[i].gb_cart->mbc1_mode = mbc1_mode;
                        dev->transferpaks[i].gb_cart->rtc.latch = rtc_latch;
                        dev->transferpaks[i].gb_cart->rtc.last_time = rtc_last_time;

                        memcpy(dev->transferpaks[i].gb_cart->rtc.regs, rtc_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->rtc.latched_regs, rtc_latched_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->cam.regs, cam_regs, POCKET_CAM_REGS_COUNT);
                    }
                    else {
                        core_log(CORE_LOG_WARNING,
                            "Savestate GB cart mismatch. Current GB cart: %s. Expected GB cart : %s",
                            (rom[GB_CART_FINGERPRINT_OFFSET] == 0x00) ? "(none)" : (const char*)(rom + GB_CART_FINGERPRINT_OFFSET),
                            (gb_fingerprint[0] == 0x00) ? "(none)" : gb_fingerprint);

                        if (dev->controllers[i].ipak == &g_itransferpak)
                            poweron_gb_cart(dev->transferpaks[i].gb_cart);
                    }
                }
            }
        }

        /* extra pif channels state */
        for (i = 0; i < PIF_CHANNELS_COUNT; ++i) {
            int offset = GETDATA(curr, int8_t);
            if (offset >= 0) {
                setup_pif_channel(&dev->pif.channels[i], dev->pif.ram + offset);
            }
            else {
                disable_pif_channel(&dev->pif.channels[i]);
            }
        }

        /* extra vi state */
        (void)ALIGNED_GETDATA(curr, uint32_t); /* legacy VI count-per-scanline */

        /* extra si state */
        dev->si.dma_dir = GETDATA(curr, uint8_t);

        /* extra dp state */
        dev->dp.do_on_unfreeze = GETDATA(curr, uint8_t);

        /* extra RDRAM register state */
        for (i = 1; i < RDRAM_MAX_MODULES_COUNT; ++i) {
            dev->rdram.regs[i][RDRAM_CONFIG_REG]       = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_ID_REG]    = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DELAY_REG]        = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MODE_REG]         = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_INTERVAL_REG] = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_ROW_REG]      = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_RAS_INTERVAL_REG] = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MIN_INTERVAL_REG] = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_ADDR_SELECT_REG]  = ALIGNED_GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_MANUF_REG] = ALIGNED_GETDATA(curr, uint32_t);
        }
    }
    else if (version >= 0x00010300)
    {
        curr = data_0001_0200;

        /* extra ai state */
        dev->ai.last_read = GETDATA(curr, uint32_t);
        dev->ai.delayed_carry = GETDATA(curr, uint32_t);

        /* extra cart_rom state */
        dev->cart.cart_rom.last_write = GETDATA(curr, uint32_t);
        curr +=4; /* used to be cart_rom.rom_written */

        /* extra sp state */
        curr += 4; /* here there used to be rsp_task_locked */

        /* extra af-rtc state */
        dev->cart.af_rtc.control = GETDATA(curr, uint16_t);
        curr += 2; /* padding to keep things 8-byte aligned */
        dev->cart.af_rtc.now = (time_t)GETDATA(curr, int64_t);
        dev->cart.af_rtc.last_update_rtc = (time_t)GETDATA(curr, int64_t);

        /* extra controllers state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            restore_game_controller_status(&dev->controllers[i], GETDATA(curr, uint8_t));
        }

        /* extra rpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            uint8_t rpk_state = GETDATA(curr, uint8_t);

            if (dev->controllers[i].ipak == &g_irumblepak) {
                set_rumble_reg(&dev->rumblepaks[i], Controls[i].Present ? rpk_state : 0);
            }
        }

        /* extra tpak state */
        for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            char gb_fingerprint[GB_CART_FINGERPRINT_SIZE];
            uint8_t rtc_regs[MBC3_RTC_REGS_COUNT];
            uint8_t rtc_latched_regs[MBC3_RTC_REGS_COUNT];
            uint8_t cam_regs[POCKET_CAM_REGS_COUNT];
            unsigned int rom_bank = 0;
            unsigned int ram_bank = 0;
            unsigned int ram_enable = 0;
            unsigned int mbc1_mode = 0;
            unsigned int rtc_latch = 0;
            time_t rtc_last_time = 0;

            unsigned int enabled = GETDATA(curr, uint32_t);
            unsigned int bank = GETDATA(curr, uint32_t);
            unsigned int access_mode = GETDATA(curr, uint32_t);
            unsigned int access_mode_changed = GETDATA(curr, uint32_t);
            COPYARRAY(gb_fingerprint, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);
            if (gb_fingerprint[0] != 0) {
                rom_bank = GETDATA(curr, uint32_t);
                ram_bank = GETDATA(curr, uint32_t);
                ram_enable = GETDATA(curr, uint32_t);
                mbc1_mode = GETDATA(curr, uint32_t);
                rtc_latch = GETDATA(curr, uint32_t);
                rtc_last_time = (time_t)GETDATA(curr, int64_t);
                COPYARRAY(rtc_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                COPYARRAY(rtc_latched_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
                COPYARRAY(cam_regs, curr, uint8_t, POCKET_CAM_REGS_COUNT);
            }

            if (ROM_SETTINGS.transferpak && !Controls[i].RawData) {

                /* init transferpak state if enabled and not controlled by input plugin */
                dev->transferpaks[i].enabled = enabled;
                dev->transferpaks[i].bank = bank;
                dev->transferpaks[i].access_mode = access_mode;
                dev->transferpaks[i].access_mode_changed = access_mode_changed;

                /* if it holds a valid cartridge init gbcart */
                if (dev->transferpaks[i].gb_cart != NULL
                 && dev->transferpaks[i].gb_cart->irom_storage != NULL) {
                    const uint8_t* rom = dev->transferpaks[i].gb_cart->irom_storage->data
                                        (dev->transferpaks[i].gb_cart->rom_storage);

                    /* verify that gb cart saved in savestate is the same
                     * as what is currently inserted in transferpak */
                    if (gb_fingerprint[0] != 0
                     && memcmp(gb_fingerprint,
                               rom + GB_CART_FINGERPRINT_OFFSET,
                               GB_CART_FINGERPRINT_SIZE) == 0) {

                        /* init gbcart state */
                        dev->transferpaks[i].gb_cart->rom_bank = rom_bank;
                        dev->transferpaks[i].gb_cart->ram_bank = ram_bank;
                        dev->transferpaks[i].gb_cart->ram_enable = ram_enable;
                        dev->transferpaks[i].gb_cart->mbc1_mode = mbc1_mode;
                        dev->transferpaks[i].gb_cart->rtc.latch = rtc_latch;
                        dev->transferpaks[i].gb_cart->rtc.last_time = rtc_last_time;

                        memcpy(dev->transferpaks[i].gb_cart->rtc.regs, rtc_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->rtc.latched_regs, rtc_latched_regs, MBC3_RTC_REGS_COUNT);
                        memcpy(dev->transferpaks[i].gb_cart->cam.regs, cam_regs, POCKET_CAM_REGS_COUNT);
                    }
                    else {
                        core_log(CORE_LOG_WARNING,
                            "Savestate GB cart mismatch. Current GB cart: %s. Expected GB cart : %s",
                            (rom[GB_CART_FINGERPRINT_OFFSET] == 0x00) ? "(none)" : (const char*)(rom + GB_CART_FINGERPRINT_OFFSET),
                            (gb_fingerprint[0] == 0x00) ? "(none)" : gb_fingerprint);

                        if (dev->controllers[i].ipak == &g_itransferpak)
                            poweron_gb_cart(dev->transferpaks[i].gb_cart);
                    }
                }
            }
        }

        /* extra pif channels state */
        for (i = 0; i < PIF_CHANNELS_COUNT; ++i) {
            int offset = GETDATA(curr, int8_t);
            if (offset >= 0) {
                setup_pif_channel(&dev->pif.channels[i], dev->pif.ram + offset);
            }
            else {
                disable_pif_channel(&dev->pif.channels[i]);
            }
        }

        /* extra si state */
        dev->si.dma_dir = GETDATA(curr, uint8_t);

        /* extra dp state */
        dev->dp.do_on_unfreeze = GETDATA(curr, uint8_t);

        /* extra vi state */
        (void)GETDATA(curr, uint32_t); /* legacy VI count-per-scanline */

        /* extra RDRAM register state */
        for (i = 1; i < RDRAM_MAX_MODULES_COUNT; ++i) {
            dev->rdram.regs[i][RDRAM_CONFIG_REG]       = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_ID_REG]    = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DELAY_REG]        = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MODE_REG]         = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_INTERVAL_REG] = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_REF_ROW_REG]      = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_RAS_INTERVAL_REG] = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_MIN_INTERVAL_REG] = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_ADDR_SELECT_REG]  = GETDATA(curr, uint32_t);
            dev->rdram.regs[i][RDRAM_DEVICE_MANUF_REG] = GETDATA(curr, uint32_t);
        }

        if (version >= 0x00010400) {
            /* verify if DD data is present (and matches what's currently loaded) */
            uint32_t disk_id = GETDATA(curr, uint32_t);

            uint32_t* current_disk_id = ((dev->dd.rom_size > 0) && dev->dd.idisk != NULL)
                ? (uint32_t*)(dev->dd.idisk->data(dev->dd.disk) + DD_DISK_ID_OFFSET)
                : NULL;

            if (current_disk_id != NULL && *current_disk_id == disk_id) {
                dev->dd.regs[DD_ASIC_DATA] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_MISC_REG] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CMD_STATUS] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CUR_TK] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_BM_STATUS_CTL] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_ERR_SECTOR] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_SEQ_STATUS_CTL] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CUR_SECTOR] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_HARD_RESET] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S0] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_HOST_SECBYTE] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S2] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_SEC_BYTE] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S4] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_C1_S6] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_CUR_ADDR] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_ID_REG] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_TEST_REG] = GETDATA(curr, uint32_t);
                dev->dd.regs[DD_ASIC_TEST_PIN_SEL] = GETDATA(curr, uint32_t);

                /* C2S buffer is expected to be always zero */
                memset(dev->dd.c2s_buf, 0, 0x400);
                COPYARRAY(dev->dd.ds_buf, curr, uint8_t, 0x100);
                COPYARRAY(dev->dd.ms_ram, curr, uint8_t, 0x40);

                dev->dd.rtc.now = (time_t)GETDATA(curr, int64_t);
                dev->dd.rtc.last_update_rtc = (time_t)GETDATA(curr, int64_t);
                dev->dd.bm_write = (unsigned char)GETDATA(curr, uint32_t);
                dev->dd.bm_reset_held = (unsigned char)GETDATA(curr, uint32_t);
                curr += sizeof(uint32_t); /* was bm_block */
                dev->dd.bm_zone = GETDATA(curr, uint32_t);
                curr += sizeof(uint32_t); /* was bm_track_offset */
            }
            else {
                curr += (3+DD_ASIC_REGS_COUNT)*sizeof(uint32_t) + 0x100 + 0x40 + 2*sizeof(int64_t) + 2*sizeof(unsigned int);
            }
        }

        if (version >= 0x00010500)
            curr += sizeof(uint32_t);

        if (version >= 0x00010700)
        {
            dev->sp.fifo[0].dir = GETDATA(curr, uint32_t);
            dev->sp.fifo[0].length = GETDATA(curr, uint32_t);
            dev->sp.fifo[0].memaddr = GETDATA(curr, uint32_t);
            dev->sp.fifo[0].dramaddr = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].dir = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].length = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].memaddr = GETDATA(curr, uint32_t);
            dev->sp.fifo[1].dramaddr = GETDATA(curr, uint32_t);
        }
        else {
            memset(dev->sp.fifo, 0, SP_DMA_FIFO_SIZE*sizeof(struct sp_dma));
        }

        if (version >= 0x00010800)
        {
            /* extra flashram state */
            COPYARRAY(dev->cart.flashram.page_buf, curr, uint8_t, 128);
            COPYARRAY(dev->cart.flashram.silicon_id, curr, uint32_t, 2);
            dev->cart.flashram.status = GETDATA(curr, uint32_t);
            dev->cart.flashram.erase_page = GETDATA(curr, uint16_t);
            dev->cart.flashram.mode = GETDATA(curr, uint16_t);
        }
        if (version >= 0x00010900)
            dev->r4300.cp0.count_phase = GETDATA(curr, uint32_t) &
                ((1u << cp0_cpu_clock_shift(&dev->r4300.cp0)) - 1);
        if (version >= 0x00010a00) {
            COPYARRAY(dev->r4300.cp0.regs_hi, curr, uint32_t, 32);
            COPYARRAY(dev->r4300.cp0.tlb_entryhi_hi, curr, uint32_t, 32);
            dev->r4300.cp0.latch = GETDATA(curr, uint64_t);
            dev->r4300.cp0.random_state = GETDATA(curr, uint32_t);
        }
        if (version >= 0x00010b00) {
            dev->dp.timing.deadline = dev->r4300.cp0.count_clock + GETDATA(curr, int64_t);
            COPYARRAY(dev->dp.timing.words, curr, uint32_t, 8);
            dev->dp.timing.pos = GETDATA(curr, uint32_t);
            dev->dp.timing.length = GETDATA(curr, uint32_t);
            dev->dp.timing.cycle_type = GETDATA(curr, uint32_t);
            dev->dp.timing.fb_size = GETDATA(curr, uint32_t);
            dev->dp.timing.modes = GETDATA(curr, uint32_t);
            dev->dp.timing.left = GETDATA(curr, uint32_t);
            dev->dp.timing.top = GETDATA(curr, uint32_t);
            dev->dp.timing.right = GETDATA(curr, uint32_t);
            dev->dp.timing.bottom = GETDATA(curr, uint32_t);
            if (version >= 0x00010f00) {
                curr = data_0001_0200 + RDP_TIMING_STATE_OFFSET;
                dev->dp.timing.tex_size = GETDATA(curr, uint32_t) & 3;
                dev->dp.timing.tex_width = GETDATA(curr, uint32_t);
                dev->dp.timing.tex_address = GETDATA(curr, uint32_t);
                dev->dp.timing.fb_width = GETDATA(curr, uint32_t);
                dev->dp.timing.fb_address = GETDATA(curr, uint32_t);
                dev->dp.timing.scissor_field = GETDATA(curr, uint32_t) & 3;
                dev->dp.timing.clock_overhang = version >= 0x00011500 ?
                    GETDATA(curr, uint32_t) & 3 : 0;
                if (version >= 0x00011900) {
                    curr = data_0001_0200 + 3960;
                    dev->dp.timing.z_address = GETDATA(curr, uint32_t) & 0xffffff;
                    dev->dp.timing.atomic_primitive = GETDATA(curr, uint32_t) & 1;
                }
            }
            if (version >= 0x00011200) {
                curr = data_0001_0200 + 4032;
                dev->r4300.pipeline_load_mask = GETDATA(curr, uint64_t) & ~UINT64_C(1);
                dev->r4300.pipeline_cached_store = GETDATA(curr, uint32_t) & 1;
                if (version >= 0x00011300) {
                    dev->r4300.pipeline_fpu_result_mask = GETDATA(curr, uint64_t) & UINT64_C(0xffffffff00000000);
                    dev->r4300.pipeline_fpu_cc = GETDATA(curr, uint32_t) & 1;
                    COPYARRAY(dev->r4300.pipeline_itlb_vpn, curr, uint32_t, 2);
                    COPYARRAY(dev->r4300.pipeline_itlb_map, curr, uint32_t, 2);
                    dev->r4300.pipeline_itlb_valid = GETDATA(curr, uint32_t) & 3;
                    dev->r4300.pipeline_itlb_lru = GETDATA(curr, uint32_t) & 1;
                } else {
                    dev->r4300.pipeline_fpu_result_mask = 0;
                    dev->r4300.pipeline_fpu_cc = 0;
                    r4300_itlb_reset(&dev->r4300);
                }
            } else {
                r4300_pipeline_reset(&dev->r4300);
                r4300_itlb_reset(&dev->r4300);
            }
            curr = data_0001_0200 + 4096;
            COPYARRAY(dev->r4300.icache_tags, curr, uint32_t, 512);
            COPYARRAY(dev->r4300.dcache_tags, curr, uint32_t, 512);
            if (version >= 0x00010c00)
                COPYARRAY(dev->r4300.dcache_words, curr, uint32_t, 2048);
            else memset(dev->r4300.dcache_tags, 0, sizeof(dev->r4300.dcache_tags));
        }
    }
    else
    {
        /* extra ai state */
        dev->ai.last_read = 0;
        dev->ai.delayed_carry = 0;

        /* extra cart_rom state */
        dev->cart.cart_rom.last_write = 0;

        /* extra af-rtc state */
        dev->cart.af_rtc.control = 0x200;
        dev->cart.af_rtc.now = 0;
        dev->cart.af_rtc.last_update_rtc = 0;

        /* extra controllers state */
        for(i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
            /* skip controllers handled by the input plugin */
            if (Controls[i].RawData)
                continue;

            dev->controllers[i].flavor->reset(&dev->controllers[i]);

            if (dev->controllers[i].ipak == &g_irumblepak) {
                poweron_rumblepak(&dev->rumblepaks[i]);
            }
            if (ROM_SETTINGS.transferpak) {
                poweron_transferpak(&dev->transferpaks[i]);
            }
        }

        /* extra pif channels state
         * HACK: Assume PIF was in channel processing mode (and not in CIC challenge mode)
         * Try to parse pif ram to setup pif channels
         */
        setup_channels_format(&dev->pif);

        /* The old count_per_scanline field was derived state. The VI timing
         * core now reconstructs its phase from the queued VI event instead. */

        /* extra si state */
        dev->si.dma_dir = SI_NO_DMA;

        /* extra dp state */
        dev->dp.do_on_unfreeze = 0;

        /* extra rdram state
         * Best effort, copy values from RDRAM module 0 except for DEVICE_ID
         * which is set in accordance with the IPL3 procedure with 2M modules.
         */
        for (i = 0; i < RDRAM_MAX_MODULES_COUNT; ++i) {
            memcpy(dev->rdram.regs[i], dev->rdram.regs[0], RDRAM_REGS_COUNT*sizeof(dev->rdram.regs[0][0]));
            dev->rdram.regs[i][RDRAM_DEVICE_ID_REG] = ri_address_to_id_field(i * 0x200000) << 2;
        }

        /* dd state */
        if (dev->dd.rom_size > 0 && dev->dd.idisk != NULL) {
            poweron_dd(&dev->dd);
        }
    }

    /* Zilmar-Spec plugin expect a call with control_id = -1 when RAM processing is done */
    if (core_input_command) {
        core_input_command(-1, NULL);
    }

    /* Retire old CPU mappings before dropping their range records. */
    unprotect_framebuffers(&dev->dp.fb);
    poweron_fb(&dev->dp.fb);

    dev->sp.rsp_task_locked = 0;
    dev->r4300.cp0.interrupt_unsafe_state = 0;
    if (version >= 0x00010d00) {
        uint32_t rsp_words[PARALLEL_RSP_STATE_WORDS];
        curr = data_0001_0200 + 16384;
        dev->sp.rsp_task_locked = GETDATA(curr, uint32_t);
        COPYARRAY(rsp_words, curr, uint32_t, PARALLEL_RSP_STATE_WORDS);
#if defined(HAVE_PARALLEL_RSP)
        parallelRSPLoadState(rsp_words);
#endif
        if (dev->sp.rsp_task_locked)
            dev->r4300.cp0.interrupt_unsafe_state |= INTR_UNSAFE_RSP;
    }

    *r4300_cp0_last_addr(&dev->r4300.cp0) = *r4300_pc(&dev->r4300);

    vi_rebase_timing(&dev->vi, legacy_vi_delay);
    if (version >= 0x00010d00) {
        curr = data_0001_0200 + 16384 + 4 + PARALLEL_RSP_STATE_WORDS * 4;
        dev->vi.field_tick_phase = GETDATA(curr, uint32_t);
        dev->vi.field_ticks = GETDATA(curr, uint32_t);
        dev->vi.field_start_count_clock = dev->r4300.cp0.count_clock + GETDATA(curr, int64_t);
        dev->sp.rsp_completion_status = GETDATA(curr, uint32_t);
    }
    else dev->sp.rsp_completion_status = SP_STATUS_HALT | SP_STATUS_BROKE;
    dev->sp.clock_overhang = version >= 0x00011800 ? GETDATA(curr, uint32_t) & 3u : 0;
    if (version < 0x00011100)
        dev->sp.rsp_completion_status &= SP_STATUS_HALT | SP_STATUS_BROKE;
    curr = data_0001_0200 + VI_LINE_STATE_OFFSET;
    if (version >= 0x00011a00 && GETDATA(curr, uint32_t) == VI_LINE_STATE_TAG) {
        const uint32_t pending = GETDATA(curr, uint32_t);
        const uint32_t count = GETDATA(curr, uint32_t);
        if (pending) add_interrupt_event_count(&dev->r4300.cp0, VI_LINE_EVT, count);
    } else vi_restore_line_interrupt(&dev->vi);
#ifdef __LIBRETRO__
    n64video_load_noise(data_0001_0200 + 20480);
#endif
    if (version >= 0x00011a00) {
        curr = data_0001_0200 + RDP_RASTER_STATE_OFFSET;
        dev->dp.timing.primitive_color = GETDATA(curr, uint32_t);
        dev->dp.timing.environment_color = GETDATA(curr, uint32_t);
        dev->dp.timing.blend_color = GETDATA(curr, uint32_t);
        dev->dp.timing.fill_color = GETDATA(curr, uint32_t);
        dev->dp.timing.combine_hi = GETDATA(curr, uint32_t);
        dev->dp.timing.combine_lo = GETDATA(curr, uint32_t);
        dev->dp.timing.primitive_depth = GETDATA(curr, uint32_t);
        dev->dp.timing.reject = GETDATA(curr, uint32_t);
        for (i = 0; i < 8; ++i) {
            struct rdp_uniform_depth *u = &dev->dp.timing.uniform[i];
            u->address = GETDATA(curr, uint32_t); u->width = GETDATA(curr, uint32_t);
            u->height = GETDATA(curr, uint32_t); u->z = GETDATA(curr, uint32_t);
            u->valid = GETDATA(curr, uint32_t);
            if (u->width > 1024 || u->height > 1024 || u->z > 0x3ffff ||
                (uint64_t)u->address + (uint64_t)u->width * u->height * 2 > 0x1000000) u->valid = 0;
        }
        if (GETDATA(curr, uint32_t) == RDP_ALPHA_STATE_TAG)
            dev->dp.timing.alpha_modes = GETDATA(curr, uint32_t) &
                (RDP_TIMING_ALPHA_MODE_VALID | RDP_TIMING_ALPHA_MODE_MASK);
        if (!rdp_counters_load(&dev->dp.counters,
                data_0001_0200 + RDP_COUNTER_STATE_OFFSET, RDP_COUNTER_STATE_BYTES)) {
            free(savestateData); return 0;
        }
    } else {
        rdp_counters_reset(&dev->dp.counters);
        dev->dp.counters.epoch = dev->r4300.cp0.count_clock * 4;
        for (i = 0; i < 3; ++i)
            dev->dp.counters.accumulated[i] =
                (uint64_t)(dev->dp.dpc_regs[DPC_BUFBUSY_REG + i] & 0xffffff) * 3;
    }
    dev->dp.timing.validate_uniform_ram = 1;
    curr = data_0001_0200 + RDP_SYNC_STATE_OFFSET;
    if (version >= 0x00011a00 && GETDATA(curr, uint32_t) == RDP_SYNC_STATE_TAG) {
        uint32_t overlap = GETDATA(curr, uint32_t);
        if (overlap <= RDP_TIMING_SYNC_OVERLAP_CLOCKS) dev->dp.timing.sync_overlap = overlap;
    }
    ai_rebase_timing(&dev->ai);
    curr = data_0001_0200 + AI_FIFO_STATE_OFFSET;
    if (GETDATA(curr, uint32_t) == AI_FIFO_STATE_TAG) {
        dev->ai.fifo[0].address = GETDATA(curr, uint32_t);
        dev->ai.fifo[1].address = GETDATA(curr, uint32_t);
    }
    curr = data_0001_0200 + PI_SHORT_DMA_STATE_OFFSET;
    const int64_t short_dma_clock = GETDATA(curr, int64_t);
    dev->pi.short_dma_clock = GETDATA(curr, uint32_t) == PI_SHORT_DMA_STATE_TAG ? short_dma_clock : 0;
    curr = data_0001_0200 + DMA_STATE_OFFSET;
    const uint32_t dma_state = GETDATA(curr, uint32_t);
    dev->si.dma_dram_addr = dev->si.regs[SI_DRAM_ADDR_REG] & 0xfffff8;
    dev->pi.pending_dma = PI_NO_DMA;
    dev->pi.write_length_lane = 0;
    if ((dma_state & DMA_STATE_MASK) == DMA_STATE_TAG) {
        dev->si.dma_dram_addr = dma_state & 0xfffff8;
        const unsigned direction = (dma_state >> 24) & 3;
        if (direction <= PI_DMA_TO_RDRAM)
            dev->pi.pending_dma = direction;
        dev->pi.write_length_lane = (dma_state >> 26) & 7;
    }
    if (version >= 0x00011400) {
        curr = data_0001_0200 + 3908;
        dev->ai.dma_start_clock = GETDATA(curr, int64_t);
        dev->ai.idle_clock = GETDATA(curr, int64_t);
        dev->ai.idle_phase = GETDATA(curr, uint64_t);
    }
#ifndef N64EMU_USF
    curr = data_0001_0200 + AI_PREFETCH_STATE_OFFSET;
    if (version >= 0x00011a00 && GETDATA(curr, uint32_t) == AI_PREFETCH_STATE_TAG) {
        uint32_t fetched = GETDATA(curr, uint32_t);
        uint32_t played = dev->ai.fifo[0].length - dev->ai.last_read;
        uint32_t first_beat = played & ~UINT32_C(7);
        if (!(fetched & 7) && fetched >= first_beat && fetched <= dev->ai.fifo[0].length &&
            fetched - first_beat <= sizeof(dev->ai.prefetch)) {
            dev->ai.fetched = fetched;
            COPYARRAY(dev->ai.prefetch, curr, uint32_t, 4);
        }
    }
#endif
    ai_restore_fetch(&dev->ai);
    rsp_rebase_dma(&dev->sp);
    curr = data_0001_0200 + RCP_PHASE_STATE_OFFSET;
    /* Previous writers left this word zero. The two clocks use quarter ticks. */
    uint32_t rcp_phase = GETDATA(curr, uint32_t);
    if (get_event(&dev->r4300.cp0.q, RSP_DMA_EVT)) dev->sp.dma_end_overhang = rcp_phase & 3;
    if (dev->dp.pipe_sync_deadline > 0) dev->dp.pipe_sync_overhang = (rcp_phase >> 2) & 3;

    curr = data_0001_0200 + SP_DMA_PROGRESS_OFFSET;
    if (version >= 0x00011a00 && GETDATA(curr, uint32_t) == SP_DMA_PROGRESS_TAG) {
        dev->sp.dma_mem_addr = GETDATA(curr, uint32_t) & 0x1ff8;
        dev->sp.dma_dram_addr = GETDATA(curr, uint32_t) & 0xfffff8;
        uint32_t cycles = GETDATA(curr, uint32_t);
        uint32_t done = GETDATA(curr, uint32_t);
        int64_t start = GETDATA(curr, int64_t);
        int64_t next = GETDATA(curr, int64_t);
        uint32_t length = ((dev->sp.fifo[0].length & 0xfff) | 7) + 1;
        uint32_t rows = ((dev->sp.fifo[0].length >> 12) & 255) + 1;
        if (cycles >= length * rows / 8 && cycles <= 131080 && done < length * rows &&
            !(done & 7) && start >= 0 && start <= INT64_MAX - (int64_t)cycles * 3 &&
            next > start && next <= start + (int64_t)cycles * 3 &&
            (dev->sp.regs[SP_DMA_BUSY_REG] & 1) && get_event(&dev->r4300.cp0.q, RSP_DMA_EVT)) {
            int64_t end = start + (int64_t)cycles * 3;
            dev->sp.dma_cycles = cycles;
            dev->sp.dma_bytes_done = done;
            dev->sp.dma_start_quarters = start;
            dev->sp.dma_next_quarters = next;
            dev->sp.dma_end_clock = end / 4 + (end % 4 != 0);
            dev->sp.dma_end_overhang = (unsigned)-end & 3;
        }
    }

    dev->dp.dma_end = dev->dp.dpc_regs[DPC_END_REG] & 0xfffff8;
    dev->dp.dma_beats = dev->dp.dma_from_rsp = 0;
    dev->dp.dma_xbus = dev->dp.dpc_regs[DPC_STATUS_REG] & DPC_STATUS_XBUS_DMEM_DMA;
    dev->dp.dma_quarters = 0;
    dev->dp.command_count = dev->dp.command_decoded = 0;
    dev->dp.timing.observe_fetch = NULL;
    curr = data_0001_0200 + DP_DMA_PROGRESS_OFFSET;
    if (version >= 0x00011a00 && GETDATA(curr, uint32_t) == DP_DMA_PROGRESS_TAG) {
        uint32_t end = GETDATA(curr, uint32_t) & 0xfffff8;
        unsigned beats = GETDATA(curr, uint32_t);
        uint32_t xbus = GETDATA(curr, uint32_t) & DPC_STATUS_XBUS_DMEM_DMA;
        uint32_t from_rsp = GETDATA(curr, uint32_t) != 0;
        int64_t quarters = GETDATA(curr, int64_t);
        unsigned count = GETDATA(curr, uint32_t);
        unsigned decoded = GETDATA(curr, uint32_t);
        if (beats <= 10 && count <= 32 && decoded <= count && count - decoded < 22 &&
            quarters >= 0 && quarters <= INT64_MAX - 32) {
            dev->dp.dma_end = end;
            dev->dp.dma_beats = beats;
            dev->dp.dma_xbus = xbus;
            dev->dp.dma_from_rsp = from_rsp;
            dev->dp.dma_quarters = quarters;
            dev->dp.command_count = count;
            dev->dp.command_decoded = decoded;
            COPYARRAY(dev->dp.command_release, curr, int64_t, count);
        }
    } else dev->dp.dpc_regs[DPC_STATUS_REG] &= ~(DPC_STATUS_DMA_BUSY | DPC_STATUS_END_VALID);

    dev->r4300.cp2_latch=0;
    memset(dev->r4300.icache_shadow_tags,0,sizeof(dev->r4300.icache_shadow_tags));
    memset(dev->r4300.icache_shadow_words,0,sizeof(dev->r4300.icache_shadow_words));
    memset(dev->r4300.write_buffer_end,0,sizeof(dev->r4300.write_buffer_end));
    memset(dev->r4300.write_buffer_data, 0, sizeof(dev->r4300.write_buffer_data));
    dev->r4300.write_buffer_count=0;
    dev->r4300.write_buffer_pending=0;
    dev->r4300.count_write_clock=0;dev->r4300.count_write_value=dev->r4300.count_write_valid=0;
    dev->r4300.prefetch_pc=dev->r4300.prefetch_op=dev->r4300.prefetch_valid=0;
    dev->r4300.retired_ops=dev->r4300.random_epoch=0;
    dev->r4300.random_value=dev->r4300.cp0.regs[CP0_RANDOM_REG]&63;
    dev->r4300.random_bound=dev->r4300.cp0.regs[CP0_WIRED_REG]&63;dev->r4300.random_wired_count=0;
    dev->r4300.irq_writeback_pending=0;dev->r4300.irq_writeback_deadline=0;
    dev->r4300.icache_fill_end=0;dev->r4300.icache_fill_index=0;
    dev->r4300.branch_target=dev->r4300.branch_sequence=0;
    memset(dev->r4300.random_wired_deadline,0,sizeof(dev->r4300.random_wired_deadline));memset(dev->r4300.random_wired_value,0,sizeof(dev->r4300.random_wired_value));
    if(version>=0x00011f00) {
        curr=(unsigned char *)data+16788288+sizeof(queue)+4+RDP_CPU_EXTRA_STATE_OFFSET;
        dev->r4300.cp2_latch=GETDATA(curr,uint64_t);
        COPYARRAY(dev->r4300.icache_shadow_tags,curr,uint32_t,512);
        COPYARRAY(dev->r4300.icache_shadow_words,curr,uint32_t,4096);
        if(version>=0x00012000) {
            COPYARRAY(dev->r4300.write_buffer_end,curr,uint64_t,4);
            dev->r4300.write_buffer_count=GETDATA(curr,uint32_t);
            dev->r4300.count_write_clock=GETDATA(curr,uint64_t);
            dev->r4300.count_write_value=GETDATA(curr,uint32_t);
            dev->r4300.count_write_valid=GETDATA(curr,uint32_t)&1;
            dev->r4300.prefetch_pc=GETDATA(curr,uint32_t);
            dev->r4300.prefetch_op=GETDATA(curr,uint32_t);
            dev->r4300.prefetch_valid=GETDATA(curr,uint32_t)&1;
            dev->r4300.retired_ops=GETDATA(curr,uint64_t);
            dev->r4300.random_epoch=GETDATA(curr,uint64_t);
            COPYARRAY(dev->r4300.random_wired_deadline,curr,uint64_t,2);
            dev->r4300.random_value=GETDATA(curr,uint32_t)&63;
            dev->r4300.random_bound=GETDATA(curr,uint32_t)&63;
            COPYARRAY(dev->r4300.random_wired_value,curr,uint32_t,2);
            dev->r4300.random_wired_count=GETDATA(curr,uint32_t);
            dev->r4300.irq_writeback_deadline=GETDATA(curr,uint64_t);
            dev->r4300.irq_writeback_pending=GETDATA(curr,uint32_t)&1;
            if(dev->r4300.random_wired_count>2){free(savestateData);return 0;}
            if(dev->r4300.write_buffer_count>4){free(savestateData);return 0;}
        }
        if(version>=0x00012100){
            dev->r4300.icache_fill_end=GETDATA(curr,uint64_t);
            dev->r4300.icache_fill_index=GETDATA(curr,uint32_t);
            if(dev->r4300.icache_fill_index>512){free(savestateData);return 0;}
        }
        if (version >= SAVESTATE_CPU_WRITE_VERSION) {
            struct r4300_core *cpu = &dev->r4300;
            for (unsigned n = 0; n < cpu->write_buffer_count; ++n) {
                struct r4300_buffered_write *write = &cpu->write_buffer_data[n];
                write->address = GETDATA(curr, uint32_t);
                COPYARRAY(write->data, curr, uint32_t, 2);
                COPYARRAY(write->mask, curr, uint32_t, 2);
                if (!(write->mask[0] | write->mask[1])) continue;
                unsigned span = write->mask[1] ? 8 : 4;
                if ((write->address & 3) || (uint64_t)write->address + span > dev->rdram.dram_size ||
                    (n && cpu->write_buffer_end[n] <= cpu->write_buffer_end[n - 1])) {
                    free(savestateData);
                    return 0;
                }
                cpu->write_buffer_pending = 1;
            }
        }
    }

#ifndef N64EMU_USF
    curr = data_0001_0200 + CPU_CACHED_BOOT_STATE_OFFSET;
    r4300_set_cached_boot(&dev->r4300, (GETDATA(curr, uint32_t) & 1) != 0);
#endif
    if (dev->aleck64.sdram) {
        const unsigned char *arcade = (const unsigned char*)data +
            16788288 + sizeof(queue) + 4 + RDP_TOTAL_EXTRA_STATE_BYTES;
        memcpy(&dev->aleck64.expansion_select, arcade, 4);
        to_little_endian_buffer(&dev->aleck64.expansion_select, 4, 1);
        arcade += 4;
        memcpy(dev->aleck64.tiles, arcade, sizeof(dev->aleck64.tiles));
        to_little_endian_buffer(dev->aleck64.tiles, 4, ALECK64_OVERLAY_WORDS);
        arcade += sizeof(dev->aleck64.tiles);
        memcpy(dev->aleck64.palette, arcade, sizeof(dev->aleck64.palette));
        to_little_endian_buffer(dev->aleck64.palette, 4, ALECK64_OVERLAY_WORDS);
        arcade += sizeof(dev->aleck64.palette);
        memcpy(dev->aleck64.video_regs, arcade, sizeof(dev->aleck64.video_regs));
        to_little_endian_buffer(dev->aleck64.video_regs, 4, 8);
        arcade += sizeof(dev->aleck64.video_regs);
        const size_t sdram_size = version >= SAVESTATE_ALECK64_SDRAM_VERSION ?
            ALECK64_SDRAM_SIZE : ALECK64_SDRAM_LEGACY_SIZE;
        memcpy(dev->aleck64.sdram, arcade, sdram_size);
        to_little_endian_buffer(dev->aleck64.sdram, 4, sdram_size / 4);
        memset(dev->aleck64.sdram + sdram_size / 4, 0, ALECK64_SDRAM_SIZE - sdram_size);
    }
    if (!dev->r4300.cache_timing) {
        struct r4300_core *cpu = &dev->r4300;
        /* Cached profiles can save dirty RDRAM lines that Off would never
         * read. Materialize them without advancing the restored clock. */
        for (unsigned index = 0; index < sizeof(cpu->dcache_tags) / sizeof(cpu->dcache_tags[0]); ++index) {
            uint32_t tag = cpu->dcache_tags[index];
            if ((tag & 3) != 3)
                continue;
            uint32_t address = (tag & 0x1ffff000) | ((index << 4) & 0xff0);
            if (address < dev->rdram.dram_size) {
                unsigned word = rdram_dram_address(address);
                memcpy(dev->rdram.dram + word, cpu->dcache_words[index], sizeof(cpu->dcache_words[index]));
            }
            else if (dev->aleck64.sdram && address - ALECK64_SDRAM < ALECK64_SDRAM_SIZE)
                memcpy(dev->aleck64.sdram + (address - ALECK64_SDRAM) / 4, cpu->dcache_words[index],
                    sizeof(cpu->dcache_words[index]));
        }
        memset(cpu->dcache_tags, 0, sizeof(cpu->dcache_tags));
        memset(cpu->icache_tags, 0, sizeof(cpu->icache_tags));
        memset(cpu->icache_shadow_tags, 0, sizeof(cpu->icache_shadow_tags));
        cpu->icache_fill_end = 0;
        if (!cpu->write_buffer_pending) cpu->write_buffer_count = 0;
        cpu->prefetch_valid = 0;
    }
    if (dev->r4300.write_buffer_pending)
        r4300_write_buffer_reschedule(&dev->r4300);

    free(savestateData);
    return 1;
}

int core_state_save(const struct device* dev, void *data)
{
    unsigned char outbuf[4];
    int i;
    struct savestate_work *save = NULL;
    /* The event list ends at its sentinel, but the fixed-size snapshot stores
     * the entire buffer. Do not serialize uninitialized stack padding. */
    char queue[1024] = {0};
    char *curr;

    /* OK to cast away const qualifier */
    const uint32_t* cp0_regs = r4300_cp0_regs((struct cp0*)&dev->r4300.cp0);

    /* GPU-owned framebuffer pixels are guest RAM too. Materialize them
     * before taking the snapshot: loading clears the framebuffer readback
     * tracking, so pending pixels would otherwise be replaced by stale RAM. */
    pre_framebuffer_read_range(&((struct device*)dev)->dp.fb, 0,
                              (uint32_t)dev->rdram.dram_size);
    ai_flush_samples(&((struct device*)dev)->ai);

    save = malloc(sizeof(*save));
    if (!save) {

        return 0;
    }
    save->mempointer = data;


    save_eventqueue_infos(&dev->r4300.cp0, queue);

    // Allocate memory for the save state data
    save->size = 16788288 + sizeof(queue) + 4 + RDP_TOTAL_EXTRA_STATE_BYTES;
    save->data = curr = malloc(save->size);
    if (save->data == NULL)
    {
        free(save);

        return 0;
    }

    memset(save->data, 0, save->size);

    // Write the save state data to memory
    PUTARRAY(savestate_magic, curr, unsigned char, 8);

#ifdef N64EMU_USF
    const uint32_t reduced_rdram = 0;
#else
    const uint32_t reduced_rdram = dev->rdram.dram_size == RDRAM_BASE_SIZE;
#endif
    const size_t rdram_words = (reduced_rdram ? RDRAM_BASE_SIZE : RDRAM_MAX_SIZE) / sizeof(uint32_t);
    unsigned version = dev->aleck64.sdram ? SAVESTATE_ALECK64_SDRAM_VERSION : SAVESTATE_CPU_WRITE_VERSION;
    outbuf[0] = (version >> 24) & 0xff;
    outbuf[1] = (version >> 16) & 0xff;
    outbuf[2] = (version >>  8) & 0xff;
    outbuf[3] = (version >>  0) & 0xff;
    PUTARRAY(outbuf, curr, unsigned char, 4);

    PUTARRAY(ROM_SETTINGS.MD5, curr, char, 32);

    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_CONFIG_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DEVICE_ID_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DELAY_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_REF_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_REF_ROW_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_RAS_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_MIN_INTERVAL_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_ADDR_SELECT_REG]);
    PUTDATA(curr, uint32_t, dev->rdram.regs[0][RDRAM_DEVICE_MANUF_REG]);

    PUTDATA(curr, uint32_t, 0); // Padding from old implementation
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INIT_MODE_REG]);
    PUTDATA(curr, uint8_t,  dev->mi.regs[MI_INIT_MODE_REG] & 0x7F);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INIT_MODE_REG] & 0x80) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INIT_MODE_REG] & 0x100) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INIT_MODE_REG] & 0x200) != 0);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_VERSION_REG]);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INTR_REG]);
    PUTDATA(curr, uint32_t, dev->mi.regs[MI_INTR_MASK_REG]);
    PUTDATA(curr, uint32_t, 0); //Padding from old implementation
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x1) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x2) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x4) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x8) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x10) != 0);
    PUTDATA(curr, uint8_t, (dev->mi.regs[MI_INTR_MASK_REG] & 0x20) != 0);
    PUTDATA(curr, uint16_t, 0); // Padding from old implementation

    PUTDATA(curr, uint32_t, dev->pi.regs[PI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_CART_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_RD_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_WR_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_LAT_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_PWD_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_PGS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM1_RLS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_LAT_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_PWD_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_PGS_REG]);
    PUTDATA(curr, uint32_t, dev->pi.regs[PI_BSD_DOM2_RLS_REG]);

    PUTDATA(curr, uint32_t, dev->sp.regs[SP_MEM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_RD_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_WR_LEN_REG]);
    PUTDATA(curr, uint32_t, 0); /* Padding from old implementation */
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_STATUS_REG]);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x1) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x2) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x4) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x8) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x10) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x20) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x40) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x80) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x100) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x200) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x400) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x800) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x1000) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x2000) != 0);
    PUTDATA(curr, uint8_t, (dev->sp.regs[SP_STATUS_REG] & 0x4000) != 0);
    PUTDATA(curr, uint8_t, 0);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DMA_FULL_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_DMA_BUSY_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs[SP_SEMAPHORE_REG]);

    PUTDATA(curr, uint32_t, dev->sp.regs2[SP_PC_REG]);
    PUTDATA(curr, uint32_t, dev->sp.regs2[SP_IBIST_REG]);

    PUTDATA(curr, uint32_t, dev->si.regs[SI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_PIF_ADDR_RD64B_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_PIF_ADDR_WR64B_REG]);
    PUTDATA(curr, uint32_t, dev->si.regs[SI_STATUS_REG]);

    PUTDATA(curr, uint32_t, dev->vi.regs[VI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_ORIGIN_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_WIDTH_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_INTR_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_CURRENT_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_BURST_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_SYNC_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_H_SYNC_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_LEAP_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_H_START_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_START_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_V_BURST_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_X_SCALE_REG]);
    PUTDATA(curr, uint32_t, dev->vi.regs[VI_Y_SCALE_REG]);
    PUTDATA(curr, uint32_t, vi_legacy_savestate_delay(&dev->vi));

    PUTDATA(curr, uint32_t, dev->ri.regs[RI_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_CONFIG_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_CURRENT_LOAD_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_SELECT_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_REFRESH_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_LATENCY_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_ERROR_REG]);
    PUTDATA(curr, uint32_t, dev->ri.regs[RI_WERROR_REG]);

    PUTDATA(curr, uint32_t, dev->ai.regs[AI_DRAM_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_LEN_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_CONTROL_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_STATUS_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_DACRATE_REG]);
    PUTDATA(curr, uint32_t, dev->ai.regs[AI_BITRATE_REG]);
    PUTDATA(curr, uint32_t, dev->ai.fifo[1].duration);
    PUTDATA(curr, uint32_t    , dev->ai.fifo[1].length);
    PUTDATA(curr, uint32_t, dev->ai.fifo[0].duration);
    PUTDATA(curr, uint32_t    , dev->ai.fifo[0].length);

    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_START_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_END_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_CURRENT_REG]);
    PUTDATA(curr, uint32_t, 0); /* Padding from old implementation */
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_STATUS_REG]);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x1) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x2) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x4) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x8) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x10) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x20) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x40) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x80) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x100) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x200) != 0);
    PUTDATA(curr, uint8_t, (dev->dp.dpc_regs[DPC_STATUS_REG] & 0x400) != 0);
    PUTDATA(curr, uint8_t, 0);
    PUTDATA(curr, uint32_t, rdp_dpc_clock_value(&dev->dp, cp0_regs[CP0_COUNT_REG]));
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_BUFBUSY_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_PIPEBUSY_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dpc_regs[DPC_TMEM_REG]);

    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_TBIST_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_TEST_MODE_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_BUFTEST_ADDR_REG]);
    PUTDATA(curr, uint32_t, dev->dp.dps_regs[DPS_BUFTEST_DATA_REG]);

    PUTARRAY(dev->rdram.dram, curr, uint32_t, rdram_words);
    curr += RDRAM_MAX_SIZE - rdram_words * sizeof(uint32_t);
    PUTARRAY(dev->sp.mem, curr, uint32_t, SP_MEM_SIZE/4);
    PUTARRAY(dev->pif.ram, curr, uint8_t, PIF_RAM_SIZE);

    PUTDATA(curr, int32_t, dev->cart.use_flashram);
    curr += 4+8+4+4; // Here used to be flashram state

    PUTARRAY(dev->r4300.cp0.tlb.LUT_r, curr, uint32_t, 0x100000);
    PUTARRAY(dev->r4300.cp0.tlb.LUT_w, curr, uint32_t, 0x100000);

    /* OK to cast away const qualifier */
    PUTDATA(curr, uint32_t, *r4300_llbit((struct r4300_core*)&dev->r4300));
    PUTARRAY(r4300_regs((struct r4300_core*)&dev->r4300), curr, int64_t, 32);
    PUTARRAY(cp0_regs, curr, uint32_t, CP0_REGS_COUNT);
    PUTDATA(curr, int64_t, *r4300_mult_lo((struct r4300_core*)&dev->r4300));
    PUTDATA(curr, int64_t, *r4300_mult_hi((struct r4300_core*)&dev->r4300));

    const cp1_reg *cp1_regs = r4300_cp1_regs((struct cp1*)&dev->r4300.cp1);
    PUTARRAY(&cp1_regs->dword, curr, int64_t, 32);

    PUTDATA(curr, uint32_t, *r4300_cp1_fcr0((struct cp1*)&dev->r4300.cp1));
    PUTDATA(curr, uint32_t, *r4300_cp1_fcr31((struct cp1*)&dev->r4300.cp1));
    for (i = 0; i < 32; i++)
    {
        PUTDATA(curr, int16_t, dev->r4300.cp0.tlb.entries[i].mask);
        PUTDATA(curr, int16_t, 0);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].vpn2);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].g);
        PUTDATA(curr, unsigned char, dev->r4300.cp0.tlb.entries[i].asid);
        PUTDATA(curr, int16_t, 0);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].pfn_even);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].c_even);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].d_even);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].v_even);
        PUTDATA(curr, char, 0);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].pfn_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].c_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].d_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].v_odd);
        PUTDATA(curr, char, dev->r4300.cp0.tlb.entries[i].r);

        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].start_even);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].end_even);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].phys_even);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].start_odd);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].end_odd);
        PUTDATA(curr, uint32_t, dev->r4300.cp0.tlb.entries[i].phys_odd);
    }
    PUTDATA(curr, uint32_t, *r4300_pc((struct r4300_core*)&dev->r4300));

    PUTDATA(curr, uint32_t, *r4300_cp0_next_interrupt((struct cp0*)&dev->r4300.cp0));
    PUTDATA(curr, uint32_t, 0); /* here there used to be next_vi */
    PUTDATA(curr, uint32_t, dev->vi.field);

    to_little_endian_buffer(queue, 4, sizeof(queue)/4);
    PUTARRAY(queue, curr, char, sizeof(queue));

    PUTDATA(curr, uint32_t, 0);

    PUTDATA(curr, uint32_t, dev->ai.last_read);
    PUTDATA(curr, uint32_t, dev->ai.delayed_carry);

    PUTDATA(curr, uint32_t, dev->cart.cart_rom.last_write);
    PUTDATA(curr, uint32_t, 0); /* used to be cart_rom.rom_written */

    PUTDATA(curr, uint32_t, 0); /* here there used to be rsp_task_locked */

    PUTDATA(curr, uint16_t, dev->cart.af_rtc.control);
    PUTDATA(curr, uint16_t, 0); /* padding to keep things aligned */
    PUTDATA(curr, int64_t, dev->cart.af_rtc.now);
    PUTDATA(curr, int64_t, dev->cart.af_rtc.last_update_rtc);

    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        PUTDATA(curr, uint8_t, dev->controllers[i].status);
    }

    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        PUTDATA(curr, uint8_t, dev->rumblepaks[i].state);
    }

    for (i = 0; i < GAME_CONTROLLERS_COUNT; ++i) {
        PUTDATA(curr, uint32_t, dev->transferpaks[i].enabled);
        PUTDATA(curr, uint32_t, dev->transferpaks[i].bank);
        PUTDATA(curr, uint32_t, dev->transferpaks[i].access_mode);
        PUTDATA(curr, uint32_t, dev->transferpaks[i].access_mode_changed);

        if (dev->transferpaks[i].gb_cart == NULL) {
            uint8_t gb_fingerprint[GB_CART_FINGERPRINT_SIZE];
            memset(gb_fingerprint, 0, GB_CART_FINGERPRINT_SIZE);
            PUTARRAY(gb_fingerprint, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);
        }
        else {
            uint8_t* rom = dev->transferpaks[i].gb_cart->irom_storage->data(dev->transferpaks[i].gb_cart->rom_storage);
            PUTARRAY(rom + GB_CART_FINGERPRINT_OFFSET, curr, uint8_t, GB_CART_FINGERPRINT_SIZE);

            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->rom_bank);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->ram_bank);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->ram_enable);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->mbc1_mode);
            PUTDATA(curr, uint32_t, dev->transferpaks[i].gb_cart->rtc.latch);
            PUTDATA(curr, int64_t, dev->transferpaks[i].gb_cart->rtc.last_time);

            PUTARRAY(dev->transferpaks[i].gb_cart->rtc.regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);
            PUTARRAY(dev->transferpaks[i].gb_cart->rtc.latched_regs, curr, uint8_t, MBC3_RTC_REGS_COUNT);

            PUTARRAY(dev->transferpaks[i].gb_cart->cam.regs, curr, uint8_t, POCKET_CAM_REGS_COUNT);
        }
    }

    for (i = 0; i < PIF_CHANNELS_COUNT; ++i) {
       PUTDATA(curr, int8_t, (dev->pif.channels[i].tx == NULL)
               ? (int8_t)-1
               : (int8_t)(dev->pif.channels[i].tx - dev->pif.ram));
    }

    PUTDATA(curr, uint8_t, dev->si.dma_dir);

    PUTDATA(curr, uint8_t, dev->dp.do_on_unfreeze);

    PUTDATA(curr, uint32_t, vi_legacy_savestate_count_per_scanline(&dev->vi));

    for (i = 1; i < RDRAM_MAX_MODULES_COUNT; ++i) {
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_CONFIG_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_DEVICE_ID_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_DELAY_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_MODE_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_REF_INTERVAL_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_REF_ROW_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_RAS_INTERVAL_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_MIN_INTERVAL_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_ADDR_SELECT_REG]);
        PUTDATA(curr, uint32_t, dev->rdram.regs[i][RDRAM_DEVICE_MANUF_REG]);
    }

    uint32_t* disk_id = ((dev->dd.rom_size > 0) && dev->dd.idisk != NULL)
        ? (uint32_t*)(dev->dd.idisk->data(dev->dd.disk) + DD_DISK_ID_OFFSET)
        : NULL;

    if (disk_id == NULL) {
        PUTDATA(curr, uint32_t, 0);
        curr += (3+DD_ASIC_REGS_COUNT)*sizeof(uint32_t) + 0x100 + 0x40 + 2*sizeof(int64_t) + 2*sizeof(uint32_t);
    }
    else {
        PUTDATA(curr, uint32_t, *disk_id);

        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_DATA]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_MISC_REG]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CMD_STATUS]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CUR_TK]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_BM_STATUS_CTL]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_ERR_SECTOR]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_SEQ_STATUS_CTL]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CUR_SECTOR]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_HARD_RESET]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S0]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_HOST_SECBYTE]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S2]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_SEC_BYTE]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S4]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_C1_S6]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_CUR_ADDR]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_ID_REG]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_TEST_REG]);
        PUTDATA(curr, uint32_t, dev->dd.regs[DD_ASIC_TEST_PIN_SEL]);

        PUTARRAY(dev->dd.ds_buf, curr, uint8_t, 0x100);
        PUTARRAY(dev->dd.ms_ram, curr, uint8_t, 0x40);

        PUTDATA(curr, int64_t, (int64_t)dev->dd.rtc.now);
        PUTDATA(curr, int64_t, (int64_t)dev->dd.rtc.last_update_rtc);
        PUTDATA(curr, uint32_t, dev->dd.bm_write);
        PUTDATA(curr, uint32_t, dev->dd.bm_reset_held);
        PUTDATA(curr, uint32_t, 0); /* was bm_track_block */
        PUTDATA(curr, uint32_t, dev->dd.bm_zone);
        PUTDATA(curr, uint32_t, 0); /* was bm_track_offset */
    }

    PUTDATA(curr, uint32_t, 0);
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].dir);
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].length);
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].memaddr);
    PUTDATA(curr, uint32_t, dev->sp.fifo[0].dramaddr);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].dir);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].length);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].memaddr);
    PUTDATA(curr, uint32_t, dev->sp.fifo[1].dramaddr);

    /* extra flashram state (since 1.8) */
    PUTARRAY(dev->cart.flashram.page_buf, curr, uint8_t, 128);
    PUTARRAY(dev->cart.flashram.silicon_id, curr, uint32_t, 2);
    PUTDATA(curr, uint32_t, dev->cart.flashram.status);
    PUTDATA(curr, uint16_t, dev->cart.flashram.erase_page);
    PUTDATA(curr, uint16_t, dev->cart.flashram.mode);
    /* COUNT divider phase (since 1.9), within the existing extra-state area. */
    PUTDATA(curr, uint32_t, dev->r4300.cp0.count_phase);
    /* Full-width COP0 state and independent RANDOM generator (since 1.10). */
    PUTARRAY(dev->r4300.cp0.regs_hi, curr, uint32_t, 32);
    PUTARRAY(dev->r4300.cp0.tlb_entryhi_hi, curr, uint32_t, 32);
    PUTDATA(curr, uint64_t, dev->r4300.cp0.latch);
    PUTDATA(curr, uint32_t, dev->r4300.cp0.random_state);
    PUTDATA(curr, int64_t, dev->dp.timing.deadline - dev->r4300.cp0.count_clock);
    PUTARRAY(dev->dp.timing.words, curr, uint32_t, 8);
    PUTDATA(curr, uint32_t, dev->dp.timing.pos);
    PUTDATA(curr, uint32_t, dev->dp.timing.length);
    PUTDATA(curr, uint32_t, dev->dp.timing.cycle_type);
    PUTDATA(curr, uint32_t, dev->dp.timing.fb_size);
    PUTDATA(curr, uint32_t, dev->dp.timing.modes);
    PUTDATA(curr, uint32_t, dev->dp.timing.left);
    PUTDATA(curr, uint32_t, dev->dp.timing.top);
    PUTDATA(curr, uint32_t, dev->dp.timing.right);
    PUTDATA(curr, uint32_t, dev->dp.timing.bottom);
    curr = save->data + 16788288 + sizeof(queue) + 4 + RDP_TIMING_STATE_OFFSET;
    PUTDATA(curr, uint32_t, dev->dp.timing.tex_size);
    PUTDATA(curr, uint32_t, dev->dp.timing.tex_width);
    PUTDATA(curr, uint32_t, dev->dp.timing.tex_address);
    PUTDATA(curr, uint32_t, dev->dp.timing.fb_width);
    PUTDATA(curr, uint32_t, dev->dp.timing.fb_address);
    PUTDATA(curr, uint32_t, dev->dp.timing.scissor_field);
    PUTDATA(curr, uint32_t, dev->dp.timing.clock_overhang);
    curr = save->data + 16788288 + sizeof(queue) + 4 + 3960;
    PUTDATA(curr, uint32_t, dev->dp.timing.z_address);
    PUTDATA(curr, uint32_t, dev->dp.timing.atomic_primitive);


    /* Preserve the oscillator phase used by COUNT-to-AI conversion. These
     * reserved bytes do not change the legacy layout or total state size. */
    curr = save->data + 16788288 + sizeof(queue) + 4 + 3900;
    PUTDATA(curr, int64_t, dev->r4300.cp0.count_clock);
    PUTDATA(curr, int64_t, dev->ai.dma_start_clock);
    PUTDATA(curr, int64_t, dev->ai.idle_clock);
    PUTDATA(curr, uint64_t, dev->ai.idle_phase);
    curr = save->data + 16788288 + sizeof(queue) + 4 + 3936;
    PUTDATA(curr, uint64_t, dev->r4300.pc_extension);
    PUTDATA(curr, int64_t, dev->dp.pipe_sync_deadline);
    curr = save->data + 16788288 + sizeof(queue) + 4 + AI_FIFO_STATE_OFFSET;
    PUTDATA(curr, uint32_t, AI_FIFO_STATE_TAG);
    PUTDATA(curr, uint32_t, dev->ai.fifo[0].address);
    PUTDATA(curr, uint32_t, dev->ai.fifo[1].address);
    curr = save->data + 16788288 + sizeof(queue) + 4 + PI_SHORT_DMA_STATE_OFFSET;
    PUTDATA(curr, int64_t, dev->pi.short_dma_clock);
    PUTDATA(curr, uint32_t, PI_SHORT_DMA_STATE_TAG);
    curr = save->data + 16788288 + sizeof(queue) + 4 + DMA_STATE_OFFSET;
    PUTDATA(curr, uint32_t, DMA_STATE_TAG | dev->si.dma_dram_addr |
        ((uint32_t)dev->pi.pending_dma << 24) | ((uint32_t)dev->pi.write_length_lane << 26));

    /* Reserved bytes before the cache extension; older states clear history. */
    curr = save->data + 16788288 + sizeof(queue) + 4 + 4032;
    PUTDATA(curr, uint64_t, dev->r4300.pipeline_load_mask);
    PUTDATA(curr, uint32_t, dev->r4300.pipeline_cached_store);
    PUTDATA(curr, uint64_t, dev->r4300.pipeline_fpu_result_mask);
    PUTDATA(curr, uint32_t, dev->r4300.pipeline_fpu_cc);
    PUTARRAY(dev->r4300.pipeline_itlb_vpn, curr, uint32_t, 2);
    PUTARRAY(dev->r4300.pipeline_itlb_map, curr, uint32_t, 2);
    PUTDATA(curr, uint32_t, dev->r4300.pipeline_itlb_valid);
    PUTDATA(curr, uint32_t, dev->r4300.pipeline_itlb_lru);

    curr = save->data + 16788288 + sizeof(queue) + 4 + CPU_CACHED_BOOT_STATE_OFFSET;
    PUTDATA(curr, uint32_t, !!(dev->r4300.startup & R4300_STARTUP_CACHED_BOOT));
    PUTDATA(curr, uint32_t, dev->r4300.cp0.overclock_shift);
    PUTDATA(curr, uint32_t, reduced_rdram);
    PUTDATA(curr, uint32_t, dev->sp.dma_end_overhang | (dev->dp.pipe_sync_overhang << 2));

    /* Fixed extension offset keeps the original extra-state layout intact. */
    curr = save->data + 16788288 + sizeof(queue) + 4 + 4096;
    PUTARRAY(dev->r4300.icache_tags, curr, uint32_t, 512);
    PUTARRAY(dev->r4300.dcache_tags, curr, uint32_t, 512);
    PUTARRAY(dev->r4300.dcache_words, curr, uint32_t, 2048);
    {
        uint32_t rsp_words[PARALLEL_RSP_STATE_WORDS] = {0};
        curr = save->data + 16788288 + sizeof(queue) + 4 + 16384;
        PUTDATA(curr, uint32_t, dev->sp.rsp_task_locked);
#if defined(HAVE_PARALLEL_RSP)
        parallelRSPSaveState(rsp_words);
#endif
        PUTARRAY(rsp_words, curr, uint32_t, PARALLEL_RSP_STATE_WORDS);
        PUTDATA(curr, uint32_t, dev->vi.field_tick_phase);
        PUTDATA(curr, uint32_t, dev->vi.field_ticks);
        PUTDATA(curr, int64_t, dev->vi.field_start_count_clock - dev->r4300.cp0.count_clock);
        PUTDATA(curr, uint32_t, dev->sp.rsp_completion_status);
        PUTDATA(curr, uint32_t, dev->sp.clock_overhang);
    }

#ifdef __LIBRETRO__
    if (n64video_noise_state_size() > RDP_COUNTER_STATE_OFFSET - 20480u) {
        free(save->data); free(save); return 0;
    }
    n64video_save_noise(save->data + 16788288 + sizeof(queue) + 4 + 20480);
#endif
    curr = save->data + 16788288 + sizeof(queue) + 4 + RDP_RASTER_STATE_OFFSET;
    PUTDATA(curr, uint32_t, dev->dp.timing.primitive_color);
    PUTDATA(curr, uint32_t, dev->dp.timing.environment_color);
    PUTDATA(curr, uint32_t, dev->dp.timing.blend_color);
    PUTDATA(curr, uint32_t, dev->dp.timing.fill_color);
    PUTDATA(curr, uint32_t, dev->dp.timing.combine_hi);
    PUTDATA(curr, uint32_t, dev->dp.timing.combine_lo);
    PUTDATA(curr, uint32_t, dev->dp.timing.primitive_depth);
    PUTDATA(curr, uint32_t, dev->dp.timing.reject);
    for (i = 0; i < 8; ++i) {
        const struct rdp_uniform_depth *u = &dev->dp.timing.uniform[i];
        PUTDATA(curr, uint32_t, u->address); PUTDATA(curr, uint32_t, u->width);
        PUTDATA(curr, uint32_t, u->height); PUTDATA(curr, uint32_t, u->z); PUTDATA(curr, uint32_t, u->valid);
    }
    PUTDATA(curr, uint32_t, RDP_ALPHA_STATE_TAG);
    PUTDATA(curr, uint32_t, dev->dp.timing.alpha_modes);
    PUTDATA(curr, uint32_t, RDP_SYNC_STATE_TAG);
    PUTDATA(curr, uint32_t, dev->dp.timing.sync_overlap);
#ifndef N64EMU_USF
    PUTDATA(curr, uint32_t, AI_PREFETCH_STATE_TAG);
    PUTDATA(curr, uint32_t, dev->ai.fetched);
    PUTARRAY(dev->ai.prefetch, curr, uint32_t, 4);
#endif
    curr = save->data + 16788288 + sizeof(queue) + 4 + SP_DMA_PROGRESS_OFFSET;
    PUTDATA(curr, uint32_t, SP_DMA_PROGRESS_TAG);
    PUTDATA(curr, uint32_t, dev->sp.dma_mem_addr);
    PUTDATA(curr, uint32_t, dev->sp.dma_dram_addr);
    PUTDATA(curr, uint32_t, dev->sp.dma_cycles);
    PUTDATA(curr, uint32_t, dev->sp.dma_bytes_done);
    PUTDATA(curr, int64_t, dev->sp.dma_start_quarters);
    PUTDATA(curr, int64_t, dev->sp.dma_next_quarters);
    curr = save->data + 16788288 + sizeof(queue) + 4 + DP_DMA_PROGRESS_OFFSET;
    PUTDATA(curr, uint32_t, DP_DMA_PROGRESS_TAG);
    PUTDATA(curr, uint32_t, dev->dp.dma_end);
    PUTDATA(curr, uint32_t, dev->dp.dma_beats);
    PUTDATA(curr, uint32_t, dev->dp.dma_xbus);
    PUTDATA(curr, uint32_t, dev->dp.dma_from_rsp);
    PUTDATA(curr, int64_t, dev->dp.dma_quarters);
    PUTDATA(curr, uint32_t, dev->dp.command_count);
    PUTDATA(curr, uint32_t, dev->dp.command_decoded);
    PUTARRAY(dev->dp.command_release, curr, int64_t, dev->dp.command_count);
    curr = save->data + 16788288 + sizeof(queue) + 4 + VI_LINE_STATE_OFFSET;
    const unsigned* vi_line = get_event(&dev->r4300.cp0.q, VI_LINE_EVT);
    PUTDATA(curr, uint32_t, VI_LINE_STATE_TAG);
    PUTDATA(curr, uint32_t, vi_line != NULL);
    PUTDATA(curr, uint32_t, vi_line ? *vi_line : 0);
    if (!rdp_counters_save(&dev->dp.counters,
            save->data + 16788288 + sizeof(queue) + 4 + RDP_COUNTER_STATE_OFFSET,
            RDP_COUNTER_STATE_BYTES)) { free(save->data); free(save); return 0; }
    curr=save->data+16788288+sizeof(queue)+4+RDP_CPU_EXTRA_STATE_OFFSET;
    PUTDATA(curr,uint64_t,dev->r4300.cp2_latch);
    PUTARRAY(dev->r4300.icache_shadow_tags,curr,uint32_t,512);
    PUTARRAY(dev->r4300.icache_shadow_words,curr,uint32_t,4096);
    PUTARRAY(dev->r4300.write_buffer_end,curr,uint64_t,4);
    PUTDATA(curr,uint32_t,dev->r4300.write_buffer_count);
    PUTDATA(curr,uint64_t,dev->r4300.count_write_clock);
    PUTDATA(curr,uint32_t,dev->r4300.count_write_value);
    PUTDATA(curr,uint32_t,dev->r4300.count_write_valid);
    PUTDATA(curr,uint32_t,dev->r4300.prefetch_pc);
    PUTDATA(curr,uint32_t,dev->r4300.prefetch_op);
    PUTDATA(curr,uint32_t,dev->r4300.prefetch_valid);
    PUTDATA(curr,uint64_t,dev->r4300.retired_ops);
    PUTDATA(curr,uint64_t,dev->r4300.random_epoch);
    PUTARRAY(dev->r4300.random_wired_deadline,curr,uint64_t,2);
    PUTDATA(curr,uint32_t,dev->r4300.random_value);
    PUTDATA(curr,uint32_t,dev->r4300.random_bound);
    PUTARRAY(dev->r4300.random_wired_value,curr,uint32_t,2);
    PUTDATA(curr,uint32_t,dev->r4300.random_wired_count);
    PUTDATA(curr,uint64_t,dev->r4300.irq_writeback_deadline);
    PUTDATA(curr,uint32_t,dev->r4300.irq_writeback_pending);
    PUTDATA(curr,uint64_t,dev->r4300.icache_fill_end);
    PUTDATA(curr,uint32_t,dev->r4300.icache_fill_index);
    for (unsigned n = 0; n < dev->r4300.write_buffer_count; ++n) {
        const struct r4300_buffered_write *write = &dev->r4300.write_buffer_data[n];
        PUTDATA(curr, uint32_t, write->address);
        PUTARRAY(write->data, curr, uint32_t, 2);
        PUTARRAY(write->mask, curr, uint32_t, 2);
    }
    memcpy(save->mempointer, save->data, save->size);
    if (dev->aleck64.sdram) {
        curr = (char*)data + save->size;
        PUTDATA(curr, uint32_t, dev->aleck64.expansion_select);
        PUTARRAY(dev->aleck64.tiles, curr, uint32_t, ALECK64_OVERLAY_WORDS);
        PUTARRAY(dev->aleck64.palette, curr, uint32_t, ALECK64_OVERLAY_WORDS);
        PUTARRAY(dev->aleck64.video_regs, curr, uint32_t, 8);
        PUTARRAY(dev->aleck64.sdram, curr, uint32_t, ALECK64_SDRAM_SIZE / 4);
    }
    free(save->data);
    free(save);

    return 1;
}

