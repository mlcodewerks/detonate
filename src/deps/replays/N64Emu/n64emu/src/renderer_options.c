#include "renderer_options.h"
#ifndef N64EMU_USF
#include "device/aleck64.h"
#include "device/rcp/rdp/performance_cores.h"
#endif
#include <string.h>

struct renderer_settings renderer_settings;
#ifndef N64EMU_USF
#define ARCADE_OPTION "n64emu_aleck64_"
#define ARCADE_COINAGE "1 coin / 1 credit|1 coin / 2 credits|1 coin / 3 credits|1 coin / 4 credits|2 coins / 1 credit|3 coins / 1 credit|4 coins / 1 credit|5 coins / 1 credit"
#define ARCADE_DIFFICULTY "Normal|Easy|Hard|Hardest"
#define ARCADE_AUTOMATIC_LEVEL "Normal|Slow|Fast 1|Fast 2"
#define ARCADE_EXTEND "30,000,000|50,000,000|70,000,000|None"
#define ARCADE_SWITCH "disabled|enabled"
static struct retro_core_option_v2_category categories[] = {
    {"hacks", "Hacks", "Compatibility settings that can change game timing or behavior."},
    {"arcade", "Arcade", "SETA Aleck64 cabinet DIP switches. Available settings depend on the game."},
    {NULL, NULL, NULL}
};
#endif
/* Legacy options are supported by every libretro frontend; first value is default.
 * Renderer resources are latched at content load; shared VI controls update live. */
static const struct retro_variable options[] = {
#ifndef N64EMU_USF
    {"n64emu_cycle_timing", "Cycle timing (restart required); on|off"},
    {"n64emu_cpu_overclock", "CPU clock multiplier (restart required); 1x|2x|4x"},
    {"n64emu_ignore_tlb_exceptions", "Ignore TLB exceptions (restart required); disabled|enabled"},
    {"n64emu_disable_expansion_pak", "Disable Expansion Pak (restart required); disabled|enabled"},
    {"n64emu_rdp_scale", "RDP resolution scale (restart required); 1x|2x|4x"},
    {ARCADE_OPTION "test", "Arcade test mode; " ARCADE_SWITCH},
    {ARCADE_OPTION "coinage", "Arcade coinage; " ARCADE_COINAGE},
    {ARCADE_OPTION "difficulty", "Arcade difficulty; " ARCADE_DIFFICULTY},
    {ARCADE_OPTION "demo_sound", "Arcade demo sound (Star Soldier, Hi Pai); enabled|disabled"},
    {ARCADE_OPTION "players", "Starting ships (Star Soldier); 3|4|2|1"},
    {ARCADE_OPTION "auto_level", "Auto level (Star Soldier); " ARCADE_AUTOMATIC_LEVEL},
    {ARCADE_OPTION "joystick", "Joystick type (Star Soldier); 2D|3D"},
    {ARCADE_OPTION "extend", "Extra ship score (Star Soldier); " ARCADE_EXTEND},
    {ARCADE_OPTION "rapid", "Rapid fire (Star Soldier); " ARCADE_SWITCH},
    {ARCADE_OPTION "language", "Language (Star Soldier); English|Japanese"},
    {ARCADE_OPTION "lives", "Starting lives (Vivid Dolls); 4|3|2|1"},
    {ARCADE_OPTION "free_play", "Free play (Hi Pai); " ARCADE_SWITCH},
    {ARCADE_OPTION "kuitan", "Allow open tanyao (Hi Pai); " ARCADE_SWITCH},
    {ARCADE_OPTION "continue", "Allow continue (Hi Pai); " ARCADE_SWITCH},
#endif
    {"wtfn64_angrylion_deinterlace", "VI deinterlacing; weave|bob"},
    {"wtfn64_vi_filter", "VI filtering; enabled|disabled"},
    {"wtfn64_vi_dedither", "VI dedithering; enabled|disabled"},
    {"wtfn64_vi_blur", "VI divot filter; enabled|disabled"},
    {"wtfn64_crop_overscan", "Crop overscan; enabled|disabled"},
    {"mupen64plus-pak1", "Player 1 controller pak; memory|none|rumble|transfer"},
    {"mupen64plus-pak2", "Player 2 controller pak; none|memory|rumble|transfer"},
    {"mupen64plus-pak3", "Player 3 controller pak; none|memory|rumble|transfer"},
    {"mupen64plus-pak4", "Player 4 controller pak; none|memory|rumble|transfer"},

    {NULL, NULL}
};

