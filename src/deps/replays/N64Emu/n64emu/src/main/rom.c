

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define __STDC_FORMAT_MACROS
#include <inttypes.h>

#define N64EMU_CORE_PROTOTYPES 1
#include "core/log.h"

#include "rom_database.h"
#include "core/types.h"
#include "device/device.h"
#include "device/r4300/jit_runtime.h"
#include "main.h"
#include <utils/md5.h>
#include "osal/preproc.h"
#include "rom.h"
#include "util.h"
#ifndef N64EMU_USF
#include "aleck64_rom.h"
#endif

#define CHUNKSIZE 1024*128 /* Read files 128KB at a time. */

/* Global loaded rom size. */
int g_rom_size = 0;

core_rom_header   ROM_HEADER;
rom_params        ROM_PARAMS;
core_rom_settings ROM_SETTINGS;

static core_system_type rom_country_code_to_system_type(uint16_t country_code);

static const uint8_t Z64_SIGNATURE[4] = { 0x80, 0x37, 0x12, 0x40 };
static const uint8_t V64_SIGNATURE[4] = { 0x37, 0x80, 0x40, 0x12 };
static const uint8_t N64_SIGNATURE[4] = { 0x40, 0x12, 0x37, 0x80 };
/* The DD subsystem loads the IPL as content and also maps it in DD ROM. */
static const uint8_t DD_Z64_SIGNATURE[4] = { 0x80, 0x27, 0x07, 0x40 };
static const uint8_t DD_V64_SIGNATURE[4] = { 0x27, 0x80, 0x40, 0x07 };
static const uint8_t DD_N64_SIGNATURE[4] = { 0x40, 0x07, 0x27, 0x80 };

/* Tests the first four bytes for a supported ROM byte order. */
bool rom_has_valid_header(const uint8_t *buffer)
{
    return memcmp(buffer, Z64_SIGNATURE, sizeof(Z64_SIGNATURE)) == 0
     || memcmp(buffer, V64_SIGNATURE, sizeof(V64_SIGNATURE)) == 0
     || memcmp(buffer, N64_SIGNATURE, sizeof(N64_SIGNATURE)) == 0
     || memcmp(buffer, DD_Z64_SIGNATURE, sizeof(DD_Z64_SIGNATURE)) == 0
     || memcmp(buffer, DD_V64_SIGNATURE, sizeof(DD_V64_SIGNATURE)) == 0
     || memcmp(buffer, DD_N64_SIGNATURE, sizeof(DD_N64_SIGNATURE)) == 0;
}

/* Copies the source block of memory to the destination block of memory while
 * switching the endianness of .v64 and .n64 images to the .z64 format, which
 * is native to the Nintendo 64. The data extraction routines and MD5 hashing
 * function may only act on the .z64 big-endian format.
 *
 * IN: src: The source block of memory. This must be a valid Nintendo 64 ROM
 *          image of 'len' bytes.
 *     len: The length of the source and destination, in bytes.
 * OUT: dst: The destination block of memory. This must be a valid buffer for
 *           at least 'len' bytes.
 *      imagetype: A pointer to a byte that gets updated with the value of
 *                 V64IMAGE, N64IMAGE or Z64IMAGE according to the format of
 *                 the source block. The value is undefined if 'src' does not
 *                 represent a valid Nintendo 64 ROM image.
 */
static void swap_copy_rom(void* dst, const void* src, size_t len, unsigned char* imagetype, bool known_arcade)
{
    memcpy(dst, src, len);
    if (known_arcade || memcmp(src, V64_SIGNATURE, sizeof(V64_SIGNATURE)) == 0 ||
        memcmp(src, DD_V64_SIGNATURE, sizeof(DD_V64_SIGNATURE)) == 0)
    {
        *imagetype = V64IMAGE;
        swap_buffer(dst, 2, len / 2);
    }
    else if (memcmp(src, N64_SIGNATURE, sizeof(N64_SIGNATURE)) == 0 ||
        memcmp(src, DD_N64_SIGNATURE, sizeof(DD_N64_SIGNATURE)) == 0)
    {
        *imagetype = N64IMAGE;
        swap_buffer(dst, 4, len / 4);
    }
    else {
        *imagetype = Z64IMAGE;
    }
}

