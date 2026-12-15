#ifndef N64EMU_DEVICE_ALECK64_H
#define N64EMU_DEVICE_ALECK64_H

#include <stdbool.h>
#include <stdint.h>

enum aleck64_game {
    ALECK64_NONE,
    ALECK64_ELEVEN_BEAT,
    ALECK64_STAR_SOLDIER,
    ALECK64_VIVID_DOLLS,
    ALECK64_MAYJINSEN,
    ALECK64_TOWER_SHAFT,
    ALECK64_DONCHAN,
    ALECK64_KURUKURU,
    ALECK64_HI_PAI,
    ALECK64_HI_PAI_2,
    ALECK64_MAHJONG_VS,
    ALECK64_MAGICAL_TETRIS
};

enum {
    /* Internal addresses in an unused CPU bus window keep cache tags and the
     * JIT page tables within their existing 29-bit physical address space. */
    ALECK64_SDRAM = 0x0e000000,
    ALECK64_SDRAM_LEGACY_SIZE = 0x400000,
    /* Mayjinsenn 3 TLB-maps both banks as a contiguous buffer. */
    ALECK64_SDRAM_SIZE = 0x800000,
    ALECK64_IO = ALECK64_SDRAM + ALECK64_SDRAM_SIZE,
    ALECK64_IO_SIZE = 0x1000,
    ALECK64_E90_VIDEO = 0x0ea00000,
    ALECK64_E92_VIDEO = 0x0eb00000,
    ALECK64_OVERLAY_WORDS = 0x1000 / 4,
    ALECK64_STATE_BYTES = ALECK64_SDRAM_SIZE + 4 + (2 * ALECK64_OVERLAY_WORDS + 8) * 4,
    ALECK64_LEGACY_STATE_BYTES = ALECK64_STATE_BYTES - (ALECK64_SDRAM_SIZE - ALECK64_SDRAM_LEGACY_SIZE)
};

struct memory;

struct aleck64 {
    enum aleck64_game game;
    uint32_t *sdram;
    uint8_t directions_buttons[2];
    uint8_t cabinet;
    uint8_t mahjong_rows[4];
    uint32_t dip_switches;
    uint32_t expansion_select;
    uint32_t tiles[ALECK64_OVERLAY_WORDS];
    uint32_t palette[ALECK64_OVERLAY_WORDS];
    uint32_t video_regs[8];
};

static inline uint32_t aleck64_bus_address(uint32_t address)
{
    if (address - UINT32_C(0xc0000000) < ALECK64_SDRAM_SIZE + ALECK64_IO_SIZE)
        return ALECK64_SDRAM + (address - UINT32_C(0xc0000000));
    if (address - UINT32_C(0xd0000000) < 0x40000)
        return ALECK64_E90_VIDEO + (address - UINT32_C(0xd0000000));
    if (address - UINT32_C(0xd0800000) < 0x10000)
        return ALECK64_E92_VIDEO + (address - UINT32_C(0xd0800000));
    return address;
}

static inline bool aleck64_uses_mahjong(enum aleck64_game game)
{
    return game == ALECK64_HI_PAI || game == ALECK64_HI_PAI_2 || game == ALECK64_MAHJONG_VS;
}

static inline uint32_t aleck64_test_dip(enum aleck64_game game)
{
    return game == ALECK64_DONCHAN || game == ALECK64_KURUKURU ? 0x01000000 : 0x00800000;
}

void aleck64_init(struct aleck64 *board, struct memory *mem, enum aleck64_game game);
void aleck64_poweron(struct aleck64 *board);
void aleck64_draw_overlay(void *opaque, uint8_t *pixels, unsigned pitch, unsigned width,
                         unsigned height, unsigned crop_x, unsigned crop_y,
                         unsigned scanout_width, unsigned source_width, unsigned row_scale);

#endif
