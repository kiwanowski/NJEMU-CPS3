/******************************************************************************

	config_tests.c

	The settings files with a made-up Memory Stick, which can be pulled out in
	the middle, and the program can be ended there. The player's settings and
	scores must survive that.

******************************************************************************/

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "common/emulator_runtime.h"

/******************************************************************************
	The Memory Stick: a few files in memory
******************************************************************************/

#define FILE_BYTES	20000

static struct {
	char path[PATH_MAX];
	char data[FILE_BYTES];
	int bytes;
} files[4];

static struct {
	int file, at, flags;
	int bytes;			/* the file has them only when it is closed */
} handles[8];

/* An error is < 0, that is all: the PSP's C library makes -1 only of some of the
 * firmware's codes. And success of close() is not < 0 */
#define NO_DEVICE	((int)0x80020321)

static int calls, pulled_at, end_at;	/* just before this call */
static bool pulled;
static int damaged;			/* files can be opened, but not read (2: only their
					   first letters, 3: they do not even have a length) */
static int writes, deleted, folder = 1;
static int room;			/* bytes that can still be written */
static int locked;			/* in files_begin(): the PSP does not fall asleep */
static jmp_buf ended;

/* What happens before a call. false: the Memory Stick is not there */
static bool stick(void)
{
	assert(locked);
	calls++;
	if (calls == end_at)
		longjmp(ended, 1);
	if (calls == pulled_at)
		pulled = true;
	return !pulled;
}

static int file_at(const char *path)
{
	int i;

	for (i = 0; i < 4; i++)
		if (files[i].path[0] && !strcmp(files[i].path, path))
			return i;
	return -1;
}

static int test_open(const char *path, int flags, ...)
{
	int i, h;

	if (!stick())
		return NO_DEVICE;
	i = file_at(path);
	if (i < 0) {
		if (!(flags & O_CREAT) || !folder) {
			errno = ENOENT;
			return -1;
		}
		for (i = 0; files[i].path[0]; i++)
			assert(i < 3);
		strcpy(files[i].path, path);
		files[i].bytes = 0;
	}
	if (flags & O_TRUNC)
		files[i].bytes = 0;
	for (h = 0; handles[h].flags; h++)
		assert(h < 7);
	handles[h].file = i;
	handles[h].at = 0;
	handles[h].flags = (flags & O_ACCMODE) == O_RDONLY ? 1 : 2;
	handles[h].bytes = files[i].bytes;

	return h + 100;
}

static ssize_t test_read(int fd, void *dst, size_t n)
{
	int h = fd - 100, left;

	if (!stick())
		return NO_DEVICE;
	assert(handles[h].flags == 1);
	if (damaged == 1 || (damaged == 2 && handles[h].at >= 60))
		return -1;
	left = files[handles[h].file].bytes - handles[h].at;
	if (left <= 0)
		return 0;
	if (n > (size_t)left)
		n = (size_t)left;
	memcpy(dst, files[handles[h].file].data + handles[h].at, n);
	handles[h].at += (int)n;

	return (ssize_t)n;
}

static ssize_t test_write(int fd, const void *src, size_t n)
{
	int h = fd - 100, end;

	if (!stick())
		return NO_DEVICE;
	assert(handles[h].flags == 2);
	writes++;
	if (n > (size_t)room)
		n = (size_t)room;
	room -= (int)n;
	end = handles[h].at + (int)n;
	assert(end <= FILE_BYTES);
	memcpy(files[handles[h].file].data + handles[h].at, src, n);
	handles[h].at = end;
	if (handles[h].bytes < end)
		handles[h].bytes = end;

	return (ssize_t)n;
}

static off_t test_lseek(int fd, off_t to, int from)
{
	if (!stick())
		return NO_DEVICE;
	if (damaged == 3)
		return -1;
	if (from == SEEK_END)
		to += handles[fd - 100].bytes;
	else
		assert(from == SEEK_SET);
	handles[fd - 100].at = (int)to;
	return to;
}

static int test_close(int fd)
{
	const bool there = stick();
	const int h = fd - 100;

	assert(handles[h].flags);
	if (there && handles[h].flags == 2)
		files[handles[h].file].bytes = handles[h].bytes;
	handles[h].flags = 0;
	return there ? 1 : NO_DEVICE;
}

static int test_remove(const char *path)
{
	int i;

	files_begin();
	i = stick() ? file_at(path) : -1;
	if (i >= 0)
		files[i].path[0] = '\0';
	files_end();
	return i < 0 ? -1 : 0;
}

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* (sprintf) */
#endif
#define open test_open
#define read test_read
#define write test_write
#define lseek test_lseek
#define close test_close
#define remove test_remove
#include "common/config.c"
#undef open
#undef read
#undef write
#undef lseek
#undef close
#undef remove

