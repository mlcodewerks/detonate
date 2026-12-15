
#include "rcp.h"
#ifdef N64EMU_USF
#include "usf/internal.h"
#endif
#include <string.h>
#include "core/audio.h"
#include "device/memory.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/rcp.h"
#include "device/rdram.h"
#include "core/log.h"
#include "core/types.h"
#include "device/device.h"
#include "device/dd_controller.h"
#include "device/r4300/r4300_core.h"
#include "device/rcp/rdp/rdp_core.h"
#include "device/pif.h"
#include "device/rcp/rcp.h"
#include "device/rdram.h"
#include "osal/preproc.h"
#include "main/main.h"
#include "core/backend.h"
#include <core/frontend.h>
#define N64EMU_CORE_PROTOTYPES 1
#include <stdint.h>
#include <string.h>
#define __STDC_FORMAT_MACROS
#include <inttypes.h>


#define AI_STATUS_BUSY UINT32_C(0x40000000)
#define AI_STATUS_FULL UINT32_C(0x80000000)
#define AI_CONTROL_ENABLE UINT32_C(1)
#define AI_LENGTH_MASK UINT32_C(0x0003fff8)
#define AI_DACRATE_MASK UINT32_C(0x00003fff)

static bool ai_dma_enabled(const struct ai_controller* ai)
{
#ifdef N64EMU_USF
    /* Some rips initialize only the FIFO registers. */
    (void)ai;
    return true;
#else
    return (ai->regs[AI_CONTROL_REG] & AI_CONTROL_ENABLE) != 0;
#endif
}

static void ai_set_format(struct ai_controller* ai)
{
    if (ai->samples_format_changed) {
        unsigned frequency = ai->regs[AI_DACRATE_REG]
            ? ai->vi->clock / (1u + ai->regs[AI_DACRATE_REG]) : 44100;
        ai->iaout->set_frequency(ai->aout, frequency);
        ai->samples_format_changed = 0;
    }
}

/* DAC dividers are video-clock periods, while the event queue and monotonic
 * CPU clock use 46.875 MHz COUNT ticks. Keep device phase in video clocks and
 * convert absolute DMA endpoints to COUNT, avoiding per-buffer rounding drift. */
static int64_t ai_clock(const struct ai_controller* ai)
{
    int64_t count = ai->mi->r4300->cp0.count_clock;
    return count / 46875000 * ai->vi->clock +
        count % 46875000 * ai->vi->clock / 46875000;
}

static int64_t ai_count_deadline(const struct ai_controller* ai, int64_t clock)
{
    return clock / ai->vi->clock * 46875000 +
        (clock % ai->vi->clock * 46875000 + ai->vi->clock - 1) / ai->vi->clock;
}

static void ai_emit_idle(struct ai_controller* ai, int64_t now)
{
#ifdef N64EMU_USF
    /* A USF stream contains submitted DMA buffers, not DAC idle time. */
    ai->idle_clock = now;
    ai->idle_phase = 0;
#else
    int64_t elapsed = now - ai->idle_clock;
    unsigned divider = ai->regs[AI_DACRATE_REG] + 1u;
    if (elapsed <= 0) return;
    ai_set_format(ai);
    uint64_t ticks = (uint64_t)elapsed;
    if (!ai->regs[AI_DACRATE_REG]) {
        ticks *= 44100;
        divider = ai->vi->clock;
    }
    ticks += ai->idle_phase;
    size_t frames = (size_t)(ticks / divider);
    ai->idle_phase = ticks % divider;
    ai->idle_clock = now;
    if (frames && ai->iaout->push_idle_samples) {
#ifdef AI_TIMING_OBSERVE
        AI_TIMING_OBSERVE(ai, "idle", frames);
#endif
        ai->iaout->push_idle_samples(ai->aout, frames);
    }
#endif
}

static uint32_t get_remaining_dma_length(struct ai_controller* ai)
{
    if (!(ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY) || !ai->fifo[0].duration)
        return 0;
    if (!ai_dma_enabled(ai)) return ai->last_read;
    cp0_update_count(ai->mi->r4300);
    int64_t elapsed = ai_clock(ai) - ai->dma_start_clock;
    if (elapsed <= 0) return ai->fifo[0].length;
    if (elapsed >= ai->fifo[0].duration) return 0;
    uint64_t consumed = (uint64_t)elapsed * (ai->fifo[0].length / 4) / ai->fifo[0].duration;
    return ai->fifo[0].length - (uint32_t)consumed * 4;
}

static unsigned int get_dma_duration(const struct ai_controller* ai, unsigned int length)
{
    unsigned int bytes_per_sample = 4; /* 16-bit stereo */
    unsigned int divider = 1 + ai->regs[AI_DACRATE_REG];

    if (!ai->regs[AI_DACRATE_REG])
        return (unsigned int)((uint64_t)(length / bytes_per_sample)
                              * ai->vi->clock / 44100);

    if (divider == 0)
        return 0;
    return (unsigned int)(((uint64_t)length * divider)
                          / bytes_per_sample);
}

#ifndef N64EMU_USF
static void ai_prefetch(struct ai_controller* ai)
{
    if (!ai_dma_enabled(ai)) return;
    const struct ai_dma* dma = &ai->fifo[0];
    const struct rdram* ram = ai->ri->rdram;
    uint32_t limit = ((dma->length - ai->last_read) & ~UINT32_C(7)) + sizeof(ai->prefetch);
    if (limit > dma->length) limit = dma->length;
    while (ai->fetched < limit) {
        uint32_t address = (dma->address + ai->fetched) & 0x00fffff8;
        uint32_t* beat = ai->prefetch + (ai->fetched / 4 & 3);
        if ((uint64_t)address + 8 <= ram->dram_size)
            memcpy(beat, ram->dram + address / 4, 8);
        else
            memset(beat, 0, 8);
        ai->fetched += 8;
    }
}
#endif

static void ai_schedule_fetch(struct ai_controller* ai)
{
#ifndef N64EMU_USF
    if (!ai_dma_enabled(ai) || ai->last_read <= 4)
        return;
    const struct ai_dma* dma = &ai->fifo[0];
    const uint32_t total = dma->length / 4;
    const uint32_t next = (dma->length - ai->last_read) / 4 + 1;
    const int64_t elapsed = ((uint64_t)next * dma->duration + total - 1) / total;
    const int64_t fetch = ai->dma_start_clock + elapsed;
    struct cp0* cp0 = &ai->mi->r4300->cp0;
    add_interrupt_event_count(cp0, AI_FETCH_EVT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)(ai_count_deadline(ai, fetch) - cp0->count_clock));
#else
    (void)ai;
#endif
}

static void ai_schedule_dma_end(struct ai_controller* ai)
{
    if (!ai_dma_enabled(ai)) return;
    struct cp0* cp0 = &ai->mi->r4300->cp0;
    int64_t end = ai->dma_start_clock + ai->fifo[0].duration;
    add_interrupt_event_count(cp0, AI_INT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)(ai_count_deadline(ai, end) - cp0->count_clock));
    ai_schedule_fetch(ai);
}

static void do_dma(struct ai_controller* ai, struct ai_dma* dma, int64_t start)
{
    ai_set_format(ai);
    ai->dma_start_clock = start;
#ifndef N64EMU_USF
    /* Queued buffers use the divider in force when their first sample plays. */
    dma->duration = get_dma_duration(ai, dma->length);
#endif

    ai->last_read = dma->length;
#ifndef N64EMU_USF
    ai->fetched = 0;
#endif

    if (ai->delayed_carry) dma->address += 0x2000;

    if (((dma->address + dma->length) & 0x1FFF) == 0)
        ai->delayed_carry = 1;
    else
        ai->delayed_carry = 0;

#ifdef N64EMU_USF
    /* USF streams are captured at DMA submission, as in lazyusf2. The DAC
     * scheduler still drives the guest's AI interrupts and FIFO status. */
    size_t ram_size = ai->ri->rdram->dram_size;
    uint32_t address = dma->address & 0x7ffff8;
    size_t bytes = dma->length;
    if (address < ram_size && bytes <= ram_size-address)
        ai->iaout->push_samples(ai->aout,(uint8_t*)ai->ri->rdram->dram+address,bytes);
    ai->last_read = 0;
#endif

    /* schedule end of dma event */
    cp0_update_count(ai->mi->r4300);
#ifdef N64EMU_USF
    struct cp0* cp0 = &ai->mi->r4300->cp0;
    /* Older rips omit the idle-thread context and expect an immediate AI
     * completion. _enablefifofull opts into the timed, two-entry FIFO. */
    if (!n64emu_usf_fifo_enabled()) {
        add_interrupt_event_count(cp0, AI_INT, cp0->regs[CP0_COUNT_REG]);
        return;
    }
#endif
#ifndef N64EMU_USF
    /* AI requests another descriptor when a buffer starts, including the
     * first one. Waiting for its last sample delays the refill notification
     * by an entire buffer. USF retains the ripper's completion convention. */
    signal_rcp_interrupt(ai->mi, MI_INTR_AI);
    ai_prefetch(ai);
#endif
    ai_schedule_dma_end(ai);
#ifdef AI_TIMING_OBSERVE
    AI_TIMING_OBSERVE(ai, "dma", dma->length / 4);
#endif
}

