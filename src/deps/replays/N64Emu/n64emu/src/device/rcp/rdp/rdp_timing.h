#ifndef WTFN64_RDP_TIMING_H
#define WTFN64_RDP_TIMING_H

#include <stdint.h>
#include <string.h>

/* Standalone C99/C++ header: no emulator structs or renderer calls required.
 * Inputs are numeric N64 command words and monotonic CPU COUNT timestamps.
 * See rdp_timing/portable/rdp_timing_adapter.h and RDP_TIMING_RESEARCH.txt for
 * host integration, big-endian byte input, fences and restore requirements.
 * SPDX-License-Identifier: BSD-3-Clause */

#ifndef RDP_TIMING_OBSERVE_SPAN
#define RDP_TIMING_OBSERVE_SPAN(t, pixels, rows) ((void)(t), (void)(pixels), (void)(rows))
#endif
#ifndef RDP_TIMING_OBSERVE_COMMAND
#define RDP_TIMING_OBSERVE_COMMAND(t, op, work) ((void)0)
#endif
#ifndef RDP_TIMING_OBSERVE_FINISH
#define RDP_TIMING_OBSERVE_FINISH(t, submitted) ((void)0)
#endif

#ifndef RDP_TIMING_OBSERVE_RESPONSE
#define RDP_TIMING_OBSERVE_RESPONSE(t, clocks) ((void)0)
#endif

/* Reserved extra-state space before the CPU-cache extension at 4096. */
#define RDP_TIMING_STATE_OFFSET 4000

#define RDP_RASTER_STATE_OFFSET 18432u
enum { RDP_TIMING_ALPHA_MODE_VALID = 0x200u, RDP_TIMING_ALPHA_MODE_MASK = 0x130u };
/* Order of DMA grants when several clients are ready together. */
enum rdp_timing_bus_client {
    RDP_BUS_VI, RDP_BUS_SI, RDP_BUS_AI, RDP_BUS_REFRESH, RDP_BUS_PI,
    RDP_BUS_MI, RDP_BUS_SP, RDP_BUS_COMMAND, RDP_BUS_SPAN
};
struct rdp_timing_bus_window {
    uint64_t begin, end;
    uint32_t period, busy; /* All values are in quarter COUNT ticks. */
};
struct rdp_timing_bus {
    struct rdp_timing_bus_window client[RDP_BUS_SPAN];
    unsigned active;
};
struct rdp_uniform_depth { uint32_t address, width, height, z, valid; };
struct rdp_timing {
    int64_t deadline;
    uint32_t words[8];
    uint32_t pos, length;
    uint32_t cycle_type, fb_size, modes;
    uint32_t left, top, right, bottom;
    uint32_t tex_size, tex_width, tex_address;
    uint32_t fb_width, fb_address, scissor_field;
    /* Quarter COUNT ticks by which the rounded deadline exceeds real work. */
    uint32_t clock_overhang;
    uint32_t sync_overlap;
    uint32_t z_address, atomic_primitive;
    uint32_t primitive_color, environment_color, blend_color, fill_color;
    uint32_t combine_hi, combine_lo, primitive_depth, reject;
    uint32_t alpha_modes;
    struct rdp_uniform_depth uniform[8];
    void (*observe_busy)(void *, int64_t, int64_t, unsigned);
    void *busy_context;
    uint32_t rdram_bytes, validate_uniform_ram;
    /* Derived bindings and submission-local progress; never serialized.
     * Reattached from the VI controller after reset/load and before feeding. */
    const uint32_t *vi_regs;
    int64_t vi_field_start;
    uint32_t vi_field_ticks;
    uint64_t vi_elapsed;
    uint32_t span_fraction; /* Submission-local Q8 remainder; never serialized. */
    uint32_t overlap_span_startup; /* Derived fast timing profile; never serialized. */
    const struct rdp_timing_bus *bus;
    uint64_t delivery_clocks;
    unsigned rdram_commands;
    unsigned flush_spans;
    void (*observe_fetch)(void *, int64_t, unsigned);
};

/* Move a request through the free portions of the captured bus schedule.
 * Coincident reservations block the bus once. VI scanout is already
 * accounted for by the phase-aware span model. */
static inline uint64_t rdp_timing_bus_service(const struct rdp_timing *t,
    enum rdp_timing_bus_client client, uint64_t offset, uint64_t clocks, int refresh)
{
    if (!clocks || !t->bus || t->deadline < 0 || t->deadline > INT64_MAX / 4)
        return clocks;
    unsigned active = t->bus->active & ((1u << client) - 1);
    if (client == RDP_BUS_SPAN) active &= ~(1u << RDP_BUS_VI);
    if (!refresh) active &= ~(1u << RDP_BUS_REFRESH);
    if (!active) return clocks;
    uint64_t first = (uint64_t)t->deadline * 4 + offset * 3;
    if (first < t->clock_overhang) return clocks;
    first -= t->clock_overhang;
    uint64_t now = first, remaining = clocks * 3;
    while (remaining) {
        uint64_t next = now + remaining, blocked = now;
        for (unsigned i = 0; i < (unsigned)client; ++i) {
            if (!(active & (1u << i))) continue;
            const struct rdp_timing_bus_window *window = &t->bus->client[i];
            if (!window->period || now >= window->end) continue;
            uint64_t start = window->begin;
            if (now >= start) {
                uint64_t phase = (now - start) % window->period;
                if (phase < window->busy) {
                    uint64_t end = now + window->busy - phase;
                    if (end > window->end) end = window->end;
                    if (blocked < end) blocked = end;
                    continue;
                }
                start = now + window->period - phase;
            }
            if (start < next && start < window->end) next = start;
        }
        if (blocked > now) {
            now = blocked;
        } else {
            remaining -= next - now;
            now = next;
        }
    }
    return (now - first + 2) / 3;
}

/* Command-derived uniform regions are proofs, not samples from GPU-stale
 * RDRAM. CPU/DMA and overlapping raster writes invalidate them. Unknown or
 * partially overwritten regions retain conservative work. */
static inline void rdp_timing_invalidate_range(struct rdp_timing *t, uint32_t address, uint64_t bytes)
{
    if (!bytes) return;
    /* RDP writes can wrap at the installed RDRAM size. Proofs name storage,
     * including when a write reaches it through an aliased address. */
    uint32_t space = t->rdram_bytes;
    if (!space || space > 0x1000000u || (space & (space - 1))) space = 0x1000000u;
    address &= space - 1;
    uint64_t end_write = (uint64_t)address + (bytes < space ? bytes : space);
    for (unsigned i = 0; i < 8; ++i) {
        struct rdp_uniform_depth *u = &t->uniform[i];
        uint64_t end = (uint64_t)u->address + (uint64_t)u->width * u->height * 2;
        if (u->valid && (bytes >= space ||
            (address < end && u->address < end_write) ||
            (end_write > space && u->address < end_write - space))) u->valid = 0;
    }
}
static inline uint32_t rdp_timing_decompress_z(uint32_t packed)
{
    static const unsigned shift[8] = {6,5,4,3,2,1,0,0};
    static const uint32_t add[8] = {0,0x20000,0x30000,0x38000,0x3c000,0x3e000,0x3f000,0x3f800};
    unsigned exponent = (packed >> 13) & 7;
    return add[exponent] + (((packed >> 2) & 0x7ff) << shift[exponent]);
}
static inline uint32_t rdp_timing_quantize_z(uint32_t z)
{
    unsigned shift = z < 0x20000 ? 6 : z < 0x30000 ? 5 : z < 0x38000 ? 4 :
        z < 0x3c000 ? 3 : z < 0x3e000 ? 2 : z < 0x3f000 ? 1 : 0;
    return (z >> shift) << shift;
}
static inline struct rdp_uniform_depth *rdp_timing_uniform(struct rdp_timing *t, uint32_t address)
{
    for (unsigned i = 0; i < 8; ++i)
        if (t->uniform[i].valid && t->uniform[i].address == address) return &t->uniform[i];
    return NULL;
}
static inline void rdp_timing_record_uniform(struct rdp_timing *t, uint32_t address,
    uint32_t width, uint32_t height, uint32_t z)
{
    if ((address & 7) || !t->rdram_bytes || (uint64_t)address + (uint64_t)width * height * 2 > t->rdram_bytes) return;
    struct rdp_uniform_depth *u = rdp_timing_uniform(t, address);
    if (!u) {
        for (unsigned i = 0; i < 8; ++i) if (!t->uniform[i].valid) { u = &t->uniform[i]; break; }
        if (!u) u = &t->uniform[(address >> 10) & 7];
    }
    u->address = address; u->width = width; u->height = height; u->z = z; u->valid = 1;
}
/* -1 unknown, 0 passes, 1 rejected. The cancelled alpha mux leaves only D.
 * Coverage-dependent alpha and noise thresholds need per-pixel information. */
static inline int rdp_timing_alpha_result(const struct rdp_timing *t)
{
    if (!(t->modes & 1)) return 0;
    if (t->modes & (2u | 0x3000u)) return -1;
    unsigned threshold = t->blend_color & 255;
    if (!threshold) return 0;
    /* Two-cycle compare sees cycle zero of the next pixel. A uniform
     * result is independent of which pixel supplied it. Chroma key can
     * override the final-cycle alpha used in one-cycle mode. */
    int two_cycle = t->cycle_type == 1;
    if (!two_cycle && (t->alpha_modes & 0x300u) != RDP_TIMING_ALPHA_MODE_VALID)
        return -1;
    unsigned a = two_cycle ? (t->combine_hi >> 12) & 7 : (t->combine_lo >> 21) & 7;
    unsigned b = (t->combine_lo >> (two_cycle ? 12 : 3)) & 7;
    unsigned c = two_cycle ? (t->combine_hi >> 9) & 7 : (t->combine_lo >> 18) & 7;
    unsigned d = (t->combine_lo >> (two_cycle ? 9 : 0)) & 7;
    if (a != b && c != 7) return -1;
    unsigned alpha;
    if (d == 3) alpha = t->primitive_color & 255;
    else if (d == 5) alpha = t->environment_color & 255;
    else if (d == 6) alpha = 255;
    else if (d == 7) alpha = 0;
    else return -1;
    unsigned max_dither = (t->alpha_modes & 0x30u) == 0x30u ? 0 : 7;
    if (alpha >= threshold) return 0;
    return alpha + max_dither < threshold ? 1 : -1;
}
static inline int rdp_timing_depth_result(struct rdp_timing *t, unsigned x1, unsigned y1)
{
    if (!(t->modes & 0x10)) return 0;
    if (!(t->modes & 4) || (t->modes & (0xc00u | 0x3000u | 8u))) return -1;
    struct rdp_uniform_depth *u = rdp_timing_uniform(t, t->z_address);
    if (!u || u->width != t->fb_width || u->height < y1 || x1 > u->width) return -1;
    unsigned z = ((t->primitive_depth >> 16) & 0x7fff) << 3;
    if (u->z == 0x3ffff || z < u->z) return 0;
    /* Known regions have DZ=1. Even at the coarsest Z precision the opaque
     * tolerance is at most 16 << 3. Close/equal depth remains unknown because
     * coverage selects strict versus tolerance comparison. */
    if (!(t->primitive_depth & 0xffff) && z > u->z + 128) return 1;
    return -1;
}