/******************************************************************************
	What the settings are about
******************************************************************************/

char launchDir[PATH_MAX] = "ms0:/CPS3/", startupDir[PATH_MAX];
int input_map[MAX_INPUTS];
int option_autoframeskip, option_controller, option_display_mode, option_fps_offset_x;
int option_fps_offset_y, option_frameskip, option_samplerate, option_showfps;
int option_sound_enable, option_sound_volume, option_speedlimit, option_video_backend;
int option_video_filter, option_vsync;

bool files_begin(void) { locked++; return !pulled; }
void files_end(void) { assert(locked > 0); locked--; }
bool emu_test_fast(void) { return false; }
void emu_test_apply_fast(void) {}
bool power_has_capability(uint32_t capability) { (void)capability; return true; }

void delete_files(const char *dir, const char *pattern)
{
	(void)dir;
	(void)pattern;
	deleted++;
}

/******************************************************************************
	Tests
******************************************************************************/

#define GAME_INI	"ms0:/CPS3/config/warzard.ini"
#define NJEMU_INI	"ms0:/CPS3/njemu.ini"

static void no_trouble(void)
{
	int h;

	for (h = 0; h < 8; h++)
		assert(!handles[h].flags);	/* a file that was left open */
	assert(!locked && !inifile_text);
	calls = pulled_at = end_at = writes = damaged = 0;
	pulled = false;
	room = FILE_BYTES;
}

/* what a player could have chosen */
static void choose(int volume, int button)
{
	option_sound_volume = volume;
	option_showfps = 1;
	input_map[P1_LP] = input_map[P1_MP] = input_map[P1_HP] = button;
	input_map[SNAPSHOT] = PLATFORM_PAD_L | PLATFORM_PAD_R;
	input_map[SWPLAYER] = button;
}

static bool has_choice(int volume, int button)
{
	return option_sound_volume == volume && option_showfps == 1
		&& input_map[P1_LP] == button && input_map[P1_HP] == button
		&& input_map[SNAPSHOT] == (PLATFORM_PAD_L | PLATFORM_PAD_R)
		&& input_map[SWPLAYER] == button;
}

static void forget(void)
{
	option_sound_volume = option_showfps = 99;
	memset(input_map, 0x55, sizeof(input_map));
}

static bool file_has(int volume, int button)
{
	bool good;

	no_trouble();
	forget();
	load_gamecfg("warzard");
	assert(!writes);
	good = has_choice(volume, button);
	no_trouble();

	return good;
}

static void test_round_trip(void)
{
	int bytes;

	/* without a file: the default settings, and there is one */
	no_trouble();
	load_gamecfg("warzard");
	assert(option_sound_volume == 10 && input_map[P1_LP] == PLATFORM_PAD_B3);
	assert(file_at(GAME_INI) == 0 && writes == 1);

	choose(10, PLATFORM_PAD_B2);
	assert(save_gamecfg("warzard") == 1 && writes == 2);
	bytes = files[0].bytes;
	assert(file_has(10, PLATFORM_PAD_B2));

	/* nothing has changed: the Memory Stick is left alone */
	assert(save_gamecfg("warzard") == 1 && !writes);

	/* a shorter text: nothing of the old one is left at the end */
	choose(9, 0);
	input_map[SERV_SWITCH] = 0;
	assert(save_gamecfg("warzard") == 1 && writes == 1 && files[0].bytes == bytes);
	assert(file_has(9, 0) && input_map[SERV_SWITCH] == 0);
	assert(save_gamecfg("warzard") == 1 && !writes);

	/* files that cannot be one of ours: too long, and as long as just possible */
	memset(files[0].data, 'x', FILE_BYTES);
	files[0].bytes = FILE_BYTES;
	assert(save_gamecfg("warzard") == 1 && files[0].bytes < 2000);
	assert(file_has(9, 0));
	memset(files[0].data, 'x', FILE_BYTES);
	files[0].bytes = INIFILE_SIZE;
	assert(save_gamecfg("warzard") == 1 && files[0].bytes == INIFILE_SIZE);
	assert(file_has(9, 0));
	files[0].bytes = INIFILE_SIZE + 1;
	assert(save_gamecfg("warzard") == 1 && files[0].bytes < 2000);
	assert(file_has(9, 0));
}

/* (setjmp() in a function of its own, or its caller's variables could be lost) */
static void save_until_the_end(void)
{
	if (!setjmp(ended))
		save_gamecfg("warzard");
	else {
		free(inifile_text);
		inifile_text = NULL;
		memset(handles, 0, sizeof(handles));
		locked = 0;
	}
}

