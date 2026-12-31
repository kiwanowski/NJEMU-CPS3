/******************************************************************************

	cps3_saving_tests.c

	A game from its start until it is left (cps3drv.c), with a PSP that falls
	asleep at any moment, and a Memory Stick that is away for a while after
	that. The player's scores and settings must survive it, a game must not
	stop loading because of it, what was chosen in the menu must happen, and a
	message must be true. Also what a screenshot shows.

******************************************************************************/

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "common/emulator_runtime.h"
#include "common/runtime_paths.h"

/******************************************************************************
	The Memory Stick: a folder in the build folder, or not there
******************************************************************************/

#define STICK		"cps3_saving_tests.tmp/"
#define SCORES		STICK "nvram/test.nv"
#define CACHE_FILE	STICK "cache/test.c3f"
#define NEVER		1000000
#define NO_DEVICE	((int)0x80020321)	/* (on a PSP not every error is -1) */
#define PAUSES		19	/* how often files_begin() waits until it gives up */

volatile int Loop, Sleep, sleep_count;

static int calls, sleep_at;	/* the PSP falls asleep just before this access */
static int away, waits;		/* then the stick is away for this many pauses */
static int away_calls, misses;	/* or for this many accesses, if it is not waited for */
static int pauses;
static bool gone;		/* it was waited for in vain */
static int depth;		/* in files_begin(): the PSP cannot fall asleep */
static bool sleep_due;		/* but afterwards */
static int home_call;		/* HOME is used just before this access */
static int sleeps, opened_at[256];	/* sleeps until then: what is open does not survive one */
static bool scores_locked;	/* write protected */
static bool scores_unreadable;
static bool no_room, taken_out;	/* not all is written; it fails only when the file is closed */
static bool cache_locked;	/* the cache file cannot be opened */
static int blocks;		/* of memory, in use */
static uint8_t eeprom[8], written[sizeof(eeprom)];
static size_t written_bytes;	/* the file has them only when it is closed */

static void sleep_mode(void)
{
	sleeps++;
	sleep_count++;
	waits = away;
	misses = away_calls;
}

/* before each access. false: the Memory Stick is not there */
static bool stick(void)
{
	assert(calls < 10000);		/* (or the game is started again and again) */
	if (++calls == sleep_at) {
		if (depth)
			sleep_due = true;
		else
			sleep_mode();
	}
	/* (HOME's callback says so again and again) */
	if (home_call && calls >= home_call)
		Loop = LOOP_EXIT;
	if (misses && misses--)
		return false;
	return !waits;
}

/* as in emumain.c, which has a test of its own */
bool files_begin(void)
{
	int tries;

	if (!depth)
		stick();		/* asleep just before is possible */
	depth++;
	for (tries = 1; (waits || misses) && !gone && tries <= PAUSES; tries++) {
		pauses++;
		if (waits)
			waits--;
		misses = 0;
	}
	gone = waits != 0;
	return !gone;
}

void files_end(void)
{
	assert(depth > 0);
	if (!--depth && sleep_due) {
		sleep_due = false;
		sleep_mode();
	}
}

static int opened(int fd)
{
	assert(fd < 256);
	if (fd >= 0)
		opened_at[fd] = sleeps;
	return fd;
}

static bool alive(int fd)
{
	return stick() && opened_at[fd] == sleeps;
}

static int test_open(const char *path, int flags, ...)
{
	if (!stick())
		return NO_DEVICE;
	if (scores_locked && flags != O_RDONLY && !strcmp(path, SCORES))
		return -1;
	if (cache_locked && !strcmp(path, CACHE_FILE))
		return -1;
	return opened(open(path, flags, 0644));
}

static ssize_t test_read(int fd, void *dst, size_t n)
{
	return alive(fd) ? read(fd, dst, n) : NO_DEVICE;
}

static ssize_t test_write(int fd, const void *src, size_t n)
{
	assert(depth);
	if (!alive(fd))
		return NO_DEVICE;
	assert(n == sizeof(written));
	if (no_room)
		return (ssize_t)n / 2;
	memcpy(written, src, n);
	written_bytes = n;
	return (ssize_t)n;
}

static off_t test_lseek(int fd, off_t to, int from)
{
	return alive(fd) ? lseek(fd, to, from) : NO_DEVICE;
}

static int test_close(int fd)
{
	bool good = alive(fd) && !(taken_out && written_bytes);

	if (good && written_bytes)
		assert(write(fd, written, written_bytes) == (ssize_t)written_bytes);
	written_bytes = 0;
	close(fd);
	return good ? 1 : NO_DEVICE;	/* (success is not < 0) */
}