static unsigned rendering_thread_count(void)
{
#ifdef N64EMU_USF
    return 1; /* Audio-only builds do not contain renderer topology support. */
#else
    unsigned cores = performance_cores_count();
    return cores > 6 ? 6 : cores ? cores : 1;
#endif
}

void renderer_register_options(retro_environment_t environment)
{
    static struct retro_core_option_v2_definition definitions[64];
    static struct retro_core_option_definition legacy_definitions[64];
    static char descriptions[64][160], values[64][256];
    unsigned version = 0, i;
    environment(RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION, &version);
    if (version >= 1) {
        memset(definitions, 0, sizeof(definitions));
        memset(legacy_definitions, 0, sizeof(legacy_definitions));
        for (i = 0; options[i].key && i < 63; ++i) {
            struct retro_core_option_v2_definition *d = &definitions[i];
            const char *separator = strchr(options[i].value, ';');
            size_t n = (size_t)(separator - options[i].value);
            unsigned j = 0;
            char *p, *next;
            memcpy(descriptions[i], options[i].value, n);
            descriptions[i][n] = 0;
            strcpy(values[i], separator + 2);
            d->key = options[i].key;
            d->desc = descriptions[i];
            d->info = strstr(d->desc, "(restart required)") ?
                "Changes take effect when content is restarted." :
                "Changes take effect while content is running.";
            if (!strcmp(d->key, "n64emu_cycle_timing")) {
                d->desc = "Cycle Timing";
                d->info = "Enabled models CPU caches and pipeline interlocks. Disabled uses cacheless CPU RAM "
                          "timing and may skip disabled floating-point inexact-status reporting. Both retain "
                          "RCP timing, arithmetic results and enabled exceptions. Close and reopen content "
                          "to apply this setting.";
            }
            if (!strcmp(d->key, "n64emu_cpu_overclock")) {
                d->info = "Run more emulated CPU cycles per system tick. 1x is stock. Higher multipliers can change game behavior. Save states require the same multiplier. Restart content after changing this option.";
                d->category_key = "hacks";
            }
            if (!strcmp(d->key, "n64emu_ignore_tlb_exceptions")) {
                d->info = "Suppress the CPU's TLB miss, invalid-entry and write-protection exceptions. Faulting accesses are skipped. Some ROM hacks rely on this behavior.";
                d->category_key = "hacks";
            }
            if (!strcmp(d->key, "n64emu_disable_expansion_pak")) {
                d->info = "Boot with a Jumper Pak and 4 MiB of RDRAM. Some games require 8 MiB. Save states require the same memory size.";
                d->category_key = "hacks";
            }
            if (!strcmp(d->key, "n64emu_rdp_scale"))
                d->category_key = "hacks";
#ifndef N64EMU_USF
            if (!strncmp(d->key, ARCADE_OPTION, sizeof(ARCADE_OPTION) - 1))
                d->category_key = "arcade";
#endif
            if (!strcmp(d->key, "wtfn64_vi_filter") || !strcmp(d->key, "wtfn64_vi_dedither") ||
                !strcmp(d->key, "wtfn64_vi_blur"))
                d->info = "Applies immediately to SoftRDP.";
            if (strstr(d->key, "-pak")) {
                d->info = "Swap this controller's accessory while playing. Memory Pak saves are retained when removed. Rumble Pak vibrates supported controllers.";
            }
            p = values[i];
            do {
                next = strchr(p, '|');
                if (next) *next++ = 0;
                d->values[j++].value = p;
                if (strstr(d->key, "-pak"))
                    d->values[j - 1].label = !strcmp(p, "memory") ? "Memory Pak" :
                        !strcmp(p, "rumble") ? "Rumble Pak" :
                        !strcmp(p, "transfer") ? "Transfer Pak" : "None";
                else if (!strcmp(d->key, "n64emu_cycle_timing"))
                    d->values[j - 1].label = !strcmp(p, "on") ? "Enabled" : "Disabled";
                p = next;
            } while (p && j < RETRO_NUM_CORE_OPTION_VALUES_MAX - 1);
            d->default_value = d->values[0].value;
            legacy_definitions[i].key = d->key;
            legacy_definitions[i].desc = d->desc;
            legacy_definitions[i].info = d->info;
            memcpy(legacy_definitions[i].values, d->values, sizeof(d->values));
            legacy_definitions[i].default_value = d->default_value;
        }
        if (version >= 2) {
#ifdef N64EMU_USF
            struct retro_core_options_v2 v2 = {NULL, definitions};
#else
            struct retro_core_options_v2 v2 = {categories, definitions};
#endif
            /* SET_CORE_OPTIONS_V2 returns category support, not registration success. */
            environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2, &v2);
        } else environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS, legacy_definitions);
        return;
    }
    environment(RETRO_ENVIRONMENT_SET_VARIABLES, (void *)options);
}
static const char *value(retro_environment_t environment, const char *key, const char *fallback)
{
    struct retro_variable var = {key, NULL};
    return environment(RETRO_ENVIRONMENT_GET_VARIABLE, &var) && var.value ? var.value : fallback;
}
enum controller_pak_option controller_read_pak_option(retro_environment_t env, unsigned port)
{
    static const char *keys[] = {"mupen64plus-pak1", "mupen64plus-pak2",
        "mupen64plus-pak3", "mupen64plus-pak4"};
    if (port >= 4) return CONTROLLER_PAK_NONE;
    enum controller_pak_option fallback = port == 0 ? CONTROLLER_PAK_MEMORY : CONTROLLER_PAK_NONE;
    const char *v = value(env, keys[port], port == 0 ? "memory" : "none");
    if (!strcmp(v, "memory")) return CONTROLLER_PAK_MEMORY;
    if (!strcmp(v, "rumble")) return CONTROLLER_PAK_RUMBLE;
    if (!strcmp(v, "transfer")) return CONTROLLER_PAK_TRANSFER;
    if (!strcmp(v, "none")) return CONTROLLER_PAK_NONE;
    return fallback;
}
static bool toggle(retro_environment_t env, const char *key, bool fallback)
{
    const char *v = value(env, key, fallback ? "enabled" : "disabled");
    return !strcmp(v, "enabled") ? true : !strcmp(v, "disabled") ? false : fallback;
}

