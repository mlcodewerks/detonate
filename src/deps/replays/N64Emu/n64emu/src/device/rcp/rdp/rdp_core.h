

#ifndef N64EMU_DEVICE_RCP_RDP_RDP_CORE_H
#define N64EMU_DEVICE_RCP_RDP_RDP_CORE_H

#include <stdint.h>

#include "fb.h"
#include "osal/preproc.h"

struct mi_controller;
struct rsp_core;

enum
{
    /* DPC status - read */
    DPC_STATUS_XBUS_DMEM_DMA = 0x001,
    DPC_STATUS_FREEZE        = 0x002,
    DPC_STATUS_FLUSH         = 0x004,
    DPC_STATUS_START_GCLK    = 0x008,
    DPC_STATUS_TMEM_BUSY     = 0x010,
    DPC_STATUS_PIPE_BUSY     = 0x020,
    DPC_STATUS_CMD_BUSY      = 0x040,
    DPC_STATUS_CBUF_READY    = 0x080,
    DPC_STATUS_DMA_BUSY      = 0x100,
    DPC_STATUS_END_VALID     = 0x200,
    DPC_STATUS_START_VALID   = 0x400,
    /* DPC status - write */
    DPC_CLR_XBUS_DMEM_DMA        = 0x001,
    DPC_SET_XBUS_DMEM_DMA        = 0x002,
    DPC_CLR_FREEZE               = 0x004,
    DPC_SET_FREEZE               = 0x008,
    DPC_CLR_FLUSH                = 0x010,
    DPC_SET_FLUSH                = 0x020,
    DPC_CLR_TMEM_CTR             = 0x040,
    DPC_CLR_PIPE_CTR             = 0x080,
    DPC_CLR_CMD_CTR              = 0x100,
    DPC_CLR_CLOCK_CTR            = 0x200
};

enum dpc_registers
{
    DPC_START_REG,
    DPC_END_REG,
    DPC_CURRENT_REG,
    DPC_STATUS_REG,
    DPC_CLOCK_REG,
    DPC_BUFBUSY_REG,
    DPC_PIPEBUSY_REG,
    DPC_TMEM_REG,
    DPC_REGS_COUNT
};

enum dps_registers
{
    DPS_TBIST_REG,
    DPS_TEST_MODE_REG,
    DPS_BUFTEST_ADDR_REG,
    DPS_BUFTEST_DATA_REG,
    DPS_REGS_COUNT
};

enum
{
    DELAY_DP_INT = 0x001,
    DELAY_UPDATESCREEN = 0x002
};

#include "rdp_timing.h"
#include "rdp_counters.h"

#define RDP_CPU_EXTRA_STATE_OFFSET RDP_EXTRA_STATE_BYTES
#define RDP_LEGACY_TOTAL_EXTRA_STATE_BYTES RDP_CPU_EXTRA_STATE_OFFSET
#define RDP_CPU_V131_STATE_BYTES (8u + 512u * 4u + 4096u * 4u)
#define RDP_CPU_V132_STATE_BYTES (RDP_CPU_V131_STATE_BYTES + 4u * 8u + 4u + 16u + 12u + 52u + 12u)
#define RDP_CPU_V133_STATE_BYTES (RDP_CPU_V132_STATE_BYTES + 12u)
#define RDP_CPU_WRITE_QUEUE_STATE_BYTES (4u * 5u * 4u)
#define RDP_CPU_EXTRA_STATE_BYTES (RDP_CPU_V133_STATE_BYTES + RDP_CPU_WRITE_QUEUE_STATE_BYTES)
#define RDP_TOTAL_EXTRA_STATE_BYTES (RDP_LEGACY_TOTAL_EXTRA_STATE_BYTES + RDP_CPU_EXTRA_STATE_BYTES)

struct rdp_core
{
    uint32_t dpc_regs[DPC_REGS_COUNT];
    uint32_t dps_regs[DPS_REGS_COUNT];
    unsigned char do_on_unfreeze;
    uint32_t clock_base;
    uint32_t clock_offset;
    /* -1: open pipe; positive: FullSync completion in COUNT ticks. */
    int64_t pipe_sync_deadline;
    uint32_t pipe_sync_overhang;
    uint32_t dma_end;
    uint32_t dma_beats;
    uint32_t dma_xbus;
    uint32_t dma_from_rsp;
    int64_t dma_quarters;
    int64_t command_release[32];
    unsigned command_count, command_decoded;

    struct fb fb;

    struct rsp_core* sp;
    struct mi_controller* mi;
    const uint32_t* vi_regs;
    void (*sample_bus)(void *, struct rdp_timing_bus *);
    void *bus_context;
    struct rdp_timing timing;
    struct rdp_counters counters;
    int instruction_timing;

};

static osal_inline uint32_t dpc_reg(uint32_t address)
{
    return (address & 0x1f) >> 2;
}

static osal_inline uint32_t dps_reg(uint32_t address)
{
    return (address & 0xf) >> 2;
}

void init_rdp(struct rdp_core* dp,
              struct rsp_core* sp,
              struct mi_controller* mi,
              struct memory* mem,
              struct rdram* rdram,
              struct r4300_core* r4300);

void poweron_rdp(struct rdp_core* dp);
uint32_t rdp_dpc_clock_value(const struct rdp_core* dp, uint32_t count);
void rdp_restore_dpc_clock(struct rdp_core* dp, uint32_t count);
uint32_t rdp_sync_full_delay(const struct rdp_core* dp);

void read_dpc_regs(void* opaque, uint32_t address, uint32_t* value);
void read_rsp_dpc_regs(void* opaque, uint32_t address, uint32_t* value);
void write_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);
void write_rsp_dpc_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void read_dps_regs(void* opaque, uint32_t address, uint32_t* value);
void write_dps_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void rdp_interrupt_event(void* opaque);
void rdp_dma_event(void* opaque);

#endif