static inline int32_t rdp_timing_signed(uint32_t value, unsigned bits)
{
    return (int32_t)(value << (32 - bits)) >> (32 - bits);
}

/* Count 64-bit words touched by a contiguous bit range. Partial words
 * cannot be shared between scanlines. Address alignment is a bus-work
 * approximation, not an RDRAM latency or arbitration model. */
static inline uint64_t rdp_timing_bus_words(uint64_t first_bit, uint64_t bits)
{
    return bits ? ((first_bit & 63) + bits + 63) / 64 : 0;
}

static inline int rdp_timing_keeps_row(const struct rdp_timing* t, int y)
{
    return !(t->scissor_field & 2) || ((y & 1) == (int)(t->scissor_field & 1));
}

static inline int rdp_timing_row_conflict(uint64_t a, uint64_t b)
{
    return (a >> 23) == (b >> 23) && (a >> 14) != (b >> 14);
}

/* VI geometry is stable while one RDP packet is evaluated. Keep the last
 * queried window in Q8 quarter-COUNT units so integer transfers and buffered
 * spans can reuse the same halfline boundary and source address. */
struct rdp_timing_vi {
    uint64_t period, phase_base, line;
    uint64_t window_begin, window_end;
    unsigned bytes, requests, buffered_words, filtered_words, total, first, last;
    unsigned source, stride, y_scale, y_offset;
    unsigned address;
    int phase_wraparound;
};

static inline uint64_t rdp_timing_vi_phase_base(const struct rdp_timing *t, uint64_t ticks,
    int *wraparound)
{
    *wraparound = 0;
    if (t->clock_overhang <= 3) {
        /* Subtract in COUNT units before reducing. Most deadlines are in
         * the currently active field, so neither timestamp needs division. */
        uint64_t delta = (uint64_t)t->deadline - (uint64_t)t->vi_field_start;
        if (t->deadline < t->vi_field_start) {
            delta = -delta % ticks;
            if (delta) delta = ticks - delta;
        } else if (delta >= ticks) {
            delta %= ticks;
        }
        uint64_t quarters = delta * 4;
        if (quarters < t->clock_overhang) quarters += ticks * 4;
        return quarters - t->clock_overhang;
    }

    /* Retain the legacy unsigned arithmetic for out-of-range overhangs
     * supplied by standalone callers. */
    int64_t start = t->deadline % (int64_t)ticks;
    int64_t origin = t->vi_field_start % (int64_t)ticks;
    if (start < 0) start += ticks;
    if (origin < 0) origin += ticks;
    uint64_t period = ticks * 4;
    uint64_t base = (uint64_t)start * 4 + period * 2 - (uint64_t)origin * 4;
    *wraparound = t->clock_overhang > base;
    base -= t->clock_overhang;
    return *wraparound ? base : base % period;
}

static inline void rdp_timing_vi_init(struct rdp_timing_vi *vi, const struct rdp_timing *t)
{
    vi->period = 0;
    const uint32_t *v = t->vi_regs;
    if (!v || (v[0] & 3) < 2 || !t->vi_field_ticks) return;
    unsigned hs = (v[9] >> 16) & 1023, he = v[9] & 1023;
    unsigned vs = (v[10] >> 16) & 1023, ve = v[10] & 1023;
    unsigned total = (v[6] & 1023) + 1;
    unsigned stride = v[2] & 4095, scale = v[12] & 4095;
    if (he <= hs || ve <= vs || vs >= total || total < 2 || !stride || !scale) return;
    uint64_t ticks = t->vi_field_ticks;
    uint64_t line = ticks * 8 / ((uint64_t)total * 3);
    if (line < 2) return;
    vi->phase_base = rdp_timing_vi_phase_base(t, ticks, &vi->phase_wraparound);
    unsigned bpp = (v[0] & 3) == 3 ? 4 : 2;
    vi->bytes = (((he - hs) * scale + 1023) >> 10) * bpp;
    vi->requests = (vi->bytes + 15) / 16;
    vi->period = ticks * 1024;
    vi->line = line;
    vi->total = total;
    vi->first = vs;
    vi->last = ve;
    vi->source = (v[1] & 0xffffffu) + (((v[12] >> 16) & 4095) >> 10) * bpp;
    vi->stride = stride * bpp;
    vi->y_scale = v[13] & 4095;
    vi->y_offset = (v[13] >> 16) & 4095;
    vi->buffered_words = (vi->bytes + 7) / 8;
    /* Progressive AA mode 0 always fetches a three-row filter window.
     * The buffered grants assume one new source row per output scanline.
     * Advancing farther reduces row reuse, up to three new rows per line. */
    if (!(v[0] & 0x340u) && vi->y_scale > 1024) {
        unsigned row_step = vi->y_scale < 3072 ? vi->y_scale : 3072;
        vi->buffered_words = (vi->buffered_words * row_step + 1023) / 1024;
    }
    vi->filtered_words = vi->buffered_words;
    if ((v[0] & 0x343u) == 2u) {
        /* Estimate the additional filter grants for buffered color-only
         * rendering from the output width. Bound them by the two extra
         * source rows, and let vertical stepping cover overlapping demand. */
        unsigned source_words = (vi->bytes + 7) / 8;
        unsigned filter_words = (he - hs + 3) / 4;
        unsigned demand = source_words + (filter_words < 2 * source_words ?
            filter_words : 2 * source_words);
        if (vi->filtered_words < demand) vi->filtered_words = demand;
    }
    vi->window_begin = vi->window_end = 0;
}

static inline uint64_t rdp_timing_vi_phase(const struct rdp_timing_vi *vi,
    uint64_t elapsed, unsigned fraction, int buffered)
{
    const uint64_t period = vi->period >> 8;
    if (elapsed >= period) elapsed %= period;
    uint64_t phase = vi->phase_base + elapsed * 3;
    if (vi->phase_wraparound && !buffered) return (phase % period) << 8;
    phase = (phase << 8) + (uint64_t)fraction * 3;
    if (phase >= vi->period) phase -= vi->period;
    return phase < vi->period ? phase : phase % vi->period;
}

/* An inactive window has no source address. Compute a new window only
 * when a span reaches a different halfline or crosses a field boundary. */
static inline void rdp_timing_vi_window(struct rdp_timing_vi *vi, uint64_t phase)
{
    if (phase >= vi->window_begin && phase < vi->window_end) return;
    unsigned halfline = (unsigned)(phase * vi->total / vi->period);
    unsigned first = halfline, last = halfline + 1;
    vi->address = UINT32_MAX;
    if (halfline < vi->first) {
        first = 0;
        last = vi->first;
    } else if (halfline >= vi->last) {
        first = vi->last;
        last = vi->total;
    } else {
        unsigned y = (((halfline - vi->first) / 2) * vi->y_scale + vi->y_offset) >> 10;
        vi->address = (vi->source + y * vi->stride) & 0xffffffu;
    }
    const uint64_t rounding = vi->total - 1;
    vi->window_begin = (first * vi->period + rounding) / vi->total;
    vi->window_end = (last * vi->period + rounding) / vi->total;
}

/* Round the Q8 boundary up to the next whole RCP clock. */
static inline uint64_t rdp_timing_vi_whole_window(const struct rdp_timing_vi *vi, uint64_t phase)
{
    return (vi->window_end - phase + 767) / 768;
}

/* A doubled VI pitch scans alternating rows of the interlaced color image. */
static inline int rdp_timing_vi_alternate_rows(const uint32_t *vi, unsigned fb_width)
{
    return vi && (vi[0] & 0x40u) && fb_width && (vi[2] & 4095u) == fb_width * 2u;
}

/* Coarse priority reservation by VI, expressed in RCP clocks per scanline.
 * Registers use the VI MMIO word order (STATUS, ORIGIN, WIDTH, ..., X/Y_SCALE).
 * This shares the span model's aggregate 16-byte request, five-clock setup
 * and three-clock handoff estimates; these are not measured VI burst sizes.
 * Arbitration stretches memory service, leaving pixel work free to overlap.
 * Coverage-dependent extra-line fetches and horizontal burst phase are not
 * simulated. Vertical phase and source-row banking follow programmed VI. */
static inline uint64_t rdp_timing_vi_service(const struct rdp_timing *t, struct rdp_timing_vi *vi,
    uint64_t bus, uint64_t overlap, uint64_t color, uint64_t depth, unsigned color_stream,
    unsigned depth_stream, unsigned depth_write, int refresh)
{
    if (t->bus && bus > overlap) {
        uint64_t service = rdp_timing_bus_service(t, RDP_BUS_SPAN, t->vi_elapsed, bus - overlap, refresh);
        bus = service + overlap;
    }
    if (!bus || !vi->period) return bus - overlap;
    uint64_t phase = rdp_timing_vi_phase(vi, t->vi_elapsed, 0, 0);
    uint64_t remaining = bus - overlap, elapsed = 0, credit = 0;
    uint64_t line = vi->line, divisor = line * (overlap ? bus : 1);
    while (remaining) {
        rdp_timing_vi_window(vi, phase);
        uint64_t window = rdp_timing_vi_whole_window(vi, phase);
        uint64_t budget = 0, service_scale = overlap ? bus : 1;
        if (vi->address != UINT32_MAX) {
            uint64_t address = vi->address;
            unsigned shared = (color_stream && rdp_timing_row_conflict(color, address * 8)) ||
                (depth_stream && rdp_timing_row_conflict(depth, address * 8));
            budget = (vi->bytes + 7) / 8 + vi->requests * (5u + 3u * depth_write + 3u * shared);
            if (budget >= line) budget = line - 1;
            /* Shared-bank VI requests remove the independent-bank overlap
             * during this active service window. Blank windows retain it. */
            unsigned same_bank = (color_stream && (color >> 23) == (address >> 20)) ||
                (depth_stream && (depth >> 23) == (address >> 20));
            if (overlap && same_bank) service_scale = bus - overlap;
        }
        /* Preserve fractional service credit when crossing a VI boundary. */
        uint64_t available = (line - budget) * service_scale;
        uint64_t stretched = (remaining * divisor - credit + available / 2) / available;
        if (stretched <= window) return elapsed + stretched;
        uint64_t service = window * available + credit;
        remaining -= service / divisor;
        credit = service % divisor;
        elapsed += window;
        phase += window * 768;
        if (phase >= vi->period) phase -= vi->period;
    }
    return elapsed;
}