/* The stick is pulled out before any of the calls, or the program is ended there. One text
 * is longer than the other, and the file has been as long as the longer one before */
static void test_saving(void)
{
	static const int button[2] = { PLATFORM_PAD_B3, PLATFORM_PAD_B3 | PLATFORM_PAD_B4 | PLATFORM_PAD_L };
	int n, last, i, ok;

	choose(8, button[1]);
	no_trouble();
	assert(save_gamecfg("warzard"));
	last = calls;
	for (i = 0; i < 4; i++)
		for (n = 1; n <= last; n++) {
			no_trouble();
			choose(8, button[i & 1]);
			assert(save_gamecfg("warzard"));
			no_trouble();
			choose(7, button[!(i & 1)]);
			if (i & 2) {
				end_at = n;
				save_until_the_end();
				ok = 0;
			} else {
				pulled_at = n;
				ok = save_gamecfg("warzard");
				/* (it was already there, only the first of two open()s failed) */
				assert(!ok);
			}
			assert(file_has(7, button[!(i & 1)]) || file_has(8, button[i & 1]));
		}
	assert(last == 8);

	/* no room, not even for all of a new file: it says so. An older file has its room */
	no_trouble();
	files[0].path[0] = '\0';
	room = 100;
	choose(5, button[0]);
	assert(!save_gamecfg("warzard"));
	no_trouble();
	assert(save_gamecfg("warzard") && file_has(5, button[0]));

	/* a file that was cut off, by an older version for example */
	files[0].bytes = 0;
	assert(save_gamecfg("warzard"));
	assert(file_has(5, button[0]));

	/* one that cannot be read any more is replaced, whatever its length was */
	i = files[0].bytes;
	choose(8, button[1]);
	assert(save_gamecfg("warzard") && files[0].bytes > i);
	for (n = 1; n <= 3; n++) {
		no_trouble();
		choose(5, button[0]);
		damaged = n;
		assert(save_gamecfg("warzard"));
		assert(files[0].bytes == i && file_has(5, button[0]));
	}

	/* a folder that is missing */
	files[0].path[0] = '\0';
	folder = 0;
	assert(!save_gamecfg("warzard"));
	folder = 1;
	assert(save_gamecfg("warzard") && file_has(5, button[0]));
}

static void test_program_settings(void)
{
	int n, last;

	no_trouble();
	load_settings();
	assert(file_at(NJEMU_INI) == 1 && !startupDir[0]);
	strcpy(startupDir, "ms0:/ROMS/Capcom = 1");
	no_trouble();
	save_settings();
	assert(writes == 1);

	no_trouble();
	load_settings();
	last = calls;
	assert(!strcmp(startupDir, "ms0:/ROMS/Capcom = 1") && !deleted && !writes);

	/* "23" that was cut off is not another version: that deletes all scores */
	for (n = 1; n <= last; n++) {
		no_trouble();
		startupDir[0] = '\0';
		pulled_at = n;
		load_settings();
		assert(!deleted && !writes && ini_version == INIVERSION);
		assert(!strcmp(startupDir, "ms0:/ROMS/Capcom = 1") || !startupDir[0]);
	}
	for (n = 1; n <= 3; n++) {
		no_trouble();
		damaged = n;
		load_settings();
		assert(!deleted && !writes && ini_version == INIVERSION);
	}

	/* a line that could not be read again is left out, and the others are saved */
	no_trouble();
	memset(startupDir, 'x', LINEBUF_SIZE);
	startupDir[LINEBUF_SIZE] = '\0';
	option_fps_offset_x = 7;
	save_settings();
	startupDir[0] = '\0';
	load_settings();
	assert(!startupDir[0] && option_fps_offset_x == 7 && !deleted);
	memset(startupDir, 'x', LINEBUF_SIZE - 18);	/* StartupDir = "..." and the line's end */
	startupDir[LINEBUF_SIZE - 18] = '\0';
	save_settings();
	startupDir[0] = '\0';
	load_settings();
	assert(strlen(startupDir) == LINEBUF_SIZE - 18 && option_fps_offset_x == 7);

	/* the settings of another version are not used, as before */
	no_trouble();
	ini_version = INIVERSION - 1;
	save_settings();
	load_settings();
	assert(deleted == 2 && ini_version == INIVERSION && !startupDir[0] && option_fps_offset_x == 0);
	deleted = 0;
}

int main(void)
{
	test_round_trip();
	test_saving();
	test_program_settings();
	puts("config_tests: all passed");
	return 0;
}
