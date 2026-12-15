#include "aleck64.h"
#include "memory.h"
#include <string.h>

static void read_sdram(void *opaque, uint32_t address, uint32_t *value)
{
    const struct aleck64 *board = opaque;
    *value = board->sdram[(address - ALECK64_SDRAM) / 4];
}

static void write_sdram(void *opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct aleck64 *board = opaque;
    masked_write(&board->sdram[(address - ALECK64_SDRAM) / 4], value, mask);
}

static void read_io(void *opaque, uint32_t address, uint32_t *value)
{
    const struct aleck64 *board = opaque;
    switch (address - ALECK64_IO) {
    case 0: {
        uint32_t pressed = board->directions_buttons[0] | ((uint32_t)board->directions_buttons[1] << 8);
        if (board->game == ALECK64_MAGICAL_TETRIS)
            pressed = (pressed & 0x3f3f) | ((board->cabinet & 1u) << 7) | ((board->cabinet & 2u) << 14);
        if (aleck64_uses_mahjong(board->game)) pressed = 0;
        if (board->game == ALECK64_TOWER_SHAFT) pressed &= 0x1f;
        if (board->game == ALECK64_KURUKURU) pressed &= 0x3f3f;
        if (board->cabinet & 0x20) pressed |= aleck64_test_dip(board->game);
        *value = (board->dip_switches | 0x0000ffff) & ~pressed;
        break;
    }
    case 4:
        *value = board->game == ALECK64_MAGICAL_TETRIS ?
            ~((uint32_t)((board->cabinet >> 2) & 3u) | (board->cabinet & 0x30u)) :
            ~((uint32_t)board->cabinet << 16);
        break;
    case 8: {
        uint8_t columns = 0;
        unsigned rows = board->expansion_select >> 8;
        if (aleck64_uses_mahjong(board->game)) {
            for (unsigned row = 0; row < 4; ++row)
                if (rows & (1u << row)) columns |= board->mahjong_rows[row];
        }
        *value = ~((uint32_t)columns << 16);
        break;
    }
    case 0x100:
        *value = 0;
        break;
    default:
        *value = UINT32_MAX;
        break;
    }
}

static void write_io(void *opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct aleck64 *board = opaque;
    if (address == ALECK64_IO + 8)
        masked_write(&board->expansion_select, value, mask);
}

static uint32_t *video_word(struct aleck64 *board, uint32_t address)
{
    const bool e90 = board->game == ALECK64_MAGICAL_TETRIS;
    const uint32_t offset = address - (e90 ? ALECK64_E90_VIDEO : ALECK64_E92_VIDEO);
    const uint32_t palette = e90 ? 0x10000 : 0x1000;
    const uint32_t control = e90 ? 0x30000 : 0x2000;
    if (offset < 0x1000) return &board->tiles[offset / 4];
    if (offset - palette < 0x1000) return &board->palette[(offset - palette) / 4];
    if (offset - control < 0x20) return &board->video_regs[(offset - control) / 4];
    return NULL;
}

static void read_video(void *opaque, uint32_t address, uint32_t *value)
{
    struct aleck64 *board = opaque;
    const uint32_t *word = video_word(board, address);
    if (word == &board->video_regs[0]) *value = (uint32_t)!(board->video_regs[7] & 1) << 16;
    else *value = word ? *word : UINT32_MAX;
}

static void write_video(void *opaque, uint32_t address, uint32_t value, uint32_t mask)
{
    struct aleck64 *board = opaque;
    uint32_t *word = video_word(board, address);
    if (word && word != &board->video_regs[0]) masked_write(word, value, mask);
}

void aleck64_init(struct aleck64 *board, struct memory *mem, enum aleck64_game game)
{
    *board = (struct aleck64){ .game = game, .dip_switches = 0xffff0000 };
    if (game == ALECK64_NONE) return;
    board->sdram = mem_base_u32(mem->base, ALECK64_SDRAM);
    const struct mem_mapping sdram = {
        ALECK64_SDRAM, ALECK64_IO - 1, CORE_MEMORY_NOTHING, { board, read_sdram, write_sdram }
    };
    const struct mem_mapping io = {
        ALECK64_IO, ALECK64_IO + ALECK64_IO_SIZE - 1, CORE_MEMORY_NOTHING, { board, read_io, write_io }
    };
    apply_mem_mapping(mem, &sdram);
    apply_mem_mapping(mem, &io);
    const bool e90 = game == ALECK64_MAGICAL_TETRIS;
    const uint32_t start = e90 ? ALECK64_E90_VIDEO : ALECK64_E92_VIDEO;
    const struct mem_mapping video = {
        start, start + (e90 ? 0x40000 : 0x10000) - 1, CORE_MEMORY_NOTHING,
        { board, read_video, write_video }
    };
    apply_mem_mapping(mem, &video);
}