static void fifo_push(struct ai_controller* ai)
{
    unsigned int duration = get_dma_duration(ai, ai->regs[AI_LEN_REG]);

    if (ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY)
    {
        ai->fifo[1].address = ai->regs[AI_DRAM_ADDR_REG] & UINT32_C(0x00fffff8);
        ai->fifo[1].length = ai->regs[AI_LEN_REG] & ~UINT32_C(7);
        ai->fifo[1].duration = duration;
#ifdef N64EMU_USF
        if (!n64emu_usf_fifo_enabled()) do_dma(ai,&ai->fifo[1],ai_clock(ai));
        else
#endif
        ai->regs[AI_STATUS_REG] |= AI_STATUS_FULL;
    }
    else
    {
        cp0_update_count(ai->mi->r4300);
        ai_emit_idle(ai, ai_clock(ai));
        ai->fifo[0].address = ai->regs[AI_DRAM_ADDR_REG] & UINT32_C(0x00fffff8);
        ai->fifo[0].length = ai->regs[AI_LEN_REG] & ~UINT32_C(7);
        ai->fifo[0].duration = duration;
        ai->regs[AI_STATUS_REG] |= AI_STATUS_BUSY;

        do_dma(ai, &ai->fifo[0], ai_clock(ai) -
            (ai->regs[AI_DACRATE_REG] ? ai->idle_phase : ai->idle_phase / 44100));
        if (ai_dma_enabled(ai)) ai->idle_phase = 0;
    }
}

static void fifo_pop(struct ai_controller* ai)
{
    int64_t end = ai->dma_start_clock + ai->fifo[0].duration;
    if (ai->regs[AI_STATUS_REG] & AI_STATUS_FULL)
    {
        ai->fifo[0].address = ai->fifo[1].address;
        ai->fifo[0].length = ai->fifo[1].length;
        ai->fifo[0].duration = ai->fifo[1].duration;
        ai->regs[AI_STATUS_REG] &= ~AI_STATUS_FULL;

        do_dma(ai, &ai->fifo[0], end);
    }
    else
    {
        ai->regs[AI_STATUS_REG] &= ~AI_STATUS_BUSY;
        ai->idle_clock = end;
        ai->idle_phase = 0;
    }
}


void init_ai(struct ai_controller* ai,
             struct mi_controller* mi,
             struct ri_controller* ri,
             struct vi_controller* vi,
             void* aout,
             const struct audio_out_backend_interface* iaout)
{
    ai->mi = mi;
    ai->ri = ri;
    ai->vi = vi;
    ai->aout = aout;
    ai->iaout = iaout;
}

void poweron_ai(struct ai_controller* ai)
{
    memset(ai->regs, 0, AI_REGS_COUNT*sizeof(uint32_t));
    memset(ai->fifo, 0, AI_DMA_FIFO_SIZE*sizeof(struct ai_dma));
    ai->samples_format_changed = 1;
    ai->last_read = 0;
#ifndef N64EMU_USF
    ai->sample_count = 0;
    ai->fetched = 0;
#endif
    ai->delayed_carry = 0;
    ai->dma_start_clock = ai->idle_clock = ai_clock(ai);
    ai->idle_phase = 0;
}

static void ai_drain_samples(struct ai_controller* ai)
{
#ifndef N64EMU_USF
    if (ai->sample_count) {
        ai->iaout->push_samples(ai->aout, ai->samples, ai->sample_count * sizeof(ai->samples[0]));
        ai->sample_count = 0;
    }
#else
    (void)ai;
#endif
}

#ifdef N64EMU_USF
static void ai_push_span(struct ai_controller* ai, unsigned int diff,
                         unsigned int length)
{
    size_t dram_size = ai->ri->rdram->dram_size;
    uint32_t start = ai->fifo[0].address & ~UINT32_C(7);

    if (start >= dram_size || diff > dram_size - start)
        return;

    if (length > dram_size - start - diff)
        length = (unsigned int)(dram_size - start - diff);

    if (length < 4)
        return;

    const unsigned char* source = (const unsigned char*)ai->ri->rdram->dram + start + diff;
    ai->iaout->push_samples(ai->aout, source, length);
}
#endif

static void ai_hand_over_played(struct ai_controller* ai, uint32_t remaining)
{
    if (remaining >= ai->last_read)
        return;
#ifdef N64EMU_USF
    ai_push_span(ai, ai->fifo[0].length - ai->last_read, ai->last_read - remaining);
    ai->last_read = remaining;
#else
    const unsigned capacity = sizeof(ai->samples) / sizeof(ai->samples[0]);
    ai_prefetch(ai);
    while (ai->last_read > remaining) {
        unsigned sample = (ai->fifo[0].length - ai->last_read) / 4;
        ai->samples[ai->sample_count++] = ai->prefetch[sample & 3];
        ai->last_read -= 4;
        if (ai->sample_count == capacity) ai_drain_samples(ai);
        if (!(ai->last_read & 7)) ai_prefetch(ai);
    }
#endif
}

void ai_flush_samples(struct ai_controller* ai)
{
    cp0_update_count(ai->mi->r4300);
    if ((ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY) && ai_dma_enabled(ai))
        ai_hand_over_played(ai, get_remaining_dma_length(ai));
    else
        ai_emit_idle(ai, ai_clock(ai));
    ai_drain_samples(ai);
}

void ai_fetch_event(void* opaque)
{
#ifndef N64EMU_USF
    struct ai_controller* ai = (struct ai_controller*)opaque;
    if ((ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY) && ai_dma_enabled(ai)) {
        ai_hand_over_played(ai, get_remaining_dma_length(ai));
        ai_schedule_fetch(ai);
    }
#else
    (void)opaque;
#endif
}

void ai_restore_fetch(struct ai_controller* ai)
{
#ifndef N64EMU_USF
    ai->sample_count = 0;
    if (ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY) {
        ai_prefetch(ai);
        ai_schedule_fetch(ai);
    }
#else
    (void)ai;
#endif
}

void ai_rebase_timing(struct ai_controller* ai)
{
    struct cp0* cp0 = &ai->mi->r4300->cp0;
    unsigned *event = get_event(&cp0->q, AI_INT);
    ai->idle_clock = ai_clock(ai);
    ai->idle_phase = 0;
    ai->dma_start_clock = ai->idle_clock - ai->fifo[0].duration;
#ifndef N64EMU_USF
    ai->regs[AI_CONTROL_REG] &= AI_CONTROL_ENABLE;
    ai->fifo[0].length &= AI_LENGTH_MASK;
    if (ai->last_read > ai->fifo[0].length) ai->last_read = ai->fifo[0].length;
    ai->last_read &= ~UINT32_C(3);
    ai->fetched = (ai->fifo[0].length - ai->last_read) & ~UINT32_C(7);
#endif
    if (event) {
#ifndef N64EMU_USF
        /* Older states could queue completion with DMA disabled because
         * the control bit did not gate the FIFO. A paused new state has no
         * completion event. Preserve the in-flight transfer in old states. */
        ai->regs[AI_CONTROL_REG] |= AI_CONTROL_ENABLE;
#endif
        int64_t end = cp0->count_clock + (int32_t)(*event - cp0->regs[CP0_COUNT_REG]);
        ai->dma_start_clock = end / 46875000 * ai->vi->clock +
            end % 46875000 * ai->vi->clock / 46875000 - ai->fifo[0].duration;
    }
    ai->samples_format_changed = 1;
}

#ifndef N64EMU_USF
static void ai_write_control(struct ai_controller* ai, uint32_t value)
{
    if (value == ai->regs[AI_CONTROL_REG]) return;
    ai_flush_samples(ai);
    ai->regs[AI_CONTROL_REG] = value;
    if (!(ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY)) return;

    struct ai_dma* dma = &ai->fifo[0];
    uint32_t played = dma->length - ai->last_read;
    int64_t now = ai_clock(ai);
    if (!value) {
        /* The DAC still advances through idle samples while the source FIFO
         * is paused. Keep its partial sample period when changing sources. */
        int64_t partial = now - ai->dma_start_clock - get_dma_duration(ai, played);
        ai->idle_clock = now;
        ai->idle_phase = partial > 0 && ai->regs[AI_DACRATE_REG] ?
            (uint64_t)partial % (ai->regs[AI_DACRATE_REG] + 1u) : 0;
        remove_event(&ai->mi->r4300->cp0.q, AI_INT);
        remove_event(&ai->mi->r4300->cp0.q, AI_FETCH_EVT);
    } else {
        uint32_t partial = ai->regs[AI_DACRATE_REG] ? ai->idle_phase : ai->idle_phase / 44100;
        ai->dma_start_clock = now - get_dma_duration(ai, played) - partial;
        ai->idle_phase = 0;
        dma->duration = get_dma_duration(ai, dma->length);
        ai_prefetch(ai);
        ai_schedule_dma_end(ai);
    }
}
#endif

void read_ai_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct ai_controller* ai = (struct ai_controller*)opaque;
    uint32_t reg = ai_reg(address);

    if (reg == AI_STATUS_REG)
    {
        *value = ai->regs[reg] | (ai->regs[reg] >> 31);
#ifndef N64EMU_USF
        if (ai->fetched == ai->fifo[0].length)
            *value &= ~AI_STATUS_BUSY;
#endif
    }
    else
    {
        /* The write-only slots mirror AI_LEN. Derive it from scheduled DMA
         * progress and expose the hardware's eight-byte length field. */
        *value = get_remaining_dma_length(ai);
        ai_hand_over_played(ai, *value);
        ai_drain_samples(ai);
#ifndef N64EMU_USF
        *value &= AI_LENGTH_MASK;
#endif
    }
}

