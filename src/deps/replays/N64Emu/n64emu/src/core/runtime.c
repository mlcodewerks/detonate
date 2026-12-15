#include "core/runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <compat/strl.h>

#include "libretro.h"
#include "libretro_private.h"
#include "core/audio.h"
#include "core/lifecycle.h"
#include "core/file.h"
#include "core/input.h"
#include "core/cheats.h"
#ifndef N64EMU_USF
#include "device/ique.h"
#include "main/aleck64_rom.h"
#include "main/ique_cmd.h"
#endif

#include "core/frontend.h"
#include "device/rcp/rdp/softrdp/softrdp_video.h"
#include "renderer_options.h"
#include "device/rcp/rdp/performance_cores.h"

#ifdef HAVE_LIBNX
#include <switch.h>
#endif



#include "core/types.h"
#include "device/r4300/r4300_core.h"
#include "device/memory.h"
#include "main/main.h"
#include "main/savestates.h"
#include "core/log.h"

#include "main/util.h"



#include "main/rom.h"
#include "core/backend.h"
#include "device/rcp/rcp.h"
#include "device/pif.h"
#include "libretro_memory.h"

#ifndef PRESCALE_WIDTH
#define PRESCALE_WIDTH 640
#endif

#ifndef PRESCALE_HEIGHT
#define PRESCALE_HEIGHT 625
#endif

#define PATH_SIZE 2048

struct retro_perf_callback perf_cb;
retro_get_cpu_features_t perf_get_cpu_features_cb = NULL;

static void quiet_log(enum retro_log_level level, const char *format, ...)
{ (void)level; (void)format; }
retro_log_printf_t log_cb = quiet_log;
retro_video_refresh_t video_cb = NULL;
retro_input_poll_t poll_cb = NULL;
retro_input_state_t input_cb = NULL;
retro_audio_sample_batch_t audio_batch_cb = NULL;
#if defined(M64P_AUDIO_SYNC_TRACE) && defined(_WIN32)
#include "../../benchmarks/audio_sync_trace.h"
#else
#define sync_open() ((void)0)
#define sync_close() ((void)0)
#define sync_begin() ((void)0)
#define sync_end() ((void)0)
#endif
retro_environment_t environ_cb = NULL;

struct retro_rumble_interface rumble;

save_memory_data saved_memory;

static bool emu_initialized = false;
static unsigned audio_buffer_size = 2048;

static unsigned retro_filtering = 0;
static bool first_context_reset = false;
static bool initializing = true;
static bool load_game_successful = false;
static double frontend_refresh_rate;
static bool renderer_open = false;
bool libretro_swap_buffer;

float retro_screen_aspect = 4.0 / 3.0;


// 64DD globals
char *retro_dd_path_img = NULL;
char *retro_dd_path_rom = NULL;

// Other Subsystems
char *retro_transferpak_rom_path = NULL;
char *retro_transferpak_ram_path = NULL;

uint32_t EnableFrameDuping = 1;
uint32_t EnableOverscan = 0;
uint32_t AspectRatio = 1;
uint32_t EnableFullspeed = 0;
uint32_t IgnoreTLBExceptions = 0;

extern struct device g_dev;
extern unsigned int r4300_emumode;


int pad_pak_types[4];
int pad_present[4] = {1, 1, 1, 1};



extern core_rom_header ROM_HEADER;
void update_variables(bool startup);
extern void deinit_audio_libretro(void);
extern void init_audio_libretro(unsigned max_audio_frames);
extern void audio_end_frame_libretro(double seconds);

static void setup_variables(void)
{
    renderer_register_options(environ_cb);

    static const struct retro_controller_description port[] = {
        {"Controller", RETRO_DEVICE_JOYPAD}};

    static const struct retro_controller_info ports[] = {
        {port, 1},
        {port, 1},
        {0, 0}};

    //environ_cb(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void *)ports);
}

static void cleanup_global_paths()
{
    // Ensure potential leftovers are cleaned up
    if (retro_dd_path_img)
    {
        free(retro_dd_path_img);
        retro_dd_path_img = NULL;
    }

    if (retro_dd_path_rom)
    {
        free(retro_dd_path_rom);
        retro_dd_path_rom = NULL;
    }

    if (retro_transferpak_rom_path)
    {
        free(retro_transferpak_rom_path);
        retro_transferpak_rom_path = NULL;
    }

    if (retro_transferpak_ram_path)
    {
        free(retro_transferpak_ram_path);
        retro_transferpak_ram_path = NULL;
    }
}



static void emu_step_initialize(void)
{
    if (emu_initialized)
        return;
    update_variables(true);
    emu_initialized = true;
    core_bind_backends();
}

