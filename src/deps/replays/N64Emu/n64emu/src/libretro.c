/* Optional libretro ABI adapter. The standalone executable does not link this. */
#include "core/runtime.h"
#include "core/log.h"

static retro_environment_t frontend_environment;
static bool memory_map_registered;

static bool publish_memory_map(bool loaded)
{
    if (!loaded) return false;

    /* RDRAM stores guest words in native byte order. The API cannot express
     * the sub-word byte lane reversal used on little-endian hosts. */
    uint64_t flags = RETRO_MEMDESC_SYSTEM_RAM | RETRO_MEMDESC_ALIGN_4 | RETRO_MEMDESC_MINSIZE_4;
#ifdef N64EMU_BIG_ENDIAN
    flags |= RETRO_MEMDESC_BIGENDIAN;
#endif
    void *ram = core_runtime_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
    const size_t size = core_runtime_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
    const struct retro_memory_descriptor regions[] = {
        { .flags = flags, .ptr = ram, .start = 0x00000000, .len = size },
        { .flags = flags, .ptr = ram, .start = 0x80000000, .len = size },
        { .flags = flags, .ptr = ram, .start = 0xa0000000, .len = size },
    };
    struct retro_memory_map map = { regions, sizeof(regions) / sizeof(regions[0]) };
    memory_map_registered = frontend_environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map);
    return true;
}

static void clear_memory_map(void)
{
    if (!memory_map_registered) return;
    struct retro_memory_map map = {0};
    memory_map_registered = false;
    frontend_environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map);
}

void  retro_init(void) { core_runtime_init(); }
void  retro_deinit(void) { core_runtime_deinit(); clear_memory_map(); }
unsigned retro_api_version(void) { return core_runtime_api_version(); }
void  retro_set_environment(retro_environment_t cb)
{
    frontend_environment = cb;
    core_runtime_set_environment(cb);
}
void  retro_set_video_refresh(retro_video_refresh_t cb) { core_runtime_set_video_refresh(cb); }
void  retro_set_audio_sample(retro_audio_sample_t cb) { core_runtime_set_audio_sample(cb); }
void  retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { core_runtime_set_audio_sample_batch(cb); }
void  retro_set_input_poll(retro_input_poll_t cb) { core_runtime_set_input_poll(cb); }
void  retro_set_input_state(retro_input_state_t cb) { core_runtime_set_input_state(cb); }
void  retro_get_system_info(struct retro_system_info *info) { core_runtime_get_system_info(info); }
void  retro_get_system_av_info(struct retro_system_av_info *info) { core_runtime_get_system_av_info(info); }
unsigned retro_get_region(void) { return core_runtime_get_region(); }
bool retro_load_game(const struct retro_game_info *game) { return publish_memory_map(core_runtime_load_game(game)); }
bool retro_load_game_special(unsigned game_type, const struct retro_game_info *info, size_t num_info)
{
    return publish_memory_map(core_runtime_load_game_special(game_type, info, num_info));
}
void  retro_unload_game(void) { core_runtime_unload_game(); clear_memory_map(); }
void  retro_run(void) { core_runtime_run(); }
void  retro_reset(void) { core_runtime_reset(); }
void * retro_get_memory_data(unsigned type) { return core_runtime_get_memory_data(type); }
size_t retro_get_memory_size(unsigned type) { return core_runtime_get_memory_size(type); }
size_t retro_serialize_size(void) { return core_runtime_serialize_size(); }
bool retro_serialize(void *data, size_t size) { return core_runtime_serialize(data, size); }
bool retro_unserialize(const void *data, size_t size) { return core_runtime_unserialize(data, size); }
void  retro_set_controller_port_device(unsigned in_port, unsigned device) { core_runtime_set_controller_port_device(in_port, device); }
void  retro_cheat_reset(void) { core_runtime_cheat_reset(); }
void retro_cheat_set(unsigned index, bool enabled, const char *codes)
{
    if (!core_runtime_cheat_set(index, enabled, codes)) {
        if (enabled) core_log(CORE_LOG_WARNING, "Unsupported N64 cheat at index %u", index);
        else core_runtime_cheat_set(index, false, NULL);
    }
}