void write_ai_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct ai_controller* ai = (struct ai_controller*)opaque;
    uint32_t reg = ai_reg(address);

    switch (reg)
    {
    case AI_LEN_REG:
        if (ai->regs[AI_STATUS_REG] & AI_STATUS_FULL) return;
        masked_write(&ai->regs[AI_LEN_REG], value, mask & AI_LENGTH_MASK);
        if (ai->regs[AI_LEN_REG] != 0) {
            fifo_push(ai);
        }
        else {
            /* stop sound */
        }
        return;

#ifndef N64EMU_USF
    case AI_CONTROL_REG:
        if (mask & AI_CONTROL_ENABLE) ai_write_control(ai, value & AI_CONTROL_ENABLE);
        return;
#endif

    case AI_STATUS_REG:
        clear_rcp_interrupt(ai->mi, MI_INTR_AI);
        return;

    case AI_DACRATE_REG: {
        const uint32_t old_rate = ai->regs[reg];
        ai_flush_samples(ai);
        masked_write(&ai->regs[reg], value, mask & AI_DACRATE_MASK);
        if (ai->regs[reg] != old_rate) {
            ai->samples_format_changed = 1;
            ai->idle_phase = 0;
#ifndef N64EMU_USF
            if ((ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY) && ai_dma_enabled(ai) && ai->last_read) {
                /* Preserve the samples already played at the old divider.
                 * Time the rest of the buffer from the rate write. */
                struct ai_dma *dma = &ai->fifo[0];
                uint32_t played = dma->length - ai->last_read;
                ai->dma_start_clock = ai_clock(ai) - get_dma_duration(ai, played);
                dma->duration = get_dma_duration(ai, dma->length);
                remove_event(&ai->mi->r4300->cp0.q, AI_INT);
                remove_event(&ai->mi->r4300->cp0.q, AI_FETCH_EVT);
                ai_schedule_dma_end(ai);
                ai_set_format(ai);
            }
#endif
        }
        return;
    }
    }

    if (reg < AI_REGS_COUNT) masked_write(&ai->regs[reg], value, mask);
}

void ai_end_of_dma_event(void* opaque)
{
    struct ai_controller* ai = (struct ai_controller*)opaque;
#ifndef N64EMU_USF
    remove_event(&ai->mi->r4300->cp0.q, AI_FETCH_EVT);
#endif

    ai_hand_over_played(ai, 0);

    ai_drain_samples(ai);
    fifo_pop(ai);
#ifdef N64EMU_USF
    raise_rcp_interrupt(ai->mi, MI_INTR_AI);
#endif
}

static int update_mi_init_mode(uint32_t* mi_init_mode, uint32_t w)
{
    /* INIT captures the length only on a set command. Paired set and
     * clear commands leave the corresponding latch alone. */
    if ((w & 0x180) == 0x080) *mi_init_mode &= ~0x80;
    if ((w & 0x180) == 0x100) *mi_init_mode = (*mi_init_mode & ~0xffu) | 0x80 | (w & 0x7f);
    if ((w & 0x600) == 0x200) *mi_init_mode &= ~0x100;
    if ((w & 0x600) == 0x400) *mi_init_mode |= 0x100;
    if ((w & 0x3000) == 0x1000) *mi_init_mode &= ~0x200;
    if ((w & 0x3000) == 0x2000) *mi_init_mode |= 0x200;
    return (w & 0x800) != 0;
}

static void update_mi_intr_mask(uint32_t* mi_intr_mask, uint32_t w)
{
    for (unsigned bit = 0; bit < 6; ++bit, w >>= 2) {
        if ((w & 3) == 1) *mi_intr_mask &= ~(1u << bit);
        if ((w & 3) == 2) *mi_intr_mask |= 1u << bit;
    }
}


void init_mi(struct mi_controller* mi, struct r4300_core* r4300)
{
    mi->r4300 = r4300;
    mi->ique = 0;
}

void poweron_mi(struct mi_controller* mi)
{
    memset(mi->regs, 0, MI_REGS_COUNT*sizeof(uint32_t));
    mi->regs[MI_VERSION_REG] = 0x02020102;
}


void read_mi_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct mi_controller* mi = (struct mi_controller*)opaque;
    uint32_t reg = mi_reg(address);

    if (reg < MI_REGS_COUNT) {
        *value = mi->regs[reg];
        return;
    }
    *value = 0;
    if (!mi->ique) return;
    switch (reg * 4) {
    case 0x14: {
        /* BB secure-kernel calls put the operation in v0 and read the
         * secure exception register. Games use keepalive during SI reads. */
        int64_t *v0 = &r4300_regs(mi->r4300)[2];
        *v0 = *v0 == 0x0e ? 0 : -1;
        mi->r4300->mmio_changed_gpr = true;
        break;
    }
    case 0x38:
        *value = mi->regs[MI_INTR_REG] | 0x02000000;
        break;
    case 0x3c:
        *value = mi->regs[MI_INTR_MASK_REG];
        break;
    }
}

void write_mi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct mi_controller* mi = (struct mi_controller*)opaque;
    uint32_t reg = mi_reg(address);

    if (mi->ique && reg == 0x3c / 4) {
        const uint32_t commands = value & mask;
        for (unsigned bit = 6; bit < 14; ++bit) {
            if (commands & (1u << (2 * bit))) mi->regs[MI_INTR_MASK_REG] &= ~(1u << bit);
            if (commands & (2u << (2 * bit))) mi->regs[MI_INTR_MASK_REG] |= 1u << bit;
        }
        reg = MI_INTR_MASK_REG;
    }

    int64_t* cp0_cycle_count = r4300_cp0_cycle_count(&mi->r4300->cp0);

    switch(reg)
    {
    case MI_INIT_MODE_REG:
        if (update_mi_init_mode(&mi->regs[MI_INIT_MODE_REG], value & mask) != 0)
        {
            clear_rcp_interrupt(mi, MI_INTR_DP);
        }
        break;
    case MI_INTR_MASK_REG:
        update_mi_intr_mask(&mi->regs[MI_INTR_MASK_REG], value & mask);

        r4300_check_interrupt(mi->r4300, CP0_CAUSE_IP2, mi->regs[MI_INTR_REG] & mi->regs[MI_INTR_MASK_REG]);
        cp0_update_count(mi->r4300);
        if (*cp0_cycle_count >= 0) gen_interrupt(mi->r4300);
        break;
    }
}

void raise_rcp_interrupt(struct mi_controller* mi, uint32_t mi_intr)
{
    mi->regs[MI_INTR_REG] |= mi_intr;

    if (mi->regs[MI_INTR_REG] & mi->regs[MI_INTR_MASK_REG])
        raise_maskable_interrupt(mi->r4300, CP0_CAUSE_IP2);
}

/* interrupt execution is scheduled (if not masked) */
void signal_rcp_interrupt(struct mi_controller* mi, uint32_t mi_intr)
{
    mi->regs[MI_INTR_REG] |= mi_intr;
    r4300_check_interrupt(mi->r4300, CP0_CAUSE_IP2, mi->regs[MI_INTR_REG] & mi->regs[MI_INTR_MASK_REG]);
}

void clear_rcp_interrupt(struct mi_controller* mi, uint32_t mi_intr)
{
    mi->regs[MI_INTR_REG] &= ~mi_intr;
    r4300_check_interrupt(mi->r4300, CP0_CAUSE_IP2, mi->regs[MI_INTR_REG] & mi->regs[MI_INTR_MASK_REG]);
}

int validate_pi_request(struct pi_controller* pi)
{
    if (pi->regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) {
        pi->regs[PI_STATUS_REG] |= PI_STATUS_ERROR;
        return 0;
    }

    return 1;
}

#ifndef N64EMU_USF
static uint64_t pi_dma_dram_clocks(uint32_t dram_addr, uint64_t bytes)
{
    /* The first buffer starts at the destination's 8-byte lane. A 2 KiB
     * RDRAM row boundary also ends a buffer, independently of the PI page. */
    uint64_t first_row = 2048 - (dram_addr & 2047);
    if (first_row > bytes)
        first_row = bytes;
    uint64_t remaining = bytes - first_row;
    uint64_t buffers = (first_row + (dram_addr & 7) + 127) / 128 +
                       (remaining + 127) / 128;
    uint64_t row_changes = (remaining + 2047) / 2048;

    /* PI clocks for setup, the tail write, buffer handoffs, and row changes.
     * Calibrated against the published N64 PI DMA timing vectors. */
    return 24 + (bytes + 15) / 16 + (buffers - 1) * 21 + row_changes * 11;
}
#endif

