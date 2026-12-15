#ifndef N64EMU_DEVICE_IQUE_H
#define N64EMU_DEVICE_IQUE_H

#include <stddef.h>
#include <stdint.h>

struct r4300_core;

enum ique_save_device {
    IQUE_EEPROM, IQUE_FLASH, IQUE_SRAM, IQUE_PAK_1, IQUE_PAK_2, IQUE_PAK_3, IQUE_PAK_4,
    IQUE_SAVE_COUNT
};

struct ique_save_layout {
    struct ique_save_region {
        uint32_t address;
        uint32_t size;
    } regions[IQUE_SAVE_COUNT];
};

void ique_default_saves(struct ique_save_layout *layout, unsigned eeprom_size);
void ique_boot(struct r4300_core *cpu, size_t rom_size, const struct ique_save_layout *layout);
void ique_sync_save(const struct r4300_core *cpu, const struct ique_save_layout *layout);

#endif
