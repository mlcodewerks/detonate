#include "../state.hpp"
#include "../dpc_bridge.h"
#include "device/memory.h"
#include <cstring>

#ifdef PARALLEL_INTEGRATION
#include "device/rcp/rsp/rsp_timing.h"
#include "core/backend.h"
namespace RSP
{
extern rsp_memory rsp;
extern short MFC0_count[32];
extern int SP_STATUS_TIMEOUT;
} // namespace RSP
#endif

using namespace RSP;

extern "C"
{
#ifdef __LIBRETRO__
    void rsp_capture_imem(const unsigned char*, const unsigned char*, unsigned,
        unsigned, unsigned, unsigned);
#endif

	static void* dpc_opaque;
	static void (*dpc_read)(void*, uint32_t, uint32_t*);
	static void (*dpc_write)(void*, uint32_t, uint32_t, uint32_t);
	static void* dma_opaque;
	static void (*dma_read)(void*, uint32_t, uint32_t);
	static void (*dma_write)(void*, uint32_t, uint32_t);
	static uint32_t dma_rdram_size = RDRAM_MAX_SIZE;
	static void* dma_scheduler;
	static int (*dma_sync)(void*, unsigned);
	static int (*dma_queue)(void*, unsigned, uint32_t);
	static void (*dma_track)(void*, unsigned, unsigned);

	void parallelRSPSetRdramSize(uint32_t size)
	{
		dma_rdram_size = size;
	}

	void parallelRSPSetDmaCallbacks(void* opaque,
	    void (*read)(void*, uint32_t, uint32_t),
	    void (*write)(void*, uint32_t, uint32_t))
	{
		dma_opaque = opaque; dma_read = read; dma_write = write;
	}

	void parallelRSPSetDmaScheduler(void* opaque,
	    int (*sync)(void*, unsigned), int (*queue)(void*, unsigned, uint32_t),
	    void (*track)(void*, unsigned, unsigned))
	{
		dma_scheduler = opaque;
		dma_sync = sync;
		dma_queue = queue;
		dma_track = track;
	}

	static bool sync_dma(RSP::CPUState* rsp, unsigned reg)
	{
		if (reg > CP0_REGISTER_DMA_BUSY || !dma_sync ||
		    !*rsp->cp0.cr[CP0_REGISTER_DMA_BUSY] ||
		    !dma_sync(dma_scheduler, rsp->cycles))
			return false;
		rsp->dirty_blocks = ~0u;
		return true;
	}

	static void notify_dma(void (*callback)(void*, uint32_t, uint32_t), uint32_t address, uint32_t size)
	{
		if (!callback) return;
		address &= 0xffffff;
		// DMA sees an unmapped range after installed RAM up to the 24-bit wrap.
		// Notify only the RDRAM actually read or written by this row.
		const uint32_t ram_size = dma_rdram_size;
		if (address < ram_size) {
			const uint32_t remaining = ram_size - address;
			callback(dma_opaque, address, size < remaining ? size : remaining);
		} else if (size > 0x1000000 - address) {
			callback(dma_opaque, 0, size - (0x1000000 - address));
		}
	}

	void parallelRSPSetDpcCallbacks(void* opaque,
	    void (*read)(void*, uint32_t, uint32_t*),
	    void (*write)(void*, uint32_t, uint32_t, uint32_t))
	{
		dpc_opaque = opaque;
		dpc_read = read;
		dpc_write = write;
	}

#ifdef INTENSE_DEBUG
	void log_rsp_mem_parallel(void);
#endif

	int RSP_MFC0(RSP::CPUState *rsp, unsigned rt, unsigned rd)
	{
		rd &= 15;
		const bool imem_changed = sync_dma(rsp, rd);
		uint32_t res = *rsp->cp0.cr[rd];
		if (rd >= CP0_REGISTER_CMD_START && dpc_read)
			dpc_read(dpc_opaque, (rd - CP0_REGISTER_CMD_START) * 4, &res);
		if (rt)
			rsp->sr[rt] = res;

		if (rd == CP0_REGISTER_SP_RESERVED)
			*rsp->cp0.cr[rd] = 1; // Atomic semaphore test-and-set, even for r0.

#ifdef PARALLEL_INTEGRATION
		// CPU-owned DMA completes through the CPU event queue in both modes.
		// A busy/full wait must yield even in the untimed UINT32_MAX slice;
		// otherwise the CPU cannot advance the event that clears the flag.
		// Bound failed semaphore acquisitions the same way. Yielding on every
		// MFC0 loses the load-to-branch pipeline delay at each JIT re-entry,
		// making the CIC-6105 boot timeout expire before its PI DMA completes.
		if (rd == CP0_REGISTER_SP_STATUS || rd >= CP0_REGISTER_CMD_START ||
		    (res && (rd == CP0_REGISTER_DMA_FULL || rd == CP0_REGISTER_DMA_BUSY ||
		             rd == CP0_REGISTER_SP_RESERVED)))
		{
			RSP::MFC0_count[rt] += 1;
			// Untimed continuations use a fixed retry delay, so retain one
			// semaphore attempt per retry in compatibility mode.
			const int poll_limit = rd == CP0_REGISTER_SP_RESERVED && rsp->cycle_limit == UINT32_MAX
			    ? 1 : RSP::SP_STATUS_TIMEOUT;
			if (RSP::MFC0_count[rt] >= poll_limit)
			{
                /* Waiting for the CPU is a scheduler yield, not a hardware
                 * HALT. BROKE can remain set while a restarted SP runs. */
                if (rsp->cycle_limit != UINT32_MAX) {
                    /* Finish this block before yielding. Returning directly
                     * after MFC0 resumes at its consumer with no predecessor
                     * load hazard in the JIT's timing model. In polling loops
                     * that loses two clocks per slice (CIC-6105 then fails the
                     * SDK boot self-test). The block guard keeps that hazard
                     * and the branch's delay slot together. */
                    rsp->cycle_limit = rsp->cycles;
                    return MODE_CONTINUE;
                }
                return MODE_TIMESLICE;
			}
		}
#endif

		//if (rd == 4) // SP_STATUS_REG
		//   fprintf(stderr, "READING STATUS REG!\n");

		return imem_changed ? MODE_CHECK_FLAGS : MODE_CONTINUE;
	}

	static inline int rsp_status_write(RSP::CPUState *rsp, uint32_t rt)
	{
		//fprintf(stderr, "Writing 0x%x to status reg!\n", rt);

		uint32_t status = *rsp->cp0.cr[CP0_REGISTER_SP_STATUS];
		const uint32_t previous_status = status;
		const uint32_t previous_irq = *rsp->cp0.irq;

		if ((rt & (SP_CLR_HALT | SP_SET_HALT)) == SP_CLR_HALT)
			status &= ~SP_STATUS_HALT;
		else if ((rt & (SP_CLR_HALT | SP_SET_HALT)) == SP_SET_HALT)
			status |= SP_STATUS_HALT;

		if (rt & SP_CLR_BROKE)
			status &= ~SP_STATUS_BROKE;

		if ((rt & (SP_CLR_INTR | SP_SET_INTR)) == SP_CLR_INTR)
			*rsp->cp0.irq &= ~1;
		else if ((rt & (SP_CLR_INTR | SP_SET_INTR)) == SP_SET_INTR)
			*rsp->cp0.irq |= 1;

		if ((rt & (SP_CLR_SSTEP | SP_SET_SSTEP)) == SP_CLR_SSTEP)
			status &= ~SP_STATUS_SSTEP;
		else if ((rt & (SP_CLR_SSTEP | SP_SET_SSTEP)) == SP_SET_SSTEP)
			status |= SP_STATUS_SSTEP;

		if ((rt & (SP_CLR_INTR_BREAK | SP_SET_INTR_BREAK)) == SP_CLR_INTR_BREAK)
			status &= ~SP_STATUS_INTR_BREAK;
		else if ((rt & (SP_CLR_INTR_BREAK | SP_SET_INTR_BREAK)) == SP_SET_INTR_BREAK)
			status |= SP_STATUS_INTR_BREAK;

		if ((rt & (SP_CLR_SIG0 | SP_SET_SIG0)) == SP_CLR_SIG0)
			status &= ~SP_STATUS_SIG0;
		else if ((rt & (SP_CLR_SIG0 | SP_SET_SIG0)) == SP_SET_SIG0)
			status |= SP_STATUS_SIG0;

		if ((rt & (SP_CLR_SIG1 | SP_SET_SIG1)) == SP_CLR_SIG1)
			status &= ~SP_STATUS_SIG1;
		else if ((rt & (SP_CLR_SIG1 | SP_SET_SIG1)) == SP_SET_SIG1)
			status |= SP_STATUS_SIG1;

		if ((rt & (SP_CLR_SIG2 | SP_SET_SIG2)) == SP_CLR_SIG2)
			status &= ~SP_STATUS_SIG2;
		else if ((rt & (SP_CLR_SIG2 | SP_SET_SIG2)) == SP_SET_SIG2)
			status |= SP_STATUS_SIG2;

		if ((rt & (SP_CLR_SIG3 | SP_SET_SIG3)) == SP_CLR_SIG3)
			status &= ~SP_STATUS_SIG3;
		else if ((rt & (SP_CLR_SIG3 | SP_SET_SIG3)) == SP_SET_SIG3)
			status |= SP_STATUS_SIG3;

		if ((rt & (SP_CLR_SIG4 | SP_SET_SIG4)) == SP_CLR_SIG4)
			status &= ~SP_STATUS_SIG4;
		else if ((rt & (SP_CLR_SIG4 | SP_SET_SIG4)) == SP_SET_SIG4)
			status |= SP_STATUS_SIG4;

		if ((rt & (SP_CLR_SIG5 | SP_SET_SIG5)) == SP_CLR_SIG5)
			status &= ~SP_STATUS_SIG5;
		else if ((rt & (SP_CLR_SIG5 | SP_SET_SIG5)) == SP_SET_SIG5)
			status |= SP_STATUS_SIG5;

		if ((rt & (SP_CLR_SIG6 | SP_SET_SIG6)) == SP_CLR_SIG6)
			status &= ~SP_STATUS_SIG6;
		else if ((rt & (SP_CLR_SIG6 | SP_SET_SIG6)) == SP_SET_SIG6)
			status |= SP_STATUS_SIG6;

		if ((rt & (SP_CLR_SIG7 | SP_SET_SIG7)) == SP_CLR_SIG7)
			status &= ~SP_STATUS_SIG7;
		else if ((rt & (SP_CLR_SIG7 | SP_SET_SIG7)) == SP_SET_SIG7)
			status |= SP_STATUS_SIG7;

		*rsp->cp0.cr[CP0_REGISTER_SP_STATUS] = status;
		/* The CPU scheduler publishes signal writes at a slice boundary.
		 * End the slice here so a later DPC FullSync cannot interrupt the
		 * CPU while an earlier SP signal is still hidden until the end of
		 * a long streaming invocation. MTC0 has no pending load result. */
#ifdef PARALLEL_INTEGRATION
		if (rsp->cycle_limit != UINT32_MAX && !(status & SP_STATUS_HALT) &&
		    (((previous_status ^ status) & 0x7f80u) ||
		     ((previous_irq ^ *rsp->cp0.irq) & 1u)))
			return MODE_TIMESLICE;
#endif
		return ((*rsp->cp0.irq & 1) || (status & (SP_STATUS_HALT | SP_STATUS_SSTEP))) ? MODE_CHECK_FLAGS : MODE_CONTINUE;
	}

#ifdef PARALLEL_INTEGRATION
	static int rsp_dma_read(RSP::CPUState *rsp)
	{
		const uint32_t ram_size = dma_rdram_size;
		uint32_t length_reg = *rsp->cp0.cr[CP0_REGISTER_DMA_READ_LENGTH];
		uint32_t length = (length_reg & 0xFFF) + 1;
		uint32_t skip = (length_reg >> 20) & 0xFF8;
		unsigned count = (length_reg >> 12) & 0xFF;

		// Force alignment.
		length = (length + 0x7) & ~0x7;
		rsp->cycles += rsp_dma_transfer_cycles(length, count + 1);
		rsp->dma_write_end = 0;
		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] &= ~0x7;
		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] &= ~0x7;

		unsigned i = 0;
		uint32_t source = *rsp->cp0.cr[CP0_REGISTER_DMA_DRAM];
		uint32_t dest = *rsp->cp0.cr[CP0_REGISTER_DMA_CACHE];