static unsigned int pi_dma_duration(const struct pi_controller* pi, uint32_t address,
                                    uint32_t dram_addr, uint32_t length, int cart_to_dram)
{
#ifdef N64EMU_USF
    (void)pi;
    (void)dram_addr;
    /* Trimmed USFs retain the paths visited with the ripper's PI scheduler. */
    if (!n64emu_usf_compare_enabled() || !n64emu_usf_fifo_enabled())
        return 0;
    return cart_to_dram && address >= 0x10000000 && address < 0x1fc00000
        ? length / 8 : 0x1000;
#else
    (void)cart_to_dram;
    unsigned domain = address >> 24;
    unsigned base = domain == 5 || (domain >= 8 && domain <= 15)
        ? PI_BSD_DOM2_LAT_REG : PI_BSD_DOM1_LAT_REG;
    uint64_t page_size = UINT64_C(1) << ((pi->regs[base+2] & 15) + 2);
    uint64_t first = address & ~UINT32_C(1), bytes = (length + 1u) & ~1u;
    uint64_t last = first + bytes - 2, pages = last/page_size - first/page_size + 1;
    uint64_t clocks = (15 + (pi->regs[base] & 255))*pages +
        ((pi->regs[base+1] & 255) + (pi->regs[base+3] & 3) + 2)*bytes/2;

    clocks += pi_dma_dram_clocks(dram_addr, bytes);
    return (unsigned int)((clocks*3 + 3)/4);
#endif
}

static void dma_pi_read(struct pi_controller* pi, void* opaque, const struct pi_dma_handler* handler,
                        uint32_t dram_addr, uint32_t cart_addr, uint32_t length)
{
    pi->write_length_lane = 0;
    const uint8_t* dram = (uint8_t*)pi->ri->rdram->dram;
    length = (length + 1) & ~1u;
    uint32_t available = dram_addr < pi->ri->rdram->dram_size
        ? (uint32_t)pi->ri->rdram->dram_size - dram_addr : 0;
    if (available > length) available = length;
    if (available) {
        pre_framebuffer_read_range(&pi->dp->fb, dram_addr, available);
        handler->dma_read(opaque, dram, dram_addr, cart_addr, available);
    }

    pi->regs[PI_DRAM_ADDR_REG] = (dram_addr + length + 7) & 0xfffff8;
    pi->regs[PI_CART_ADDR_REG] = cart_addr + length;
}

static void dma_pi_write(struct pi_controller* pi, void* opaque, const struct pi_dma_handler* handler,
                         uint32_t dram_addr, uint32_t cart_addr, uint32_t length)
{
    uint32_t bus_length = (length + 1) & ~1u;
    uint8_t* dram = (uint8_t*)pi->ri->rdram->dram;
    unsigned misalign = dram_addr & 7;
    unsigned first_span = 2048 - (dram_addr & 2047);
    const int row_first = first_span < 128 - misalign;
    if (!row_first) first_span = 128 - misalign;
    pi->write_length_lane = length <= 8 && (!row_first || length <= first_span) ? misalign : 0;
    /* A partial first row keeps its byte count. A full first buffer consumes
     * the last halfword, including its padded byte. */
    if (length >= (row_first ? first_span + 1 : first_span - 1))
        length = bus_length;
    if (length < first_span || (row_first && length == first_span))
        length = length > misalign ? length - misalign : 0;
    unsigned second_hole = first_span + 128 - misalign;
    int short_first = first_span < 8;
    if (short_first && length > second_hole) length += misalign;
    uint32_t available = dram_addr < pi->ri->rdram->dram_size
        ? (uint32_t)pi->ri->rdram->dram_size - dram_addr : 0;
    if (available > length) available = length;
    if (available) {
        invalidate_r4300_cached_code(pi->mi->r4300, dram_addr, available);
        if (!misalign) handler->dma_write(opaque, dram, dram_addr, cart_addr, available, 0);
        else {
            /* PI's first 128-byte buffer loses the initial destination lanes.
             * At a short RDRAM-page boundary, the following buffer inherits
             * that lane displacement too. Read every source byte, including
             * the bytes consumed by holes, without modifying their RAM lanes. */
            uint8_t buffer[128];
            uint32_t buffered = UINT32_MAX;
            for (unsigned i = 0; i < available; ++i) {
                unsigned hole_begin = first_span > misalign ? first_span - misalign : 0;
                if (i >= hole_begin && i < first_span) continue;
                if (short_first && i >= second_hole && i < second_hole + misalign) continue;
                unsigned source = short_first && i >= second_hole ? i - misalign : i;
                unsigned block = source & ~127u;
                if (buffered != block) {
                    const uint32_t remaining = bus_length - block;
                    const uint32_t chunk = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
                    memset(buffer, 0, sizeof(buffer));
                    handler->dma_write(opaque, buffer, 0, cart_addr, chunk, block);
                    buffered = block;
                }
                dram[(dram_addr + i) ^ S8] = buffer[(source & 127) ^ S8];
            }
        }
    }

    if (available) {
        post_framebuffer_write(&pi->dp->fb, dram_addr, available);
    }

    pi->regs[PI_DRAM_ADDR_REG] = (dram_addr + length + 7) & 0xfffff8;
    pi->regs[PI_CART_ADDR_REG] = cart_addr + bus_length;
}

static void start_pi_dma(struct pi_controller* pi, enum pi_dma_dir direction)
{
    const uint32_t cart_addr = pi->regs[PI_CART_ADDR_REG] & ~UINT32_C(1);
    const uint32_t dram_addr = pi->regs[PI_DRAM_ADDR_REG] & 0xfffffe;
    const int to_rdram = direction == PI_DMA_TO_RDRAM;
    const uint32_t length = (pi->regs[to_rdram ? PI_WR_LEN_REG : PI_RD_LEN_REG] & 0xffffff) + 1;
    const struct pi_dma_handler* handler = NULL;
    void* opaque = NULL;
    pi->get_pi_dma_handler(pi->cart, pi->dd, cart_addr, &opaque, &handler);
    if (!handler) {
        core_log(CORE_LOG_WARNING, "Unknown PI DMA endpoint: 0x%" PRIX32, cart_addr);
        return;
    }
    const unsigned cycles = pi_dma_duration(pi, cart_addr, dram_addr, length, to_rdram);
    pi->pending_dma = direction;
    pi->regs[PI_STATUS_REG] |= PI_STATUS_DMA_BUSY;
    cp0_update_count(pi->mi->r4300);
    pi->short_dma_clock = 0;
#ifdef N64EMU_USF
    /* Rips can consume a submitted buffer before their synthetic PI IRQ. */
    if (to_rdram) dma_pi_write(pi, opaque, handler, dram_addr, cart_addr, length);
    else dma_pi_read(pi, opaque, handler, dram_addr, cart_addr, length);
    pi->pending_dma = PI_NO_DMA;
#else
    if (to_rdram && length <= 256 && dram_addr < pi->ri->rdram->dram_size &&
        length > (dram_addr & 7) &&
        cart_addr >= MM_CART_ROM && cart_addr - MM_CART_ROM < CART_ROM_MAX_SIZE)
        pi->short_dma_clock = pi->mi->r4300->cp0.count_clock;
#endif
    add_interrupt_event(&pi->mi->r4300->cp0, PI_INT, cycles);
}


void init_pi(struct pi_controller* pi,
             pi_dma_handler_getter get_pi_dma_handler,
             struct cart* cart,
             struct dd_controller* dd,
             struct mi_controller* mi,
             struct ri_controller* ri,
             struct rdp_core* dp)
{
    pi->get_pi_dma_handler = get_pi_dma_handler;
    pi->cart = cart;
    pi->dd = dd;
    pi->mi = mi;
    pi->ri = ri;
    pi->dp = dp;
}

void poweron_pi(struct pi_controller* pi)
{
    memset(pi->regs, 0, PI_REGS_COUNT*sizeof(uint32_t));
    pi->short_dma_clock = 0;
    pi->pending_dma = PI_NO_DMA;
    pi->write_length_lane = 0;
}

static uint32_t pi_length_readback(struct pi_controller* pi)
{
    uint32_t idle = 0x7f - pi->write_length_lane;
#ifndef N64EMU_USF
    if ((pi->regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY) && pi->pending_dma != PI_NO_DMA) {
        struct r4300_core* cpu = pi->mi->r4300;
        const uint32_t cart = pi->regs[PI_CART_ADDR_REG] & ~UINT32_C(1);
        const uint32_t dram = pi->regs[PI_DRAM_ADDR_REG] & 0xfffffe;
        const int to_rdram = pi->pending_dma == PI_DMA_TO_RDRAM;
        const uint32_t bytes = (pi->regs[to_rdram ? PI_WR_LEN_REG : PI_RD_LEN_REG] & 0xffffff) + 1;
        cp0_update_count(cpu);
        const unsigned int* end = get_event(&cpu->cp0.q, PI_INT);
        if (end) {
            unsigned duration = pi_dma_duration(pi, cart, dram, bytes, to_rdram);
            unsigned remaining = *end - cpu->cp0.regs[CP0_COUNT_REG];
            unsigned elapsed = remaining <= duration ? duration - remaining :
                (int32_t)remaining < 0 ? duration : 0;

            /* Locate the active buffer on the same timing curve that
             * schedules the interrupt. The RAM commit may still be pending. */
            uint32_t low = 0, high = bytes;
            while (low + 1 < high) {
                uint32_t mid = low + (high - low) / 2;
                if (pi_dma_duration(pi, cart, dram, mid, to_rdram) <= elapsed)
                    low = mid;
                else
                    high = mid;
            }
            uint32_t first_row = 2048 - (dram & 2047);
            uint32_t first_buffer = 128 - (dram & 7);
            if (first_buffer > first_row)
                first_buffer = first_row;
            uint32_t offset = 0, limit = first_buffer;
            if (low >= first_row) {
                offset = first_row + ((low - first_row) & ~UINT32_C(127));
                limit = 128;
            } else if (low >= first_buffer) {
                offset = first_buffer + ((low - first_buffer) & ~UINT32_C(127));
                limit = first_row - offset;
                if (limit > 128) limit = 128;
            }
            uint32_t chunk = bytes - offset;
            return (chunk < limit ? chunk : limit) - 1;
        }
    }
#endif
    return idle;
}