static inline uint64_t rdp_timing_vi_bus(const struct rdp_timing *t, struct rdp_timing_vi *vi,
    uint64_t bus, uint64_t color, uint64_t depth, unsigned color_stream, unsigned depth_stream,
    unsigned depth_write)
{
    return rdp_timing_vi_service(t, vi, bus, 0, color, depth, color_stream, depth_stream, depth_write, 0);
}

/* Estimate a 16-byte color buffer: eight RGBA16 or four RGBA32 pixels.
 * Only RGBA16 is hardware-calibrated. RGBA32 conservatively services Z at
 * each color-buffer boundary too, even though Z remains 16 bits per pixel.
 * Retain the historical eight-pixel fallback for other framebuffer sizes. */
static inline unsigned rdp_timing_buffer_pixels(unsigned bpp)
{
    return bpp == 32 ? 4u : 8u;
}

static inline unsigned rdp_timing_buffers(unsigned bpp, unsigned left, unsigned right)
{
    unsigned pixels = rdp_timing_buffer_pixels(bpp);
    return right > left ? (right + pixels - 1) / pixels - left / pixels : 0;
}

/* Preserve the calibrated buffered row-switch estimate, but classify each
 * color buffer at its own address. A span can cross a 2 KiB row or a
 * 1 MiB bank, so its first pixel cannot classify every buffer. The common
 * case stays constant-time; only boundary-crossing spans need a buffer walk.
 * This still estimates transactions from buffer entry addresses, rather
 * than modeling individual RDRAM requests or keeping rows open across spans. */
static inline uint64_t rdp_timing_row_clocks(uint64_t color, uint64_t depth,
    unsigned bpp, unsigned left, unsigned right, unsigned color_read,
    unsigned depth_read, unsigned color_write, unsigned depth_write)
{
    if (right <= left || !(depth_read || depth_write)) return 0;
    unsigned segments = rdp_timing_buffers(bpp, left, right);
    unsigned mask = rdp_timing_buffer_pixels(bpp) - 1;
    unsigned switches = (color_read && depth_read) + depth_write;
    /* These paths leave a row switch between buffers that is not covered
     * by the existing read/write turnaround estimate: read-only color/Z,
     * write-only color/Z, or compare-only Z followed by a color store. */
    unsigned return_color = (!color_write && !depth_write && color_read && depth_read) ||
        (color_write && depth_write && !color_read && !depth_read);
    unsigned return_depth = color_write && depth_read && !color_read && !depth_write;
    uint64_t color_last = color + (uint64_t)(right - left - 1) * bpp;
    uint64_t depth_last = depth + (uint64_t)(right - left - 1) * 16;
    if ((color >> 14) == (color_last >> 14) && (depth >> 14) == (depth_last >> 14))
        return rdp_timing_row_conflict(color, depth) ?
            3u * ((uint64_t)segments * switches +
                (uint64_t)(segments - 1) * (return_color || return_depth)) : 0;

    uint64_t clocks = 0, previous_color = 0, previous_depth = 0;
    for (unsigned x = left; x < right;) {
        uint64_t c = color + (uint64_t)(x - left) * bpp;
        uint64_t d = depth + (uint64_t)(x - left) * 16;
        if (rdp_timing_row_conflict(c, d)) clocks += 3u * switches;
        if (x != left) {
            if (return_color && rdp_timing_row_conflict(previous_depth, c)) clocks += 3;
            if (return_depth && rdp_timing_row_conflict(previous_color, d)) clocks += 3;
        }
        previous_color = c;
        previous_depth = d;
        x = (x | mask) + 1;
    }
    return clocks;
}

/* Count buffers whose complete color/Z ranges occupy separate banks.
 * Partial buffers crossing a bank retain the conservative turnaround cost. */
static inline uint64_t rdp_timing_separate_buffers(uint64_t color, uint64_t depth,
    unsigned bpp, unsigned left, unsigned right)
{
    if (right <= left) return 0;
    uint64_t c_last = color + (uint64_t)(right - left - 1) * bpp;
    uint64_t d_last = depth + (uint64_t)(right - left - 1) * 16;
    if ((color >> 23) == (c_last >> 23) && (depth >> 23) == (d_last >> 23))
        return (color >> 23) != (depth >> 23) ? rdp_timing_buffers(bpp, left, right) : 0;
    uint64_t separate = 0;
    unsigned mask = rdp_timing_buffer_pixels(bpp) - 1;
    for (unsigned x = left; x < right;) {
        unsigned end = (x | mask) + 1;
        if (end > right) end = right;
        uint64_t c = color + (uint64_t)(x - left) * bpp;
        uint64_t d = depth + (uint64_t)(x - left) * 16;
        if ((c >> 23) != (d >> 23) &&
            (c >> 23) == ((c + (uint64_t)(end - x - 1) * bpp) >> 23) &&
            (d >> 23) == ((d + (uint64_t)(end - x - 1) * 16) >> 23)) ++separate;
        x = end;
    }
    return separate;
}

/* Hardware-calibrated buffered RGBA16 service. The profile bits select
 * actual RDP interfaces: color read, depth read, color write, depth write.
 * Rejected Z-update retains the writeback reservation bit (16). Rates are
 * Q8 RCP clocks per eight-pixel buffer, with Q8 additional same-bank row
 * handoff work. Fractional service carries across all spans in a packet.
 *
 * These effective throughputs were calibrated against Thar0's published
 * counter envelopes (a81ced93b28d51b920b5f9470d0bcc5f03726ae4). They are
 * aggregate interface rates, not individual RDRAM signal latencies. The
 * calculation uses live span geometry; it recognizes no ROM or test image.
 * RGBA32, other sizes and bank-crossing spans retain the prior estimate.
 * See benchmarks/RDP_HARDWARE_TIMING.md for calibration scope and limits. */
static const uint16_t rdp_buffer_rate[2][20] = {
    { 0, 2802, 2802, 4411, 2051, 4266, 4580, 6115, 0, 0, 0, 0, 3614, 5823, 5923, 7395, 0, 0, 2806, 4430 }, /* 1-cycle */
    { 0, 4180, 4664, 4851, 4101, 4226, 4784, 5658, 0, 0, 0, 0, 4222, 5628, 5629, 7314, 0, 0, 4665, 4858 }, /* 2-cycle */
};
static const uint16_t rdp_buffer_bank_rate[2][20] = {
    { 0, 0, 0, 649, 0, 0, 644, 817, 0, 0, 0, 0, 1294, 1336, 1308, 2109, 0, 0, 0, 642 }, /* 1-cycle */
    { 0, 0, 0, 414, 0, 0, 152, 789, 0, 0, 0, 0, 803, 1668, 1713, 2343, 0, 0, 0, 438 }, /* 2-cycle */
};

/* Q12 exposed grant cost per VI 64-bit transfer word: independent
 * service, independent color/Z banks, color-bank recovery, depth-bank
 * recovery, and common-bank recovery. Negative split-bank terms are
 * buffering credits; the complete reservation is always nonnegative.
 * Measured rejection interfaces also supply the corresponding read-only
 * case. Unmeasured traffic mixes reuse the nearest client schedule. */
static const int32_t rdp_vi_grants[2][20][5] = {
    { /* 1-cycle */
        { 0, 0, 0, 0, 0 }, /* 0: no memory client */
        { 0, 0, 0, 0, 0 }, /* 1: color read, discarded result */
        { 0, 0, 0, 0, 0 }, /* 2: depth read, rejected */
        { 0, 0, 0, 0, 0 }, /* 3: color/depth reads, rejected */
        { 12444, 0, 18571, 18571, 18571 }, /* 4: color write */
        { 21329, 0, 10100, 10100, 10100 }, /* 5: color read/write */
        { 0, 0, 0, 0, 0 }, /* 6: depth read then color write */
        { 0, 0, 0, 0, 0 }, /* 7: color/depth reads then color write */
        { 0, 0, 0, 0, 0 }, /* 8: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 9: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 10: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 11: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 12: color/depth writes */
        { 0, 0, 0, 0, 0 }, /* 13: color read then color/depth writes */
        { 22052, 847, 13692, 13692, 7234 }, /* 14: depth read then color/depth writes */
        { 21278, 2900, 20866, 20866, 4416 }, /* 15: color/depth reads and writes */
        { 0, 0, 0, 0, 0 }, /* 16: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 17: unused interface combination */
        { 3883, 0, 14110, 14110, 14110 }, /* 18: rejected depth with writeback reservation */
        { 13230, -1720, 15022, 15022, 4135 }, /* 19: rejected color/depth with writeback reservation */
    },
    { /* 2-cycle */
        { 0, 0, 0, 0, 0 }, /* 0: no memory client */
        { 0, 0, 0, 0, 0 }, /* 1: color read, discarded result */
        { 0, 0, 0, 0, 0 }, /* 2: depth read, rejected */
        { 0, 0, 0, 0, 0 }, /* 3: color/depth reads, rejected */
        { 1998, 0, 1722, 1722, 1722 }, /* 4: color write */
        { 12083, 0, 16308, 16308, 16308 }, /* 5: color read/write */
        { 0, 0, 0, 0, 0 }, /* 6: depth read then color write */
        { 0, 0, 0, 0, 0 }, /* 7: color/depth reads then color write */
        { 0, 0, 0, 0, 0 }, /* 8: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 9: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 10: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 11: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 12: color/depth writes */
        { 0, 0, 0, 0, 0 }, /* 13: color read then color/depth writes */
        { 22098, 8457, 13344, 13344, 6859 }, /* 14: depth read then color/depth writes */
        { 19538, 3040, 20680, 20680, 5474 }, /* 15: color/depth reads and writes */
        { 0, 0, 0, 0, 0 }, /* 16: unused interface combination */
        { 0, 0, 0, 0, 0 }, /* 17: unused interface combination */
        { 1987, 0, 1584, 1584, 1584 }, /* 18: rejected depth with writeback reservation */
        { 9775, -1325, 8267, 8267, 3406 }, /* 19: rejected color/depth with writeback reservation */
    },
};
/* Same RDRAM device, different bank: shared interface recovery. */
static const int32_t rdp_vi_device_grant[2] = { 620, 0 };
/* Q8 time, Q12 exposed service per VI transfer word. Source scanout width,
 * field/halfline phase and bank/device topology remain live inputs. */