#ifndef N64EMU_USF
struct arcade_dip_field {
    const char *key;
    unsigned shift, mask;
    uint8_t encoding[8];
};

static unsigned arcade_option_index(retro_environment_t env, const char *key)
{
    const char *selected = value(env, key, "");
    for (unsigned i = 0; options[i].key; ++i) {
        if (strcmp(key, options[i].key)) continue;
        const char *choice = strchr(options[i].value, ';') + 2;
        for (unsigned index = 0; index < 8; ++index) {
            const char *end = strchr(choice, '|');
            const size_t length = end ? (size_t)(end - choice) : strlen(choice);
            if (strncmp(selected, choice, length) == 0 && selected[length] == 0)
                return index;
            if (!end) break;
            choice = end + 1;
        }
        break;
    }
    return 0;
}

void arcade_read_options(retro_environment_t env, struct aleck64 *board)
{
    static const struct arcade_dip_field star_soldier[] = {
        {ARCADE_OPTION "coinage",     24, 7, {7, 6, 5, 4, 3, 2, 1, 0}},
        {ARCADE_OPTION "players",    27, 3, {3, 2, 1, 0}},
        {ARCADE_OPTION "auto_level", 29, 3, {3, 2, 1, 0}},
        {ARCADE_OPTION "joystick",   31, 1, {0, 1}},
        {ARCADE_OPTION "difficulty", 16, 3, {3, 2, 1, 0}},
        {ARCADE_OPTION "extend",     18, 3, {3, 2, 1, 0}},
        {ARCADE_OPTION "rapid",      20, 1, {0, 1}},
        {ARCADE_OPTION "demo_sound", 21, 1, {0, 1}},
        {ARCADE_OPTION "language",   22, 1, {1, 0}},
        {NULL}
    };
    static const struct arcade_dip_field vivid_dolls[] = {
        {ARCADE_OPTION "coinage",    24, 7, {7, 3, 5, 1, 6, 2, 4, 0}},
        {ARCADE_OPTION "difficulty", 16, 3, {3, 2, 1, 0}},
        {ARCADE_OPTION "lives",      18, 3, {3, 2, 1, 0}},
        {NULL}
    };
    static const struct arcade_dip_field hi_pai[] = {
        {ARCADE_OPTION "coinage",    24, 7, {7, 3, 5, 4, 6, 2, 1, 0}},
        {ARCADE_OPTION "free_play",  31, 1, {1, 0}},
        {ARCADE_OPTION "difficulty", 16, 7, {7, 4, 2, 0}},
        {ARCADE_OPTION "kuitan",     19, 1, {0, 1}},
        {ARCADE_OPTION "continue",   20, 1, {0, 1}},
        {ARCADE_OPTION "demo_sound", 21, 1, {0, 1}},
        {NULL}
    };
    if (board->game == ALECK64_NONE) return;
    const struct arcade_dip_field *fields = NULL;
    switch (board->game) {
    case ALECK64_STAR_SOLDIER: fields = star_soldier; break;
    case ALECK64_VIVID_DOLLS: fields = vivid_dolls; break;
    case ALECK64_HI_PAI:
    case ALECK64_HI_PAI_2: fields = hi_pai; break;
    default: break;
    }
    uint32_t dips = 0xffff0000;
    for (const struct arcade_dip_field *f = fields; f && f->key; ++f) {
        const unsigned index = arcade_option_index(env, f->key);
        dips = (dips & ~(f->mask << f->shift)) | ((uint32_t)f->encoding[index] << f->shift);
    }
    if (toggle(env, ARCADE_OPTION "test", false)) dips &= ~aleck64_test_dip(board->game);
    board->dip_switches = dips;
}
#endif

