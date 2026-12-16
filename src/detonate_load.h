#pragma once
#include "libretro.h"

#ifdef __cplusplus
extern "C" {
#endif
RETRO_API bool detonate_load_game_async(const struct retro_game_info *game);
/* 0: loading, 1: complete, -1: failed (browser remains usable). */
RETRO_API int detonate_load_status(void);
/* Optional standalone refill. Call only between retro_run calls on the
 * frontend thread. Produces up to one audio tick without input or video. */
RETRO_API void detonate_run_audio(void);
#ifdef __cplusplus
}
#endif