#ifdef __LIBRETRO__
        uint32_t audit_source = source, audit_dest = dest;
#endif

#ifdef INTENSE_DEBUG
		fprintf(stderr, "DMA READ: (0x%x <- 0x%x) len %u, count %u, skip %u\n", dest & 0x1ffc, source & 0x7ffffc,
		        length, count + 1, skip);
#endif

		do
		{
			notify_dma(dma_read, source, length);
			const uint32_t ram = source & 0xffffff;
			const uint32_t offset = dest & 0xfff;
			if (length <= 0x1000 - offset && ram < ram_size && length <= ram_size - ram)
			{
				const bool imem = (dest & 0x1000) != 0;
				std::memcpy((imem ? rsp->imem : rsp->dmem) + (offset >> 2),
				            rsp->rdram + (ram >> 2), length);
				if (imem)
				{
					const unsigned first = offset / CODE_BLOCK_SIZE;
					const unsigned last = (offset + length - 1) / CODE_BLOCK_SIZE;
					const uint32_t blocks = (UINT32_MAX << first) & (UINT32_MAX >> (31 - last));
					// A compiled region can also start in the preceding block.
					rsp->dirty_blocks |= blocks | (blocks >> 1);
				}
			}
			else
			{
				unsigned j = 0;
				do
				{
					const uint32_t source_addr = (source + j) & 0xFFFFFC;
					uint32_t dest_addr = (dest & 0x1000) | ((dest + j) & 0xFFC);
					const uint32_t word = source_addr < ram_size ? rsp->rdram[source_addr >> 2] : 0;

					if (dest_addr & 0x1000)
					{
						// Invalidate IMEM.
						unsigned block = (dest_addr & 0xfff) / CODE_BLOCK_SIZE;
						rsp->dirty_blocks |= (0x3 << block) >> 1;
						rsp->imem[(dest_addr & 0xfff) >> 2] = word;
					}
					else
						rsp->dmem[dest_addr >> 2] = word;

					j += 4;
				} while (j < length);
			}

			source += length + (i < count ? skip : 0);
			dest = (dest & 0x1000) | ((dest + length) & 0xFFF);
		} while (++i <= count);