static inline uint64_t rdp_timing_buffered_vi(struct rdp_timing *t, struct rdp_timing_vi *vi,
    uint64_t work, unsigned profile, uint64_t color, uint64_t depth,
    unsigned color_live, unsigned depth_live)
{
    if (t->bus && (color_live || depth_live)) {
        uint64_t clocks = (work + 255) / 256;
        uint64_t service = rdp_timing_bus_service(t, RDP_BUS_SPAN, t->vi_elapsed, clocks, 0);
        work += (service - clocks) * 256;
    }
    if (!vi->period) return work;
    unsigned op = (t->words[0] >> 24) & 63u;
    /* With ordinary vertical stepping the color-only estimate covers
     * rectangles and triangles that omit either shade or Z interpolation. */
    unsigned color_filter = (profile == 4 || profile == 5) &&
        (vi->y_scale > 1024 || (op != 0x0d && op != 0x0f));
    uint64_t words = color_filter ? vi->filtered_words : vi->buffered_words;
    if(profile==1 || profile==2)profile=18;
    else if(profile==3)profile=19;
    else if(profile==6)profile=5;
    else if(profile==7)profile=15;
    else if(profile==12)profile=4;
    else if(profile==13)profile=14;
    const int32_t *grants = rdp_vi_grants[t->cycle_type][profile];
    if (!grants[0]) return UINT64_MAX;

    uint64_t phase = rdp_timing_vi_phase(vi, t->vi_elapsed, t->span_fraction, 1);
    uint64_t remaining = work, elapsed = 0, credit = 0;
    uint64_t denominator = vi->line * 4096;
    unsigned split = color_live && depth_live && (color >> 23) != (depth >> 23);
    while (remaining) {
        rdp_timing_vi_window(vi, phase);
        uint64_t window = (vi->window_end - phase + 2) / 3, budget = 0;
        if (vi->address != UINT32_MAX) {
            unsigned address = vi->address;
            unsigned cb = color_live && (color >> 23) == (address >> 20);
            unsigned zb = depth_live && (depth >> 23) == (address >> 20);
            int64_t exposed=grants[0]+(split?grants[1]:0);
            if(cb&&zb)exposed+=grants[4];
            else if(cb)exposed+=grants[2];
            else if(zb)exposed+=grants[3];
            else if((color_live&&(color>>24)==(address>>21)) ||
                    (depth_live&&(depth>>24)==(address>>21)))exposed+=rdp_vi_device_grant[t->cycle_type];
            if (exposed < 0) exposed = 0;
            budget = words * (uint64_t)exposed;
            if (budget >= denominator) budget = denominator - 1;
        }
        uint64_t available=denominator-budget;
        uint64_t demand=remaining*denominator;
        uint64_t stretched=demand<=credit?0:(demand-credit+available-1)/available;
        if(stretched<=window)return elapsed+stretched;
        /* Preserve fractional grants across halfline boundaries. Otherwise a
         * saturated VI could round every window to zero and never progress. */
        uint64_t service=window*available+credit;
        uint64_t served=service/denominator;
        credit=service%denominator;
        if(served>remaining)served=remaining;
        remaining -= served;
        elapsed += window;
        phase += window * 3;
        if (phase >= vi->period) phase -= vi->period;
    }
    return elapsed;
}

/* First-buffer response under a live three-client bank conflict. The aggregate
 * bound is calibrated on short-span game sequences; the wide-span interface
 * rates remain constrained separately by console counter measurements.
 * Separate banks, open-row reads, blanking and service that already covers
 * the response retain their existing schedule. All addresses are bit offsets. */
enum { RDP_SHARED_BANK_READ_RESPONSE = 95,
       RDP_SHARED_BANK_BUFFERED_TRIANGLE_RESPONSE = 77,
       RDP_SHARED_DEVICE_READ_RECOVERY_Q8 = 256 };
static inline unsigned rdp_timing_shared_bank_read_response(
    const struct rdp_timing *t, struct rdp_timing_vi *vi, uint64_t service,
    uint64_t color, uint64_t depth, unsigned color_read, unsigned depth_read)
{
    if (!color_read || !depth_read ||
        service >= UINT64_C(2) * RDP_SHARED_BANK_READ_RESPONSE * 256 ||
        !rdp_timing_row_conflict(color, depth) || !vi->period) return 0;
    rdp_timing_vi_window(vi, rdp_timing_vi_phase(vi, t->vi_elapsed, t->span_fraction, 1));
    return vi->address != UINT32_MAX && (vi->address >> 20) == (color >> 23) ?
        RDP_SHARED_BANK_READ_RESPONSE : 0;
}

static inline unsigned rdp_timing_span_startup(const struct rdp_timing *t, int memory_overlap,
    unsigned depth_read, unsigned depth_write)
{
    if (t->reject)
        return 4u + 2u * t->cycle_type;

    unsigned op = (t->words[0] >> 24) & 63;
    if (t->atomic_primitive || op < 8 || op > 15 ||
        t->vi_elapsed <= t->length / 2 || t->vi_elapsed <= t->delivery_clocks)
        return 15u;

    /* Both profiles use the same video-calibrated startup when 16-bit
     * one-cycle triangles enable framebuffer reads and Z compare, with
     * neither interpolated Z nor Z writes. */
    if (t->cycle_type == 0 && t->fb_size == 2 && !(op & 1u) &&
        (t->modes & 0x70u) == 0x50u)
        return 11u;

    /* Later RGBA16 two-cycle spans use the same startup estimate in both
     * CPU profiles. The paired framebuffer and depth-read path pipelines
     * setup with prior buffered work unless color depends on the coverage
     * overflow decision. With depth active and no framebuffer read, expose
     * the depth drain before starting the next span. These aggregate
     * estimates were checked against moving replay sequences. */
    if (t->cycle_type == 1 && t->fb_size == 2) {
        if (depth_read && (t->modes & 0xc0u) == 0x40u)
            return 9u;
        if ((depth_read || depth_write) && !(t->modes & 0x40u))
            return 19u;
    }

    /* Later triangle spans can stage setup while the previous span drains.
     * The detailed estimate credits this only for short spans with separate
     * color/Z banks and memory service beyond the raster floor. */
    if (!t->cycle_type && !(t->modes & 0x40u) &&
        rdp_timing_vi_alternate_rows(t->vi_regs, t->fb_width)) {
        /* A double-pitch interlaced layout limits the Off profile's
         * speculative setup overlap. Preserve the independently modeled
         * bank overlap and retain three clocks of credit otherwise. */
        if (memory_overlap) return 11u;
        return t->overlap_span_startup ? 12u : 15u;
    }
    return t->overlap_span_startup ? 9u : memory_overlap ? 11u : 15u;
}