static FILE *test_fopen(const char *path, const char *mode)
{
	FILE *f = NULL;

	if (stick() && !(scores_unreadable && !strcmp(path, SCORES)))
		f = fopen(path, mode);
	if (f)
		opened(fileno(f));
	return f;
}

/* (of a file that dies just then a part may still come) */
static size_t test_fread(void *dst, size_t size, size_t n, FILE *f)
{
	return fread(dst, size, alive(fileno(f)) ? n : n / 2, f);
}

static size_t test_fwrite(const void *src, size_t size, size_t n, FILE *f)
{
	return alive(fileno(f)) && !no_room ? fwrite(src, size, n, f) : n / 2;
}

/* (a file that dies while it is written loses its size: that would be written last of all) */
static int test_fclose(FILE *f)
{
	const bool good = alive(fileno(f));

	fflush(f);
	if (!good && (fcntl(fileno(f), F_GETFL) & O_ACCMODE) != O_RDONLY)
		assert(ftruncate(fileno(f), 0) == 0);
	fclose(f);
	return good ? 0 : EOF;
}

static int test_rename(const char *path, const char *to)
{
	return stick() ? rename(path, to) : -1;
}

/* (the PSP's C library knows only -1 for an error here, and says that it is done) */
static int test_remove(const char *path)
{
	return stick() ? remove(path) : 0;
}

static int test_stat(const char *path, struct stat *st)
{
	return stick() ? stat(path, st) : -1;
}

static int test_mkdir(const char *path, mode_t mode)
{
	return stick() ? mkdir(path, mode) : -1;
}

static void *test_malloc(size_t n)
{
	blocks++;
	return malloc(n);
}

static void *test_calloc(size_t n, size_t size)
{
	blocks++;
	return calloc(n, size);
}

static void test_free(void *p)
{
	blocks -= p != NULL;
	free(p);
}

static int test_usleep(unsigned us)
{
	(void)us;
	abort();
}

#define open test_open
#define read test_read
#define write test_write
#define lseek test_lseek
#define close test_close
#define fopen test_fopen
#define fread test_fread
#define fwrite test_fwrite
#define fclose test_fclose
#define rename test_rename
#define remove test_remove
#define stat(path, st) test_stat(path, st)
#define mkdir test_mkdir
#define malloc test_malloc
#define calloc test_calloc
#define free test_free
#define usleep test_usleep
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic ignored "-Wformat-truncation"	/* (its paths have room for 1,023 letters) */
#endif
#include "cps3/cps3drv.c"
#undef open
#undef read
#undef write
#undef lseek
#undef close
#undef fopen
#undef fread
#undef fwrite
#undef fclose
#undef rename
#undef remove
#undef stat
#undef mkdir
#undef malloc
#undef calloc
#undef free
#undef usleep

/******************************************************************************
	The settings (config.c is tested with the file browser): only a volume
******************************************************************************/

#define DEFAULT_VOLUME	1

static int volume, volume_there;	/* in use; in the settings file */
static bool settings_locked;

void load_gamecfg(const char *name)
{
	assert(!strcmp(name, "test") && depth);
	volume = stick() ? volume_there : DEFAULT_VOLUME;
}

int save_gamecfg(const char *name)
{
	assert(!strcmp(name, "test") && depth);
	if (!stick() || settings_locked)
		return 0;
	volume_there = volume;
	return 1;
}

/******************************************************************************
	The player
******************************************************************************/

static const int *plan;		/* what is chosen in the game's menu, one after the other */
static int played, reached;	/* how often; the scores by then */
static int starts;		/* how often it is loaded, also in vain */
static bool started;
static int lines;		/* on the loading screen */
static bool first_line;		/* the next one is the first of a start */
static bool switch_used;	/* the power switch, in the menu: as long as the program has the
				   second processor, the PSP does not fall asleep */
static bool list_saved;		/* the list of compiled code */
#define MENU	-1		/* for the plan: the menu is opened, and the game goes on */
static bool menu;
static int scores_in_menu;	/* on the Memory Stick */
static char message[256];
static int messages, message_at;	/* the last one: after so many accesses */
static bool home_in_message, game_fails;