#ifdef N64EMU_USF
void main_prerun(void);
int n64emu_usf_prepare(void)
{
    if (!load_game_successful) return 0;
    emu_step_initialize();
    if (initializing) { main_prerun(); initializing = false; }
    return g_EmulatorRunning;
}
void n64emu_usf_step(void)
{
    main_run();
    ai_flush_samples(&g_dev.ai);
}
#endif

#ifndef N64EMU_USF
static void apply_boot_cheats(struct device *dev) { cheats_apply(dev, true); }
#endif

void run_emulation_frame()
{
    if (initializing)
    {
        extern void main_prerun(void);
        main_prerun();
        initializing = false;
#ifndef N64EMU_USF
        arcade_read_options(environ_cb, &g_dev.aleck64);
        g_dev.on_boot = apply_boot_cheats;
        apply_boot_cheats(&g_dev);
#endif
    }
    main_run();
}

const char *retro_get_system_directory(void)
{
    const char *dir = NULL;
    environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &dir);

    return dir ? dir : ".";
}

void core_runtime_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void core_runtime_set_audio_sample(retro_audio_sample_t cb) {}
void core_runtime_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
#if defined(M64P_AUDIO_SYNC_TRACE) && defined(_WIN32)
    sync_frontend = cb;
    audio_batch_cb = sync_audio;
#else
    audio_batch_cb = cb;
#endif
}
void core_runtime_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
void core_runtime_set_input_state(retro_input_state_t cb) { input_cb = cb; }

/* DD IPL dumps use a different boot signature from cartridge ROMs. */
static int dd_ipl_signature(const void *data, size_t size)
{
    const unsigned char *p = (const unsigned char *)data;
    if (!p || size < 4) return 0;
    return (p[0]==0x80 && p[1]==0x27 && p[2]==0x07 && p[3]==0x40) ||
           (p[0]==0x27 && p[1]==0x80 && p[2]==0x40 && p[3]==0x07) ||
           (p[0]==0x40 && p[1]==0x07 && p[2]==0x27 && p[3]==0x80);
}

static int dd_ipl_valid(const void *data, size_t size)
{
    return size >= 0x1000 && size <= 0x400000 && !(size & 3) &&
           dd_ipl_signature(data, size);
}

bool core_runtime_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info)
{
    size_t outSize = 0;
    bool result = false;
    void *gameBuffer = NULL;

    if (load_game_successful) return false;
    cleanup_global_paths();

    switch (game_type)
    {
    case RETRO_GAME_TYPE_DD:
    {
        struct retro_game_info ipl = {0};
        const char *content_path = NULL;
        void *bios_buffer = NULL;
        size_t bios_size = 0;
        int need_default = 1;
        if (!info || (num_info != 1 && num_info != 2) || !info[0].path)
            return false;
        retro_dd_path_img = strdup(info[0].path);
        if (!retro_dd_path_img) return false;
        if (num_info == 2) {
            result = info[1].path && load_file(info[1].path, &gameBuffer, &outSize) == file_ok;
            if (!result) { cleanup_global_paths(); break; }
            content_path = info[1].path;
            if (dd_ipl_signature(gameBuffer, outSize)) {
                if (!dd_ipl_valid(gameBuffer, outSize)) {
                    free(gameBuffer); gameBuffer = NULL;
                    result = false; cleanup_global_paths(); break;
                }
                /* Retain the explicit-IPL form as well as Disk + Cartridge. */
                retro_dd_path_rom = strdup(info[1].path);
                result = retro_dd_path_rom != NULL;
                need_default = 0;
            }
        }
        if (need_default) {
            /* A disk alone has no info[1]; a companion cartridge is not an
             * IPL. Resolve the BIOS separately in the system directory. */
            static const char *const names[] = {"IPL.n64", "64DD_IPL.bin"};
            const char *directory = NULL;
            unsigned i;
            result = false;
            environ_cb(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &directory);
            if (!directory || !*directory) directory = ".";
            for (i = 0; i < sizeof(names)/sizeof(names[0]); ++i) {
                size_t bytes = strlen(directory) + strlen(names[i]) + 2;
                retro_dd_path_rom = malloc(bytes);
                if (!retro_dd_path_rom) break;
                snprintf(retro_dd_path_rom, bytes, "%s/%s", directory, names[i]);
                result = load_file(retro_dd_path_rom, &bios_buffer, &bios_size) == file_ok;
                result = result && dd_ipl_valid(bios_buffer, bios_size);
                if (result) break;
                free(bios_buffer); bios_buffer = NULL; bios_size = 0;
                free(retro_dd_path_rom); retro_dd_path_rom = NULL;
            }
        }
        if (result) {
            if (!gameBuffer) {
                gameBuffer = bios_buffer; bios_buffer = NULL;
                outSize = bios_size; content_path = retro_dd_path_rom;
            }
            ipl.path = content_path;
            ipl.data = gameBuffer;
            ipl.size = outSize;
            result = core_runtime_load_game(&ipl);
        }
        free(gameBuffer); gameBuffer = NULL; free(bios_buffer);
        if (!result) cleanup_global_paths();
        break;
    }
    case RETRO_GAME_TYPE_TRANSFERPAK:
        if (num_info == 3)
        {
            retro_transferpak_ram_path = strdup(info[0].path);
            retro_transferpak_rom_path = strdup(info[1].path);
        }
        else
        {
            return false;
        }

        log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[0].path);
        log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[1].path);
        log_cb(RETRO_LOG_INFO, "Loading %s...\n", info[2].path);
        result = load_file(info[2].path, &gameBuffer, &outSize) == file_ok;
        if (result)
        {
            memcpy(&info[2].data, &gameBuffer, sizeof(void *));
            memcpy(&info[2].size, &outSize, sizeof(size_t));
            result = result && core_runtime_load_game(&info[2]);
            if (gameBuffer)
            {
                free(gameBuffer);
                gameBuffer = NULL;
                // To prevent potential double free // TODO: revisit later
                memcpy(&info[2].data, &gameBuffer, sizeof(void *));
            }
        }
        break;
    default:
        return false;
    }

    return result;
}