static inline uint64_t rdp_timing_buffered_span(struct rdp_timing *t, struct rdp_timing_vi *vi,
    unsigned left, unsigned right,
    uint64_t color,uint64_t depth,unsigned color_read,unsigned depth_read,
    unsigned color_write,unsigned depth_write)
{
    unsigned op = (t->words[0] >> 24) & 63;
    unsigned profile=color_read|depth_read*2u|color_write*4u|depth_write*8u;
    if(t->reject && depth_read && (t->modes&0x20u))profile|=16;
    unsigned rate=rdp_buffer_rate[t->cycle_type][profile];
    if(!rate)return UINT64_MAX;
    uint64_t pixels=right-left,segments=rdp_timing_buffers(16,left,right);
    if(!segments)return UINT64_MAX;
    unsigned color_live=color_read||color_write,depth_live=depth_read||depth_write;
    uint64_t last_color=color+(pixels-1)*16,last_depth=depth+(pixels-1)*16;
    // A crossing needs a mixed-bank request schedule. Keep its existing bound.
    if((color_live&&(color>>23)!=(last_color>>23)) ||
       (depth_live&&(depth>>23)!=(last_depth>>23)))return UINT64_MAX;
    unsigned independent_devices=color_live&&depth_live&&(color>>24)!=(depth>>24);
    /* Coverage-times-alpha moves opaque/interpenetrating Z comparison after
     * the combiner. With no color fetch, separate RDRAM devices can overlap
     * the color store with the depth read/write client. Reuse the calibrated
     * single-client rates as an aggregate overlap estimate; these late-depth
     * mixes are constrained by game sequences, not independent counter data. */
    unsigned parallel_depth=independent_devices && !t->cycle_type && profile==14 &&
        (t->modes&0x1000u) && !(t->modes&0x800u);
    if(parallel_depth) {
        unsigned depth_rate=rdp_buffer_rate[t->cycle_type][5];
        unsigned color_rate=rdp_buffer_rate[t->cycle_type][4];
        rate=depth_rate>color_rate?depth_rate:color_rate;
    }
    uint64_t q=segments*rate;
    /* Separate-bank rates do not distinguish a shared RDRAM device from
     * independent devices. Estimate exposed read turnaround in Q8 clocks
     * per buffer when the two-cycle consumer reads both banks of one device.
     * One-cycle interleaving and single-read paths keep their old service.
     * This is an aggregate video calibration, not measured request latency.
     * Charge service before the response bound so existing read-fill time
     * can cover it, rather than adding the same recovery to the final span. */
    if(t->cycle_type && color_read && depth_read &&
       (color>>24)==(depth>>24) && (color>>23)!=(depth>>23))
        q+=segments*RDP_SHARED_DEVICE_READ_RECOVERY_Q8;
    unsigned switches=(color_read&&depth_read)+depth_write;
    unsigned back=(!color_write&&!depth_write&&color_read&&depth_read) ||
        (color_write&&depth_write&&!color_read&&!depth_read) ||
        (color_write&&depth_read&&!color_read&&!depth_write);
    uint64_t full=3u*(segments*switches+(segments-1)*back);
    if(full && color_live && depth_live && (color>>23)==(depth>>23)) {
        uint64_t distance=color>depth?color-depth:depth-color;
        uint64_t rows;
        // Every buffered transition must change rows in this common case,
        // including returns from the preceding buffer. No buffer walk needed.
        if(distance>=((pixels*16)+UINT64_C(16384)))rows=full;
        else rows=rdp_timing_row_clocks(color,depth,16,left,right,color_read,depth_read,color_write,depth_write);
        q+=(uint64_t)rdp_buffer_bank_rate[t->cycle_type][profile]*segments*rows/full;
    }
    /* Partial buffers and unaligned words retain their actual transfer work;
     * a complete eight-pixel RGBA16 client transfers two 64-bit words. */
    int64_t transfer_delta=((int64_t)rdp_timing_bus_words(color,pixels*16)-(int64_t)segments*2)*
        (color_read+color_write)+
        ((int64_t)rdp_timing_bus_words(depth,pixels*16)-(int64_t)segments*2)*(depth_read+depth_write);
    if(transfer_delta<0) {
        uint64_t credit=(uint64_t)(-transfer_delta)*256;
        q=q>credit?q-credit:0;
    } else q+=(uint64_t)transfer_delta*256;
    uint64_t raster=pixels*(t->cycle_type+1)*256;
    if(q<raster)q=raster;
    /* Same-bank and separate-device spans retain the hardware-calibrated
     * response path. The unmeasured two-bank/single-device topology permits
     * read-fill latency to overlap VI-adjusted service. Apply its floor after
     * service, so pipeline latency is not stretched as additional bus work.
     * Two-cycle translucent primitives with compare-only depth and no AA or
     * coverage selection can also cover the response with memory service.
     * The short-span floors (49/60 clocks per read stream) are aggregate
     * video calibrations, not independent request-latency measurements. */
    unsigned paired=color_read && depth_read &&
        (color>>24)==(depth>>24) && (color>>23)!=(depth>>23);
    unsigned compare_only_feedback=t->cycle_type && profile==7 &&
        (t->modes&0x2cc8u)==0x840u;
    unsigned response_after_vi=(paired && !t->cycle_type) || compare_only_feedback;
    unsigned response=paired && t->cycle_type?60u:49u;
    /* A pixel-alpha forced blend consumes framebuffer feedback after the
     * combiner, without the earlier AA memory-coverage dependency. Independent
     * devices can cover its read fill, as on the late-depth path. Fog/shade
     * alpha and other blender muxes have different dependencies and retain
     * their schedule. Both writeback clients must be live; compare-only,
     * translucent/decal, rejected and two-cycle paths retain their schedule. */
    unsigned pixel_alpha_blend=(t->modes&0xcccc0000u)==0x00400000u;
    unsigned parallel_feedback=independent_devices && !t->cycle_type &&
        color_read && depth_read && color_write && depth_write && pixel_alpha_blend &&
        !(t->modes&0x800u) &&
        (t->modes&0x4000u) && !(t->modes&8u);
    if(parallel_depth || parallel_feedback)
        response=(rdp_buffer_rate[t->cycle_type][2]+255)/256;

    /* In the alternating-row layout, short RGBA16 triangles that blend
     * pixel alpha against framebuffer color expose different read floors
     * with and without texture work. These are replay-calibrated response
     * estimates. The sustained buffered service above remains applicable. */
    unsigned feedback_startup = 0;
    if (pixels <= 16 && !t->cycle_type && profile == 5 && pixel_alpha_blend &&
        (t->modes & 0x48c8u) == 0x4040u && !t->atomic_primitive &&
        rdp_timing_vi_alternate_rows(t->vi_regs, t->fb_width)) {
        if (op == 0x0e && pixels <= 8) {
            response = 68;
            feedback_startup = 15;
        } else if (op == 0x0c) {
            response = 34;
            feedback_startup = 12;
        }
    }
    unsigned shared=rdp_timing_shared_bank_read_response(t,vi,q,color,depth,color_read,depth_read);
    if (shared > response) {
        response = shared;
        /* This response already includes active VI contention. For buffered
         * two-cycle triangles, arbitrate the transfers before applying the
         * video-calibrated floor so that scanout contention can also satisfy
         * the response. */
        if (t->cycle_type == 1 && !t->atomic_primitive && op >= 8 && op <= 15) {
            response = RDP_SHARED_BANK_BUFFERED_TRIANGLE_RESPONSE;
            response_after_vi = 1;
        }
    }
    /* Accurate timing treats the default independent-device one-cycle read
     * fill as elapsed pipeline time. VI arbitration stretches the transfers,
     * then the response floor bounds their completion. The fast profile uses
     * its calibrated response before arbitration and its FullSync allowance. */
    if (!t->overlap_span_startup && !t->cycle_type && profile == 15 &&
        independent_devices && !parallel_feedback)
        response_after_vi = 1;
    uint64_t transient=(color_read+depth_read)*response*256;
    if(!response_after_vi) {
        RDP_TIMING_OBSERVE_RESPONSE(t,transient>q?(transient-q+255)/256:0);
        if(q<transient)q=transient;
    }
    int memory_overlap = pixels <= 64 && q > raster + 8 * 256 &&
        color_live && depth_live && (color >> 23) != (depth >> 23);
    /* Narrow textured feedback exposes the full setup. Untextured feedback
     * can share three setup clocks with the previous buffered span. */
    unsigned startup = rdp_timing_span_startup(t, memory_overlap, depth_read, depth_write);
    if (startup < feedback_startup) startup = feedback_startup;
    /* Buffered stores can overlap setup for the next narrow textured span
     * in the alternating-row layout. The fast profile already credits
     * this overlap in its store startup estimate. */
    if (!t->cycle_type && op == 0x0e && profile == 4 && pixels <= 8 &&
        !t->atomic_primitive && !t->overlap_span_startup &&
        t->vi_elapsed > t->length / 2 && t->vi_elapsed > t->delivery_clocks &&
        (t->modes & 0x4040u) == 0x4000u &&
        rdp_timing_vi_alternate_rows(t->vi_regs, t->fb_width))
        startup -= 2;
    /* Short textured Z triangles without shade or AA still wait for
     * framebuffer feedback in the translucent compare-only path. */
    if (!t->cycle_type && op == 0x0b && profile == 7 && pixels <= 16 &&
        !t->atomic_primitive && independent_devices &&
        (t->modes & 0x6cc8u) == 0x4840u)
        startup += 30;
    /* Short, coverage-dependent color and Z reads from separate banks on
     * one device expose setup that sustained transfer rates can hide.
     * Replay calibration distinguishes opaque writeback from translucent
     * compare-only feedback and credits the fast profile's setup overlap. */
    if (paired && t->cycle_type == 1 && !t->atomic_primitive &&
        pixels <= 32 && op >= 8 && op <= 15) {
        if (profile == 15 && !t->overlap_span_startup && (t->modes & 0x3cc8u) == 0x2048u)
            startup += 35;
        else if (profile == 7 && (t->modes & 0x4cc8u) == 0x48c8u)
            startup += t->overlap_span_startup ? 20u : 36u;
    }
    if(parallel_depth) {
        uint64_t pipeline=raster+startup*256u;
        if(q<pipeline)q=pipeline;
    } else q+=startup*256u;
    q=rdp_timing_buffered_vi(t,vi,q,profile,color,depth,color_live,depth_live);
    if(q==UINT64_MAX)return q;
    if(response_after_vi) {
        transient+=startup*256u;
        RDP_TIMING_OBSERVE_RESPONSE(t,transient>q?(transient-q+255)/256:0);
        if(q<transient)q=transient;
    }
    /* Two-cycle opaque triangles that derive blend alpha from coverage
     * expose additional work with both reads and writebacks on a single
     * split-bank device. The replay-derived estimate scales the elapsed
     * service, so additional buffers retain the dependency. */
    if (paired && t->cycle_type == 1 && op == 0x0f && profile == 15 &&
        !t->atomic_primitive && (t->modes & 0x3cc8u) == 0x3048u)
        q += q * (t->overlap_span_startup ? 58u : 64u) / 100u;
    q+=t->span_fraction;
    t->span_fraction=(uint32_t)(q&255);
    return q>>8;
}

/* The edge walker visits states 0 through 8 for each row. */
enum { RDP_TIMING_EDGE_SPAN_CLOCKS = 9 };

/* RDRAM transfers use estimated 16-byte color-buffer segments (eight RGBA16
 * or four RGBA32 pixels). RGBA32 segmentation is a capacity extrapolation,
 * not a measured hardware buffer size. Charge bus
 * traffic independently of pixel throughput, allowing the two to overlap.
 * The 15-clock span startup, 5-clock transaction and 3-clock turnaround
 * overheads are estimates checked against Thar0/RDP-Timing-Tests, not
 * constants fitted to a game.
 * VI reserves memory service through the coarse model above; other RCP
 * clients and individual memory requests remain unmodeled. Uniform
 * command-derived rejection suppresses stores while retaining earlier reads. */
