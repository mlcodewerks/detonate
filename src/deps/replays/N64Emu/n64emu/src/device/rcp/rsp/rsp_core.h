

#ifndef N64EMU_DEVICE_RCP_RSP_RSP_CORE_H
#define N64EMU_DEVICE_RCP_RSP_RSP_CORE_H

#include <stdint.h>

#include "osal/preproc.h"

struct mi_controller;
struct rdp_core;
struct ri_controller;

enum { SP_MEM_SIZE = 0x2000 };

enum
{
    /* SP_STATUS - read */
    SP_STATUS_HALT       = 0x0001,
    SP_STATUS_BROKE      = 0x0002,
    SP_STATUS_DMA_BUSY   = 0x0004,
    SP_STATUS_DMA_FULL   = 0x0008,
    SP_STATUS_IO_FULL    = 0x0010,
    SP_STATUS_SSTEP      = 0x0020,
    SP_STATUS_INTR_BREAK = 0x0040,
    SP_STATUS_SIG0       = 0x0080,
    SP_STATUS_YIELD      = 0x0080,
    SP_STATUS_SIG1       = 0x0100,
    SP_STATUS_YIELDED    = 0x0100,
    SP_STATUS_SIG2       = 0x0200,
    SP_STATUS_TASKDONE   = 0x0200,
    SP_STATUS_SIG3       = 0x0400,
    SP_STATUS_SIG4       = 0x0800,
    SP_STATUS_SIG5       = 0x1000,
    SP_STATUS_SIG6       = 0x2000,
    SP_STATUS_SIG7       = 0x4000,
};

enum sp_registers
{
    SP_MEM_ADDR_REG,
    SP_DRAM_ADDR_REG,
    SP_RD_LEN_REG,
    SP_WR_LEN_REG,
    SP_STATUS_REG,
    SP_DMA_FULL_REG,
    SP_DMA_BUSY_REG,
    SP_SEMAPHORE_REG,
    SP_REGS_COUNT
};

enum sp_registers2
{
    SP_PC_REG,
    SP_IBIST_REG,
    SP_REGS2_COUNT
};

enum sp_dma_dir
{
    SP_DMA_READ,
    SP_DMA_WRITE
};

enum { SP_DMA_FIFO_SIZE = 2} ;

struct sp_dma
{
    uint32_t dir;
    uint32_t length;
    uint32_t memaddr;
    uint32_t dramaddr;
};

struct rsp_core
{
    uint32_t* mem;
    uint32_t regs[SP_REGS_COUNT];
    uint32_t regs2[SP_REGS2_COUNT];
    uint32_t rsp_task_locked;

    struct mi_controller* mi;
    struct rdp_core* dp;
    struct ri_controller* ri;
    struct sp_dma fifo[SP_DMA_FIFO_SIZE];
    int64_t dma_end_clock;
    uint32_t dma_end_overhang;
    uint32_t dma_mem_addr, dma_dram_addr;
    uint32_t dma_cycles, dma_bytes_done;
    int64_t dma_start_quarters, dma_next_quarters;
    /* Timed RSP continuations advance from scheduled boundaries, even if the
     * CPU services SP_INT late. Overhang is excess quarter COUNT ticks at the
     * start/end of a slice; only the end phase must be saved. */
    int64_t slice_start_clock, slice_end_clock;
    uint32_t slice_overhang, clock_overhang;
    /* Pending HALT/BROKE and SIG values in low bits; changed SIG mask in
     * bits 23..30, IRQ clear in bit 15, IRQ set in bit 31. Bit 2 marks native
     * slice ownership. This fits the existing serialized pending word. */
    uint32_t rsp_completion_status;
    int cycle_timing;
};

#define RSP_PENDING_SIGNALS UINT32_C(0x7f80)
#define RSP_PENDING_NATIVE UINT32_C(0x4)
#define RSP_PENDING_IRQ_CLEAR UINT32_C(0x8000)
#define RSP_PENDING_IRQ_SET UINT32_C(0x80000000)

static osal_inline uint32_t rsp_mem_address(uint32_t address)
{
    return (address & 0x1fff) >> 2;
}

static osal_inline uint32_t rsp_reg(uint32_t address)
{
    return (address & 0x1f) >> 2;
}

static osal_inline uint32_t rsp_reg2(uint32_t address)
{
    return (address & 0x1f) >> 2;
}

void init_rsp(struct rsp_core* sp,
              uint32_t* sp_mem,
              struct mi_controller* mi,
              struct rdp_core* dp,
              struct ri_controller* ri);

void poweron_rsp(struct rsp_core* sp);

void read_rsp_mem(void* opaque, uint32_t address, uint32_t* value);
void write_rsp_mem(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void read_rsp_regs(void* opaque, uint32_t address, uint32_t* value);
void write_rsp_regs(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void read_rsp_regs2(void* opaque, uint32_t address, uint32_t* value);
void write_rsp_regs2(void* opaque, uint32_t address, uint32_t value, uint32_t mask);

void do_SP_Task(struct rsp_core* sp);
void rsp_dma_read_memory(void* opaque, uint32_t address, uint32_t length);
void rsp_dma_write_memory(void* opaque, uint32_t address, uint32_t length);
int rsp_sync_native_dma(void* opaque, unsigned cycles);
int rsp_queue_native_dma(void* opaque, unsigned reg, uint32_t value);
void rsp_track_native_dma(void* opaque, unsigned first_cycle, unsigned last_cycle);

void rsp_interrupt_event(void* opaque);
void rsp_end_of_dma_event(void* opaque);
void rsp_rebase_dma(struct rsp_core* sp);

#endif