void core_runtime_set_environment(retro_environment_t cb)
{
    environ_cb = cb;

    static const struct retro_subsystem_memory_info memory_info_dd[] = {
        {"srm", RETRO_MEMORY_DD},
        {}};

    static const struct retro_subsystem_memory_info memory_info_transferpak[] = {
        {"srm", RETRO_MEMORY_TRANSFERPAK},
        {}};

    static const struct retro_subsystem_rom_info dd_roms[] = {
        {"Disk", "ndd", true, false, true, memory_info_dd, 1},
        {"Cartridge", "n64|v64|z64|bin|u1", true, false, true, NULL, 0},
        {}};

    static const struct retro_subsystem_rom_info transferpak_roms[] = {
        {"Gameboy RAM", "ram|sav", true, false, true, NULL, 0},
        {"Gameboy ROM", "rom|gb|gbc", true, false, true, NULL, 0},
        {"Cartridge", "n64|v64|z64|bin|u1", true, false, true, memory_info_transferpak, 1},
        {}};

    static const struct retro_subsystem_info subsystems[] = {
        {"N64 Disk Drive", "ndd", dd_roms, 2, RETRO_GAME_TYPE_DD},
        {"N64 Transferpak", "gb", transferpak_roms, 3, RETRO_GAME_TYPE_TRANSFERPAK},
        {}};

    environ_cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void *)subsystems);

#ifndef N64EMU_USF
    /* Open the container through VFS so frontends that normally load
     * compressed members into memory can hand us the whole Aleck64 set. */
    static const struct retro_system_content_info_override content_overrides[] = {
        {"zip|7z|cmd", true, false},
        {NULL, false, false}
    };
    environ_cb(RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE, (void *)content_overrides);
#endif
    setup_variables();
}

void core_runtime_get_system_info(struct retro_system_info *info)
{
    info->library_name = "n64emu";
    info->library_version = N64EMU_VERSION;
#ifdef N64EMU_USF
    info->valid_extensions = "n64|v64|z64|bin|u1";
#else
    info->valid_extensions = "n64|v64|z64|bin|u1|u2|u3|u4|app|cmd|zip|7z";
#endif
    info->need_fullpath = false;
#ifdef N64EMU_USF
    info->block_extract = false;
#else
    info->block_extract = true;
#endif
}

void core_runtime_get_system_av_info(struct retro_system_av_info *info)
{
    info->geometry.base_width = 640;
    info->geometry.base_height = 480;
    info->geometry.max_width = 640 * (renderer_settings.upscale ? renderer_settings.upscale : 1);
    info->geometry.max_height = 625 * (renderer_settings.upscale ? renderer_settings.upscale : 1);
    info->geometry.aspect_ratio = 640.0 / 480.0;
    info->timing.fps = frontend_refresh_rate > 0.0 ? frontend_refresh_rate :
        vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype);
    info->timing.sample_rate = 44100.0;
}

unsigned core_runtime_get_region(void)
{
    return ((ROM_PARAMS.systemtype == SYSTEM_PAL) ? RETRO_REGION_PAL : RETRO_REGION_NTSC);
}



void core_runtime_init(void)
{
    core_file_init(environ_cb);
    struct retro_log_callback log;
    unsigned colorMode = RETRO_PIXEL_FORMAT_XRGB8888;

    if (environ_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log))
        log_cb = log.log;
    else
        log_cb = quiet_log;

    if (environ_cb(RETRO_ENVIRONMENT_GET_PERF_INTERFACE, &perf_cb))
        perf_get_cpu_features_cb = perf_cb.get_cpu_features;
    else
        perf_get_cpu_features_cb = NULL;

    environ_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &colorMode);
    rumble.set_rumble_state = NULL;
    if (!environ_cb(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble))
        rumble.set_rumble_state = NULL;



    initializing = true;
}