static inline uint64_t rdp_timing_span(struct rdp_timing* t, struct rdp_timing_vi *vi, int y, int left, int right)
{
    if (right <= left) return 0;
    if (!rdp_timing_keeps_row(t, y)) {
        if (t->cycle_type < 2) return 0;
        /* Field scissoring suppresses stores while the edge walker advances. */
        t->vi_elapsed += RDP_TIMING_EDGE_SPAN_CLOCKS;
        return RDP_TIMING_EDGE_SPAN_CLOCKS;
    }
    uint64_t pixels = (unsigned)(right - left);
    uint64_t bits_per_pixel = 4u << (t->fb_size & 3);
    uint64_t first = (uint64_t)t->fb_address * 8 +
        ((uint64_t)y * t->fb_width + (unsigned)left) * bits_per_pixel;
    uint64_t color = rdp_timing_bus_words(first, pixels * bits_per_pixel);
    if (t->cycle_type >= 2) {
        uint64_t work = rdp_timing_vi_bus(t, vi, color, first, 0, 1, 0, 0);
        /* The edge walk overlaps the copy pipeline and RDRAM store service. */
        if (work < RDP_TIMING_EDGE_SPAN_CLOCKS) work = RDP_TIMING_EDGE_SPAN_CLOCKS;
        if (t->cycle_type == 2) {
            /* The copy pipeline processes four texels per step. The store
             * estimate separately accounts for framebuffer size and alignment. */
            uint64_t copy_clocks = (pixels + 3) / 4;
            if (work < copy_clocks) work = copy_clocks;
        }
        t->vi_elapsed += work;
        return work;
    }
    unsigned op = (t->words[0] >> 24) & 63;
    unsigned z = (op >= 8 && op <= 15 && (op & 1)) || (t->modes & 4);
    unsigned color_read = (t->modes >> 6) & 1;
    unsigned depth_read = z && (t->modes & 0x10);
    unsigned depth_write = z && (t->modes & 0x20) && !t->reject;
    unsigned color_write = !t->reject;
    uint64_t segments = rdp_timing_buffers((unsigned)bits_per_pixel,
        (unsigned)left, (unsigned)right);
    uint64_t bus = color * (color_write + color_read);
    uint64_t depth = (uint64_t)t->z_address * 8 +
        ((uint64_t)y * t->fb_width + (unsigned)left) * 16;
    uint64_t depth_words = rdp_timing_bus_words(depth, pixels * 16);
    if(t->fb_size==2) {
        uint64_t buffered=rdp_timing_buffered_span(t,vi,(unsigned)left,(unsigned)right,first,depth,
            color_read,depth_read,color_write,depth_write);
        if(buffered!=UINT64_MAX){t->vi_elapsed+=buffered;return buffered;}
    }
    bus += depth_words * (depth_read + depth_write);
    bus += segments * 5 * (color_write + color_read + depth_read + depth_write);
    /* Reads precede writes in a span segment. Changing bus direction costs
     * time even when color/depth occupy separate banks. If the last read is
     * depth, its transition to the color write can overlap the row change;
     * count that boundary once rather than adding two turnaround penalties.
     * The three-clock estimate comes from console color read/write tests. */
    unsigned turnarounds = color_write && (color_read || depth_read);
    uint64_t row_clocks = rdp_timing_row_clocks(first, depth, (unsigned)bits_per_pixel,
        (unsigned)left, (unsigned)right, color_read, depth_read, color_write, depth_write);
    bus += row_clocks;
    /* A depth read followed by color/Z stores must activate the color row
     * without an earlier color fetch. Expose one/two extra clocks per
     * conflicting buffer in one/two-cycle mode, respectively. */
    if (color_write && depth_read && depth_write && !color_read) {
        if (t->fb_size == 2)
            bus += (row_clocks / 3) * (1u + t->cycle_type);
        /* Estimate the store-to-read handoff between conflicting RGBA32
         * buffers when the two-cycle pipeline also updates Z. The first
         * buffer has no preceding store. */
        if (t->fb_size == 3 && t->cycle_type == 1 && row_clocks > 3)
            bus += 4 * (row_clocks / 3 - 1);
    }
    bus += segments * 3 * turnarounds;
    uint64_t bank_overlap = 0;
    /* Aggregate write-buffer overlap, constrained by console RGBA16 tests.
     * Independent color/Z banks can cover part of the read/write handoff.
     * Keep at least one of the three estimated turnaround clocks. */
    /* A single write stream in two-cycle color/Z-read spans can cover
     * two handoff clocks per buffer. A second write stream removes this
     * opportunity unless the banks are independent (handled below). */
    if (color_write && !depth_write && color_read && depth_read && t->cycle_type && t->fb_size == 2)
        bank_overlap = segments * 2;
    if (color_write && depth_write && (color_read || depth_read) && t->fb_size == 2) {
        unsigned hidden = color_read + depth_read + t->cycle_type;
        if (hidden > 2) hidden = 2;
        bank_overlap = hidden * rdp_timing_separate_buffers(first, depth,
            (unsigned)bits_per_pixel, (unsigned)left, (unsigned)right);
    }
    /* A bank-crossing span needs a per-bank service schedule; retain the
     * conservative estimate rather than assigning its credit to one bank. */
    if (bank_overlap && vi->period &&
        (((first + (pixels - 1) * bits_per_pixel) >> 23) != (first >> 23) ||
        ((depth + (pixels - 1) * 16) >> 23) != (depth >> 23))) bank_overlap = 0;
    bus = rdp_timing_vi_service(t, vi, bus, bank_overlap, first, depth, color_write || color_read,
        depth_read || depth_write, depth_write, 0);
    uint64_t raster = pixels * (t->cycle_type + 1);
    /* Effective buffered-read floor calibrated against Thar0's 320x240
     * RGBA16 rejection cases with VI off. At eight pixels per buffer the
     * measured one-cycle floors are about 11 clocks for one read stream,
     * and 17 for two streams in separate banks. Reuse the transfer-word
     * cost, with four response clocks after the first request; consecutive
     * requests overlap one issue clock. Two-cycle Z consumption exposes
     * about two more clocks per buffer after pixel/read work overlaps.
     * These are rounded aggregate costs, not measured per-request latencies.
     * RGBA32 uses four-pixel segments with the same per-segment overhead;
     * Z transfer words still use 16 bits per pixel. Smaller spans and other
     * formats remain extrapolations of this model. */
    unsigned reads = color_read + depth_read;
    uint64_t response = 0;
    if (reads) {
        response = color * color_read + depth_words * depth_read +
            segments * (4u * reads + 5u);
        if (response < raster) response = raster;
        if (t->cycle_type && depth_read) response += segments * 2;
        /* Interleaved color/Z reads expose one stream's VI queue delay
         * after buffered pixel work. A single read stream retains its
         * existing overlap. Take the maximum against stretched bus work
         * below, so the same contention is never added to both paths. */
        if (reads > 1) {
            uint64_t stream = depth_words + segments * 5;
            response += rdp_timing_vi_bus(t, vi, stream, first, depth,
                color_write || color_read, depth_read || depth_write, depth_write) - stream;
        }
    }
    /* The bus estimate already contains read transfers and row switches.
     * Expose only the floor beyond both occupied paths, avoiding a second
     * charge for response time already covered by memory work. */
    uint64_t occupied = bus > raster ? bus : raster;
    uint64_t uncovered = response > occupied ? response - occupied : 0;
    /* The wide-rectangle floor describes steady buffered throughput. Short
     * spans also expose pipeline fill before that throughput is reached.
     * Use the larger of the two uncovered estimates, not their sum. Raster
     * work hides this transient completely for the calibrated 320-pixel
     * rectangles. Use the same 49-clock estimate per read stream in either
     * render mode; two-cycle pixel work and Z consumption are accounted for
     * above. Subtract occupied bus/pixel work from this aggregate floor,
     * just as for the steady response estimate. Subtracting only raster
     * clocks double-charges bus work and can make a memory-bound span
     * cheaper when its pixel work increases in two-cycle mode.
     * The fill floor is calibrated against fixed game-video intervals;
     * wide-rectangle console tests hide it under raster work and do not
     * independently measure it. It remains shared across games.
     * This remains an aggregate estimate, not a measured request latency. */
    uint64_t transient = reads * 49u;
    transient = transient > occupied ? transient - occupied : 0;
    if (transient > uncovered) uncovered = transient;
    RDP_TIMING_OBSERVE_RESPONSE(t, uncovered);
    int memory_overlap = pixels <= 64 && occupied > raster + 8 &&
        (color_read || color_write) && (depth_read || depth_write) &&
        (first >> 23) != (depth >> 23);
    unsigned startup = rdp_timing_span_startup(t, memory_overlap, depth_read, depth_write);
    uint64_t work = startup + occupied + uncovered;
    t->vi_elapsed += work;
    return work;
}

/* Fill and copy spans repeat their bus alignment within 16 rows even for 4-bit
 * images. Other render modes also depend on color/depth bank addresses. */
static inline uint64_t rdp_timing_rectangle(struct rdp_timing* t,
    unsigned x0, unsigned y0, unsigned x1, unsigned y1)
{
    if (x1 <= x0 || y1 <= y0) return 0;
    struct rdp_timing_vi vi;
    rdp_timing_vi_init(&vi, t);
    unsigned period = 16u >> (t->fb_size & 3);
    unsigned rows = y1 - y0;
    const unsigned external = t->bus ? t->bus->active & ~((1u << RDP_BUS_VI) | (1u << RDP_BUS_REFRESH)) : 0;
    if (t->cycle_type >= 2 && rows > period && !external) {
        uint64_t blank_clocks = UINT64_MAX;
        if (vi.period) {
            uint64_t phase = rdp_timing_vi_phase(&vi, t->vi_elapsed, 0, 0);
            rdp_timing_vi_window(&vi, phase);
            blank_clocks = vi.address == UINT32_MAX && !vi.phase_wraparound ?
                rdp_timing_vi_whole_window(&vi, phase) : 0;
        }
        if (blank_clocks) {
            /* A rectangle that fits entirely in blanking contends with no
             * VI requests. Count its repeating word alignment once. */
            struct rdp_timing_vi blank;
            blank.period = 0;
            unsigned tail = rows % period;
            uint64_t start = t->vi_elapsed;
            uint64_t repeated = 0, remainder = 0;
            for (unsigned i = 0; i < period; ++i) {
                uint64_t span = rdp_timing_span(t, &blank, y0 + i, x0, x1);
                repeated += span;
                if (i < tail) remainder += span;
            }
            uint64_t work = repeated * (rows / period) + remainder;
            if (work <= blank_clocks && (!vi.period || work <= UINT64_MAX - start)) {
                t->vi_elapsed = start + work;
                return work;
            }
            t->vi_elapsed = start;
        }
    }
    uint64_t work = 0;
    for (unsigned y = y0; y < y1; ++y)
        work += rdp_timing_span(t, &vi, y, x0, x1);
    return work;
}

/* A linear pair of edges has its extrema at the endpoints. If its order
 * crosses within these (at most four) quarter rows, retain the discrete
 * walk so rejecting crossed samples has exactly the original behavior. */
static inline void rdp_timing_edge_bounds(int64_t a, int64_t b, int64_t da, int64_t db,
    int samples, int flip, int64_t* left, int64_t* right)
{
    int64_t l = flip ? a : b, r = flip ? b : a;
    int64_t dl = flip ? da : db, dr = flip ? db : da;
    int64_t last_l = l + dl * (samples - 1), last_r = r + dr * (samples - 1);
    if (l <= r && last_l <= last_r) {
        l = (l < last_l ? l : last_l) >> 16;
        r = ((r > last_r ? r : last_r) >> 16) + 1;
        if (l < *left) *left = l;
        if (r > *right) *right = r;
    } else if (l <= r || last_l <= last_r) {
        for (int q = 0; q < samples; ++q, l += dl, r += dr) {
            if (l > r) continue;
            int64_t lp = l >> 16, rp = (r >> 16) + 1;
            if (lp < *left) *left = lp;
            if (rp > *right) *right = rp;
        }
    }
}

/* A load issues whole TMEM words in aligned 64-byte memory requests. The
 * full-burst cadence includes read response latency and the request handoff.
 * A source range can cross a RDRAM row
 * before the last word is complete, and each tile row restarts at its own
 * source stride. Model the memory side separately from TMEM throughput. */
static inline uint64_t rdp_timing_load(struct rdp_timing *t, unsigned op, int queued)
{
    unsigned sl = (t->words[0] >> 12) & 4095, tl = t->words[0] & 4095;
    unsigned sh = (t->words[1] >> 12) & 4095, th = t->words[1] & 4095;
    if (sh < sl) return 0;
    if (op == 0x33) {
        if (sh - sl >= 2048) return 0;
        tl &= 1023;
        th = tl; /* The low field in LoadBlock is DXT, not a final row. */
    } else {
        if (th < tl) return 0;
        sl >>= 2; tl >>= 2; sh >>= 2; th >>= 2;
    }
    unsigned texels = sh - sl + 1;
    unsigned palette = op == 0x30 && t->tex_size == 2;
    unsigned texels_per_step = t->tex_size ? 16u >> t->tex_size : 4;
    if (palette) texels_per_step = 1;
    unsigned steps = (texels + texels_per_step - 1) / texels_per_step;
    unsigned row_clocks = steps;
    if (row_clocks < RDP_TIMING_EDGE_SPAN_CLOCKS)
        row_clocks = RDP_TIMING_EDGE_SPAN_CLOCKS;
    unsigned bytes = steps * (palette ? 2 : t->tex_size ? 8 : 1);
    uint64_t start = t->vi_elapsed;
    uint32_t open_row[16];
    unsigned active_banks = 0;
    /* Expose the measured handoff for an idle load. Queued raster work can
     * overlap most of that latency, as can the fast timing profile. */
    const unsigned handoff = queued || t->overlap_span_startup ? 2 : 18;
    struct rdp_timing_vi vi;
    rdp_timing_vi_init(&vi, t);
    for (unsigned row = tl; row <= th; ++row) {
        uint64_t source = (uint64_t)t->tex_address +
            (((uint64_t)row * t->tex_width + sl) << t->tex_size) / 2;
        /* CI4 and odd-address TLUT reads rotate within the aligned word. */
        uint64_t address = source & ~UINT64_C(7);
        uint64_t end = (source + bytes - (palette && (source & 1)) + 7) & ~UINT64_C(7);
        uint64_t row_start = t->vi_elapsed;
        while (address < end) {
            uint64_t physical = address & 0xffffffu;
            uint64_t next = (address | 2047u) + 1;
            if (next > end) next = end;
            unsigned bank = (unsigned)(physical >> 20);
            unsigned row_id = (unsigned)(physical >> 11);
            unsigned setup = !(active_banks & (1u << bank)) || open_row[bank] != row_id ? 5 : 0;
            active_banks |= 1u << bank;
            open_row[bank] = row_id;
            uint64_t bursts = (next + 63) / 64 - address / 64;
            uint64_t clocks = (next - address) / 8 + bursts * handoff + setup;
            /* Only the new burst model accounts for refresh separately.
             * The calibrated span costs already include refresh. */
            t->vi_elapsed += rdp_timing_vi_service(t, &vi, clocks, 0, physical * 8, 0, 1, 0, 0, 1);
            address = next;
        }
        if (t->vi_elapsed - row_start < row_clocks)
            t->vi_elapsed = row_start + row_clocks;
    }
    return t->vi_elapsed - start;
}

