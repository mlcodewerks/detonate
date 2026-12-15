

#ifndef __SAVESTAVES_H__
#define __SAVESTAVES_H__

enum {
    SAVESTATE_CPU_WRITE_VERSION = 0x00012600,
    SAVESTATE_ALECK64_SDRAM_VERSION = 0x00012700
};

struct device;
int core_state_save(const struct device *dev, void *data);
int core_state_load(struct device *dev, const void *data);
#endif