void core_runtime_deinit(void)
{
    // Prevent yield to game_thread on unsuccessful context request
    if (load_game_successful)
        core_runtime_unload_game();
    rumble.set_rumble_state = NULL;

    deinit_audio_libretro();

    if (perf_cb.perf_log)
        perf_cb.perf_log();



}

static void update_controllers(void)
{
    for (unsigned port = 0; port < 4; ++port) {
        enum controller_pak_option selected = controller_read_pak_option(environ_cb, port);
        int pak = selected == CONTROLLER_PAK_MEMORY ? ACCESSORY_MEMPAK :
            selected == CONTROLLER_PAK_RUMBLE ? ACCESSORY_RUMBLE_PAK :
            selected == CONTROLLER_PAK_TRANSFER ? ACCESSORY_TRANSFER_PAK : ACCESSORY_NONE;
        if (pad_pak_types[port] == pak) continue;
        pad_pak_types[port] = pak;
        Controls[port].accessory = pak;
        main_request_accessory(port);
    }
}

static char *find_sidecar(const char *path, const char *suffix)
{
    if (!path || strlen(path) > SIZE_MAX - strlen(suffix) - 1) return NULL;
    size_t size = strlen(path) + strlen(suffix) + 1;
    char *result = malloc(size);
    if (!result) return NULL;
    snprintf(result, size, "%s%s", path, suffix);
    core_file *file = core_file_open(result, "rb");
    if (!file) { free(result); return NULL; }
    core_file_close(file);
    return result;
}

#ifndef N64EMU_USF
static bool load_archive_parent(const char *path, void **data, size_t *size)
{
    const char *separator = rom_archive_separator(path);
    if (!separator) return false;
    const size_t length = (size_t)(separator - path);
    char *archive_path = malloc(length + 1);
    if (!archive_path) return false;
    memcpy(archive_path, path, length);
    archive_path[length] = 0;
    const bool loaded = load_file(archive_path, data, size) == file_ok;
    free(archive_path);
    if (loaded && *size <= UINT32_MAX && rom_is_archive(*data, *size)) return true;
    free(*data);
    *data = NULL;
    return false;
}
#endif

static void format_saved_memory(void)
{
    format_sram(saved_memory.sram);
    format_eeprom(saved_memory.eeprom, EEPROM_MAX_SIZE);
    format_flashram(saved_memory.flashram);
    format_mempak(saved_memory.mempack + 0 * MEMPAK_SIZE);
    format_mempak(saved_memory.mempack + 1 * MEMPAK_SIZE);
    format_mempak(saved_memory.mempack + 2 * MEMPAK_SIZE);
    format_mempak(saved_memory.mempack + 3 * MEMPAK_SIZE);
}



bool core_runtime_load_game(const struct retro_game_info *game)
{
    return core_runtime_load_game_with_ique_keys(game, NULL);
}

