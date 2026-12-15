
#include "lifecycle.h"
#include "main/main.h"
#include "main/rom.h"
#include "device/memory.h"
static bool content_open;
bool core_open_content(const void *data, unsigned size, const char *path, struct ique_load_context *ique)
{
    if (content_open || g_mem_base || !data || size < 4) return false;
    g_mem_base = init_mem_base();
    if (!g_mem_base) return false;
    if (open_rom(data, size, path, ique) != CORE_OK) {
        release_mem_base(g_mem_base);
        g_mem_base = NULL;
        return false;
    }
    content_open = true;
    return true;
}
void core_close_content(void)
{
    if (!g_mem_base) return;
    main_stop();
    if (content_open) close_rom();
    content_open = false;
    release_mem_base(g_mem_base);
    g_mem_base = NULL;
}