/* the scores on the Memory Stick. -1: none, or not all of them */
static int scores_there(void)
{
	uint8_t there[sizeof(eeprom) + 1];
	int fd = open(SCORES, O_RDONLY), n;

	if (fd < 0)
		return -1;
	n = (int)read(fd, there, sizeof(there));
	close(fd);
	return n == sizeof(eeprom) && !memcmp(there, there + 1, sizeof(eeprom) - 1) ? there[0] : -1;
}

/* the screen, in test_screenshot() */
static int skipping = -1;	/* so many frames after each one that is drawn. -1: none is drawn */
static int skip_counter;
static int frame, drawn, shown;	/* by number: this one, the last one drawn, the one on the screen */
static int draws, screenshots;
static int popup;		/* a message is still there for so many frames */
static bool popup_shown;
static int resets, resets_before;	/* of the FPS display: so far, and when the game last ran */
static const int *pressed_at;	/* the screenshot buttons, in these two frames */

void cps3_run_frame(void)
{
	frame++;
	resets_before = resets;
	if (started) {
		/* the game begins with what is on the Memory Stick */
		const int there = scores_unreadable ? -1 : scores_there();

		started = false;
		assert(eeprom[0] == (there < 0 ? 0 : there));
		assert(volume == volume_there);
	}
	assert(!memcmp(eeprom, eeprom + 1, sizeof(eeprom) - 1));
	reached = eeprom[0] + 1;
	memset(eeprom, reached, sizeof(eeprom));
	volume++;
	if (game_fails)
		fatalerror("CPS3: cannot go on");
	else if (plan[played] == MENU)
		menu = true;
	else
		Loop = plan[played];
	played++;
}

void fatalerror(const char *text, ...)
{
	va_list arg;

	va_start(arg, text);
	vsnprintf(message, sizeof(message), text, arg);
	va_end(arg);
	message_at = calls;
	fatal_error = 1;
	Loop = LOOP_BROWSER;
}

void show_fatal_error(void)
{
	assert(!depth);
	if (home_call && calls >= home_call)
		Loop = LOOP_EXIT;
	if (fatal_error) {
		messages += Loop != LOOP_EXIT;	/* (else it would not be shown) */
		if (home_in_message)
			Loop = LOOP_EXIT;
	}
	fatal_error = 0;
}

/******************************************************************************
	The rest of the program, as far as cps3drv.c needs it
******************************************************************************/

#pragma GCC diagnostic ignored "-Wunused-parameter"

static bool paged;

static const cps3_worker_t second_processor;

static const struct cps3_worker *take_processor(void *data, int mode)
{
	return &second_processor;
}

static void give_processor_back(void *data)
{
	if (switch_used)
		sleep_mode();
	switch_used = false;
}

static void nothing(void *data) {}
static uint64_t no_time(void *data) { return 0; }
static platform_driver_t test_platform = {
	.startWorker = take_processor, .stopWorker = give_processor_back
};
static void present(void *data, uint8_t layer, const RECT *src, const RECT *dst) {}
static void upload(void *data, uint8_t layer) {}
static void upload_rect(void *data, uint8_t layer, int x, int y, int w, int h, const uint16_t *src, int pitch) {}
static video_driver_t test_video = {
	.clearScreen = nothing, .beginFrame = nothing, .endFrame = nothing, .presentDirectTexture = present,
	.commitTextureUpdates = upload, .writeDirectTextureRect = upload_rect
};
static ticker_driver_t test_ticker = { .currentUs = no_time };
static struct sound_t test_sound;

platform_driver_t *const platform_driver = &test_platform;
video_driver_t *video_driver = &test_video;
ticker_driver_t *const ticker_driver = &test_ticker;
thread_driver_t *const thread_driver = NULL;
const cache_storage_driver_t *const cache_storage_driver = NULL;
void *platform_data, *video_data, *ticker_data;
struct sound_t *sound = &test_sound;

const char njemu_build_id[] = "test";
char launchDir[PATH_MAX] = STICK, game_name[16] = "test", parent_name[16];
int fatal_error;
uint32_t frames_late;
int option_autoframeskip, option_display_mode, option_frameskip, option_sound_enable;
int option_speedlimit, option_vsync;