enum {
    RDP_TIMING_SYNC_LOAD_CLOCKS = 22,
    RDP_TIMING_SYNC_TILE_CLOCKS = 30,
    RDP_TIMING_SYNC_PIPE_CLOCKS = 47,
    RDP_TIMING_SYNC_DECODE_CLOCKS = 3,
    RDP_TIMING_FULLSYNC_STROBE_CLOCKS = 42,
    RDP_TIMING_FULLSYNC_RELEASE_CLOCKS = 2,
    RDP_TIMING_SYNC_OVERLAP_CLOCKS = 49
};

/* Native raster work, independent of host rendering speed/upscaling. Costs
 * follow the documented 1/2-cycle pixel and 64-bit fill/copy throughputs.
 * Edge/coverage and RDRAM arbitration remain estimates, not a cycle-accurate
 * rasterizer. A packet can arrive over several DPC END writes. */
static inline uint64_t rdp_timing_clocks_queued(struct rdp_timing* t, int queued)
{
    const uint32_t* w = t->words;
    unsigned op = (w[0] >> 24) & 63;
    uint64_t work = 0;
    t->delivery_clocks = t->length / 2;
    if (t->rdram_commands)
        t->delivery_clocks = rdp_timing_bus_service(t, RDP_BUS_COMMAND, 0, t->delivery_clocks, 0);
    t->vi_elapsed = t->delivery_clocks;
    t->span_fraction = 0;
    t->reject = 0;
    if (t->flush_spans && ((op >= 8 && op <= 15) || op == 0x24 || op == 0x25 ||
        op == 0x30 || op == 0x33 || op == 0x34 || op == 0x36)) {
        RDP_TIMING_OBSERVE_COMMAND(t, op, 0);
        return t->delivery_clocks;
    }
    if (op == 0x3a) t->primitive_color = w[1];
    if (op == 0x3b) t->environment_color = w[1];
    if (op == 0x39) t->blend_color = w[1];
    if (op == 0x37) t->fill_color = w[1];
    if (op == 0x2e) t->primitive_depth = w[1];
    if (op == 0x3c) { t->combine_hi = w[0]; t->combine_lo = w[1]; }
    if (op == 0x2f) {
        t->cycle_type = (w[0] >> 20) & 3; t->modes = w[1];
        t->atomic_primitive = (w[0] >> 23) & 1;
        t->alpha_modes = RDP_TIMING_ALPHA_MODE_VALID | (w[0] & RDP_TIMING_ALPHA_MODE_MASK);
    }
    if (op == 0x3e) t->z_address = w[1] & 0xffffff;
    if (op == 0x3f) {
        t->fb_size = (w[0] >> 19) & 3;
        t->fb_width = (w[0] & 1023) + 1;
        t->fb_address = w[1] & 0xffffff;
    }
    if (op == 0x3d) {
        t->tex_size = (w[0] >> 19) & 3;
        t->tex_width = (w[0] & 1023) + 1;
        t->tex_address = w[1] & 0xffffff;
    }
    if (op == 0x2d) {
        t->left = (w[0] >> 12) & 4095; t->top = w[0] & 4095;
        t->right = (w[1] >> 12) & 4095; t->bottom = w[1] & 4095;
        t->scissor_field = (w[1] >> 24) & 3;
    }
    if (op >= 8 && op <= 15 && t->right > t->left && t->bottom > t->top) {
        t->reject = t->cycle_type < 2 && rdp_timing_alpha_result(t) == 1;
        int yh = rdp_timing_signed(w[1], 14), ym = rdp_timing_signed(w[1] >> 16, 14);
        int yl = rdp_timing_signed(w[0], 14);
        int first = yh >> 2, last = (yl + 3) >> 2;
        int clip_first = t->top >> 2, clip_last = (t->bottom + 3) >> 2;
        if (first < clip_first) first = clip_first;
        if (last > clip_last) last = clip_last;
        /* Primitive-Z draws can reject every covered pixel when the
         * entire clipped region has a proven closer depth. Keep Z reads. */
        if (!t->reject && first < last && t->cycle_type < 2 &&
            rdp_timing_depth_result(t, (t->right + 3) >> 2, last) == 1)
            t->reject = 1;
        int64_t xh = rdp_timing_signed(w[4], 28), xm = rdp_timing_signed(w[6], 28);
        int64_t xl = rdp_timing_signed(w[2], 28);
        /* Match the rasterizer's signed 30-bit edge increments. The upper
         * two packet bits do not turn a negative slope into positive work. */
        int32_t dh = rdp_timing_signed(w[5], 30), dm = rdp_timing_signed(w[7], 30);
        int32_t dl = rdp_timing_signed(w[3], 30);
        int flip = (w[0] >> 23) & 1;
        int64_t ah = xh & ~INT64_C(1), am = xm & ~INT64_C(1), al = xl & ~INT64_C(1);
        int64_t sh = (dh >> 2) & ~1, sm = (dm >> 2) & ~1, sl = (dl >> 2) & ~1;
        struct rdp_timing_vi vi;
        if (first < last) rdp_timing_vi_init(&vi, t);
        for (int y = first; y < last; ++y) {
            int keep_row = rdp_timing_keeps_row(t, y);
            if (!keep_row && t->cycle_type < 2) continue;
            /* The rasterizer visits the union of all four quarter-row edges,
             * including its last pixel even when that pixel has zero coverage.
             * A midpoint sample drops work on thin or steep triangles. */
            int lo = y * 4, hi = lo + 4;
            if (lo < yh) lo = yh;
            if (lo < (int)t->top) lo = t->top;
            if (hi > yl) hi = yl;
            if (hi > (int)t->bottom) hi = t->bottom;
            if (hi <= lo) continue;
            int64_t left = INT64_MAX, right = INT64_MIN;
            int upper = hi < ym ? hi : ym;
            if (lo < upper)
                rdp_timing_edge_bounds(ah + sh * (lo - (yh & ~3)),
                    am + sm * (lo - (yh & ~3)), sh, sm, upper - lo, flip, &left, &right);
            int lower = lo > ym ? lo : ym;
            if (lower < hi)
                rdp_timing_edge_bounds(ah + sh * (lower - (yh & ~3)),
                    al + sl * (lower - ym), sh, sl, hi - lower, flip, &left, &right);
            if (left < (int64_t)(t->left >> 2)) left = t->left >> 2;
            if (right > (int64_t)((t->right + 3) >> 2)) right = (t->right + 3) >> 2;
            if (right > left) {
                if (keep_row) RDP_TIMING_OBSERVE_SPAN(t, right-left, 1);
                work += rdp_timing_span(t, &vi, y, (int)left, (int)right);
            }
        }
    } else if (op == 0x24 || op == 0x25 || op == 0x36) {
        uint32_t left = (w[1] >> 12) & 4095, top = w[1] & 4095;
        uint32_t right = (w[0] >> 12) & 4095, bottom = w[0] & 4095;
        if (t->cycle_type >= 2) { right = (right | 3) + 1; bottom = (bottom | 3) + 1; }
        if (left < t->left) left = t->left;
        if (top < t->top) top = t->top;
        if (right > t->right) right = t->right;
        if (bottom > t->bottom) bottom = t->bottom;
        if (right > left && bottom > top) {
            int x0 = left >> 2, x1 = (right + 3) >> 2;
            unsigned rows = ((bottom + 3) >> 2) - (top >> 2);
            if (t->scissor_field & 2) {
                unsigned y0 = top >> 2;
                if (!rdp_timing_keeps_row(t, y0)) ++y0;
                rows = y0 < ((bottom+3)>>2) ? (((bottom+3)>>2)-y0+1)/2 : 0;
            }
            RDP_TIMING_OBSERVE_SPAN(t, x1-x0, rows);
            int alpha = rdp_timing_alpha_result(t);
            int depth = rdp_timing_depth_result(t, x1, (bottom + 3) >> 2);
            t->reject = t->cycle_type < 2 && (alpha == 1 || depth == 1);
            work = rdp_timing_rectangle(t, x0, top >> 2, x1, (bottom + 3) >> 2);
            /* The scissor can extend beyond the programmed row stride. */
            uint64_t end_pixel = (uint64_t)t->fb_width * (((bottom + 3) >> 2) - 1) + x1;
            if (rows && !t->reject)
                rdp_timing_invalidate_range(t, t->fb_address, (end_pixel * (4u << t->fb_size) + 7) / 8);
            if (t->cycle_type == 3 && t->fb_size == 2 && !left && !top &&
                !(t->scissor_field & 2) && !(bottom & 3) &&
                (unsigned)x1 == t->fb_width && !(t->fill_color & 3) &&
                (t->fill_color >> 16) == (t->fill_color & 0xffff))
                rdp_timing_record_uniform(t, t->fb_address, t->fb_width, (bottom + 3) >> 2,
                    rdp_timing_decompress_z(t->fill_color));
            if (rows && t->cycle_type < 2 && (t->modes & 0x24u) == 0x24u && !t->reject) {
                rdp_timing_invalidate_range(t, t->z_address, end_pixel * 2);
                if (!left && !top && !(t->scissor_field & 2) && !((right | bottom) & 3) &&
                    !(t->modes & (8u | 0x3000u)) &&
                    (unsigned)x1 == t->fb_width && alpha == 0 && depth == 0 &&
                    !(t->primitive_depth & 0xffff))
                    rdp_timing_record_uniform(t, t->z_address, t->fb_width, (bottom + 3) >> 2,
                        rdp_timing_quantize_z(((t->primitive_depth >> 16) & 0x7fff) << 3));
            }
        }
    }
    if (op >= 8 && op <= 15 && work && !t->reject) {
        uint64_t end_pixel = (uint64_t)t->fb_width * (((t->bottom + 3) >> 2) - 1) + ((t->right + 3) >> 2);
        rdp_timing_invalidate_range(t, t->fb_address, (end_pixel * (4u << t->fb_size) + 7) / 8);
        if (t->cycle_type < 2 && (t->modes & 0x20) && ((op & 1) || (t->modes & 4)))
            rdp_timing_invalidate_range(t, t->z_address, end_pixel * 2);
    }
    if (op == 0x30 || op == 0x33 || op == 0x34)
        work = rdp_timing_load(t, op, queued);
    if (!work) t->reject = 0;
    /* No-memory alpha failure: 4/6 clocks per span plus eleven drain clocks.
     * Including the rectangle delivery clock gives the measured twelve-clock
     * primitive overhead, independently of width, height or ROM identity. */
    if (work && t->reject && !(t->modes & 0x50u)) work += 11;
    if (work && t->atomic_primitive &&
        ((op >= 8 && op <= 15) || op == 0x24 || op == 0x25 || op == 0x36))
        work += 35; /* SDK specifies 30-40 idle clocks per primitive. */
    /* Pipeline synchronization has a cost even for an empty display list. */
    if (op == 0x26) work += RDP_TIMING_SYNC_LOAD_CLOCKS + RDP_TIMING_SYNC_DECODE_CLOCKS;
    if (op == 0x27) work += RDP_TIMING_SYNC_PIPE_CLOCKS + RDP_TIMING_SYNC_DECODE_CLOCKS;
    if (op == 0x28) work += RDP_TIMING_SYNC_TILE_CLOCKS + RDP_TIMING_SYNC_DECODE_CLOCKS;
    if (op == 0x29) work += RDP_TIMING_FULLSYNC_STROBE_CLOCKS + RDP_TIMING_FULLSYNC_RELEASE_CLOCKS;
    uint64_t clocks = t->delivery_clocks + work;
    RDP_TIMING_OBSERVE_COMMAND(t, op, work);
    /* Raster/transfer work is serialized with packet delivery here. Pipeline
     * overlap between commands and contention with clients other than VI
     * remain unmodeled; span memory traffic overlaps its pixel pipeline. */
    return clocks;
}