void read_pi_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct pi_controller* pi = (struct pi_controller*)opaque;
    uint32_t reg = pi_reg(address);

    *value = reg < PI_REGS_COUNT ? pi->regs[reg] : 0;

    if (reg == PI_WR_LEN_REG || reg == PI_RD_LEN_REG)
        *value = pi_length_readback(pi);
    else if (reg == PI_CART_ADDR_REG)
        *value &= 0xFFFFFFFE;
    else if (reg == PI_DRAM_ADDR_REG)
        *value &= 0xFFFFFE;
}

void write_pi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct pi_controller* pi = (struct pi_controller*)opaque;
    uint32_t reg = pi_reg(address);

    if (reg >= PI_REGS_COUNT) return;
    if (reg != PI_STATUS_REG && !validate_pi_request(pi)) return;
    switch (reg)
    {
    case PI_CART_ADDR_REG:
        if (pi->dd != NULL) {
            masked_write(&pi->regs[PI_CART_ADDR_REG], value, mask);
            dd_on_pi_cart_addr_write(pi->dd, pi->regs[PI_CART_ADDR_REG]);
            return;
        }
        break;

    case PI_RD_LEN_REG:
        masked_write(&pi->regs[PI_RD_LEN_REG], value, mask);
        start_pi_dma(pi, PI_DMA_TO_CART);
        return;

    case PI_WR_LEN_REG:
        masked_write(&pi->regs[PI_WR_LEN_REG], value, mask);
        start_pi_dma(pi, PI_DMA_TO_RDRAM);
        return;

    case PI_STATUS_REG:
        if (value & mask & PI_STATUS_CLR_INTR)
        {
            pi->regs[reg] &= ~PI_STATUS_INTERRUPT;
            clear_rcp_interrupt(pi->mi, MI_INTR_PI);
        }
        if (value & mask & PI_STATUS_RESET) {
            struct cp0* cp0 = &pi->mi->r4300->cp0;
            pi->short_dma_clock = 0;
            pi->pending_dma = PI_NO_DMA;
            if (pi->regs[PI_STATUS_REG] & (PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY)) {
                cp0_update_count(pi->mi->r4300);
                if (cp0->q.first && cp0->q.first->data.type == PI_INT)
                    remove_interrupt_event(cp0);
                else remove_event(&cp0->q, PI_INT);
            }
            pi->regs[PI_STATUS_REG] &= ~(PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY | PI_STATUS_ERROR);
        }
        return;

    case PI_BSD_DOM1_LAT_REG:
    case PI_BSD_DOM1_PWD_REG:
    case PI_BSD_DOM2_LAT_REG:
    case PI_BSD_DOM2_PWD_REG:
        masked_write(&pi->regs[reg], value, mask);
        pi->regs[reg] &= 255;
        return;
    case PI_BSD_DOM1_PGS_REG:
    case PI_BSD_DOM2_PGS_REG:
        masked_write(&pi->regs[reg], value, mask);
        pi->regs[reg] &= 15;
        return;
    case PI_BSD_DOM1_RLS_REG:
    case PI_BSD_DOM2_RLS_REG:
        masked_write(&pi->regs[reg], value, mask);
        pi->regs[reg] &= 3;
        return;
    }

    masked_write(&pi->regs[reg], value, mask);
    if (reg == PI_DRAM_ADDR_REG) pi->regs[reg] &= 0xfffffe;
    if (reg == PI_CART_ADDR_REG) pi->regs[reg] &= ~1u;
}

void pi_end_of_dma_event(void* opaque)
{
    struct pi_controller* pi = (struct pi_controller*)opaque;
    if (!(pi->regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY)) {
        pi->regs[PI_STATUS_REG] &= ~PI_STATUS_IO_BUSY;
        return; /* CPU bus writes do not generate a DMA interrupt. */
    }
    /* Native states from before deferred DMA already contain the payload and
     * advanced addresses. Their pending interrupt only needs to clear BUSY. */
    uint32_t cart_addr = pi->regs[PI_CART_ADDR_REG] & ~UINT32_C(1);
    if (pi->pending_dma != PI_NO_DMA) {
        const struct pi_dma_handler* handler = NULL;
        void* endpoint = NULL;
        const uint32_t dram_addr = pi->regs[PI_DRAM_ADDR_REG] & 0xfffffe;
        pi->get_pi_dma_handler(pi->cart, pi->dd, cart_addr, &endpoint, &handler);
        if (handler && pi->pending_dma == PI_DMA_TO_RDRAM)
            dma_pi_write(pi, endpoint, handler, dram_addr, cart_addr, (pi->regs[PI_WR_LEN_REG] & 0xffffff) + 1);
        else if (handler)
            dma_pi_read(pi, endpoint, handler, dram_addr, cart_addr, (pi->regs[PI_RD_LEN_REG] & 0xffffff) + 1);
    }
    pi->pending_dma = PI_NO_DMA;
    pi->regs[PI_STATUS_REG] &= ~(PI_STATUS_DMA_BUSY | PI_STATUS_IO_BUSY);
    pi->regs[PI_STATUS_REG] |= PI_STATUS_INTERRUPT;

    if (pi->dd && cart_addr >= MM_DD_C2S_BUFFER && cart_addr < MM_DD_REGS)
        dd_update_bm(pi->dd);

    raise_rcp_interrupt(pi->mi, MI_INTR_PI);
}

void init_ri(struct ri_controller* ri, struct rdram* rdram)
{
    ri->rdram = rdram;
}

void poweron_ri(struct ri_controller* ri)
{
    memset(ri->regs, 0, RI_REGS_COUNT*sizeof(uint32_t));
}


void read_ri_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct ri_controller* ri = (struct ri_controller*)opaque;
    uint32_t reg = ri_reg(address);

    *value = ri->regs[reg];
    if (reg == RI_CURRENT_LOAD_REG)
        *value = (ri->regs[RI_ERROR_REG] & 1) | 6 |
            (ri->regs[RI_MODE_REG] & 8) | (ri->regs[RI_SELECT_REG] & 16);
}

void write_ri_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct ri_controller* ri = (struct ri_controller*)opaque;
    uint32_t reg = ri_reg(address);

    if (reg == RI_ERROR_REG)
        ri->regs[reg] = 0;
    else if (reg == RI_WERROR_REG)
        ri->regs[reg] = 0xff; 
    else
        masked_write(&ri->regs[reg], value, mask);
}

#ifndef N64EMU_USF
static void rdram_bus_window(struct rdp_timing_bus *bus, enum rdp_timing_bus_client client,
    uint64_t begin, uint64_t end, uint32_t period, uint32_t busy)
{
    if (begin >= end || !period || !busy) return;
    struct rdp_timing_bus_window *window = &bus->client[client];
    window->begin = begin;
    window->end = end;
    window->period = period;
    window->busy = busy < period ? busy : period;
    bus->active |= 1u << client;
}

static uint64_t rdram_event_quarters(const struct cp0 *cp0, int event)
{
    const unsigned int *due = get_event(&cp0->q, event);
    int32_t delay = due ? (int32_t)(*due - cp0->regs[CP0_COUNT_REG]) : 0;
    return ((uint64_t)cp0->count_clock + (delay > 0 ? (unsigned)delay : 0)) * 4;
}

