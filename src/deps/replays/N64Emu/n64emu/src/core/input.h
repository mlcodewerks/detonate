#ifndef N64EMU_INPUT_H
#define N64EMU_INPUT_H
#include "core/backend.h"
#include "device/aleck64.h"
void core_input_rumble(unsigned port, uint16_t strength);
void core_input_describe(enum aleck64_game arcade);
const char *core_input_button_label(enum aleck64_game arcade, unsigned port, unsigned id);
void core_input_poll_aleck64(struct aleck64 *board);
#endif