void renderer_read_options(retro_environment_t env)
{
    struct renderer_settings *s = &renderer_settings;
    memset(s, 0, sizeof(*s));
#ifdef N64EMU_USF
    /* USF snapshots retain the ripper's legacy instruction clock. */
    s->per_cycle_timing = false;
    s->component_timing = false;
    s->upscale = 1;
#else
    /* Explicit opt-in; obsolete/invalid settings leave Accurate enabled. */
    const bool disable_cache_timing = !strcmp(value(env, "n64emu_cycle_timing", "on"), "off");
    const char *overclock = value(env, "n64emu_cpu_overclock", "1x");
    const char *scale = value(env, "n64emu_rdp_scale", "1x");
    s->per_cycle_timing = !disable_cache_timing;
    s->cpu_overclock_shift = !strcmp(overclock, "2x") ? 1 : !strcmp(overclock, "4x") ? 2 : 0;
    s->ignore_tlb_exceptions = toggle(env, "n64emu_ignore_tlb_exceptions", false);
    s->disable_expansion_pak = toggle(env, "n64emu_disable_expansion_pak", false);
    s->relaxed_fp_status = N64EMU_RELAXED_FP_STATUS_AVAILABLE && disable_cache_timing;
    s->component_timing = true;
    s->upscale = !strcmp(scale, "4x") ? 4 : !strcmp(scale, "2x") ? 2 : 1;
#endif
    s->threads = rendering_thread_count();
    renderer_read_live_options(env);
}

void renderer_read_live_options(retro_environment_t env)
{
    struct renderer_settings *s = &renderer_settings;
    s->native_lod = true;
    s->vi_filter = toggle(env, "wtfn64_vi_filter", true);
    s->dedither = toggle(env, "wtfn64_vi_dedither", true);
    s->blur = toggle(env, "wtfn64_vi_blur", true);
    s->overscan = toggle(env, "wtfn64_crop_overscan", false);
    s->bob = strcmp(value(env, "wtfn64_angrylion_deinterlace", "weave"), "bob") == 0;
}