void aleck64_poweron(struct aleck64 *board)
{
    if (!board->sdram) return;
    memset(board->sdram, 0, ALECK64_SDRAM_SIZE);
    memset(board->directions_buttons, 0, sizeof(board->directions_buttons));
    memset(board->mahjong_rows, 0, sizeof(board->mahjong_rows));
    board->cabinet = 0;
    board->expansion_select = 0;
    memset(board->tiles, 0, sizeof(board->tiles));
    memset(board->palette, 0, sizeof(board->palette));
    memset(board->video_regs, 0, sizeof(board->video_regs));
}

static uint8_t expand_color(unsigned component)
{
    return (uint8_t)((component << 3) | (component >> 2));
}

void aleck64_draw_overlay(void *opaque, uint8_t *pixels, unsigned pitch, unsigned width,
                         unsigned height, unsigned crop_x, unsigned crop_y,
                         unsigned scanout_width, unsigned source_width, unsigned row_scale)
{
    const struct aleck64 *board = opaque;
    if (!board->sdram || !(board->video_regs[7] & 1)) return;

    /* The ST-0039 character ROM's decode is unknown. Use the indexed
     * playfield tile approximation from MAME's E90 driver.
     * Reference: mamedev/mame, src/mame/nintendo/aleck64.cpp (BSD-3-Clause,
     * copyright Ville Linde and the MAME project). */
    static const uint32_t tile_rows[8] = {
        0x86666543, 0x97564114, 0x98651115, 0x98751146,
        0x98765566, 0x98677656, 0x98888876, 0x89999998
    };
    /* Attribute bit 5 exposes the playfield separator. The middle of each
     * empty cell is transparent, and the edge shades use palette entries 13-15. */
    static const uint8_t separator[] = { 14, 13, 0, 0, 0, 13, 14, 15 };
    if (!source_width) source_width = 320;
    for (unsigned entry = 0; entry < ALECK64_OVERLAY_WORDS; entry += 2) {
        const uint32_t tile = board->tiles[entry];
        const uint32_t xy = board->tiles[entry + 1];
        if (!(tile | xy)) continue;
        const bool empty = (tile & 0x20) != 0;
        const int x = ((int16_t)(xy >> 16) >> 1) + 4;
        const int y = ((int)(xy & 0xff) + 7) * (int)row_scale - (int)crop_y;
        const unsigned bank = ((tile & 6) >> 1) | ((tile & 0xc0) >> 4) |
            ((xy & 0xff00) == 0xbc00 ? 32 : 0);
        for (unsigned col = 0; col < 8; ++col) {
            const int source_x = x + (int)col;
            if (source_x < 0 || (empty && !separator[col])) continue;
            int left = (int)((uint64_t)source_x * scanout_width / source_width) - (int)crop_x;
            int right = (int)((uint64_t)(source_x + 1) * scanout_width / source_width) - (int)crop_x;
            if (left < 0) left = 0;
            if (right > (int)width) right = (int)width;
            if (left >= right) continue;
            for (unsigned row = 0; row < 8 * row_scale; ++row) {
                const int screen_y = y + (int)row;
                if ((unsigned)screen_y >= height) continue;
                const unsigned shade = empty ? separator[col] :
                    (tile_rows[row / row_scale] >> (28 - col * 4)) & 15;
                const unsigned index = bank * 16 + shade;
                const uint16_t color = (uint16_t)(board->palette[index / 2] >> (index & 1 ? 0 : 16));
                uint8_t *pixel = pixels + 4 * ((size_t)screen_y * pitch + left);
                for (int screen_x = left; screen_x < right; ++screen_x, pixel += 4) {
                    pixel[0] = expand_color((color >> 10) & 31);
                    pixel[1] = expand_color((color >> 5) & 31);
                    pixel[2] = expand_color(color & 31);
                    pixel[3] = 0xff;
                }
            }
        }
    }
}