bool emu_test_exit_after_init(void) { return false; }
/* (these are in emumain.c and ui.c) */
static bool kept;
void autoframeskip_reset(void)
{
	skip_counter = 0;
	resets++;
}
void keep_this_frame(void) { kept = true; }
uint8_t skip_this_frame(void) { return !kept && (skipping < 0 || skip_counter % (skipping + 1)); }
void update_screen(void)
{
	if (!skip_this_frame()) {
		shown = drawn;
		popup_shown = popup > 0;
	}
	popup -= popup > 0;
	kept = false;
	skip_counter++;
}
void save_snapshot(void)
{
	/* the game as it is now, with its FPS, without the message about the one before */
	assert(shown == frame && !popup_shown && (!frame || resets == resets_before));
	popup = 5;
	screenshots++;
}
void showmenu(void) { scores_in_menu = scores_there(); }
void ui_popup(const char *text, ...) {}
void ui_popup_reset(void) { popup = 0; }
void video_get_pixel_aspect_ratio(int *numerator, int *denominator) { *numerator = *denominator = 1; }
void msg_printf(const char *text, ...)
{
	/* what an earlier start has left there is not shown again */
	assert(!first_line || !lines);
	first_line = false;
	lines++;
}
void msg_screen_clear(void) { lines = 0; }
void error_memory(const char *name) { fatalerror("no memory for %s", name); }
/* (these two are shown at once, on the loading screen) */
static void loading_error(const char *name, const char *trouble)
{
	file_close();
	snprintf(message, sizeof(message), "%s is %s", name, trouble);
	msg_printf("%s\n", message);
	message_at = calls;
	messages++;
	Loop = LOOP_BROWSER;
}
void error_crc(const char *name) { loading_error(name, "damaged"); }
void error_file(const char *name) { loading_error(name, "missing"); }
uint32_t gamepad_count(void) { return 1; }
uint32_t poll_gamepad_index(uint32_t controller)
{
	return pressed_at && (frame == pressed_at[0] || frame == pressed_at[1]) ? PLATFORM_PAD_L : 0;
}
bool pad_menu_combo_pressed(uint32_t buttons)
{
	bool pressed = menu;

	menu = false;
	return pressed;
}
void pad_wait_clear(void) {}
int32_t power_query_bus_clock_mhz(void) { return 0; }
int32_t power_query_cpu_clock_mhz(void) { return 0; }
int32_t power_query_firmware_cpu_clock_mhz(void) { return 0; }
int sound_thread_start(void) { return 1; }
void sound_thread_stop(void) {}
void sound_thread_enable(int enable) {}
void sound_thread_notify_power_event(int suspending) {}
void sound_thread_pause(int pause) {}
void sound_thread_reset_producer(void) {}

/* the core */
uint16_t cps3_input[4];
cps3_profile_t cps3_profile;
uint64_t (*cps3_profile_clock)(void);
cps3_stats_t cps3_stats;
static const cps3_rom_t test_roms[] = {
	{ .name = "program", .size = 32, .crc = 1, .type = CPS3_ROM_PRG },
	{ .name = "graphics", .size = 32, .crc = 2, .type = CPS3_ROM_GFX },
	{ .name = "graphics", .size = 32, .crc = 2, .type = CPS3_ROM_GFX }
};
static const cps3_game_t test_game = { .name = "test", .fullname = "Test", .year = "1996" };
static const cps3_game_t game_with_roms = {
	.name = "test", .fullname = "Test", .year = "1996", .roms = test_roms, .rom_count = 3
};
static bool with_roms, rom_missing, rom_damaged;
static int openings, good_ones;	/* the first ones of a start are there and not damaged after all */
static int graphics;		/* so many were opened to make the cache file */
static uint32_t rom;		/* the one that is open, by its CRC. 0: none */
static int rom_opened_at;

rom_file_open_result_t file_open(const char *name, const char *parent, uint32_t crc)
{
	/* (the cache file is not finished after HOME: that would take too long) */
	assert(Loop == LOOP_EXEC);
	file_close();
	if (!stick() || (rom_missing && openings >= good_ones))
		return ROM_FILE_OPEN_NOT_FOUND;
	rom = crc;
	rom_opened_at = sleeps;
	openings++;
	graphics += crc == 2;
	return ROM_FILE_OPEN_OK;
}

size_t file_read(void *dst, size_t length)
{
	bool damaged = rom_damaged && openings > good_ones;
	size_t n = stick() && rom_opened_at == sleeps && !damaged ? length : length / 2;

	assert(rom);
	memset(dst, 'a' + (int)rom, n);
	memset((char *)dst + n, '?', length - n);
	return n;
}

int file_close(void)
{
	rom = 0;
	return 1;
}

const cps3_game_t *cps3_find_game(const char *name)
{
	starts++;
	openings = 0;
	first_line = true;
	return with_roms ? &game_with_roms : &test_game;
}

