#ifndef N64EMU_LIFECYCLE_H
#define N64EMU_LIFECYCLE_H
#include <stdbool.h>
struct ique_load_context;
bool core_open_content(const void *data, unsigned size, const char *path, struct ique_load_context *ique);
void core_close_content(void);
#endif
