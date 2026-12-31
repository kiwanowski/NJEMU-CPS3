/******************************************************************************

	snapshot_tests.c

	A screenshot must never replace an older one, also not if a number between
	the older ones is free. And how the program waits for the Memory Stick after
	sleep mode: files_begin() and files_end(). And that the player sees an error.
	And which frames are skipped.

******************************************************************************/

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/******************************************************************************
	The Memory Stick: a folder in the build folder, or not there
******************************************************************************/

#define STICK	"snapshot_tests.tmp"
#define FOLDER	STICK "/PICTURE/CPS3"

static bool away;
static int back_after;		/* it is back after this many pauses. 0: never */
static int pauses;
static int locked, locks;	/* the power switch, and how often */

static int test_open(const char *path, int flags)
{
	assert(!(flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC)));	/* only a look */
	assert(locked);
	/* (on a PSP not every error is -1) */
	return away ? (int)0x80020321 : open(path, flags);
}

static int test_mkdir(const char *path, mode_t mode)
{
	assert(locked);
	return away ? -1 : mkdir(path, mode);
}

static int test_usleep(unsigned us)
{
	(void)us;
	if (++pauses == back_after)
		away = false;
	return 0;
}

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* (sprintf) */
#endif
#define open test_open
#define mkdir test_mkdir
#define usleep test_usleep
#define main program_main
#include "emumain.c"
#undef open
#undef mkdir
#undef usleep
#undef main

/******************************************************************************
	The rest of the program
******************************************************************************/

static int taken, last_number;	/* pictures; the number in the last message */

/* as in png.c, but the picture is only one letter */
int save_png(const char *path)
{
	const char letter = (char)('a' + taken);
	struct stat st;
	int fd;

	assert(locked && (away || stat(path, &st) != 0));
	fd = away ? -1 : open(path, O_WRONLY | O_CREAT, 0644);
	if (fd < 0)
		return 0;
	assert(write(fd, &letter, 1) == 1 && close(fd) == 0);
	taken++;
	return 1;
}

void ui_popup(const char *text, ...)
{
	va_list args;

	(void)text;	/* (since C23 va_start() does not look at it) */
	va_start(args, text);
	assert(!strcmp(va_arg(args, char *), "warzard"));
	last_number = va_arg(args, int);
	va_end(args);
}

static int muted;
void sound_mute(int mute) { muted += mute ? 1 : -1; }

static void keep_awake(void *data, bool on)
{
	(void)data;
	assert(locked == !on);
	locked = on;
	locks += on;
}

/* the screen and the buttons, in test_error() */
static int refreshes, home_at;	/* HOME is used at this one */
static int down[2][2];		/* a button is down from this one until that one, twice */
static bool pressed;

static bool button_down(void)
{
	return (refreshes >= down[0][0] && refreshes < down[0][1]) ||
		(refreshes >= down[1][0] && refreshes < down[1][1]);
}

static void refresh(void *data)
{
	(void)data;
	assert(refreshes < 1000);
	if (++refreshes == home_at)
		Loop = LOOP_EXIT;
}

static void flip(void *data, bool vsync)
{
	(void)vsync;
	refresh(data);
}

static void frame(void *data) { (void)data; }
static video_driver_t test_video_driver = {
	.beginFrame = frame, .endFrame = frame, .flipScreen = flip, .waitVsync = refresh
};

void pad_update(void) { pressed = button_down(); }
bool pad_pressed_any(void) { return pressed; }
void pad_wait_clear(void)
{
	while (button_down()) {
		refresh(NULL);
		if (!Loop)
			break;
	}
	pressed = false;
}

/* a frame, in test_frames(): 1/60 s of the game, and no message */
static uint64_t now;
static uint64_t current_us(void *data) { (void)data; return now; }
static void yield(void) {}
void set_gamepad_edge_capture(bool enabled) { (void)enabled; }
bool power_query_battery_status(power_battery_status_t *status) { (void)status; return false; }
int ui_popup_visible(void) { return 0; }
int ui_show_popup(int draw) { return draw; }

