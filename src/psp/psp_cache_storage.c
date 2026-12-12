/******************************************************************************

	psp_cache_storage.c

	Read-only access to large cache files with the kernel's asynchronous
	I/O: a background read runs in the I/O manager's worker for the handle
	while the caller keeps emulating.

******************************************************************************/

#include <pspiofilemgr.h>
#include "common/cache_storage_driver.h"

#define MAX_HANDLES 4

/* the worker must issue a request as soon as it gets one, so it runs just
   above the emulation thread; it spends nearly all its time waiting for
   the Memory Stick */
#define ASYNC_PRIORITY (NJEMU_MAIN_THREAD_PRIORITY - 1)

static struct {
	SceUID fd;
	int pending;
} handles[MAX_HANDLES];

static int slot_of(int handle)
{
	return (handle >= 0 && handle < MAX_HANDLES && handles[handle].fd > 0) ? handle : -1;
}

static int psp_cache_open(const char *path)
{
	int i;

	for (i = 0; i < MAX_HANDLES; i++) {
		if (handles[i].fd > 0)
			continue;
		handles[i].fd = sceIoOpen(path, PSP_O_RDONLY, 0);
		if (handles[i].fd < 0) {
			handles[i].fd = 0;
			return -1;
		}
		handles[i].pending = 0;
		sceIoChangeAsyncPriority(handles[i].fd, ASYNC_PRIORITY);
		return i;
	}
	return -1;
}

static int psp_cache_finish_async(int handle, int wait, int64_t *bytes)
{
	SceInt64 res = -1;
	int h = slot_of(handle), r;

	if (h < 0 || !handles[h].pending)
		return -1;
	r = wait ? sceIoWaitAsync(handles[h].fd, &res) : sceIoPollAsync(handles[h].fd, &res);
	if (r == 1 && !wait)
		return 0;
	handles[h].pending = 0;
	if (r < 0 || res < 0)
		return -1;
	if (bytes)
		*bytes = res;
	return 1;
}

static int psp_cache_read_at(int handle, uint64_t offset, void *buffer, size_t size)
{
	int h = slot_of(handle);
	char *dst = (char *)buffer;

	if (h < 0)
		return 0;
	if (handles[h].pending)
		psp_cache_finish_async(h, 1, NULL);
	if (sceIoLseek(handles[h].fd, (SceOff)offset, PSP_SEEK_SET) != (SceOff)offset)
		return 0;
	while (size) {
		int n = sceIoRead(handles[h].fd, dst, size);
		if (n <= 0)
			return 0;
		dst += n;
		size -= (size_t)n;
	}
	return 1;
}

static void psp_cache_close(int handle)
{
	int h = slot_of(handle);

	if (h < 0)
		return;
	if (handles[h].pending)
		psp_cache_finish_async(h, 1, NULL);
	sceIoClose(handles[h].fd);
	handles[h].fd = 0;
}

static int psp_cache_read_at_async(int handle, uint64_t offset, void *buffer, size_t size)
{
	int h = slot_of(handle);

	if (h < 0 || handles[h].pending)
		return 0;
	if (sceIoLseek(handles[h].fd, (SceOff)offset, PSP_SEEK_SET) != (SceOff)offset)
		return 0;
	if (sceIoReadAsync(handles[h].fd, buffer, (SceSize)size) < 0)
		return 0;
	handles[h].pending = 1;
	return 1;
}

const cache_storage_driver_t cache_storage_psp = {
	psp_cache_open,
	psp_cache_read_at,
	psp_cache_close,
	NULL,
	psp_cache_read_at_async,
	psp_cache_finish_async,
};