uint32_t cps3_game_user_size(const cps3_game_t *game) { return 64; }
int cps3_game_rom_layout(const cps3_game_t *game, int index, cps3_rom_layout_t *layout)
{
	*layout = (cps3_rom_layout_t){ .type = CPS3_ROM_GFX, .offset = index == 2 ? 32 : 0, .stride = 1 };
	return 1;
}
void cps3_rom_place(int index, const uint8_t *data, uint32_t size)
{
	assert(size == test_roms[index].size && data[0] == 'a' + index + 1 && data[size - 1] == data[0]);
}
int cps3_finish_load(void) { return 1; }
void cps3_reset(void) {}
uint8_t *cps3_eeprom_data(void) { return eeprom; }
uint32_t cps3_eeprom_size(void) { return sizeof(eeprom); }
void cps3_set_color_converter(cps3_color_converter_t conv) {}
int cps3_set_worker(const cps3_worker_t *worker) { return 1; }
int cps3_set_strip_rows(int rows) { return rows; }
int cps3_set_resolve_variant(int variant) { return variant; }
int cps3_render(uint16_t *dst, int pitch, int *width, int *height)
{
	drawn = frame;
	draws++;
	return 0;
}
void cps3_sound_render(int16_t *buffer, int samples, int rate) {}
void cps3_set_profile_clock(uint64_t (*now_us)(void)) {}
uint32_t cps3_debug_pc(void) { return 0; }
uint32_t cps3_program_held(void) { return 0; }
int cps3_flash_is_paged(void) { return paged; }
uint32_t cps3_flash_grow(uint32_t keep_free) { return 0; }
uint32_t cps3_flash_plan_load(const char *path) { return 0; }
int cps3_flash_plan_save(const char *path) { return 0; }
const cps3_flash_stats_t *cps3_flash_stats(void) { static cps3_flash_stats_t none; return &none; }
const uint32_t *cps3_drc_blocks(uint32_t *count) { *count = 1; return NULL; }
void cps3_drc_ahead_begin(const uint32_t *pcs, uint32_t count) {}
int cps3_drc_ahead(void) { return 0; }
uint32_t cps3_drc_list_load(const char *path, const char *set, uint32_t *pcs, uint32_t max) { return 0; }
uint32_t cps3_drc_list_seed(const char *path, const char *set, uint32_t *pcs, uint32_t max, uint32_t loaded) { return 0; }
int cps3_drc_list_save(const char *path, const char *set)
{
	assert(depth);
	/* it may take the last room on the Memory Stick: after the scores */
	assert(scores_locked || scores_unreadable || no_room || taken_out || waits || scores_there() == eeprom[0]);
	return list_saved = stick();
}

int cps3_init(const cps3_game_t *game, const cps3_config_t *config)
{
	paged = config->user_paged;
	started = true;
	memset(eeprom, 0, sizeof(eeprom));
	return 1;
}

void cps3_exit(void)
{
	memset(eeprom, 0xee, sizeof(eeprom));
}

/******************************************************************************
	Tests
******************************************************************************/

static void put_file(const char *path, int letter, size_t bytes)
{
	char data[64];
	FILE *f = fopen(path, "wb");

	assert(f && bytes <= sizeof(data));
	memset(data, letter, bytes);
	assert(fwrite(data, 1, bytes, f) == bytes);
	fclose(f);
}

static void remove_all(void)
{
	unlink(SCORES);
	unlink(CACHE_FILE "/x");
	rmdir(CACHE_FILE);
	unlink(CACHE_FILE);
	unlink(CACHE_FILE ".tmp/x");
	rmdir(CACHE_FILE ".tmp");
	unlink(CACHE_FILE ".tmp");
	rmdir(STICK "nvram");
	rmdir(STICK "cache");
	rmdir(STICK);
}

/* a game with scores (10) and settings (volume 3) that were saved earlier */
static void begin(void)
{
	remove_all();
	mkdir(STICK, 0755);
	mkdir(STICK "nvram", 0755);
	mkdir(STICK "cache", 0755);
	put_file(SCORES, 10, sizeof(eeprom));
	put_file(CACHE_FILE, 0, 64);
	volume_there = 3;
	calls = sleep_at = away = waits = away_calls = misses = pauses = home_call = 0;
	reached = messages = message_at = starts = graphics = good_ones = 0;
	gone = sleep_due = with_roms = rom_missing = rom_damaged = cache_locked = false;
	scores_locked = scores_unreadable = settings_locked = no_room = taken_out = false;
	switch_used = home_in_message = game_fails = list_saved = false;
	message[0] = '\0';
}