bool core_runtime_load_game_with_ique_keys(const struct retro_game_info *game, const char *key_directory)
{
    if (!game || load_game_successful) return false;
#ifdef N64EMU_USF
    (void)key_directory;
    struct ique_load_context *ique = NULL;
#else
    struct ique_load_context ique_context = {
        .system_dir = retro_get_system_directory(), .key_directory = key_directory
    };
    struct ique_load_context *ique = &ique_context;
#endif
    const void *content_data = game->data;
    size_t content_size = game->size;
    void *file_data = NULL;
    renderer_read_options(environ_cb);
#ifndef N64EMU_USF
    if (log_cb)
        log_cb(RETRO_LOG_INFO, "Renderer: SoftRDP (%s), upscale %ux, automatic performance-core affinity.\n",
                softrdp_simd_name(), renderer_settings.upscale);
#endif
    performance_cores_init();
    performance_cores_set_enabled(true);
    initializing = true;

    // Workaround for broken subsystem on static platforms
    if (!retro_dd_path_img) retro_dd_path_img = find_sidecar(game->path, ".ndd");
    if (!retro_transferpak_rom_path) retro_transferpak_rom_path = find_sidecar(game->path, ".gb");
    if (retro_transferpak_rom_path && !retro_transferpak_ram_path)
        retro_transferpak_ram_path = find_sidecar(game->path, ".sav");

    // Init default vals
    load_game_successful = false;


    if (game->size > UINT32_MAX) goto load_failed;
    bool load_from_path = !content_data;
#ifndef N64EMU_USF
    const bool open_cmd = rom_has_extension(game->path, ".cmd") && !rom_archive_separator(game->path);
    if (open_cmd) load_from_path = false;
#endif
    if (load_from_path) {
        if (!game->path) goto load_failed;
        file_status_t status = load_file(game->path, &file_data, &content_size);
        if (status != file_ok
#ifndef N64EMU_USF
            && (status != file_open_error || !load_archive_parent(game->path, &file_data, &content_size))
#endif
        ) goto load_failed;
        if (content_size > UINT32_MAX) goto load_failed;
        content_data = file_data;
    }
#ifndef N64EMU_USF
    else if (!open_cmd && !rom_is_archive(content_data, content_size)) {
        size_t archive_size;
        if (load_archive_parent(game->path, &file_data, &archive_size)) {
            content_size = archive_size;
            content_data = file_data;
        }
    }
    if ((open_cmd || rom_has_extension(game->path, ".app")) && !rom_is_archive(content_data, content_size) &&
        !ique_load_content(game->path, &content_data, &content_size, &file_data, ique))
        goto load_failed;
#endif

    /* Loading is synchronous and open_rom copies into core-owned storage.
     * Borrow frontend data during this call, avoiding an extra full ROM copy. */
    bool loaded = core_open_content(content_data, (uint32_t)content_size, game->path, ique);
    free(file_data); file_data = NULL;
    if (!loaded) {
        if (log_cb) log_cb(RETRO_LOG_ERROR, "Failed to load content.\n");
        goto load_failed;
    }
#ifndef N64EMU_USF
    if (ique->has_cmd) {
        if (!ROM_PARAMS.ique_entry) {
            core_log(CORE_LOG_ERROR, "iQue .cmd does not describe an iQue game image.");
            goto load_failed;
        }
        const uint32_t boot_limit = ROM_PARAMS.ique_entry +
            (g_rom_size - 0x1000 < 0x100000 ? g_rom_size - 0x1000 : 0x100000);
        for (unsigned i = 0; i < IQUE_SAVE_COUNT; ++i) {
            const struct ique_save_region *region = &ique->saves.regions[i];
            if (region->size && region->address < boot_limit) {
                core_log(CORE_LOG_ERROR, "iQue .cmd save region overlaps the game boot segment.");
                goto load_failed;
            }
        }
        ROM_PARAMS.ique_saves = ique->saves;
    }
#endif
    if (log_cb)
        log_cb(RETRO_LOG_INFO, "Timing: %s.\n", renderer_settings.per_cycle_timing ?
                "Accurate" : renderer_settings.relaxed_fp_status ?
                "Off (cacheless CPU RAM timing, relaxed FP inexact status)" : "Off (cacheless CPU RAM timing)");
    format_saved_memory();
    deinit_audio_libretro();
    init_audio_libretro(audio_buffer_size);
    sync_open();
    emu_step_initialize();
    if (ROM_PARAMS.aleck64 != ALECK64_NONE) core_input_describe(ROM_PARAMS.aleck64);

    frontend_refresh_rate = vi_expected_refresh_rate_from_tv_standard(ROM_PARAMS.systemtype);
    load_game_successful = true;
#ifndef N64EMU_USF
    /* Frontends can inspect RDRAM before device power-on in the first frame. */
    memset(core_runtime_get_memory_data(RETRO_MEMORY_SYSTEM_RAM), 0,
           core_runtime_get_memory_size(RETRO_MEMORY_SYSTEM_RAM));
#endif
    return true;
load_failed:
    free(file_data);
    core_close_content();
    cleanup_global_paths();
    return false;
}

void core_runtime_unload_game(void)
{
    sync_close();
    core_runtime_cheat_reset();

    /* Release backends and decoded CPU code before unmapping guest memory. */
    core_close_content();
    rdp_counters_reset(&g_dev.dp.counters);


    cleanup_global_paths();

    emu_initialized = false;
    load_game_successful = false;
    initializing = true;
    frontend_refresh_rate = 0.0;
}

void update_variables(bool startup)
{
    if (startup)
    {

        EnableFrameDuping = 1;
        EnableFullspeed = 0;
        r4300_emumode = EMUMODE_DYNAREC;
        retro_screen_aspect = 4.0 / 3.0;
        AspectRatio = 1; // Aspect::a43
        EnableOverscan = 0;
        IgnoreTLBExceptions = renderer_settings.ignore_tlb_exceptions ? TLB_EXCEPTIONS_IGNORE_ALL : 1;
        update_controllers();
    }
    else
    {
        renderer_read_live_options(environ_cb);
#ifndef N64EMU_USF
        arcade_read_options(environ_cb, &g_dev.aleck64);
#endif
        if (renderer_open)
        {
            n64video_set_vi_options(renderer_settings.vi_filter, renderer_settings.dedither,
                    renderer_settings.blur, renderer_settings.overscan, renderer_settings.bob);
            n64video_set_native_lod(renderer_settings.native_lod);
        }
    }
}

