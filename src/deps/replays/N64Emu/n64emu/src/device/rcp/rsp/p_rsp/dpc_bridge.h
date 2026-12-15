#ifndef WTFN64_RSP_DPC_BRIDGE_H
#define WTFN64_RSP_DPC_BRIDGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Internal integration hook; keep the public RSP plugin ABI unchanged. */
void parallelRSPSetDpcCallbacks(void* opaque,
    void (*read)(void*, uint32_t, uint32_t*),
    void (*write)(void*, uint32_t, uint32_t, uint32_t));
/* RSP-initiated DMA uses direct RAM pointers. Synchronize reads before the
 * copy, and notify complete written rows after every word is committed. */
void parallelRSPSetDmaCallbacks(void* opaque,
    void (*read)(void*, uint32_t, uint32_t),
    void (*write)(void*, uint32_t, uint32_t));
void parallelRSPSetDmaScheduler(void* opaque,
    int (*sync)(void*, unsigned),
    int (*queue)(void*, unsigned, uint32_t),
    void (*track)(void*, unsigned, unsigned));
void parallelRSPSetRdramSize(uint32_t size);
unsigned int parallelRSPExecutedCycles(void);
enum { PARALLEL_RSP_STATE_WORDS = 369 };
/* Five scalar control words and 33 GPR words precede the vector bank. */
enum { PARALLEL_RSP_STATE_VECTOR_OFFSET = 38, PARALLEL_RSP_STATE_FLAGS_OFFSET = 294 };
void parallelRSPSaveState(uint32_t* words);
void parallelRSPLoadState(const uint32_t* words);

#ifdef __cplusplus
}
#endif

#endif