#ifdef __LIBRETRO__
        if (audit_dest & 0x1000)
            rsp_capture_imem(reinterpret_cast<const unsigned char *>(rsp->imem),
                reinterpret_cast<const unsigned char *>(rsp->dmem), audit_dest,
                audit_source, length_reg, rsp->pc);
#endif
		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] = source & 0xffffff;
		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] = dest;
		*rsp->cp0.cr[CP0_REGISTER_DMA_READ_LENGTH] =
			*rsp->cp0.cr[CP0_REGISTER_DMA_WRITE_LENGTH] = (length_reg & 0xff800000) | 0xff8;

#ifdef INTENSE_DEBUG
		log_rsp_mem_parallel();
#endif
		return rsp->dirty_blocks ? MODE_CHECK_FLAGS : MODE_CONTINUE;
	}

	static void charge_dma_write(RSP::CPUState *rsp, uint32_t dest, uint32_t source,
	                             uint32_t length, unsigned count)
	{
		constexpr unsigned row_size = 2048;
		constexpr unsigned write_reuse_cycles = 128;
		const unsigned row_offset = dest & (row_size - 1);
		const bool contiguous = count == 0 && !(source & 0x1000) && dest < dma_rdram_size;
		const bool reuse = contiguous && row_offset && length <= row_size - row_offset &&
			dest == rsp->dma_write_end && rsp->cycles - rsp->dma_write_cycle <= write_reuse_cycles;
		const unsigned minimum = reuse ? 24 : 25;
		const unsigned payload = length / 8;
		rsp->cycles += (payload < minimum ? minimum : payload) * (count + 1);
		rsp->dma_write_end = contiguous ? dest + length : 0;
		rsp->dma_write_cycle = rsp->cycles;
	}

	static void rsp_dma_write(RSP::CPUState *rsp)
	{
		const uint32_t ram_size = dma_rdram_size;
		uint32_t length_reg = *rsp->cp0.cr[CP0_REGISTER_DMA_WRITE_LENGTH];
		uint32_t length = (length_reg & 0xFFF) + 1;
		uint32_t skip = (length_reg >> 20) & 0xFF8;
		unsigned count = (length_reg >> 12) & 0xFF;

		// Force alignment.
		length = (length + 0x7) & ~0x7;
		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] &= ~0x7;
		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] &= ~0x7;

		uint32_t dest = *rsp->cp0.cr[CP0_REGISTER_DMA_DRAM];
		uint32_t source = *rsp->cp0.cr[CP0_REGISTER_DMA_CACHE];

		// Estimate one clock of write setup overlap for consecutive DMEM
		// transfers to the same RDRAM row within the current scheduler slice.
		charge_dma_write(rsp, dest, source, length, count);