void rcp_sample_rdram_bus(void *opaque, struct rdp_timing_bus *bus)
{
    const struct device *dev = (const struct device*)opaque;
    const struct r4300_core *cpu = &dev->r4300;
    const struct cp0 *cp0 = &cpu->cp0;
    if (cp0->count_clock < 0) return;
    const uint64_t now = (uint64_t)cp0->count_clock * 4;
    const struct vi_controller *vi = &dev->vi;
    uint32_t half_lines = (vi->regs[VI_V_SYNC_REG] & 1023) + 1;
    uint64_t field = (uint64_t)vi->field_ticks * 4;
    uint32_t line = (uint32_t)(field * 2 / half_lines);
    if (line && vi->field_start_count_clock >= 0) {
        uint64_t origin = (uint64_t)vi->field_start_count_clock * 4;
        unsigned status = vi->regs[VI_STATUS_REG];
        unsigned h = vi->regs[VI_H_START_REG], v = vi->regs[VI_V_START_REG];
        unsigned hs = h >> 16 & 1023, he = h & 1023;
        unsigned vs = v >> 16 & 1023, ve = v & 1023;
        unsigned scale = vi->regs[VI_X_SCALE_REG] & 4095;
        if (ve > half_lines) ve = half_lines;
        if ((status & 3) >= 2 && he > hs && ve > vs && scale &&
            (vi->regs[VI_WIDTH_REG] & 4095)) {
            unsigned bytes = ((he - hs) * scale + 1023) / 1024 * ((status & 3) == 3 ? 4 : 2);
            unsigned bursts = (bytes + 127) / 128;
            unsigned beats = bytes < 128 ? (bytes + 7) / 8 : 16;
            uint32_t busy = 3 * (beats + 5);
            uint64_t begin = origin + field * vs / half_lines;
            uint64_t end = origin + field * ve / half_lines;
            if (end > now)
                rdram_bus_window(bus, RDP_BUS_VI, begin, end, line / bursts, busy);
        }
        const uint32_t ri_refresh = dev->ri.regs[RI_REFRESH_REG];
        if ((ri_refresh & 0x20000u) && origin + field > now) {
            /* The refresh timer comes from horizontal sync, even in
             * blanking. The programmed clean delay is the idle baseline. */
            int writes = dev->pi.pending_dma == PI_DMA_TO_RDRAM || cpu->write_buffer_pending ||
                ((dev->sp.regs[SP_STATUS_REG] & SP_STATUS_DMA_BUSY) &&
                 dev->sp.fifo[0].dir == SP_DMA_READ);
            unsigned delay = ((ri_refresh >> (writes || !(ri_refresh & 0x40000u) ? 8 : 0)) & 255) + 1;
            rdram_bus_window(bus, RDP_BUS_REFRESH, origin, origin + field, line, delay * 3);
        }
    }
    if (dev->si.dma_dir != SI_NO_DMA &&
        (dev->si.regs[SI_STATUS_REG] & (SI_STATUS_DMA_BUSY | SI_STATUS_IO_BUSY)) == SI_STATUS_DMA_BUSY) {
        uint64_t end = rdram_event_quarters(cp0, SI_INT);
        unsigned busy = 3 * (8 + (dev->si.dma_dir == SI_DMA_WRITE ? 5 : 1));
        if (end > now)
            rdram_bus_window(bus, RDP_BUS_SI, end > now + busy ? end - busy : now, end, busy, busy);
    }
    const struct ai_controller *ai = &dev->ai;
    if (vi->clock && (ai->regs[AI_STATUS_REG] & AI_STATUS_BUSY) && ai_dma_enabled(ai) &&
        ai->fetched < ai->fifo[0].length) {
        const struct ai_dma *dma = &ai->fifo[0];
        uint32_t drained = ai->fetched >= 8 ? ai->fetched - 8 : 0;
        uint64_t elapsed = ((uint64_t)drained * dma->duration + dma->length - 1) / dma->length;
        int64_t next = ai_count_deadline(ai, ai->dma_start_clock + elapsed);
        int64_t last = ai_count_deadline(ai, ai->dma_start_clock + dma->duration);
        uint32_t period = (uint32_t)((uint64_t)dma->duration * 8 * 4 * 46875000 /
                                      ((uint64_t)dma->length * vi->clock));
        if (next >= 0 && last > cp0->count_clock)
            rdram_bus_window(bus, RDP_BUS_AI, (uint64_t)next * 4, (uint64_t)last * 4, period, 18);
    }
    const struct pi_controller *pi = &dev->pi;
    if ((pi->regs[PI_STATUS_REG] & PI_STATUS_DMA_BUSY) && pi->pending_dma != PI_NO_DMA) {
        const int inbound = pi->pending_dma == PI_DMA_TO_RDRAM;
        uint32_t addr = pi->regs[PI_DRAM_ADDR_REG] & 0xfffffe;
        uint32_t bytes = (pi->regs[inbound ? PI_WR_LEN_REG : PI_RD_LEN_REG] & 0xffffff) + 1;
        uint64_t end = rdram_event_quarters(cp0, PI_INT);
        uint64_t duration = (uint64_t)pi_dma_duration(pi, pi->regs[PI_CART_ADDR_REG], addr, bytes, inbound) * 4;
        uint32_t bursts = (bytes + (addr & 7) + 127) / 128;
        uint32_t period = (uint32_t)(duration / bursts);
        uint32_t beats = bytes < 128 ? (bytes + (addr & 7) + 7) / 8 : 16;
        if (end > now)
            rdram_bus_window(bus, RDP_BUS_PI, end > duration ? end - duration : 0, end, period,
                             (beats + (inbound ? 1 : 5)) * 3);
    }
    if (cpu->write_buffer_pending && cpu->write_buffer_count) {
        unsigned shift = cp0_cpu_clock_shift(cp0);
        uint64_t end = ((cpu->write_buffer_end[cpu->write_buffer_count - 1] +
                         (1u << shift) - 1) >> shift) * 4;
        if (end > now)
            rdram_bus_window(bus, RDP_BUS_MI, now, end, 4, 4);
    }
    const struct rsp_core *sp = &dev->sp;
    if ((sp->regs[SP_STATUS_REG] & SP_STATUS_DMA_BUSY) && sp->dma_end_clock > cp0->count_clock) {
        uint64_t end = (uint64_t)sp->dma_end_clock * 4 - sp->dma_end_overhang;
        rdram_bus_window(bus, RDP_BUS_SP, now, end, 3, 3);
    }
}
#endif

enum { SI_PIF_ADDR_MASK = PIF_ROM_SIZE + PIF_RAM_SIZE - 4, SI_DRAM_ADDR_MASK = 0xfffffc };

static void copy_pif_rdram(struct si_controller* si)
{
    struct rdram* ram = si->ri->rdram;
    const int to_rdram = si->dma_dir == SI_DMA_READ;
    const uint32_t pif_base = si->regs[to_rdram ? SI_PIF_ADDR_RD64B_REG : SI_PIF_ADDR_WR64B_REG] & SI_PIF_ADDR_MASK;
    uint32_t address = si->dma_dram_addr;
    for (uint32_t offset = 0; offset < PIF_RAM_SIZE; address = 0) {
        uint32_t span = PIF_RAM_SIZE - offset;
        if (span > 0x1000000 - address)
            span = 0x1000000 - address;
        uint32_t valid = address < ram->dram_size ? (uint32_t)ram->dram_size - address : 0;
        if (valid > span)
            valid = span;

        if (to_rdram) {
            if (valid) {
                invalidate_r4300_cached_code(si->mi->r4300, address, valid);
                for (uint32_t i = 0; i < valid; i += 4) {
                    const uint32_t pif_addr = pif_base + offset + i;
                    uint32_t word = 0;
                    if (pif_addr < PIF_ROM_SIZE)
                        memcpy(&word, si->pif->base + pif_addr, sizeof(word));
                    else if (pif_addr < PIF_ROM_SIZE + PIF_RAM_SIZE) {
                        memcpy(&word, si->pif->ram + pif_addr - PIF_ROM_SIZE, sizeof(word));
                        word = tohl(word);
                    }
                    ram->dram[(address + i) / 4] = word;
                }
                post_framebuffer_write(&si->dp->fb, address, valid);
            }
        } else {
            if (valid)
                pre_framebuffer_read_range(&si->dp->fb, address, valid);
            for (uint32_t i = 0; i < span; i += 4) {
                const uint32_t pif_addr = pif_base + offset + i;
                if (pif_addr >= PIF_ROM_SIZE && pif_addr < PIF_ROM_SIZE + PIF_RAM_SIZE) {
                    const uint32_t word = i < valid ? fromhl(ram->dram[(address + i) / 4]) : 0;
                    memcpy(si->pif->ram + pif_addr - PIF_ROM_SIZE, &word, sizeof(word));
                }
            }
        }
        offset += span;
    }
}

static unsigned int si_duration(struct si_controller* si, int read)
{
#ifdef N64EMU_USF
    (void)si; (void)read;
    return n64emu_usf_compare_enabled() && n64emu_usf_fifo_enabled() ? 0x900 : 0;
#else
    if (si->dma_duration) return si->dma_duration; 
    unsigned clocks = read ? 13600 : 4065;
    if (read) {
        unsigned offset = 0, channel = 0;
        const uint8_t* ram = si->pif->ram;
        while (offset < 64 && channel < 5) {
            unsigned send = ram[offset++];
            if (send == 0xfe) { clocks += 1420; break; }
            if (send == 0xff) { clocks += 1420; continue; }
            if (send == 0 || send == 0xfd) { clocks += 1420; ++channel; continue; }
            if (offset >= 64) break;
            unsigned receive = ram[offset++] & 63;
            offset += (send & 63) + receive;
            clocks += channel == 4 ? 20000 : si->pif->channels[channel].jbd ? 22000 : 18000;
            ++channel;
        }
    }
    return (clocks*3 + 3)/4;
#endif
}

static void start_si_dma(struct si_controller* si, bool to_rdram)
{
    si->dma_dir = to_rdram ? SI_DMA_READ : SI_DMA_WRITE;
    si->dma_dram_addr = si->regs[SI_DRAM_ADDR_REG] & 0xfffff8;

    cp0_update_count(si->mi->r4300);
    si->regs[SI_STATUS_REG] |= SI_STATUS_DMA_BUSY;
    add_interrupt_event(&si->mi->r4300->cp0, SI_INT,
        si_duration(si, to_rdram) + add_random_interrupt_time(si->mi->r4300));
}

void init_si(struct si_controller* si,
             unsigned int dma_duration,
             struct mi_controller* mi,
             struct pif* pif,
             struct ri_controller* ri,
             struct rdp_core* dp)
{
    si->dma_duration = dma_duration;
    si->mi = mi;
    si->pif = pif;
    si->ri = ri;
    si->dp = dp;
}