/* and what has nothing to do with it */
#pragma GCC diagnostic ignored "-Wunused-parameter"
#define NOT_USED	{ abort(); }
const char njemu_build_id[] = "test";
layer_texture_info_t emu_layer_textures[1];
uint8_t emu_layer_textures_count;
clut_info_t emu_clut_info;
static platform_driver_t test_platform_driver = { .keepAwake = keep_awake };
static thread_driver_t test_thread_driver = { .yieldThread = yield };
static ticker_driver_t test_ticker_driver = { .currentUs = current_us };
platform_driver_t *const platform_driver = &test_platform_driver;
thread_driver_t *const thread_driver = &test_thread_driver;
ticker_driver_t *const ticker_driver = &test_ticker_driver;
video_driver_t *video_driver = &test_video_driver;
void *ticker_data, *video_data;
UI_PALETTE ui_palette[UI_PAL_MAX];
void cps3_main(void) NOT_USED
void file_browser(void) NOT_USED
void load_settings(void) NOT_USED
void save_settings(void) NOT_USED
bool pad_init(void) NOT_USED
void pad_exit(void) NOT_USED
void platform_memory_info_apply_env_overrides(platform_memory_info_t *info) NOT_USED
void platform_memory_info_log(const platform_memory_info_t *info) NOT_USED
void sound_thread_init(void) NOT_USED
void sound_thread_exit(void) NOT_USED
int video_backend_option_available(int id) NOT_USED
void video_backend_select(int id) NOT_USED
int video_filter_count(void) NOT_USED
int ui_init(void) NOT_USED
void ui_exit(void) NOT_USED
const ui_layout_metrics_t *ui_layout_get(void) NOT_USED
void load_background(int number) {}
void show_background(void) {}
int draw_battery_status(int draw) { return 0; }
void draw_dialog(int sx, int sy, int ex, int ey) {}
void boxfill_alpha(int sx, int sy, int ex, int ey, int r, int g, int b, int alpha) NOT_USED
void small_font_print_scaled(int sx, int sy, const char *s, int bg, int size) NOT_USED
int uifont_get_string_width(const char *s) { return 100; }
void uifont_print_center(int sy, int r, int g, int b, const char *s) NOT_USED
void uifont_print_shadow(int sx, int sy, int r, int g, int b, const char *s) {}
void uifont_print_shadow_center(int sy, int r, int g, int b, const char *s) {}

/******************************************************************************
	Tests
******************************************************************************/

#define NUMBERS	110

static const char *path_of(int number)
{
	static char path[64];

	snprintf(path, sizeof(path), FOLDER "/warzard_%02d.png", number);
	return path;
}

/* the pictures there are, as text: '.' none, a capital letter: an older one */
static const char *pictures(void)
{
	static char text[NUMBERS + 1];
	int i, end = 0;

	for (i = 1; i < NUMBERS; i++) {
		FILE *f = fopen(path_of(i), "rb");

		text[i - 1] = '.';
		if (f) {
			text[i - 1] = (char)getc(f);
			assert(getc(f) == EOF);
			fclose(f);
			end = i;
		}
	}
	text[end] = '\0';
	return text;
}

/* a new session with a game */
static void begin(const char *older)
{
	int i;

	assert(!locked && !files_depth && !muted);
	for (i = 1; i < NUMBERS; i++)
		unlink(path_of(i));
	rmdir(FOLDER);
	rmdir(STICK "/PICTURE");
	mkdir(STICK, 0755);
	away = false;
	taken = last_number = pauses = back_after = 0;
	snap_no = -1;
	if (older[0]) {
		mkdir(STICK "/PICTURE", 0755);
		mkdir(FOLDER, 0755);
	}
	for (i = 0; older[i]; i++)
		if (older[i] != '.') {
			FILE *f = fopen(path_of(i + 1), "wb");

			assert(f && putc(older[i], f) == older[i] && fclose(f) == 0);
		}
}

static void snapshots(int n)
{
	while (n--)
		save_snapshot();
}

static void test_pictures(void)
{
	char many[100];

	/* a memory stick without the folders */
	begin("");
	snapshots(3);
	assert(!strcmp(pictures(), "abc") && last_number == 3);

	/* after the older ones, and into the gaps between them */
	begin("AB");
	snapshots(2);
	assert(!strcmp(pictures(), "ABab") && last_number == 4);
	begin("A.CD.F");
	snapshots(4);
	assert(!strcmp(pictures(), "AaCDbFcd"));
	begin("..C");
	snapshots(3);
	assert(!strcmp(pictures(), "abCc"));

	/* one that is deleted meanwhile is not looked for */
	begin("ABC");
	snapshots(1);
	unlink(path_of(2));
	snapshots(1);
	assert(!strcmp(pictures(), "A.Cab"));

	/* the Memory Stick is away: no picture, and the next ones have to look again,
	   whether it was the first one or not */
	begin("ABC");
	away = true;
	snapshots(2);
	assert(taken == 0 && last_number == 0);
	away = false;
	snapshots(2);
	assert(!strcmp(pictures(), "ABCab"));
	away = true;
	snapshots(1);
	away = false;
	snapshots(2);
	assert(!strcmp(pictures(), "ABCabcd"));

	/* just after waking up it is waited for */
	begin("ABC.E");
	away = true;
	back_after = 3;
	snapshots(3);
	assert(pauses == 3 && !strcmp(pictures(), "ABCaEbc"));

	/* more than two digits */
	memset(many, 'X', sizeof(many) - 1);
	many[sizeof(many) - 1] = '\0';
	begin(many);
	snapshots(2);
	assert(!strncmp(pictures(), many, 99) && !strcmp(pictures() + 99, "ab") && last_number == 101);
}

