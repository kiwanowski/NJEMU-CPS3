/******************************************************************************

	platform_driver.h

******************************************************************************/

#ifndef PLATFORM_DRIVER_H
#define PLATFORM_DRIVER_H

#include <stdbool.h>
#include <stddef.h>
#include "platform_memory_info.h"

struct cps3_worker;

typedef struct platform_driver
{
	/* Human-readable identifier. */
	const char *ident;
	/* Creates and initializes handle to platform driver.
	*
	* Returns: platform driver handle on success, otherwise NULL.
	**/
	void *(*init)(void);
	/* Stops and frees driver data. */
	void (*free)(void *data);
	void (*main)(void *data, int argc, char *argv[]);
	/* Captures normalized platform memory telemetry. Returns false when the
	 * platform cannot provide any useful memory information. R10 cache capacity
	 * is established by retained allocation probes; this is diagnostic data.
	 */
	bool (*queryMemoryInfo)(void *data, platform_memory_info_t *out);
	/* Optional pre-initialization hook for preserving launch metadata across
	 * platform resets. Called before init(), while argc/argv are intact. */
	void (*prepareLaunch)(int argc, char *argv[]);
	/* Optional: the device for diagnostics (model, firmware) as one line of
	 * text. Returns false when there is nothing to say. */
	bool (*describeDevice)(void *data, char *out, size_t size);
	/* Optional: a second processor that takes work from the renderer
	 * (cps3_worker_t): mode 1 the PSP's Media Engine, 2 a worker
	 * thread of the main CPU's (for emulators that lack it). NULL when it
	 * cannot be had; state says why, or how it runs. */
	const struct cps3_worker *(*startWorker)(void *data, int mode);
	/* once a frame, in the game and in its menus, and while a sleep is
	 * waited for (the processor given back for it, taken again after it) */
	void (*workerFrame)(void *data);
	/* gives the processor back */
	void (*stopWorker)(void *data);
	const char *(*workerState)(void *data);
	/* Optional: on, the device does not go to sleep until the call with off.
	 * A sleep that has been asked for before comes first. Not nested: see
	 * files_begin() in emulator_runtime.h. */
	void (*keepAwake)(void *data, bool on);

} platform_driver_t;


extern platform_driver_t *const platform_driver;

extern void *platform_data;

#endif /* PLATFORM_DRIVER_H */