void poweron_si(struct si_controller* si)
{
    memset(si->regs, 0, SI_REGS_COUNT*sizeof(uint32_t));
    si->dma_dir = SI_NO_DMA;
    si->dma_dram_addr = 0;
}


void read_si_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct si_controller* si = (struct si_controller*)opaque;
    uint32_t reg = si_reg(address);

    *value = reg < SI_REGS_COUNT ? si->regs[reg] : 0;
    if (reg == SI_PIF_ADDR_RD64B_REG || reg == SI_PIF_ADDR_WR64B_REG)
        *value &= SI_PIF_ADDR_MASK;
    if (reg == SI_DRAM_ADDR_REG) *value &= SI_DRAM_ADDR_MASK;
}

void write_si_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct si_controller* si = (struct si_controller*)opaque;
    uint32_t reg = si_reg(address);

    if ((si->regs[SI_STATUS_REG] & SI_STATUS_DMA_BUSY) &&
        (reg == SI_DRAM_ADDR_REG || reg == SI_PIF_ADDR_RD64B_REG || reg == SI_PIF_ADDR_WR64B_REG)) {
        si->regs[SI_STATUS_REG] |= SI_STATUS_DMA_ERROR;
        return;
    }

    switch (reg)
    {
    case SI_DRAM_ADDR_REG:
        masked_write(&si->regs[SI_DRAM_ADDR_REG], value, mask);
        si->regs[SI_DRAM_ADDR_REG] &= SI_DRAM_ADDR_MASK;
        break;

    case SI_PIF_ADDR_RD64B_REG:
    case SI_PIF_ADDR_WR64B_REG:
        /* Both command ports share the PIF address register. */
        masked_write(&si->regs[reg], value, mask);
        si->regs[reg] &= SI_PIF_ADDR_MASK;
        si->regs[reg == SI_PIF_ADDR_RD64B_REG ? SI_PIF_ADDR_WR64B_REG : SI_PIF_ADDR_RD64B_REG] = si->regs[reg];
        start_si_dma(si, reg == SI_PIF_ADDR_RD64B_REG);
        break;

    case SI_STATUS_REG:
        /* clear si interrupt */
        si->regs[SI_STATUS_REG] &= ~SI_STATUS_INTERRUPT;
        clear_rcp_interrupt(si->mi, MI_INTR_SI);
        break;
    }
}

void si_end_of_dma_event(void* opaque)
{
    struct si_controller* si = (struct si_controller*)opaque;

    /* DRAM -> PIF : start the PIF processing */
    if (si->dma_dir == SI_DMA_WRITE) {
        if (si->regs[SI_STATUS_REG] & SI_STATUS_IO_BUSY) {
            process_pif_ram(si->pif);
        } else {
            copy_pif_rdram(si);
            if ((si->regs[SI_PIF_ADDR_WR64B_REG] & SI_PIF_ADDR_MASK) >= PIF_ROM_SIZE)
                process_pif_ram(si->pif);
        }
    }
    /* PIF -> DRAM : copy to RDRAM */
    else if (si->dma_dir == SI_DMA_READ) {
        if ((si->regs[SI_PIF_ADDR_RD64B_REG] & SI_PIF_ADDR_MASK) + PIF_RAM_SIZE > PIF_ROM_SIZE)
            update_pif_ram(si->pif);
        copy_pif_rdram(si);
    }

    /* SI_CONTROL increments between beats, leaving the last beat's address. */
    if (si->dma_dir != SI_NO_DMA && !(si->regs[SI_STATUS_REG] & SI_STATUS_IO_BUSY))
        si->regs[SI_DRAM_ADDR_REG] = (si->regs[SI_DRAM_ADDR_REG] + PIF_RAM_SIZE - 8) & SI_DRAM_ADDR_MASK;

    /* end DMA */
    si->dma_dir = SI_NO_DMA;
    si->regs[SI_STATUS_REG] &= ~(SI_STATUS_DMA_BUSY | SI_STATUS_IO_BUSY);

    /* raise si interrupt */
    si->regs[SI_STATUS_REG] |= SI_STATUS_INTERRUPT;
    raise_rcp_interrupt(si->mi, MI_INTR_SI);
}

unsigned int vi_clock_from_tv_standard(core_system_type tv_standard)
{
    switch(tv_standard)
    {
    case SYSTEM_PAL:
        return 49656530;
    case SYSTEM_MPAL:
        return 48628316;
    case SYSTEM_NTSC:
    default:
        return 48681812;
    }
}

unsigned int vi_expected_refresh_rate_from_tv_standard(core_system_type tv_standard)
{
    switch (tv_standard)
    {
    case SYSTEM_PAL:
        return 50;
    case SYSTEM_NTSC:
    case SYSTEM_MPAL:
    default:
        return 60;
    }
}

static unsigned int vi_v_total(const struct vi_controller* vi)
{
    return (vi->regs[VI_V_SYNC_REG] & UINT32_C(0x3ff)) + 1u;
}

static int64_t vi_halfline_start(const struct vi_controller* vi, unsigned halfline)
{
    return vi->field_start_count_clock +
        vi_halfline_count_offset(halfline, vi_v_total(vi), vi->field_ticks);
}

static void vi_queue_line_interrupt(struct vi_controller* vi, int64_t match)
{
    struct cp0* cp0 = &vi->mi->r4300->cp0;
    const int64_t due = match + VI_LINE_IRQ_SYNC_TICKS;
    add_interrupt_event_count(cp0, VI_LINE_EVT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)(due - cp0->count_clock));
}

/* VI_SYNC compares the raw half-line. VI_CONTROLLER synchronizes the rising
 * edge into the RCP domain. VI_INT is the separate host field boundary. */
static void vi_schedule_line_interrupt(struct vi_controller* vi, int64_t earliest,
                                       bool allow_current_line)
{
    const unsigned line = vi->regs[VI_V_INTR_REG] & 0x3ffu;
    if (!(vi->regs[VI_STATUS_REG] & 3u) || line >= vi_v_total(vi) || !vi->field_ticks ||
        get_event(&vi->mi->r4300->cp0.q, VI_LINE_EVT)) return;

    int64_t match = vi_halfline_start(vi, line);
    if (match < earliest) {
        if (!allow_current_line || earliest >= vi_halfline_start(vi, line + 1)) return;
        match = earliest;
    }
    vi_queue_line_interrupt(vi, match);
}

static void vi_cancel_timed_event(struct cp0* cp0, int type)
{
    if (get_next_event_type(&cp0->q) == type) remove_interrupt_event(cp0);
    else remove_event(&cp0->q, type);
}

static void vi_reprogram_line_interrupt(struct vi_controller* vi, bool match_current)
{
    struct r4300_core* cpu = vi->mi->r4300;
    struct cp0* cp0 = &cpu->cp0;
    cp0_update_count(cpu);
    const unsigned* old = get_event(&cp0->q, VI_LINE_EVT);
    if (old && (int32_t)(*old - cp0->regs[CP0_COUNT_REG]) <= 0)
        signal_rcp_interrupt(vi->mi, MI_INTR_VI);
    if (old) vi_cancel_timed_event(cp0, VI_LINE_EVT);
    if (match_current && !(vi->regs[VI_STATUS_REG] & 3u) && !vi->regs[VI_V_INTR_REG])
        vi_queue_line_interrupt(vi, cp0->count_clock);
    else vi_schedule_line_interrupt(vi, cp0->count_clock, match_current);
}

void vi_restore_line_interrupt(struct vi_controller* vi)
{
    struct cp0* cp0 = &vi->mi->r4300->cp0;
    if (get_event(&cp0->q, VI_INT))
        vi_schedule_line_interrupt(vi, cp0->count_clock + 1, false);
}

/* VI periods are video-clock cycles; interrupt deadlines are COUNT ticks.
 * COUNT is the fixed 93.75 MHz CPU clock divided by two. */
static uint64_t vi_period_numerator(const struct vi_controller* vi)
{
    if (vi->regs[VI_H_SYNC_REG] && vi->regs[VI_V_SYNC_REG] && vi->clock)
        return UINT64_C(46875000) * vi_v_total(vi) *
               ((vi->regs[VI_H_SYNC_REG] & 0xfff) + 1u);
    return UINT64_C(46875000);
}

static uint32_t vi_period_denominator(const struct vi_controller* vi)
{
    if (vi->regs[VI_H_SYNC_REG] && vi->regs[VI_V_SYNC_REG] && vi->clock)
        return vi->clock * 2u;
    return vi->expected_refresh_rate ? vi->expected_refresh_rate : 60u;
}

static unsigned int vi_next_field_ticks(struct vi_controller* vi)
{
    const uint32_t denominator = vi_period_denominator(vi);
    const uint64_t scaled = vi_period_numerator(vi) + vi->field_tick_phase;
    uint64_t ticks = scaled / denominator;
    vi->field_tick_phase = scaled % denominator;

    if (ticks == 0)
        ticks = 1;
    if (ticks > UINT32_MAX)
        ticks = UINT32_MAX;

    vi->field_ticks = (uint32_t)ticks;
    return (unsigned int)ticks;
}

double vi_actual_refresh_rate(const struct vi_controller* vi)
{
    if (vi == NULL || vi->clock == 0)
        return 0.0;

    return 46875000.0 * vi_period_denominator(vi) / vi_period_numerator(vi);
}

