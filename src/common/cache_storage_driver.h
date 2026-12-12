/******************************************************************************
 *
 * cache_storage_driver.h
 *
 * Optional platform accelerator for large read-only cache files.
 *
 ******************************************************************************/

#ifndef CACHE_STORAGE_DRIVER_H
#define CACHE_STORAGE_DRIVER_H

#include <stddef.h>
#include <stdint.h>

typedef struct cache_storage_driver
{
	/* Returns a handle >= 0, or -1. */
	int (*open)(const char *path);
	/* Returns nonzero when all 'size' bytes were read. */
	int (*readAt)(int handle, uint64_t offset, void *buffer, size_t size);
	/* Waits for a background read still running on 'handle', then closes it. */
	void (*close)(int handle);
	void (*profile)(int handle, const char *name); /* Optional diagnostic snapshot. */
	/* Optional background read, one at a time per handle: returns nonzero
	 * when the read has started; 'buffer' belongs to it until finishAsync()
	 * has reported the result. */
	int (*readAtAsync)(int handle, uint64_t offset, void *buffer, size_t size);
	/* Returns 1 when the background read has completed (its byte count in
	 * *bytes), 0 while it is still running (only when wait == 0) and -1 on
	 * failure or when no read was started. */
	int (*finishAsync)(int handle, int wait, int64_t *bytes);
} cache_storage_driver_t;

extern const cache_storage_driver_t *const cache_storage_driver;

#endif /* CACHE_STORAGE_DRIVER_H */