static core_result load_rom(const uint8_t* romimage, size_t size, enum aleck64_game arcade, bool ique_app)
{
    MD5_CTX state;
    unsigned char digest[16];
    char buffer[256];
    unsigned char imagetype;
    int i;

    bool ique_prefix = false;
#ifndef N64EMU_USF
    /* Some decrypted dumps prepend 32 bytes to the normal ROM header. */
    if (arcade == ALECK64_NONE && romimage && size > 0x1020 && !rom_has_valid_header(romimage) &&
        rom_has_valid_header(romimage + 0x20)) {
        romimage += 0x20;
        size -= 0x20;
        ique_prefix = true;
    }
#endif
    if (romimage == NULL || size < 0x1000 || size > CART_ROM_MAX_SIZE || (size & 3) ||
        (arcade == ALECK64_NONE && !rom_has_valid_header(romimage)))
    {
        core_log(CORE_LOG_ERROR, ique_app ? "iQue .app requires a decrypted game image." :
            "open_rom(): not a valid ROM image");
        return CORE_INVALID_INPUT;
    }

    /* Clear Byte-swapped flag, since ROM is now deleted. */
    g_RomWordsLittleEndian = 0;
    /* allocate new buffer for ROM and copy into this buffer */
    g_rom_size = size;
    uint8_t *rom = (uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM);
    swap_copy_rom(rom, romimage, size, &imagetype, arcade != ALECK64_NONE);
    /* ROM is now in N64 native (big endian) byte order */

#ifndef N64EMU_USF
    if (arcade == ALECK64_NONE) {
        const char *incomplete = NULL;
        arcade = aleck64_identify_rom(rom, size, &incomplete);
        if (incomplete) {
            core_log(CORE_LOG_ERROR, "The %s program ROM is incomplete. Open a complete arcade set.", incomplete);
            return CORE_INVALID_INPUT;
        }
    }
#endif
    ROM_PARAMS.aleck64 = arcade;
    ROM_PARAMS.ique_entry = 0;

    memcpy(&ROM_HEADER, (uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), sizeof(core_rom_header));
    const uint32_t entry = tohl(ROM_HEADER.PC);
#ifndef N64EMU_USF
    /* Retail iQue builds omit the N64 title, media and ID fields. Require
     * that layout and a libultra version for automatic detection of bare ROMs. */
    static const uint8_t blank_title_and_id[0x28] = {0};
    bool ique_header = size >= 0x100000 && rom[0x0e] == 0x14 &&
        rom[0x0f] >= 'L' && rom[0x0f] <= 'Z' &&
        memcmp(rom + 0x18, blank_title_and_id, sizeof(blank_title_and_id)) == 0;
    if (arcade == ALECK64_NONE && (ique_app || ique_prefix || ique_header)) {
        if (size == 0x1000 || (entry & 3) || entry < 0x80000400u || entry >= 0x80400000u) {
            core_log(CORE_LOG_ERROR, "iQue game has an invalid RAM entry address.");
            return CORE_INVALID_INPUT;
        }
        ROM_PARAMS.ique_entry = entry;
    }
#else
    (void)ique_prefix;
#endif

    /* Calculate MD5 hash  */
    MD5_Init(&state);
    MD5_Update(&state, mem_base_u32(g_mem_base, MM_CART_ROM), g_rom_size);
    MD5_Final(digest, &state);
    for ( i = 0; i < 16; ++i )
        sprintf(buffer+i*2, "%02X", digest[i]);
    buffer[32] = '\0';
    strcpy(ROM_SETTINGS.MD5, buffer);

    /* add some useful properties to ROM_PARAMS */
    const uint8_t country_code = ((const uint8_t*)&ROM_HEADER)[0x3e];
    ROM_PARAMS.systemtype = rom_country_code_to_system_type(country_code);

    memcpy(ROM_PARAMS.headername, ROM_HEADER.Name, 20);
    ROM_PARAMS.headername[20] = '\0';
    trim(ROM_PARAMS.headername); /* Remove trailing whitespace from ROM name. */

    rom_database_settings((const uint8_t*)&ROM_HEADER, &ROM_SETTINGS);
    rom_database_mister((const uint8_t*)mem_base_u32(g_mem_base, MM_CART_ROM), size, digest,
        &ROM_SETTINGS, &ROM_PARAMS.systemtype);
    if (arcade != ALECK64_NONE) {
        ROM_PARAMS.systemtype = SYSTEM_NTSC;
        ROM_SETTINGS.savetype = SAVETYPE_EEPROM_4K;
        ROM_SETTINGS.mempak = ROM_SETTINGS.rumble = ROM_SETTINGS.transferpak = ROM_SETTINGS.biopak = 0;
        core_log(CORE_LOG_INFO, "System: SETA Aleck64 (%s)", arcade == ALECK64_MAGICAL_TETRIS ? "E90" : "E92");
    }
    if (ROM_PARAMS.ique_entry) {
        ROM_PARAMS.systemtype = SYSTEM_NTSC;
#ifndef N64EMU_USF
        ique_default_saves(&ROM_PARAMS.ique_saves,
            ROM_SETTINGS.savetype == SAVETYPE_EEPROM_16K ? 0x800 : 0x200);
#endif
        core_log(CORE_LOG_INFO, "System: iQue Player (decrypted game)");
    }

    /* print out a bunch of info about the ROM */
    core_log(CORE_LOG_INFO, "Name: %s", ROM_PARAMS.headername);
    imagestring(imagetype, buffer);
    core_log(CORE_LOG_INFO, "MD5: %s", ROM_SETTINGS.MD5);
    core_log(CORE_LOG_INFO, "CRC: %08" PRIX32 " %08" PRIX32, tohl(ROM_HEADER.CRC1), tohl(ROM_HEADER.CRC2));
    core_log(CORE_LOG_INFO, "Imagetype: %s", buffer);
    core_log(CORE_LOG_INFO, "Rom size: %d bytes (or %d Mb or %d Megabits)", g_rom_size, g_rom_size/1024/1024, g_rom_size/1024/1024*8);
    core_log(CORE_LOG_VERBOSE, "ClockRate = %" PRIX32, tohl(ROM_HEADER.ClockRate));
    core_log(CORE_LOG_INFO, "Version: %" PRIX32, tohl(ROM_HEADER.Release));
    if(tohl(ROM_HEADER.Manufacturer_ID) == 'N')
        core_log(CORE_LOG_INFO, "Manufacturer: Nintendo");
    else
        core_log(CORE_LOG_INFO, "Manufacturer: %" PRIX32, tohl(ROM_HEADER.Manufacturer_ID));
    core_log(CORE_LOG_VERBOSE, "Cartridge_ID: %" PRIX16, ROM_HEADER.Cartridge_ID);
    countrycodestring(country_code, buffer);
    core_log(CORE_LOG_INFO, "Country: %s", buffer);
    core_log(CORE_LOG_VERBOSE, "PC = %" PRIX32, entry);
    core_log(CORE_LOG_VERBOSE, "Save type: %d", ROM_SETTINGS.savetype);

    return CORE_OK;
}

