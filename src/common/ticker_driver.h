/******************************************************************************

	ticker_driver.h

******************************************************************************/

#ifndef TICKER_DRIVER_H
#define TICKER_DRIVER_H

#include <stdint.h>
#include <stdbool.h>
#include <sys/time.h>
#include <time.h>

/* Hardware CPU event counters (readCpuCounters). They wrap at 32 bits, so
   only the difference between two reads means anything. */
enum
{
	TICKER_CPU_CYCLES,             /* CPU clock cycles */
	TICKER_CPU_STALL_MEMORY,       /* cycles stalled waiting for memory */
	TICKER_CPU_STALL_OTHER,        /* cycles stalled for other reasons */
	TICKER_CPU_SLEEP,              /* cycles the CPU slept (idle) */
	TICKER_CPU_ICACHE_MISSES,
	TICKER_CPU_DCACHE_MISSES,
	TICKER_CPU_DCACHE_WRITEBACKS,
	TICKER_CPU_CACHED_ACCESSES,    /* cached loads and stores */
	TICKER_CPU_UNCACHED_ACCESSES,  /* uncached loads and stores */
	TICKER_CPU_SYSTEM_CYCLES,      /* the profiler's "system clock": counts at the CPU's rate */
	TICKER_CPU_COUNTERS
};

/* Statistical profiler setup (startSampling). */
typedef struct ticker_sampling
{
	uint32_t interval_us;          /* one sample this often, on every thread */
	/* the SH-2 recompiler's code buffer: its helpers in
	   [jit_start, jit_helpers_end), translated blocks up to jit_end */
	uintptr_t jit_start, jit_helpers_end, jit_end;
	const char *symbols_path;      /* the program's functions (njemu-tool elf-symbols) */
	const char *report_path;       /* the profile, rewritten by writeSampleReport */
	const char *build_id;          /* must match the symbol file's */
	const char *title;             /* first line of the report */
	uint32_t slow_frame_us;        /* frames longer than this count as slow */
} ticker_sampling_t;

typedef struct ticker_driver
{
	/* Human-readable identifier. */
	const char *ident;
	/* Creates and initializes handle to ticker driver.
	*
	* Returns: ticker driver handle on success, otherwise NULL.
	**/
	void *(*init)(void);
	/* Stops and frees driver data. */
   	void (*free)(void *data);
	uint64_t (*currentUs)(void *data);
	/* Optional (may be NULL): reads the hardware CPU event counters into
	 * counters[TICKER_CPU_COUNTERS]. The counters cover every thread.
	 *
	 * Returns: false when the platform cannot read them; a driver that
	 * fails once keeps returning false.
	 **/
	bool (*readCpuCounters)(void *data, uint32_t *counters);
	/* Optional (all may be NULL): a sampling profiler that records the
	 * interrupted program counter every interval on every thread.
	 * startSampling returns false when the platform cannot sample.
	 * sampleFrame ends a frame of frame_us: its samples count for all
	 * frames, and for slow frames when frame_us is over the setup's
	 * slow_frame_us; discard drops them (a pause). writeSampleReport
	 * rewrites the report with the totals so far. stopSampling must run
	 * before the program exits. */
	bool (*startSampling)(void *data, const ticker_sampling_t *setup);
	void (*sampleFrame)(void *data, uint32_t frame_us, bool discard);
	bool (*writeSampleReport)(void *data);
	void (*stopSampling)(void *data);

} ticker_driver_t;

extern ticker_driver_t *const ticker_driver;
extern void *ticker_data;

#endif /* TICKER_DRIVER_H */