#ifdef INTENSE_DEBUG
		fprintf(stderr, "DMA WRITE: (0x%x <- 0x%x) len %u, count %u, skip %u\n", dest & 0x7ffffc, source & 0x1ffc,
		        length, count + 1, skip);
#endif

		unsigned i = 0;
		do
		{
			const uint32_t ram = dest & 0xffffff;
			const uint32_t offset = source & 0xfff;
			if (length <= 0x1000 - offset && ram < ram_size && length <= ram_size - ram)
			{
				const uint32_t *bank = (source & 0x1000) ? rsp->imem : rsp->dmem;
				std::memcpy(rsp->rdram + (ram >> 2), bank + (offset >> 2), length);
			}
			else
			{
				unsigned j = 0;

				do
				{
					uint32_t source_addr = (source & 0x1000) | ((source + j) & 0xFFC);
					const uint32_t dest_addr = (dest + j) & 0xFFFFFC;

					if (dest_addr < ram_size)
						rsp->rdram[dest_addr >> 2] = (source_addr & 0x1000) ? rsp->imem[(source_addr & 0xfff) >> 2] : rsp->dmem[source_addr >> 2];

					j += 4;
				} while (j < length);
			}

			notify_dma(dma_write, dest, length);
			source = (source & 0x1000) | ((source + length) & 0xFFF);
			dest += length + (i < count ? skip : 0);
		} while (++i <= count);

		*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] = source;
		*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] = dest & 0xffffff;
		*rsp->cp0.cr[CP0_REGISTER_DMA_READ_LENGTH] =
			*rsp->cp0.cr[CP0_REGISTER_DMA_WRITE_LENGTH] = (length_reg & 0xff800000) | 0xff8;