void core_runtime_run(void)
{
    if (!load_game_successful) return;
    libretro_swap_buffer = false;
    static bool updated = false;

    if (environ_cb(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated)
    {
        update_variables(false);
        update_controllers();
    }

    struct performance_affinity emulation_affinity;
    performance_emulation_enter(&emulation_affinity);
    sync_begin();
    const bool first_frame = initializing;
    const int64_t audio_start_clock = g_dev.r4300.cp0.count_clock;
    run_emulation_frame();
#ifndef N64EMU_USF
    if (ROM_PARAMS.aleck64 == ALECK64_NONE && input_cb && cheats_use_button() &&
        input_cb(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3))
        cheats_press_button();
    cheats_apply(&g_dev, false);
    if (ROM_PARAMS.ique_entry) ique_sync_save(&g_dev.r4300, &ROM_PARAMS.ique_saves);
#endif
    /* The frontend must pace these same guest fields, rather than advancing
     * a nominal 60/50 fields per wall-clock second for every VI mode. */
    const double refresh_rate = vi_actual_refresh_rate(&g_dev.vi);
    if (refresh_rate > 0.0 &&
        (refresh_rate - frontend_refresh_rate > 0.000001 ||
         frontend_refresh_rate - refresh_rate > 0.000001))
    {
        struct retro_system_av_info info;
        frontend_refresh_rate = refresh_rate;
        core_runtime_get_system_av_info(&info);
        environ_cb(RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO, &info);
    }
    ai_flush_samples(&g_dev.ai);
    /* DMA samples follow the guest oscillator, including fractional fields
     * and CPU service latency. A fixed 1/60 budget accumulates audio until
     * the queue starts dropping it. Boot/reset may restart the guest clock;
     * budget just one field then, matching audio's silent startup. */
    int64_t audio_ticks = g_dev.r4300.cp0.count_clock - audio_start_clock;
    if (first_frame || audio_ticks < 0)
        audio_ticks = g_dev.vi.field_ticks;
    audio_end_frame_libretro(audio_ticks / 46875000.0);
    sync_end();
    performance_core_leave(&emulation_affinity);

    {
#ifndef N64EMU_USF
        extern void softrdp_present(bool new_frame);
        softrdp_present(libretro_swap_buffer);
#endif
    }
}
void core_runtime_reset(void)
{
    if (g_EmulatorRunning) main_reset(ROM_PARAMS.aleck64 != ALECK64_NONE || ROM_PARAMS.ique_entry != 0);
}

void *core_runtime_get_memory_data(unsigned type)
{
    if (!load_game_successful) return NULL;
    switch (type)
    {
    case RETRO_MEMORY_SYSTEM_RAM:
        return mem_base_u32(g_mem_base, MM_RDRAM_DRAM);
    case RETRO_MEMORY_TRANSFERPAK:
    case RETRO_MEMORY_DD:
    case RETRO_MEMORY_SAVE_RAM:
        return &saved_memory;
    }
    return NULL;
}

size_t core_runtime_get_memory_size(unsigned type)
{
    if (!load_game_successful) return 0;
    switch (type)
    {
    case RETRO_MEMORY_SYSTEM_RAM:
        return ROM_PARAMS.aleck64 == ALECK64_MAGICAL_TETRIS ||
            (renderer_settings.disable_expansion_pak && ROM_PARAMS.aleck64 == ALECK64_NONE && !ROM_PARAMS.ique_entry) ?
            RDRAM_BASE_SIZE : RDRAM_MAX_SIZE;
    case RETRO_MEMORY_TRANSFERPAK:
    case RETRO_MEMORY_DD:
    case RETRO_MEMORY_SAVE_RAM:
        return sizeof(saved_memory);
    }

    return 0;
}

size_t core_runtime_serialize_size(void)
{
    size_t base=16788288 + 1024 + 4 + RDP_TOTAL_EXTRA_STATE_BYTES;
    return base + (ROM_PARAMS.aleck64 == ALECK64_NONE ? 0 : ALECK64_STATE_BYTES);
}

bool core_runtime_serialize(void *data, size_t size)
{
    if (!g_EmulatorRunning || !data || size < core_runtime_serialize_size()) return false;
    if(!main_statesave(data))return false;
    return true;
}

bool core_runtime_unserialize(const void *data, size_t size)
{
    if (!g_EmulatorRunning || !data || size < 44) return false;
    const unsigned char* header = data;
    unsigned version = ((unsigned)header[8] << 24) | ((unsigned)header[9] << 16) |
                       ((unsigned)header[10] << 8) | header[11];
    size_t extra = version >= 0x00012600 ? RDP_TOTAL_EXTRA_STATE_BYTES : version >= 0x00012100 ? RDP_LEGACY_TOTAL_EXTRA_STATE_BYTES + RDP_CPU_V133_STATE_BYTES : version >= 0x00012000 ? RDP_LEGACY_TOTAL_EXTRA_STATE_BYTES + RDP_CPU_V132_STATE_BYTES : version >= 0x00011f00 ? RDP_LEGACY_TOTAL_EXTRA_STATE_BYTES + RDP_CPU_V131_STATE_BYTES : version >= 0x00011b00 ? RDP_LEGACY_TOTAL_EXTRA_STATE_BYTES : version >= 0x00011a00 ? RDP_EXTRA_STATE_BYTES : version >= 0x00010e00 ? 151552 : version >= 0x00010d00 ? 20480 : version >= 0x00010c00 ? 16384 :
                   version >= 0x00010b00 ? 8192 : version >= 0x00010200 ? 4096 : 0;
    if (ROM_PARAMS.aleck64 != ALECK64_NONE) {
        if (version == SAVESTATE_ALECK64_SDRAM_VERSION) extra += ALECK64_STATE_BYTES;
        else if (version == SAVESTATE_CPU_WRITE_VERSION) extra += ALECK64_LEGACY_STATE_BYTES;
        else return false;
    }
    if (size < 16788288 + 1024 + 4 + extra) return false;
    if(!main_stateload(data))return false;
#ifndef N64EMU_USF
    if (ROM_PARAMS.ique_entry) ique_sync_save(&g_dev.r4300, &ROM_PARAMS.ique_saves);
    /* Queued PCM and resampler history belong to the abandoned timeline. */
    reset_audio_timeline_libretro(&g_dev.ai);
#endif
    return true;
}

void core_runtime_set_controller_port_device(unsigned in_port, unsigned device)
{
    if (in_port >= GAME_CONTROLLERS_COUNT) return;

    bool present = device != RETRO_DEVICE_NONE;
    if (!present && pad_present[in_port] && g_EmulatorRunning) {
        const struct pak_interface *pak = g_dev.controllers[in_port].ipak;
        if (pak == &g_irumblepak)
            poweron_rumblepak(&g_dev.rumblepaks[in_port]);
        else if (pak == &g_itransferpak || Controls[in_port].RawData)
            core_input_rumble(in_port, 0);
    }
    pad_present[in_port] = present;
    Controls[in_port].Present = present;
}

unsigned core_runtime_api_version(void) { return RETRO_API_VERSION; }

void core_runtime_cheat_reset(void)
{
#ifndef N64EMU_USF
    cheats_clear();
#endif
}

bool core_runtime_cheat_set(unsigned index, bool enabled, const char *codes)
{
#ifdef N64EMU_USF
    (void)index;
    (void)enabled;
    (void)codes;
    return false;
#else
    return load_game_successful && cheats_set(index, enabled, codes);
#endif
}

bool core_runtime_cheat_validate(const char *codes)
{
#ifdef N64EMU_USF
    (void)codes;
    return false;
#else
    return cheats_validate(codes);
#endif
}

void core_runtime_cheat_press_button(void)
{
#ifndef N64EMU_USF
    if (load_game_successful) cheats_press_button();
#endif
}

void retro_return(void)
{
}

















#ifndef N64EMU_USF
void renderer_process_display_list(void)
{
}

void renderer_process_commands(void)
{
    n64video_process_list();
}

void renderer_close_content(void)
{
    if (!renderer_open) return;
    renderer_open = false;
    n64video_close();
}

int renderer_open_content(void)
{
    struct n64video_config config;
    n64video_config_init(&config);
    config.parallel = true;
#ifdef N64EMU_USF
    config.parallel = false;
#endif
    config.num_workers = renderer_settings.threads;
    config.upscale = renderer_settings.upscale;
    config.dithering = true;
    config.vi.mode = renderer_settings.vi_filter ? VI_MODE_NORMAL : VI_MODE_COLOR;
    config.vi.vi_dedither = renderer_settings.dedither;
    config.vi.vi_blur = renderer_settings.blur;
    config.vi.hide_overscan = renderer_settings.overscan;
    config.vi.bob_deinterlace = renderer_settings.bob;
    config.gfx.rdram = gfx_info.RDRAM;
    config.gfx.rdram_size = *gfx_info.RDRAM_SIZE;
    config.gfx.dmem = gfx_info.DMEM;
    config.gfx.mi_intr_reg = gfx_info.MI_INTR_REG;
    config.gfx.mi_intr_cb = gfx_info.CheckInterrupts;
    config.gfx.dp_reg = (uint32_t **)&gfx_info.DPC_START_REG;
    config.gfx.vi_reg = (uint32_t **)&gfx_info.VI_STATUS_REG;
    if (ROM_PARAMS.aleck64 != ALECK64_NONE) {
        config.gfx.overlay_context = &g_dev.aleck64;
        config.gfx.draw_overlay = aleck64_draw_overlay;
    }
    n64video_init(&config);
    n64video_set_native_lod(renderer_settings.native_lod);
    if (log_cb) {
        extern uint32_t parallel_num_workers(void);
        extern const char *retro_eventcount_backend_name(void);
        log_cb(RETRO_LOG_INFO, "SoftRDP: %u rendering workers, generation/eventcount synchronization (%s).\n",
                parallel_num_workers(), parallel_num_workers() > 1 ?
                retro_eventcount_backend_name() : "serial");
    }
    renderer_open = true;

    return 1;
}

void renderer_present(void)
{
    n64video_update_screen();
}

void renderer_show_framebuffer(void)
{
    renderer_present();
}

void renderer_vi_status_changed(void) {}

void renderer_vi_width_changed(void) {}

void renderer_framebuffer_write(unsigned int addr, unsigned int size) {
}

void renderer_framebuffer_read(unsigned int addr) {
}

void renderer_framebuffer_info(void *pinfo) {
    memset(pinfo, 0, 6 * sizeof(core_framebuffer_info));
}

int renderer_framebuffer_pages(uint8_t *pages, unsigned count) {
    (void)pages; (void)count;
    return 0;
}

void renderer_framebuffer_read_range(unsigned address, unsigned size) {
    (void)size;
    renderer_framebuffer_read(address);
}


#endif /* !N64EMU_USF: audio builds supply renderer stubs. */

#if defined(N64EMU_HEADLESS_BENCHMARK)
CORE_EXPORT void retro_debug_av_timing(struct core_av_timing_snapshot *out)
{
    const struct cp0 *cp0 = &g_dev.r4300.cp0;
    *out = (struct core_av_timing_snapshot) {
        .clock = cp0->count_clock,
        .vi_boundary = g_dev.vi.field_start_count_clock,
        .rdp_deadline = g_dev.dp.timing.deadline,
        .vi_origin = g_dev.vi.regs[VI_ORIGIN_REG],
        .ai_divider = g_dev.ai.regs[AI_DACRATE_REG],
        .ai_status = g_dev.ai.regs[AI_STATUS_REG],
        .ai_remaining = g_dev.ai.last_read,
        .ai_queued = (g_dev.ai.regs[AI_STATUS_REG] >> 31) ? g_dev.ai.fifo[1].length : 0,
    };
    for (const struct node *event = cp0->q.first; event; event = event->next) {
        if (event->data.type == DP_INT) out->dp_irq = event->data.deadline;
        if (event->data.type == RSP_DMA_EVT) out->rsp_dma = event->data.deadline;
        if (event->data.type == AI_INT) out->ai_completion = event->data.deadline;
    }
}

/* Sample at the video callback, before the next field changes VI registers. */
CORE_EXPORT void retro_debug_vi(uint32_t out[14])
{
    memcpy(out, g_dev.vi.regs, sizeof(g_dev.vi.regs));
}

/* Read-only timing snapshot used by benchmarks/headless/benchmark.c. */
/* Observe a physical RAM word through the matching cached KSEG0 line without
 * filling, flushing or charging the guest cache. NULL output probes support. */
CORE_EXPORT bool retro_debug_peek_word(uint32_t address, uint32_t *out)
{
    struct r4300_core *r = &g_dev.r4300;
    if ((address & 3) || address >= core_runtime_get_memory_size(RETRO_MEMORY_SYSTEM_RAM)) return false;
    if (out) {
        unsigned index = (address >> 4) & 511;
        if (r->cache_timing == 1 &&
            (r->dcache_tags[index] & ~2u) == ((address & 0x1ffff000) | 1))
            *out = r->dcache_words[index][(address >> 2) & 3];
        else *out = g_dev.rdram.dram[address >> 2];
    }
    return true;
}

CORE_EXPORT void retro_debug_timing(uint32_t out[12])
{
    struct r4300_core *r = &g_dev.r4300;
    struct cp0 *c = &r->cp0;

    out[0] = *r4300_pc(r);
    out[1] = c->regs[CP0_COUNT_REG];
    out[2] = (uint32_t)c->cycle_count;
    out[3] = c->next_interrupt;
    out[4] = c->last_addr;
    out[5] = r->delay_slot;
    out[6] = c->q.first ? (uint32_t)c->q.first->data.type : UINT32_C(0xffffffff);
    out[7] = c->q.first ? c->q.first->data.count : 0;
    out[8] = c->regs[CP0_CAUSE_REG];
    out[9] = c->regs[CP0_STATUS_REG];
    out[10] = r->emumode;
    out[11] = c->interrupt_unsafe_state;
}
#endif
