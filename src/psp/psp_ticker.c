#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <psptypes.h>
#include <time.h>
#include <psprtc.h>
#include <pspthreadman.h>
#include <kubridge.h>
#include "common/ticker_driver.h"
#include "psp/psp_sampler.h"

/* The Allegrex profiler: hardware event counters at 0xbc400000, laid out
   as PspDebugProfilerRegs (pspdebug.h). Only kernel mode can reach them;
   they are read a word at a time through kubridge's kuKernelPeekw() and
   enabled with kuKernelPokew(), which ARK and PRO CFW export from
   SystemControl. Not through kuKernelCall(): ARK's raises the thread's
   user level around the call, which flushes both caches twice and looks up
   a kernel function each time (about 50-100 us), and the builds that read
   the counters with it four times a frame froze on hardware. PPSSPP has
   no such counters. */
#define PROFILER_BASE   0xbc400000u
#define PROFILER_WORDS  20

enum
{
	PROF_ENABLE,
	PROF_SYSTEMCK,
	PROF_CPUCK,
	PROF_INTERNAL,
	PROF_MEMORY,
	PROF_COPZ,
	PROF_VFPU,
	PROF_SLEEP,
	PROF_BUS_ACCESS,
	PROF_UNCACHED_LOAD,
	PROF_UNCACHED_STORE,
	PROF_CACHED_LOAD,
	PROF_CACHED_STORE,
	PROF_I_MISS,
	PROF_D_MISS,
	PROF_D_WRITEBACK
};

typedef struct psp_ticker {
	int profiler;                    /* 0: not tried, 1: working, -1: unavailable */
	uint32_t regs[PROFILER_WORDS];
} psp_ticker_t;

/* the registers the counters use, one kernel read each */
static const uint8_t profiler_read_set[] = {
	PROF_SYSTEMCK, PROF_CPUCK, PROF_INTERNAL, PROF_MEMORY, PROF_COPZ, PROF_VFPU,
	PROF_SLEEP, PROF_UNCACHED_LOAD, PROF_UNCACHED_STORE, PROF_CACHED_LOAD,
	PROF_CACHED_STORE, PROF_I_MISS, PROF_D_MISS, PROF_D_WRITEBACK
};

static void profiler_read(psp_ticker_t *psp)
{
	size_t i;

	for (i = 0; i < sizeof(profiler_read_set); i++) {
		int reg = profiler_read_set[i];
		psp->regs[reg] = kuKernelPeekw((void *)(uintptr_t)(PROFILER_BASE + reg * 4u));
	}
}

static void profiler_enable(int on)
{
	kuKernelPokew((void *)(uintptr_t)(PROFILER_BASE + PROF_ENABLE * 4u), on ? 1u : 0u);
}

static void *psp_init(void) {
	psp_ticker_t *psp = (psp_ticker_t*)calloc(1, sizeof(psp_ticker_t));
	return psp;
}

static void psp_free(void *data) {
	psp_ticker_t *psp = (psp_ticker_t*)data;
	psp_sampler_free();
	if (psp && psp->profiler > 0)
		profiler_enable(0);
	free(psp);
}

static uint64_t psp_currentUs(void *data) {
	(void)data;
	return sceKernelGetSystemTimeWide();
}

static bool psp_readCpuCounters(void *data, uint32_t *counters)
{
	psp_ticker_t *psp = (psp_ticker_t *)data;
	const uint32_t *r;

	if (!psp || psp->profiler < 0)
		return false;
	if (psp->profiler == 0) {
		uint32_t first;

		/* without kubridge (or on PPSSPP) the calls do not reach the
		   registers: require the cycle counter to advance */
		psp->profiler = -1;
		memset(psp->regs, 0, sizeof(psp->regs));
		profiler_enable(1);
		profiler_read(psp);
		first = psp->regs[PROF_CPUCK];
		sceKernelDelayThread(1000);
		profiler_read(psp);
		if (psp->regs[PROF_CPUCK] == first)
			return false;
		psp->profiler = 1;
	} else {
		profiler_read(psp);
	}

	r = psp->regs;
	counters[TICKER_CPU_CYCLES] = r[PROF_CPUCK];
	counters[TICKER_CPU_STALL_MEMORY] = r[PROF_MEMORY];
	counters[TICKER_CPU_STALL_OTHER] = r[PROF_INTERNAL] + r[PROF_COPZ] + r[PROF_VFPU];
	counters[TICKER_CPU_SLEEP] = r[PROF_SLEEP];
	counters[TICKER_CPU_ICACHE_MISSES] = r[PROF_I_MISS];
	counters[TICKER_CPU_DCACHE_MISSES] = r[PROF_D_MISS];
	counters[TICKER_CPU_DCACHE_WRITEBACKS] = r[PROF_D_WRITEBACK];
	counters[TICKER_CPU_CACHED_ACCESSES] = r[PROF_CACHED_LOAD] + r[PROF_CACHED_STORE];
	counters[TICKER_CPU_UNCACHED_ACCESSES] = r[PROF_UNCACHED_LOAD] + r[PROF_UNCACHED_STORE];
	counters[TICKER_CPU_SYSTEM_CYCLES] = r[PROF_SYSTEMCK];
	return true;
}

/* the sampling profiler (psp_sampler.c) has one instance */
static bool psp_startSampling(void *data, const ticker_sampling_t *setup)
{
	(void)data;
	return psp_sampler_start(setup);
}

static void psp_sampleFrame(void *data, uint32_t frame_us, bool discard)
{
	(void)data;
	psp_sampler_frame(frame_us, discard);
}

static bool psp_writeSampleReport(void *data)
{
	(void)data;
	return psp_sampler_report();
}

static void psp_stopSampling(void *data)
{
	(void)data;
	psp_sampler_free();
}

ticker_driver_t ticker_psp = {
	"psp",
	psp_init,
	psp_free,
	psp_currentUs,
	psp_readCpuCounters,
	psp_startSampling,
	psp_sampleFrame,
	psp_writeSampleReport,
	psp_stopSampling,
};