core_result open_rom(const unsigned char* romimage, unsigned int size, const char *path,
                     struct ique_load_context *ique)
{
#ifndef N64EMU_USF
    if (romimage && rom_is_archive(romimage, size)) {
        uint8_t *rom = NULL;
        size_t rom_size = 0;
        enum aleck64_game arcade = ALECK64_NONE;
        bool ique_app = false;
        if (!load_rom_archive(romimage, size, path, &rom, &rom_size, &arcade, &ique_app, ique)) {
            core_log(CORE_LOG_ERROR, "Open a ZIP or 7z archive containing one cartridge ROM, one iQue .cmd and its payload, or a complete Aleck64 set.");
            return CORE_INVALID_INPUT;
        }
        const core_result result = load_rom(rom, rom_size, arcade, ique_app);
        free(rom);
        return result;
    }
    return load_rom(romimage, size, ALECK64_NONE,
        rom_has_extension(path, ".app") || rom_has_extension(path, ".cmd"));
#else
    (void)path;
    (void)ique;
    return load_rom(romimage, size, ALECK64_NONE, false);
#endif
}

core_result close_rom(void)
{
    if (g_dev.r4300.jit) {
        uint64_t cache[2];
        r4300_jit_cache_stats(&g_dev.r4300, cache);
        core_log(CORE_LOG_INFO, "Cached CPU blocks: decoded=%" PRIu64 " restored=%" PRIu64,
            cache[0], cache[1]);
    }
#ifdef HAVE_N64EMUJIT
    if (g_dev.r4300.emumode == EMUMODE_DYNAREC) {
        uint64_t stats[4], optimized[2], code[3];
        r4300_jit_stats(&g_dev.r4300, stats);
        r4300_jit_optimization_stats(&g_dev.r4300, optimized);
        core_log(CORE_LOG_INFO, "n64emuJIT: blocks=%" PRIu64 " native=%" PRIu64
            " entries=%" PRIu64 " commits=%" PRIu64,
            stats[0], stats[1], stats[2], stats[3]);
        core_log(CORE_LOG_INFO, "n64emuJIT optimization: fast=%" PRIu64 " links=%" PRIu64 " direct=%" PRIu64,
            optimized[0], optimized[1], r4300_jit_direct_links(&g_dev.r4300));
        r4300_jit_code_stats(&g_dev.r4300, code);
        core_log(CORE_LOG_INFO, "n64emuJIT linkage: bytes=%" PRIu64 " relative_calls=%" PRIu64 " absolute_calls=%" PRIu64,
            code[0], code[1], code[2]);
    }
#endif
    r4300_jit_destroy(&g_dev.r4300);

    /* Clear Byte-swapped flag, since ROM is now deleted. */
    g_RomWordsLittleEndian = 0;
    ROM_PARAMS.aleck64 = ALECK64_NONE;
    ROM_PARAMS.ique_entry = 0;
    core_log(CORE_LOG_STATUS, "Rom closed.");

    return CORE_OK;
}

/********************************************************************************************/
/* ROM utility functions */

// Get the system type associated to a ROM country code.
static core_system_type rom_country_code_to_system_type(uint16_t country_code)
{
    switch (country_code & UINT16_C(0xFF))
    {
        // PAL codes
        case 0x44:
        case 0x46:
        case 0x48:
        case 0x49:
        case 0x4c:
        case 0x50:
        case 0x53:
        case 0x55:
        case 0x57:
        case 0x58:
        case 0x59:
        case 0x5a:
            return SYSTEM_PAL;

        // NTSC codes
        case 0x37:
        case 0x41:
        case 0x45:
        case 0x4a:
        default: // Fallback for unknown codes
            return SYSTEM_NTSC;
    }
}