/* (the first test: what files_begin() knows of the program's folder is kept) */
static void test_files(void)
{
	begin("");

	/* at the first look the PSP may have slept since the program was started. What
	   was never there is used as it is, and waited for only that one time */
	away = true;
	assert(files_begin() && locked && pauses == FILES_TRIES - 1);
	files_end();
	assert(files_begin() && pauses == FILES_TRIES - 1);
	files_end();

	/* there; within another one the switch stays locked */
	away = false;
	pauses = locks = 0;
	assert(files_begin() && files_begin() && locked);
	files_end();
	assert(locked);
	files_end();
	assert(!locked && locks == 1 && !pauses);

	/* away for a moment */
	away = true;
	back_after = 4;
	assert(files_begin() && pauses == 4);
	files_end();

	/* for good: that is waited for once, and it says so every time */
	away = true;
	pauses = back_after = 0;
	assert(!files_begin() && locked);
	files_end();
	assert(pauses == FILES_TRIES - 1);
	assert(!files_begin());
	files_end();
	assert(pauses == FILES_TRIES - 1 && !locked);

	/* until it is there again */
	away = false;
	assert(files_begin());
	files_end();
	away = true;
	pauses = 0;
	assert(!files_begin() && pauses == FILES_TRIES - 1);
	files_end();
	away = false;
	assert(files_begin());
	files_end();
}

/* when an error's screen is closed; a button is down from a to b and from c to d */
static int closed_at(int a, int b, int c, int d, int home)
{
	down[0][0] = a;
	down[0][1] = b;
	down[1][0] = c;
	down[1][1] = d;
	refreshes = 0;
	home_at = home;
	fatalerror("CPS3: %s", "no room");
	assert(fatal_error && Loop == LOOP_BROWSER);
	show_fatal_error();
	assert(!fatal_error);
	return refreshes;
}

static void test_error(void)
{
	/* a button within the first second, or held until later, was meant for the game */
	assert(closed_at(0, 10, 200, 210, 0) == 210);
	assert(closed_at(40, 59, 200, 210, 0) == 210);
	assert(closed_at(0, 150, 200, 210, 0) == 210);
	assert(closed_at(59, 150, 200, 210, 0) == 210);
	assert(closed_at(100, 110, 200, 210, 0) == 110);
	assert(Loop == LOOP_BROWSER);

	/* HOME ends the program after 5 seconds, whatever it is doing */
	assert(closed_at(0, 0, 0, 0, 20) <= 22 && Loop == LOOP_EXIT);
	assert(closed_at(0, 0, 0, 0, 120) <= 122 && Loop == LOOP_EXIT);
	assert(closed_at(0, 500, 0, 0, 20) <= 22 && Loop == LOOP_EXIT);
	assert(closed_at(0, 500, 0, 0, 120) <= 122 && Loop == LOOP_EXIT);

	/* no error, no screen */
	refreshes = 0;
	show_fatal_error();
	assert(!refreshes);
}

/* which of 24 frames are drawn if keep_this_frame() is called before one of them */
static const char *frames_drawn(int level, int kept)
{
	static char text[25];
	int i;

	refreshes = home_at = 0;
	option_frameskip = level;
	autoframeskip_reset();
	for (i = 0; i < 24; i++) {
		int skipped, before;

		if (i == kept)
			keep_this_frame();
		skipped = skip_this_frame();
		text[i] = skipped ? '.' : 'X';
		before = refreshes + (i == 0);	/* (the first one waits for the refresh as well) */
		now += 16667;
		update_screen();
		assert(refreshes == before + !skipped);
	}
	return text;
}

static void test_frames(void)
{
	/* that one is drawn, and of the others the same as always */
	assert(!strcmp(frames_drawn(0, -1), "XXXXXXXXXXXXXXXXXXXXXXXX"));
	assert(!strcmp(frames_drawn(0, 5), "XXXXXXXXXXXXXXXXXXXXXXXX"));
	assert(!strcmp(frames_drawn(11, -1), "X...........X..........."));
	assert(!strcmp(frames_drawn(11, 5), "X....X......X..........."));
	assert(!strcmp(frames_drawn(11, 12), "X...........X..........."));
	assert(!strcmp(frames_drawn(11, 23), "X...........X..........X"));
	assert(!strcmp(frames_drawn(11, 24), "X...........X..........."));

	/* and the FPS display goes on: two of 12 frames were drawn, then one */
	frames_drawn(11, 5);
	assert(game_speed_percent > 99 && game_speed_percent < 101);
	assert(frames_per_second > 9.9f && frames_per_second < 10.1f);
	now += 16667;
	update_screen();
	assert(game_speed_percent > 99 && game_speed_percent < 101);
	assert(frames_per_second > 4.9f && frames_per_second < 5.1f);
}

int main(void)
{
	strcpy(launchDir, STICK "/");
	strcpy(screenshotDir, FOLDER);
	strcpy(game_name, "warzard");

	test_files();
	test_pictures();
	test_error();
	test_frames();

	begin("");
	rmdir(STICK);
	puts("snapshot_tests: all passed");
	return 0;
}
