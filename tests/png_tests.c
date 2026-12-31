/******************************************************************************

	png_tests.c

	Writing a screenshot: what was saved is whole, another picture is never
	touched, and what could not be written does not stay there.

******************************************************************************/

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/******************************************************************************
	The Memory Stick: it has room for one file, the picture
******************************************************************************/

#define PICTURE		"ms0:/PICTURE/CPS3/warzard_01.png"
#define FILE_BYTES	(480 * 272 * 4)
#define OLDER		"an older picture"

static unsigned char data[FILE_BYTES];
static int bytes;		/* -1: there is no file */

/* An error is < 0, that is all: the PSP's C library makes -1 only of some of the
 * firmware's codes. And success of close() is not < 0 */
#define NO_DEVICE	((int)0x80020321)

static int room;		/* bytes that can still be written */
static bool away;		/* there is no Memory Stick */
static bool taken_out;		/* it is not there any more when the file is closed */
static int is_open, at, removed;

static int test_open(const char *path, int flags, ...)
{
	assert(!strcmp(path, PICTURE) && !is_open && !(flags & O_TRUNC));
	if (away)
		return NO_DEVICE;
	if (bytes < 0 && !(flags & O_CREAT)) {
		errno = ENOENT;
		return -1;
	}
	if (bytes < 0)
		bytes = 0;
	is_open = 1;
	at = 0;

	return 5;
}

static ssize_t test_write(int fd, const void *src, size_t n)
{
	assert(fd == 5 && is_open);
	if (n > (size_t)room)
		n = (size_t)room;
	room -= (int)n;
	assert(at + n <= FILE_BYTES);
	memcpy(data + at, src, n);
	at += (int)n;
	if (bytes < at)
		bytes = at;

	return (ssize_t)n;
}

static off_t test_lseek(int fd, off_t to, int from)
{
	assert(fd == 5 && is_open && to == 0 && from == SEEK_END);
	at = bytes;
	return at;
}

static int test_close(int fd)
{
	assert(fd == 5 && is_open);
	is_open = 0;
	return taken_out ? NO_DEVICE : 1;
}

static int test_remove(const char *path)
{
	assert(!strcmp(path, PICTURE) && !is_open);
	removed++;
	bytes = -1;
	return 0;
}

#define open test_open
#define write test_write
#define lseek test_lseek
#define close test_close
#define remove test_remove
#include "common/png.c"
#undef open
#undef write
#undef lseek
#undef close
#undef remove

/******************************************************************************
	The rest of the program
******************************************************************************/

void *video_data;

static uint16_t screen[BUF_WIDTH * SCR_HEIGHT];
static int messages;

void ui_popup(const char *text, ...)
{
	(void)text;
	messages++;
}

static void *test_frame(void *unused, int frame, int x, int y)
{
	(void)unused;
	(void)frame;
	(void)x;
	(void)y;
	return screen;
}

static video_driver_t test_video_driver = { .frameAddr = test_frame };
video_driver_t *video_driver = &test_video_driver;

/******************************************************************************
	Tests
******************************************************************************/

static void begin(void)
{
	bytes = -1;
	room = FILE_BYTES;
	away = taken_out = false;
	is_open = removed = messages = 0;
}

int main(void)
{
	int i, n, whole;

	for (i = 0; i < BUF_WIDTH * 40; i++)
		screen[i] = (uint16_t)(rand() & 0x7fff);

	begin();
	assert(save_png(PICTURE) == 1 && !messages && !removed && !is_open);
	assert(!memcmp(data, PNG_Signature, 8) && !memcmp(data + bytes - 8, "IEND", 4));
	whole = bytes;

	/* there is one already */
	begin();
	bytes = (int)strlen(OLDER);
	memcpy(data, OLDER, strlen(OLDER));
	assert(save_png(PICTURE) == 0 && messages && !removed && !is_open);
	assert(bytes == (int)strlen(OLDER) && !memcmp(data, OLDER, strlen(OLDER)));

	/* but not an empty one, of a program that was ended just then */
	begin();
	bytes = 0;
	assert(save_png(PICTURE) == 1 && bytes == whole && !messages);

	/* no room: what is there of it is removed */
	for (n = 0; n < whole; n += 499) {
		begin();
		room = n;
		assert(save_png(PICTURE) == 0 && bytes == -1 && messages && removed == 1 && !is_open);
	}
	begin();
	taken_out = true;
	assert(save_png(PICTURE) == 0 && messages == 1 && removed == 1);

	/* no Memory Stick, or no folder on it */
	begin();
	away = true;
	assert(save_png(PICTURE) == 0 && messages == 1 && !removed);

	puts("png_tests: all passed");
	return 0;
}