#ifdef INTENSE_DEBUG
		log_rsp_mem_parallel();
#endif
	}
#endif

	int RSP_MTC0(RSP::CPUState *rsp, unsigned rd, unsigned rt)
	{
		uint32_t val = rsp->sr[rt];
		rd &= 15;
		const bool imem_changed = sync_dma(rsp, rd);
		if (rd >= CP0_REGISTER_CMD_START && dpc_write)
		{
			dpc_write(dpc_opaque, (rd - CP0_REGISTER_CMD_START) * 4, val, ~0u);
			return MODE_CONTINUE;
		}

		switch (static_cast<CP0Registers>(rd & 15))
		{
		case CP0_REGISTER_DMA_CACHE:
			if (dma_queue && dma_queue(dma_scheduler, rd, val)) break;
			*rsp->cp0.cr[CP0_REGISTER_DMA_CACHE] = val & 0x1ff8;
			break;

		case CP0_REGISTER_DMA_DRAM:
			if (dma_queue && dma_queue(dma_scheduler, rd, val)) break;
			*rsp->cp0.cr[CP0_REGISTER_DMA_DRAM] = val & 0xfffff8;
			break;

		case CP0_REGISTER_DMA_READ_LENGTH:
#ifdef PARALLEL_INTEGRATION
		case CP0_REGISTER_DMA_WRITE_LENGTH:
		{
			if (dma_queue && dma_queue(dma_scheduler, rd, val))
				return imem_changed ? MODE_CHECK_FLAGS : MODE_CONTINUE;
			const unsigned start = rsp->cycles;
			if (dma_track && rsp->cycle_limit != UINT32_MAX) {
				const unsigned length = ((val & 0xfff) | 7) + 1;
				const unsigned count = (val >> 12) & 255;
				if (rd == CP0_REGISTER_DMA_READ_LENGTH) {
					rsp->cycles += rsp_dma_transfer_cycles(length, count + 1);
					rsp->dma_write_end = 0;
				} else charge_dma_write(rsp, *rsp->cp0.cr[CP0_REGISTER_DMA_DRAM],
				                        *rsp->cp0.cr[CP0_REGISTER_DMA_CACHE], length, count);
				dma_track(dma_scheduler, start, rsp->cycles);
				// This instruction has charged the transfer through its final beat.
				// Retire it before resuming the microcode at that clock.
				const bool dma_changed = sync_dma(rsp, rd);
				return imem_changed || dma_changed ? MODE_CHECK_FLAGS : MODE_CONTINUE;
			}
			*rsp->cp0.cr[rd] = val;
			int mode = imem_changed ? MODE_CHECK_FLAGS : MODE_CONTINUE;
			if (rd == CP0_REGISTER_DMA_READ_LENGTH)
				mode = rsp_dma_read(rsp);
			else
				rsp_dma_write(rsp);
			if (dma_track) dma_track(dma_scheduler, start, rsp->cycles);
			return mode;
		}
#else
			*rsp->cp0.cr[CP0_REGISTER_DMA_READ_LENGTH] = val;
			return MODE_DMA_READ;
		case CP0_REGISTER_DMA_WRITE_LENGTH:
			*rsp->cp0.cr[CP0_REGISTER_DMA_WRITE_LENGTH] = val;
			break;
#endif

		case CP0_REGISTER_SP_STATUS:
			return rsp_status_write(rsp, val);
		case CP0_REGISTER_DMA_FULL:
		case CP0_REGISTER_DMA_BUSY:
			break; // Read-only from either processor.

		case CP0_REGISTER_SP_RESERVED:
			// CXD4 forces this to 0.
			*rsp->cp0.cr[CP0_REGISTER_SP_RESERVED] = 0;
			break;

		case CP0_REGISTER_CMD_START:
#ifdef INTENSE_DEBUG
			fprintf(stderr, "CMD_START 0x%x\n", val & 0xfffffff8u);
#endif
			*rsp->cp0.cr[CP0_REGISTER_CMD_START] = *rsp->cp0.cr[CP0_REGISTER_CMD_CURRENT] =
			    *rsp->cp0.cr[CP0_REGISTER_CMD_END] = val & 0xfffffff8u;
			break;

		case CP0_REGISTER_CMD_END:
#ifdef INTENSE_DEBUG
			fprintf(stderr, "CMD_END 0x%x\n", val & 0xfffffff8u);
#endif
			*rsp->cp0.cr[CP0_REGISTER_CMD_END] = val & 0xfffffff8u;

#ifdef PARALLEL_INTEGRATION
			renderer_process_commands();
#endif
			break;

		case CP0_REGISTER_CMD_CLOCK:
			*rsp->cp0.cr[CP0_REGISTER_CMD_CLOCK] = val;
			break;

		case CP0_REGISTER_CMD_STATUS:
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] &= ~(!!(val & 0x1) << 0);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] |= (!!(val & 0x2) << 0);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] &= ~(!!(val & 0x4) << 1);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] |= (!!(val & 0x8) << 1);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] &= ~(!!(val & 0x10) << 2);
			*rsp->cp0.cr[CP0_REGISTER_CMD_STATUS] |= (!!(val & 0x20) << 2);
			*rsp->cp0.cr[CP0_REGISTER_CMD_TMEM_BUSY] &= !(val & 0x40) * -1;
			*rsp->cp0.cr[CP0_REGISTER_CMD_CLOCK] &= !(val & 0x200) * -1;
			break;

		case CP0_REGISTER_CMD_CURRENT:
		case CP0_REGISTER_CMD_BUSY:
		case CP0_REGISTER_CMD_PIPE_BUSY:
		case CP0_REGISTER_CMD_TMEM_BUSY:
			break;

		default:
			*rsp->cp0.cr[rd & 15] = val;
			break;
		}

		return imem_changed ? MODE_CHECK_FLAGS : MODE_CONTINUE;
	}
}