/* what all of the cache file consists of, or -1 */
static int cache_there(void)
{
	uint8_t there[64 + 1];
	int fd = open(CACHE_FILE, O_RDONLY), n;

	if (fd < 0)
		return -1;
	n = (int)read(fd, there, sizeof(there));
	close(fd);
	return n == 64 && !memcmp(there, there + 1, 64 - 1) ? there[0] : -1;
}

static bool file_there(const char *path)
{
	struct stat st;

	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void play(const int *choices)
{
	plan = choices;
	played = 0;
	cps3_main();
	assert(!depth && !worker_on && !frame_buffer && !game && !drc_list && flash_fd < 0 && !rom && !blocks);
	/* a cache file that is not finished must not stay, it can have up to 64 MB. (It can only be
	   removed if the Memory Stick comes back in time.) And one in its place must be whole: it
	   would be used for ever */
	assert(!file_there(CACHE_FILE ".tmp") || waits);
	assert(!file_there(CACHE_FILE) || cache_there() >= 0);
}

static const int to_browser[] = { LOOP_BROWSER };
static const int to_exit[] = { LOOP_EXIT };
static const int reset_and_exit[] = { LOOP_RESET, LOOP_EXIT };
static const int restart_and_browser[] = { LOOP_RESTART, LOOP_BROWSER };
static const int menu_and_exit[] = { MENU, LOOP_EXIT };

static void test_without_sleep(void)
{
	begin();
	play(to_browser);
	assert(Loop == LOOP_BROWSER && scores_there() == 11 && volume_there == 4 && list_saved);
	play(to_exit);
	assert(Loop == LOOP_EXIT && scores_there() == 12 && volume_there == 5 && starts == 2 && !messages);

	begin();
	play(reset_and_exit);
	assert(Loop == LOOP_EXIT && played == 2 && scores_there() == 12 && volume_there == 5 && starts == 1);
	begin();
	play(restart_and_browser);
	assert(Loop == LOOP_BROWSER && played == 2 && scores_there() == 12 && volume_there == 5);
	assert(starts == 2 && !messages);

	/* the scores are saved when the menu is opened, too */
	begin();
	play(menu_and_exit);
	assert(played == 2 && scores_in_menu == 11 && scores_there() == 12 && volume_there == 5 && !messages);
	begin();
	scores_locked = true;
	play(menu_and_exit);
	assert(played == 2 && scores_in_menu == 10 && messages == 1);

	/* no scores yet, or not all of them */
	begin();
	unlink(SCORES);
	play(to_browser);
	assert(scores_there() == 1 && !messages);
	begin();
	put_file(SCORES, 10, sizeof(eeprom) - 1);
	play(to_browser);
	assert(scores_there() == 1 && !messages);

	/* there is a file, but it cannot be read: it stays as it is */
	begin();
	scores_unreadable = true;
	play(to_browser);
	assert(played == 1 && scores_there() == 10 && volume_there == 4 && messages == 1);
	assert(!strcmp(message, "The scores were not saved: cannot read nvram/test.nv"));
}

/* Asleep at any moment, and the Memory Stick comes back in time: the game is there all the same,
   without a message, and nothing is lost. */
static void test_asleep(void)
{
	static const int times[] = { 0, 1, 3, PAUSES };
	int n, i;

	for (i = 0; i < 2 * 8; i++) {
		for (n = 1; ; n++) {
			begin();
			with_roms = true;
			if (i & 1)
				unlink(CACHE_FILE);	/* it has to be made */
			sleep_at = n;
			if (i & 2)
				away = times[i / 4];
			else
				away_calls = 1 << i / 4;
			play(restart_and_browser);
			if (calls < n)
				break;
			assert(played == 2 && !messages && Loop == LOOP_BROWSER);
			assert(scores_there() == 12 && volume_there == 5 && list_saved && starts <= 3);
			/* (one that is there is not made again) */
			assert(cache_there() == (i & 1 ? 'c' : 0) && (i & 1 || !graphics));
		}
		assert(n > 30);
	}

	/* the power switch was used in the menu: asleep as soon as the second processor is given back */
	begin();
	switch_used = true;
	away = NEVER;
	play(to_browser);
	assert(scores_there() == 11 && volume_there == 4 && list_saved && !messages && !pauses);
}

/* The Memory Stick does not come back: a message, once, and the older scores and settings stay */
static void test_away_for_good(void)
{
	int n, not_saved = 0;

	for (n = 1; ; n++) {
		begin();
		with_roms = true;
		sleep_at = n;
		away = NEVER;
		play(to_browser);
		if (calls < n)
			break;
		assert(Loop == LOOP_BROWSER && starts <= 2 && pauses <= PAUSES);
		if (!played)
			assert(messages == 1 && !strcmp(message, "CPS3: cannot read the Memory Stick"));
		else if (messages) {
			assert(!strcmp(message, "The scores and settings were not saved: cannot write nvram/test.nv"));
			not_saved++;
		}
		assert(scores_there() == (messages ? 10 : 11) && volume_there == (messages ? 3 : 4));
	}
	assert(n > 15 && not_saved);

	/* it was away already when the game was chosen */
	begin();
	away = NEVER;
	sleep_mode();
	play(to_browser);
	assert(!played && messages == 1 && !strcmp(message, "CPS3: cannot read the Memory Stick"));
	assert(starts == 1 && scores_there() == 10 && volume_there == 3);
	assert(calls == 2);		/* (at its start and its end it is looked for, that is all) */
}

/* Without sleep mode it is the files: the message names the one. A sleep before or meanwhile does
   not change it */
static void test_bad_files(void)
{
	static const struct {
		bool *trouble, make_cache;
		int good;
		const char *message;
	} cases[] = {
		{ &rom_missing, false, 0, "program is missing" },
		{ &rom_damaged, false, 0, "program is damaged" },
		{ &rom_missing, true, 0, "graphics is missing" },
		{ &rom_damaged, true, 0, "graphics is damaged" },
		{ &rom_missing, true, 1, "graphics is missing" },	/* half of the cache file is made */
		{ &rom_damaged, true, 1, "graphics is damaged" },
		{ &no_room, true, 0, "CPS3: write error on cache/test.c3f.tmp" },
		{ &cache_locked, false, 0, "CPS3: cannot open cache/test.c3f" },
		{ NULL, true, 0, "CPS3: cannot create cache/test.c3f.tmp" }
	};
	int i, n;

	for (i = 0; i < 9; i++) {
		for (n = -1; n <= 0 || calls >= n; n++) {
			begin();
			with_roms = true;
			good_ones = cases[i].good;
			if (cases[i].make_cache)
				unlink(CACHE_FILE);
			if (cases[i].trouble)
				*cases[i].trouble = true;
			else {
				mkdir(CACHE_FILE ".tmp", 0755);		/* in its place */
				put_file(CACHE_FILE ".tmp/x", 0, 1);
			}
			away = 2;
			if (n < 0)
				sleep_mode();
			sleep_at = n;
			play(to_browser);
			assert(!played && messages == 1 && !strcmp(message, cases[i].message));
			assert(starts == 1 || (starts == 2 && n > 0));
			assert(Loop == LOOP_BROWSER && scores_there() == 10 && volume_there == 3);
		}
		assert(n > 4);
	}
}

/* HOME at any moment while a game is loaded. The PSP may fall asleep soon after it, and files may
   be missing or damaged: the program ends, and no message comes any more */
static void test_home(void)
{
	static const int times[] = { 0, 1, PAUSES, NEVER };
	int i, n, later, unfinished = 0;

	for (i = 0; i < 2 * 4 * 5; i++) {
		for (later = 0; later <= 6; later++) {
			for (n = 1; ; n++) {
				begin();
				with_roms = true;
				if (i & 1)
					unlink(CACHE_FILE);	/* it has to be made */
				away = times[i / 2 % 4];
				rom_missing = i / 8 == 1;
				rom_damaged = i / 8 >= 2;
				good_ones = i / 8 - 2;
				home_call = n;
				sleep_at = later ? n + later : 0;
				play(to_browser);
				if (played || (messages && message_at < n))
					break;		/* HOME came too late */
				assert(!messages && Loop == LOOP_EXIT && starts == 1);
				assert(scores_there() == 10 && volume_there == 3);
				unfinished += i & 1 && cache_there() < 0;
			}
			assert(n > (i / 8 ? 3 : 10));
		}
	}
	assert(unfinished > 100);
}

/* What cannot be written or read for another reason: a message, but then it goes on as chosen */
static void test_locked(void)
{
	static const int *const plans[] = { to_browser, to_exit, restart_and_browser };
	static const int ends[] = { LOOP_BROWSER, LOOP_EXIT, LOOP_BROWSER };
	int i;

	for (i = 0; i < 3; i++) {
		const int times = i == 2 ? 2 : 1;

		begin();
		settings_locked = true;
		play(plans[i]);
		assert(!strcmp(message, "The settings were not saved: cannot write config/test.ini"));
		assert(messages == times && played == times && Loop == ends[i]);
		assert(scores_there() == 10 + times && volume_there == 3 && list_saved);

		begin();
		scores_locked = true;
		play(plans[i]);
		assert(!strcmp(message, "The scores were not saved: cannot write nvram/test.nv"));
		assert(messages == times && played == times && Loop == ends[i]);
		assert(scores_there() == 10 && volume_there == 3 + times && list_saved);
	}

	/* a Memory Stick that is full, or is taken out */
	for (i = 0; i < 2; i++) {
		begin();
		no_room = !i;
		taken_out = i;
		play(to_browser);
		assert(messages == 1 && !strncmp(message, "The scores", 10));
		assert(scores_there() == 10 && volume_there == 4);
	}

	/* both: one message */
	begin();
	settings_locked = scores_locked = true;
	play(to_browser);
	assert(messages == 1 && !strncmp(message, "The scores and settings", 23));

	/* the game itself ends with an error: that is the message, and what was played is saved */
	begin();
	game_fails = settings_locked = true;
	play(restart_and_browser);
	assert(played == 1 && messages == 1 && Loop == LOOP_BROWSER);
	assert(!strcmp(message, "CPS3: cannot go on") && scores_there() == 11);

	/* HOME while the message is shown */
	begin();
	settings_locked = home_in_message = true;
	play(restart_and_browser);
	assert(played == 1 && messages == 1 && Loop == LOOP_EXIT && scores_there() == 11);
}

/* The cache file is made if there is none, or one of another size */
static void test_cache_file(void)
{
	int i;

	for (i = 0; i < 3; i++) {
		begin();
		with_roms = true;
		if (i)
			put_file(CACHE_FILE, 0, 10);
		else
			unlink(CACHE_FILE);
		if (i == 2)		/* and one that was not finished */
			put_file(CACHE_FILE ".tmp", 0, 10);
		play(to_browser);
		assert(played == 1 && !messages && cache_there() == 'c');
	}

	/* something is in its place that cannot be removed: a message, and the game is not
	   started again and again */
	begin();
	unlink(CACHE_FILE);
	mkdir(CACHE_FILE, 0755);
	put_file(CACHE_FILE "/x", 0, 1);
	play(to_browser);
	assert(!played && messages == 1 && !strcmp(message, "CPS3: cannot create cache/test.c3f"));
	assert(Loop == LOOP_BROWSER && scores_there() == 10 && volume_there == 3);
}

/* Two screenshots, the second one while the message about the first is still there or has just
   gone, with and without skipped frames (save_snapshot() checks what they show) */
static void test_screenshot(void)
{
	int choices[24], at[2], i;

	for (i = 0; i < 23; i++)
		choices[i] = LOOP_EXEC;
	choices[23] = LOOP_BROWSER;
	pressed_at = at;
	input_map[SNAPSHOT] = PLATFORM_PAD_L;
	for (skipping = 0; skipping <= 11; skipping += skipping < 3 ? 1 : 4) {
		for (at[0] = 0; at[0] < 12; at[0]++) {
			for (at[1] = at[0] + 2; at[1] < at[0] + 11; at[1]++) {
				begin();
				frame = draws = screenshots = popup = 0;
				shown = drawn = -1;
				popup_shown = false;
				play(choices);
				assert(frame == 24 && screenshots == 2 && !messages);
				/* (nothing is drawn twice; before the first frame there is nothing to show) */
				assert(skipping || draws == frame + (at[0] == 0));
			}
		}
	}
	skipping = -1;
	input_map[SNAPSHOT] = 0;
	pressed_at = NULL;
}

int main(void)
{
	unsetenv("CPS3_INTERPRETER");
	setenv("CPS3_PAGED", "1", 1);		/* as on a PSP */
	test_cache_file();
	test_without_sleep();
	test_asleep();
	test_away_for_good();
	test_bad_files();
	test_home();
	test_locked();
	test_screenshot();
	unsetenv("CPS3_PAGED");			/* everything in memory */
	test_without_sleep();
	test_locked();

	remove_all();
	puts("cps3_saving_tests: all passed");
	return 0;
}