static inline uint64_t rdp_timing_clocks(struct rdp_timing* t)
{
    return rdp_timing_clocks_queued(t, 0);
}

/* Standalone command cost; queued work carries its rounding in finish(). */
static inline uint32_t rdp_timing_command(struct rdp_timing* t)
{
    uint64_t ticks = (rdp_timing_clocks(t) * 3 + 3) / 4;
    return ticks > UINT32_MAX ? UINT32_MAX : (uint32_t)ticks;
}

/* Submission-local milestone, never part of serialized timing state. */
struct rdp_timing_sync {
    int seen;
    int one_cycle_without_image_read;
    uint32_t fb_width;
    int64_t deadline;
    int one_cycle_aa_image_read;
    int64_t strobe_deadline;
    int64_t drain_deadline;
};

static inline void rdp_timing_finish_at(struct rdp_timing* t, int64_t submitted,
    unsigned submitted_overhang, struct rdp_timing_sync* sync)
{
    /* Compare actual quarter-COUNT times when a native RSP submission and
     * the previous completion round up to the same tick. */
    submitted_overhang &= 3u;
    if (t->deadline < submitted ||
        (t->deadline == submitted && t->clock_overhang >= submitted_overhang)) {
        t->deadline = submitted;
        t->clock_overhang = submitted_overhang;
        t->sync_overlap = 0;
    }
    unsigned op = (t->words[0] >> 24) & 63;
    unsigned primitive = !t->flush_spans &&
        ((op >= 8 && op <= 15) || op == 0x24 || op == 0x25 || op == 0x36);
    unsigned sync_op = op >= 0x26 && op <= 0x29;
    unsigned load = !t->flush_spans && (op == 0x30 || op == 0x33 || op == 0x34);
    int64_t begin = t->deadline >= INT64_MIN / 4 && t->deadline <= INT64_MAX / 4 ?
        (t->deadline == INT64_MIN / 4 && t->clock_overhang ? INT64_MIN :
            t->deadline * 4 - t->clock_overhang) : INT64_MAX;
    /* A submitted packet can wait behind raster work even after its bytes
     * have reached the shuffler. */
    const int queued = t->deadline > submitted || t->clock_overhang < submitted_overhang;
    uint64_t clocks = rdp_timing_clocks_queued(t, queued);
    if (t->observe_fetch && begin < INT64_MAX - (int64_t)(t->delivery_clocks * 3))
        t->observe_fetch(t->busy_context, begin + (int64_t)(t->delivery_clocks * 3), t->length / 2);
    uint64_t quarters = clocks * 3 - t->clock_overhang;
    int64_t drain_deadline = t->deadline;
    int64_t strobe_deadline = 0;
    if (sync_op) {
        /* The attribute countdown can overlap the queued pipeline tail.
         * Command delivery stays visible and FullSync also waits for the
         * memory span unit to release the interrupt. */
        unsigned overlap = t->sync_overlap * 3;
        uint64_t queued_ticks = (uint64_t)t->deadline - (uint64_t)submitted;
        if (queued_ticks <= RDP_TIMING_SYNC_OVERLAP_CLOCKS) {
            unsigned queued = (unsigned)queued_ticks * 4 + submitted_overhang - t->clock_overhang;
            if (overlap > queued) overlap = queued;
        }
        if (op == 0x29) {
            int strobe = (int)(clocks - RDP_TIMING_FULLSYNC_RELEASE_CLOCKS) * 3 - (int)overlap;
            int relative = strobe - (int)t->clock_overhang;
            int rounded = relative > 0 ? (relative + 3) / 4 : relative / 4;
            strobe_deadline = rounded > 0 && t->deadline > INT64_MAX - rounded ?
                INT64_MAX : t->deadline + rounded;
            quarters = (strobe > 0 ? (unsigned)strobe : 0) +
                RDP_TIMING_FULLSYNC_RELEASE_CLOCKS * 3 - t->clock_overhang;
        } else {
            uint64_t wait = (clocks - t->delivery_clocks) * 3;
            quarters -= overlap < wait ? overlap : wait;
        }
    }
    if (sync_op) t->sync_overlap = 0;
    else if ((primitive || load) && clocks > t->delivery_clocks) {
        uint64_t work = clocks - t->delivery_clocks;
        t->sync_overlap = work < RDP_TIMING_SYNC_OVERLAP_CLOCKS ?
            (uint32_t)work : (uint32_t)RDP_TIMING_SYNC_OVERLAP_CLOCKS;
    }
    uint64_t ticks = (quarters + 3) / 4;
    if (ticks > (uint64_t)INT64_MAX || t->deadline > INT64_MAX - (int64_t)ticks) {
        t->deadline = INT64_MAX;
        t->clock_overhang = 0;
    } else {
        t->deadline += (int64_t)ticks;
        t->clock_overhang = (uint32_t)(ticks * 4 - quarters);
    }
    if (t->observe_busy && begin != INT64_MAX && t->deadline <= INT64_MAX / 4) {
        unsigned mask = 1u | ((primitive || sync_op || load) ? 2u : 0u) | (load ? 4u : 0u);
        int64_t end = t->deadline * 4 - t->clock_overhang;
        /* FullSync can wait on its own countdown after raster and command
         * work have retired. That wait gates the interrupt and pipe status. */
        if (op == 0x29 && (uint64_t)(end - begin) > t->delivery_clocks * 3)
            end = begin + (int64_t)(t->delivery_clocks * 3);
        if (primitive && t->reject && !(t->modes & 0x50u)) {
            t->observe_busy(t->busy_context, begin, end, 1);
            t->observe_busy(t->busy_context, begin, end - (t->cycle_type + 1) * 3, 2);
        } else if(primitive && t->fb_size==2 && t->cycle_type<2 && end-begin>48) {
            /* The buffered client retires before the final pixel-pipeline
             * drain. Counting identical intervals loses this counter skew. */
            t->observe_busy(t->busy_context,begin,end-48,1);
            t->observe_busy(t->busy_context,begin,end,2);
        } else t->observe_busy(t->busy_context, begin, end, mask);
    }
    if (sync && !sync->seen && ((t->words[0] >> 24) & 63) == 0x29) {
        sync->seen = 1;
        sync->one_cycle_without_image_read = t->cycle_type == 0 && !(t->modes & 0x40u);
        sync->one_cycle_aa_image_read = t->cycle_type == 0 && (t->modes & 0x48u) == 0x48u;
        sync->fb_width = t->fb_width;
        sync->deadline = t->deadline;
        sync->strobe_deadline = strobe_deadline;
        sync->drain_deadline = drain_deadline;
    }
    RDP_TIMING_OBSERVE_FINISH(t, submitted);
    t->pos = 0;
}

static inline void rdp_timing_finish(struct rdp_timing* t, int64_t submitted,
    struct rdp_timing_sync* sync)
{
    rdp_timing_finish_at(t, submitted, 0, sync);
}

static inline uint32_t rdp_timing_packet_words(uint32_t first_word)
{
    static const unsigned triangle_words[8] = {8,12,24,28,24,28,40,44};
    unsigned op = (first_word >> 24) & 63;
    return op >= 8 && op <= 15 ? triangle_words[op - 8] :
           (op == 0x24 || op == 0x25 ? 4 : 2);
}

static inline void rdp_timing_word(struct rdp_timing* t, uint32_t word, int64_t submitted)
{
    if (!t->pos) {
        t->length = rdp_timing_packet_words(word);
    }
    if (t->pos < 8) t->words[t->pos] = word;
    if (++t->pos == t->length) {
        rdp_timing_finish(t, submitted, NULL);
    }
}

/* The estimator needs the first eight triangle words, not the shade/texture/Z
 * payload. Consume contiguous command windows by packet, retaining the same
 * framing and partial-packet state as the scalar feeder. */
static inline void rdp_timing_words_sync_at(struct rdp_timing* t, const uint32_t* words,
    uint32_t count, int64_t submitted, unsigned submitted_overhang, struct rdp_timing_sync* sync)
{
    while (count) {
        if (!t->pos) {
            rdp_timing_word(t, *words++, submitted);
            --count;
        }
        uint32_t n = t->length - t->pos;
        if (n > count) n = count;
        if (t->pos < 8) {
            uint32_t keep = 8 - t->pos;
            if (keep > n) keep = n;
            memcpy(t->words + t->pos, words, keep * sizeof(*words));
        }
        t->pos += n;
        words += n;
        count -= n;
        if (t->pos == t->length) rdp_timing_finish_at(t, submitted, submitted_overhang, sync);
    }
}

static inline void rdp_timing_words_sync(struct rdp_timing* t, const uint32_t* words,
    uint32_t count, int64_t submitted, struct rdp_timing_sync* sync)
{
    rdp_timing_words_sync_at(t, words, count, submitted, 0, sync);
}

static inline void rdp_timing_words(struct rdp_timing* t, const uint32_t* words,
    uint32_t count, int64_t submitted)
{
    rdp_timing_words_sync(t, words, count, submitted, NULL);
}
#endif