unsigned int vi_legacy_savestate_delay(const struct vi_controller* vi)
{
    uint64_t ticks;

    if (vi == NULL)
        return 0;

    {
        const uint32_t denominator = vi_period_denominator(vi);
        ticks = (vi_period_numerator(vi) + denominator / 2u) / denominator;
    }

    if (ticks > UINT32_MAX)
        ticks = UINT32_MAX;
    return (unsigned int)ticks;
}

unsigned int vi_legacy_savestate_count_per_scanline(const struct vi_controller* vi)
{
    const unsigned int vtotal = vi_v_total(vi);
    uint64_t delay;

    if (vtotal == 0)
        return 0;

    delay = vi_legacy_savestate_delay(vi);
    return (unsigned int)((delay + vtotal / 2u) / vtotal);
}

void vi_rebase_timing(struct vi_controller* vi, unsigned int legacy_delay)
{
    struct cp0* cp0;
    struct node* e;
    int64_t remaining;
    int64_t elapsed;

    if (vi == NULL || vi->mi == NULL || vi->mi->r4300 == NULL)
        return;

    cp0 = &vi->mi->r4300->cp0;
    vi->field_tick_phase = 0;
    vi->field_ticks = legacy_delay ? legacy_delay : vi_legacy_savestate_delay(vi);

    cp0_update_count(vi->mi->r4300);
    vi->field_start_count_clock = cp0->count_clock;

    /* Old savestates serialized delay but not fractional phase. Keep the
     * queued VI event exactly where it was and reconstruct only the current
     * field position. */
    for (e = cp0->q.first; e != NULL; e = e->next)
    {
        if (e->data.type != VI_INT)
            continue;

        remaining = e->data.deadline - cp0->count_clock;
        elapsed = (int64_t)vi->field_ticks - remaining;
        if (elapsed > 0 && elapsed < (int64_t)vi->field_ticks)
            vi->field_start_count_clock -= elapsed;
        break;
    }
}

void vi_schedule_vertical_interrupt(struct vi_controller* vi)
{
    struct cp0* cp0 = &vi->mi->r4300->cp0;
    unsigned int ticks;

    cp0_update_count(vi->mi->r4300);
    vi->field_start_count_clock = cp0->count_clock;
    ticks = vi_next_field_ticks(vi);
    add_interrupt_event(cp0, VI_INT, ticks);
    vi_schedule_line_interrupt(vi, vi->field_start_count_clock, false);
}

void set_vi_vertical_interrupt(struct vi_controller* vi)
{
    if (!get_event(&vi->mi->r4300->cp0.q, VI_INT)
        && vi->regs[VI_V_SYNC_REG])
    {
        vi_schedule_vertical_interrupt(vi);
    }
}

void init_vi(struct vi_controller* vi, unsigned int clock, unsigned int expected_refresh_rate,
             struct mi_controller* mi, struct rdp_core* dp)
{
    vi->clock = clock;
    vi->expected_refresh_rate = expected_refresh_rate;
    vi->mi = mi;
    vi->dp = dp;
}

void poweron_vi(struct vi_controller* vi)
{
    memset(vi->regs, 0, VI_REGS_COUNT*sizeof(uint32_t));
    vi->regs[VI_V_INTR_REG] = 0x3ff;
    vi->field = 0;
    vi->field_tick_phase = 0;
    vi->field_start_count_clock = 0;
    vi->field_ticks = 0;
}

static const uint32_t vi_reg_mask[VI_REGS_COUNT] = {
    0x0001ffff, 0x00ffffff, 0x00000fff, 0x000003ff, 0x000003ff,
    0x3fffffff, 0x000003ff, 0x001f0fff, 0x0fff0fff, 0x03ff03ff,
    0x03ff03ff, 0x03ff03ff, 0x0fff0fff, 0x0fff0fff
};

void read_vi_regs(void* opaque, uint32_t address, uint32_t* value)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t reg = vi_reg(address);
    if (reg >= VI_REGS_COUNT) {
        *value = 0;
        return;
    }

    if (reg == VI_CURRENT_REG)
    {
        if (!(vi->regs[VI_STATUS_REG] & 3u)) {
            *value = 0;
            return;
        }
        struct cp0* cp0 = &vi->mi->r4300->cp0;
        uint64_t elapsed;
        uint64_t halfline;
        const unsigned int vtotal = vi_v_total(vi);

        cp0_update_count(vi->mi->r4300);
        elapsed = cp0->count_clock > vi->field_start_count_clock
            ? (uint64_t)(cp0->count_clock - vi->field_start_count_clock) : 0;

        /* The refresh edge samples the line after crossing into the RCP
         * domain. Use the same field phase as the VI event and retain the
         * preceding sample during the short synchronization interval. */
        const unsigned sync_ticks = 8;
        unsigned field = vi->field;
        if (vi->field_ticks && vi->regs[VI_H_SYNC_REG] && elapsed < sync_ticks &&
            vi->field_start_count_clock > 0) {
            elapsed += vi->field_ticks;
            field ^= (vi->regs[VI_STATUS_REG] >> 6) & 1;
        }
        if (vi->regs[VI_H_SYNC_REG] && elapsed >= sync_ticks) elapsed -= sync_ticks;
        halfline = (vi->field_ticks != 0)
            ? (elapsed * vtotal) / vi->field_ticks : 0;

        if (vtotal != 0)
            halfline %= vtotal;
        vi->regs[VI_CURRENT_REG] = ((uint32_t)halfline & ~UINT32_C(1)) | field;
    }

    *value = vi->regs[reg] & vi_reg_mask[reg];
}

void write_vi_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    uint32_t reg = vi_reg(address);
    if (reg >= VI_REGS_COUNT) return;
    mask &= vi_reg_mask[reg];

    switch(reg)
    {
    case VI_STATUS_REG:
        if ((vi->regs[VI_STATUS_REG] & mask) != (value & mask))
        {
            const bool was_active = (vi->regs[VI_STATUS_REG] & 3u) != 0;
            masked_write(&vi->regs[VI_STATUS_REG], value, mask);
            const bool active = (vi->regs[VI_STATUS_REG] & 3u) != 0;
            if (active && !was_active && vi->regs[VI_V_SYNC_REG]) {
                /* VI_SYNC_FSM restarts its counters when video unblanks. */
                struct cp0* cp0 = &vi->mi->r4300->cp0;
                vi_cancel_timed_event(cp0, VI_INT);
                vi_cancel_timed_event(cp0, VI_LINE_EVT);
                vi->field = 0;
                vi->field_tick_phase = 0;
                vi_schedule_vertical_interrupt(vi);
            } else if (was_active && !active) {
                vi_reprogram_line_interrupt(vi, vi->regs[VI_V_INTR_REG] == 0);
            }
            renderer_vi_status_changed();
        }
        return;

    case VI_WIDTH_REG:
        if ((vi->regs[VI_WIDTH_REG] & mask) != (value & mask))
        {
            masked_write(&vi->regs[VI_WIDTH_REG], value, mask);
            renderer_vi_width_changed();
        }
        return;

    case VI_CURRENT_REG:
        clear_rcp_interrupt(vi->mi, MI_INTR_VI);
        return;

    case VI_V_SYNC_REG:
    case VI_H_SYNC_REG:
        if ((vi->regs[reg] & mask) != (value & mask))
        {
            masked_write(&vi->regs[reg], value, mask);
            /* Keep the queued boundary; subsequent fields use the new period. */
            vi->field_tick_phase = 0;
            set_vi_vertical_interrupt(vi);
            if (reg == VI_V_SYNC_REG) vi_reprogram_line_interrupt(vi, false);
        }
        return;

    case VI_V_INTR_REG:
        if ((vi->regs[reg] & mask) != (value & mask)) {
            masked_write(&vi->regs[reg], value, mask);
            vi_reprogram_line_interrupt(vi, true);
        }
        set_vi_vertical_interrupt(vi);
        return;
    }

    masked_write(&vi->regs[reg], value, mask);
}

void vi_vertical_interrupt_event(void* opaque)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    struct cp0* cp0 = &vi->mi->r4300->cp0;

    if (vi->dp->do_on_unfreeze & DELAY_DP_INT)
        vi->dp->do_on_unfreeze |= DELAY_UPDATESCREEN;
    else
        renderer_present();

    /* allow main module to do things on VI event */
    new_vi();

    /* toggle vi field if in interlaced mode */
    vi->field ^= (vi->regs[VI_STATUS_REG] >> 6) & 0x1;

    /* The oscillator does not stop while the CPU finishes an instruction.
     * Anchor to the scheduled field boundary, not its eventual service time,
     * or every late VI permanently moves video behind the audio DAC. */
    int64_t boundary = cp0->q.first->data.deadline;
    remove_interrupt_event(cp0);
    cp0_update_count(vi->mi->r4300);
    vi->field_start_count_clock = boundary;
    uint32_t ticks = vi_next_field_ticks(vi);
    add_interrupt_event_count(cp0, VI_INT, cp0->regs[CP0_COUNT_REG] +
        (uint32_t)(boundary + ticks - cp0->count_clock));

    vi_schedule_line_interrupt(vi, boundary, false);
}

void vi_line_interrupt_event(void* opaque)
{
    struct vi_controller* vi = (struct vi_controller*)opaque;
    raise_rcp_interrupt(vi->mi, MI_INTR_VI);
}
