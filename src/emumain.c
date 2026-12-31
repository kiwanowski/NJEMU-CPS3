/*****************************************************************************

	emumain.c

	Emulation Core

******************************************************************************/

#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "emucfg.h"
#include "common/auto_frameskip.h"
#include "common/config.h"
#include "common/ui_draw.h"
#include "common/ui_layout.h"
#include "common/ui.h"
#include "common/png_io.h"
#include "common/emulator_options.h"
#include "common/emulator_runtime.h"
#include "common/emulator_video.h"
#include "common/filer.h"
#include "common/frame_pacing.h"
#include "common/input_driver.h"
#include "common/platform_driver.h"
#include "common/platform_memory_info.h"
#include "common/power_driver.h"
#include "common/runtime_paths.h"
#include "common/path_utils.h"
#include "common/sound.h"
#include "common/thread_driver.h"
#include "common/ticker_driver.h"
#include "common/ui_defs.h"
#include "common/ui_text.h"
#include "common/video_driver.h"
#include "common/video_geometry.h"

#include "cps3/cps3drv.h"
#include "sound/sndintrf.h"


#define FRAMESKIP_LEVELS	AUTO_FRAMESKIP_LEVEL_COUNT


/******************************************************************************
	Global Variables
******************************************************************************/

char game_name[16];
char parent_name[16];

char game_dir[PATH_MAX];
/* cache_dir holds the graphics flash images (cache/<set>.c3f). */
char cache_dir[PATH_MAX];
char processed_dir[PATH_MAX];
char cache_parent_name[16];

int option_showfps;
int option_fps_offset_x;
int option_fps_offset_y;
int option_speedlimit;
int option_autoframeskip;
int option_frameskip;
int option_vsync;
int option_display_mode;
#define DEFAULT_VIDEO_OUTPUT_MODE VIDEO_OUTPUT_480I
int option_video_output_mode = DEFAULT_VIDEO_OUTPUT_MODE;
int option_video_offset_x;
int option_video_offset_y;
int option_video_backend = VIDEO_BACKEND_AUTO;
int option_video_filter = VIDEO_FILTER_NONE;
int option_cache_read_size = CACHE_READ_SIZE_AUTO;
int option_audio_processor = AUDIO_PROCESSOR_AUTO;

int option_sound_enable;
int option_samplerate;
int option_sound_volume;

int machine_driver_type;
int machine_init_type;
int machine_input_type;
int machine_screen_type;
int machine_sound_type;

uint32_t frames_displayed;
uint32_t frames_late;
int fatal_error;

char launchDir[PATH_MAX] = {0};
char screenshotDir[PATH_MAX] = {0};
void *platform_data = NULL;

/******************************************************************************
	Local Variables
******************************************************************************/

static int frameskip;
static int frameskipadjust;
static int frameskip_counter;

static uint64_t last_skipcount0_time;
static uint64_t this_frame_base;
static uint32_t frames_since_flip;		/* emulated, this one included */
static uint32_t flip_refresh;			/* refresh_count() at the last flip */
static int warming_up;

static int frames_since_last_fps;
static int rendered_frames_since_last_fps;
static float game_speed_percent;
static float frames_per_second;

static int snap_no = -1;

static char fatal_error_message[256];

static const uint8_t skiptable[FRAMESKIP_LEVELS][FRAMESKIP_LEVELS] =
{
	{ 0,0,0,0,0,0,0,0,0,0,0,0 },
	{ 0,0,0,0,0,0,0,0,0,0,0,1 },
	{ 0,0,0,0,0,1,0,0,0,0,0,1 },
	{ 0,0,0,1,0,0,0,1,0,0,0,1 },
	{ 0,0,1,0,0,1,0,0,1,0,0,1 },
	{ 0,1,0,0,1,0,1,0,0,1,0,1 },
	{ 0,1,0,1,0,1,0,1,0,1,0,1 },
	{ 0,1,0,1,1,0,1,0,1,1,0,1 },
	{ 0,1,1,0,1,1,0,1,1,0,1,1 },
	{ 0,1,1,1,0,1,1,1,0,1,1,1 },
	{ 0,1,1,1,1,1,0,1,1,1,1,1 },
	{ 0,1,1,1,1,1,1,1,1,1,1,1 }
};

static int show_frames_each_second = 0;
static bool gamepad_edges_armed;

/******************************************************************************
	Global Variables/Structures
******************************************************************************/

uint8_t __attribute__((aligned(64))) gulist[GULIST_SIZE];
RECT full_rect = { 0, 0, SCR_WIDTH, SCR_HEIGHT };

/******************************************************************************
	Global Variables
******************************************************************************/

volatile int Loop;
volatile int Sleep;
volatile int sleep_count;

/******************************************************************************
	Local Functions
******************************************************************************/

/*--------------------------------------------------------
	FPS Display
--------------------------------------------------------*/

static void show_fps(bool draw)
{
	const ui_layout_metrics_t *layout;
	int glyph_size = 8;
	int sx;
	int sy;
	int text_width;
	char buf[32];

	sprintf(buf, "%s%2d %.2f%% %.2ffps",
		option_autoframeskip ? "auto" : "fskp",
		frameskip,
		game_speed_percent,
		frames_per_second);

#if !defined(GUI)
	/* NO_GUI now suppresses menus only; avoid the old per-frame console output
	 * when the FPS HUD is being drawn. */
	if (!draw)
		printf("%s\n", buf);
#endif
	if (!draw)
		return;

	layout = ui_layout_get();
	/* Keep the HUD readable on low-line-count outputs such as PS2 240p. The
	 * normal 8x8 font would otherwise become roughly 5 output scanlines after
	 * the 4:3/non-square-pixel UI transform. Scale only this compact HUD font;
	 * the menu renderer keeps its normal responsive layout. */
	if (layout->scale > 0.0f && layout->scale < 1.0f) {
		glyph_size = (int)(8.0f / layout->scale + 0.9999f);
		if (glyph_size > 16)
			glyph_size = 16;
	}
	text_width = (int)strlen(buf) * glyph_size;
	sx = layout->logical_width - text_width - option_fps_offset_x;
	sy = option_fps_offset_y;
	if (sx < 0)
		sx = 0;
	if (sy < 0)
		sy = 0;
	if (sy > layout->logical_height - glyph_size)
		sy = layout->logical_height > glyph_size ?
			layout->logical_height - glyph_size : 0;
	small_font_print_scaled(sx, sy, buf, 1, glyph_size);
}


/*--------------------------------------------------------
	Battery Low Warning Display
--------------------------------------------------------*/

/* the low-battery warning, blinking: whether it is shown this frame */
static int battery_warning(char *warning, size_t size)
{
	power_battery_status_t battery;

	if (power_query_battery_status(&battery) && !battery.charging)
	{
		int bat = battery.percent;

		if (bat < 10)
		{
			static uint32_t counter = 0;

			counter++;
			if ((counter % 120) < 80)
			{
				snprintf(warning, size, TEXT(WARNING_BATTERY_IS_LOW_PLEASE_CHARGE_BATTERY), bat);
				return 1;
			}
		}
	}
	return 0;
}


/******************************************************************************
	Global Functions
******************************************************************************/

/*--------------------------------------------------------
	Start Emulation
--------------------------------------------------------*/

void emu_main(void)
{

	snap_no = -1;
	set_gamepad_edge_capture(false);
	gamepad_edges_armed = false;

	sound_thread_init();
	machine_main();
	sound_thread_exit();
	set_gamepad_edge_capture(false);
	gamepad_edges_armed = false;

}

bool emu_test_exit_after_init(void)
{
	return false;
}

static uint32_t emu_test_frame_limit(void)
{
	return 0;
}

bool emu_test_fast(void)
{
	return false;
}

void emu_test_apply_fast(void)
{
}

static bool emu_test_frame_limit_reached(void)
{
	static uint32_t elapsed_frames;
	static uint64_t start_us;
	uint32_t frame_limit = emu_test_frame_limit();

	if (frame_limit == 0)
		return false;

	if (elapsed_frames == 0)
		start_us = ticker_driver->currentUs(ticker_data);
	elapsed_frames++;
	if (elapsed_frames == frame_limit && elapsed_frames > 1)
	{
		const uint64_t duration_us = ticker_driver->currentUs(ticker_data) - start_us;
		/* One summary only for an explicitly frame-limited test. Loading is
		 * excluded, and N samples cover N-1 emulated frame intervals. */
		printf("[test] %u frame intervals in %.3fs: %.2f emulated fps "
			"(frameskip=%d, audio=%d, speedlimit=%d)\n",
			(unsigned int)(elapsed_frames - 1), duration_us / 1000000.0,
			duration_us ? (elapsed_frames - 1) * 1000000.0 / duration_us : 0.0,
			frameskip, option_sound_enable, option_speedlimit);
	}
	return elapsed_frames >= frame_limit;
}


/*--------------------------------------------------------
	Initialize Frameskip
--------------------------------------------------------*/

void autoframeskip_reset(void)
{
	frameskip = option_autoframeskip ? 0 : option_frameskip;
	frameskipadjust = 0;
	frameskip_counter = 0;

	rendered_frames_since_last_fps = 0;
	frames_since_last_fps = 0;

	game_speed_percent = 100;
	frames_per_second = REFRESH_RATE;
	frames_displayed = 0;

	warming_up = 1;
}


/*--------------------------------------------------------
	Frameskip Table
--------------------------------------------------------*/

static bool frame_kept;

/* the frame whose update_screen() is due is drawn, whatever the table says */
void keep_this_frame(void)
{
	frame_kept = true;
}

uint8_t skip_this_frame(void)
{
	return !frame_kept && skiptable[frameskip][frameskip_counter];
}


/*--------------------------------------------------------
	Screen Update
--------------------------------------------------------*/

/* always 0 where the driver does not count them: no refresh is then missed */
static uint32_t refresh_count(bool *in_vblank)
{
	*in_vblank = false;
	return video_driver->refreshCount ?
		video_driver->refreshCount(video_data, in_vblank) : 0;
}

void update_screen(void)
{
	/* Leave edge capture disabled in the browser and during ROM loading.
	 * Arm it at the first emulated frame; this cannot replay a launch tap. */
	if (!gamepad_edges_armed) {
		set_gamepad_edge_capture(true);
		gamepad_edges_armed = true;
	}
	uint8_t skipped_it = skip_this_frame();
	bool in_vblank;

	if (show_frames_each_second && !option_showfps &&
		(frames_displayed % 60) == 0)
	{
		show_fps(false);
	}

	if (!skipped_it)
	{
		/* Target rendering has already completed its frame at this point. UI
		 * primitives (notably PSP GU draws) require their own valid backend
		 * frame, so the FPS counter, the low-battery warning and popup
		 * messages are drawn in a small overlay pass, when there are any. */
		char warning[128];
		int battery = battery_warning(warning, sizeof(warning));
		int overlay = option_showfps || battery || ui_popup_visible();

		if (overlay)
			video_driver->beginFrame(video_data);
		if (option_showfps)
			show_fps(true);
		if (battery)
		{
			boxfill_alpha(0, 254, SCR_WIDTH-1, SCR_HEIGHT-1, COLOR_BLACK, 12);
			uifont_print_center(256, UI_COLOR(UI_PAL_WARNING), warning);
		}
		ui_show_popup(1);
		if (overlay)
			video_driver->endFrame(video_data);
	}
	else
	{
		ui_show_popup(0);
	}

	frames_since_flip++;
	if (warming_up)
	{
		video_driver->waitVsync(video_data);
		last_skipcount0_time = ticker_driver->currentUs(ticker_data) - (int)((float)FRAMESKIP_LEVELS * TICKS_PER_FRAME);
		warming_up = 0;
		flip_refresh = refresh_count(&in_vblank);
	}

	if (frameskip_counter == 0)
		this_frame_base = last_skipcount0_time + (int)((float)FRAMESKIP_LEVELS * TICKS_PER_FRAME);

	frames_displayed++;
	frames_since_last_fps++;
	if (emu_test_frame_limit_reached())
		Loop = LOOP_EXIT;

	if (!skipped_it)
	{
		uint64_t curr = ticker_driver->currentUs(ticker_data);
		uint64_t target = this_frame_base +
			(int)((float)frameskip_counter * TICKS_PER_FRAME);
		bool queued_flip = option_vsync == VSYNC_MODE_TRIPLE &&
			video_driver->flipScreenQueued != NULL;
		uint32_t refreshes = refresh_count(&in_vblank) - flip_refresh;
		bool refresh_missed = frame_pacing_refresh_missed(
			frames_since_flip, refreshes);
		bool sync_flip = frame_pacing_should_sync_flip(
			option_speedlimit != 0, option_vsync, curr, target, refresh_missed);
		bool scheduler_blocked = sync_flip;

		if (!option_speedlimit &&
			(option_vsync == VSYNC_MODE_ADAPTIVE || option_vsync == VSYNC_MODE_ON) &&
			frame_pacing_shown_late(frames_since_flip, refreshes, in_vblank))
			frames_late++;

		/* With software pacing but no useful VBlank wait, reach the emulation
		 * deadline before presenting. If VSync is useful, present first: waiting
		 * for VBlank may consume most/all of the remaining budget. */
		if (option_speedlimit && !sync_flip)
		{
			uint64_t delay = frame_pacing_sleep_us(true, curr, target);
			if (delay != 0)
			{
				usleep(delay);
				scheduler_blocked = true;
			}
		}

		if (queued_flip)
			video_driver->flipScreenQueued(video_data);
		else
			video_driver->flipScreen(video_data, sync_flip);
		flip_refresh = refresh_count(&in_vblank);
		frames_since_flip = 0;
		curr = ticker_driver->currentUs(ticker_data);

		/* A synchronous flip blocks until VBlank. Re-sample the clock before
		 * applying the software limit so that VSync time is never counted twice. */
		if (option_speedlimit && sync_flip)
		{
			uint64_t delay = frame_pacing_sleep_us(true, curr, target);
			if (delay != 0)
			{
				usleep(delay);
				scheduler_blocked = true;
				curr = ticker_driver->currentUs(ticker_data);
			}
		}

		/* Falling behind the frame deadline can remove every natural blocking
		 * point even with the limiter enabled. Yield explicitly in that case. */
		if (!scheduler_blocked)
			thread_driver->yieldThread();

		rendered_frames_since_last_fps++;

		if (frameskip_counter == 0)
		{
			uint64_t elapsed_us = curr - last_skipcount0_time;

			/* Presentation FPS and emulation speed are intentionally different.
			 * Auto frame skipping reduces rendered_frames_since_last_fps by design;
			 * feeding that value back into game speed creates a positive feedback
			 * loop where every skipped frame asks the controller to skip more. */
			frames_per_second = auto_frameskip_frame_rate(
				(uint32_t)rendered_frames_since_last_fps, elapsed_us);
			game_speed_percent = auto_frameskip_speed_percent(
				(uint32_t)frames_since_last_fps, elapsed_us, (float)FPS);

			last_skipcount0_time = curr;
			frames_since_last_fps = 0;
			rendered_frames_since_last_fps = 0;

			if (option_autoframeskip)
			{
				if (option_speedlimit && frames_displayed > 2 * FRAMESKIP_LEVELS)
					auto_frameskip_adjust_level(&frameskip, &frameskipadjust,
						game_speed_percent);
			}
		}
	}
	else
	{
		/* Skipped frames still run emulation work. Without a present or
		 * software-pacing wait, a run of skipped frames can starve the
		 * lower-priority audio thread on cooperative EE scheduling. */
		thread_driver->yieldThread();
	}

	frame_kept = false;
	frameskip_counter = (frameskip_counter + 1) % FRAMESKIP_LEVELS;
}


/*--------------------------------------------------------
	Files And Sleep
--------------------------------------------------------*/

#define FILES_TRIES     20
#define FILES_RETRY_US  250000

static int files_depth;

/* The program's folder can be opened. stat() fails for a device's root, and
   opendir() takes some of the firmware's errors for success. */
static bool launch_dir_there(void)
{
	int fd = open(launchDir, O_RDONLY | O_DIRECTORY);

	if (fd < 0)
		return false;
	close(fd);
	return true;
}

bool files_begin(void)
{
	/* the program's folder: not tried yet, never reached so far, reached by
	   the last call, or by an earlier one only. It is waited for once, also
	   at the start (the PSP may have slept since the program was loaded). */
	static enum { FILES_FIRST, FILES_UNKNOWN, FILES_THERE, FILES_GONE } state;
	int tries;
	bool there;

	if (files_depth++ == 0 && platform_driver->keepAwake != NULL)
		platform_driver->keepAwake(platform_data, true);

	there = launch_dir_there();
	for (tries = 1; !there && (state == FILES_FIRST || state == FILES_THERE) &&
		tries < FILES_TRIES; tries++)
	{
		usleep(FILES_RETRY_US);
		there = launch_dir_there();
	}
	if (there)
		state = FILES_THERE;
	else if (state == FILES_THERE)
		state = FILES_GONE;
	else if (state == FILES_FIRST)
		state = FILES_UNKNOWN;
	return state != FILES_GONE;
}

void files_end(void)
{
	if (--files_depth == 0 && platform_driver->keepAwake != NULL)
		platform_driver->keepAwake(platform_data, false);
}


/*--------------------------------------------------------
	Fatal Error Message
--------------------------------------------------------*/

void fatalerror(const char *text, ...)
{
	va_list arg;

	va_start(arg, text);
	vsnprintf(fatal_error_message, sizeof(fatal_error_message), text, arg);
	va_end(arg);

	fatal_error = 1;
	Loop = LOOP_BROWSER;
}


/*--------------------------------------------------------
	Display Fatal Error Message
--------------------------------------------------------*/

void show_fatal_error(void)
{
	if (fatal_error)
	{
		int sx, sy, ex, ey;
		int width = uifont_get_string_width(fatal_error_message);
		int update = 1, shown = 0;

		sx = (SCR_WIDTH - width) >> 1;
		sy = (SCR_HEIGHT - FONTSIZE) >> 1;
		ex = sx + width;
		ey = sy + (FONTSIZE - 1);

		load_background(WP_LOGO);

		while (Loop != LOOP_EXIT)
		{
			if (update)
			{
				video_driver->beginFrame(video_data);
				show_background();
				uifont_print_shadow(8, 5, UI_COLOR(UI_PAL_TITLE), TEXT(FATAL_ERROR));
				draw_dialog(sx - FONTSIZE/2, sy - FONTSIZE/2, ex + FONTSIZE/2, ey + FONTSIZE/2);
				uifont_print_shadow_center(sy, UI_COLOR(UI_PAL_SELECT), fatal_error_message);

				update = draw_battery_status(1);
				video_driver->endFrame(video_data);
				video_driver->flipScreen(video_data, 1);

				/* the game's buttons must not close it: neither one pressed
				   within a second nor one still held then */
				if (!shown)
				{
					for (; shown < 60 && Loop != LOOP_EXIT; shown++)
						video_driver->waitVsync(video_data);
					pad_wait_clear();
				}
			}
			else
			{
				update = draw_battery_status(0);
				video_driver->waitVsync(video_data);
			}

			pad_update();

			if (pad_pressed_any())
				break;
		}

		pad_wait_clear();

		fatal_error = 0;
	}
}


/*------------------------------------------------------
	Save Screenshot
------------------------------------------------------*/

/* the folder and the ones above it: a memory stick may have no PICTURE */
static void make_dirs(const char *dir)
{
	char path[PATH_MAX];
	char *p;

	if (!path_format(path, sizeof(path), "%s", dir)) return;
	for (p = strchr(path + 1, '/'); p; p = strchr(p + 1, '/'))
	{
		if (p[-1] == ':')	/* the device, "ms0:" */
			continue;
		*p = '\0';
		mkdir(path, 0777);
		*p = '/';
	}
	mkdir(path, 0777);
}

void save_snapshot(void)
{
	char path[PATH_MAX];

	sound_mute(1);
	files_begin();
	make_dirs(screenshotDir);

	if (snap_no == -1)
		snap_no = 1;

	/* a free number, looked for every time: if older pictures were deleted, there
	   are gaps between the others */
	while (path_format(path, sizeof(path), "%s/%s_%02d.png", screenshotDir, game_name, snap_no))
	{
		int fd = open(path, O_RDONLY);

		if (fd < 0)
		{
			if (save_png(path))
				ui_popup(TEXT(SNAPSHOT_SAVED_AS_x_PNG), game_name, snap_no++);
			break;
		}
		close(fd);
		snap_no++;
	}

	files_end();
	sound_mute(0);
}


int main(int argc, char *argv[]) {
	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
		printf("%s %s [%s/%s]\n", APPNAME_STR, njemu_build_id, TARGET_STR, PLATFORM_STR);

		    // Init process
		if (platform_driver->prepareLaunch != NULL)
			platform_driver->prepareLaunch(argc, argv);
		platform_data = platform_driver->init();
		if (platform_data == NULL) {
			printf("Failed to initialize platform driver\n");
			return 1;
		}
		if (platform_driver->queryMemoryInfo != NULL) {
			platform_memory_info_t memory_info;
			if (platform_driver->queryMemoryInfo(platform_data, &memory_info)) {
				platform_memory_info_apply_env_overrides(&memory_info);
				platform_memory_info_log(&memory_info);
			}
		}
		ticker_data = ticker_driver->init();
		if (ticker_data == NULL) {
			printf("Failed to initialize ticker driver\n");
			goto cleanup_platform;
		}
	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);

		if (getcwd(launchDir, sizeof(launchDir)) == NULL) {
			printf("Failed to determine launch directory\n");
			goto cleanup_ticker;
		}
		printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
		{
			size_t launch_len = strlen(launchDir);
			if (launch_len == 0 || launchDir[launch_len - 1] != '/') {
				if (launch_len + 1 >= sizeof(launchDir)) {
					printf("Launch directory path is too long\n");
					goto cleanup_ticker;
				}
				launchDir[launch_len++] = '/';
				launchDir[launch_len] = '\0';
			}
		}
	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);

	memset(screenshotDir, 0x00, sizeof(screenshotDir));

	// Call main platform-specific entry point
	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
	platform_driver->main(platform_data, argc, argv);

	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
		printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
			/* Global settings must be available before video creation. In particular,
			 * PS2 selects its physical GS timing from njemu.ini at startup. */
			load_settings();
			if (!video_backend_option_available(option_video_backend))
			{
				printf("Requested video backend %d is unavailable; falling back to Auto.\n",
					option_video_backend);
				option_video_backend = VIDEO_BACKEND_AUTO;
			}
			video_backend_select(option_video_backend);
			if (option_video_filter >= video_filter_count())
				option_video_filter = VIDEO_FILTER_NONE;
			printf("Video backend: %s\n", video_driver->ident);
			printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
		if (!pad_init()) {
			printf("Failed to initialize input driver\n");
			goto cleanup_ticker;
		}
		printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);

		video_data = video_driver->init(emu_layer_textures, emu_layer_textures_count, &emu_clut_info);
		if (video_data == NULL) {
			printf("Failed to initialize video driver\n");
			goto cleanup_input;
		}

// #if defined(GUI) && defined(PS2)
// 	while(1) {
// 		printf("==> emumain: before beginFrame\n");
// 		video_driver->beginFrame(video_data);
// 		video_driver->fillFrame(video_data, COMMON_GRAPHIC_OBJECTS_SHOW_FRAME_BUFFER, 0x00FF0000);
// 		printf("==> emumain: before endFrame\n");
// 		video_driver->endFrame(video_data);
// 		printf("==> emumain: before flipScreen\n");
// 		video_driver->flipScreen(video_data, 1);
// 		printf("==> emumain: after flipScreen, sleeping\n");
// 	}
// #endif

		if (!ui_init()) {
			printf("Failed to initialize UI draw driver\n");
			goto cleanup_video;
		}

	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
		printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
		file_browser();
		ui_exit();
		printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
		video_driver->free(video_data);
	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);
	pad_exit();
	printf("===> %s, %s:%i\n", __FUNCTION__, __FILE__, __LINE__);

	// Platform exit
	ticker_driver->free(ticker_data);
		platform_driver->free(platform_data);

		return 0;

cleanup_video:
		video_driver->free(video_data);
cleanup_input:
		pad_exit();
cleanup_ticker:
		ticker_driver->free(ticker_data);
cleanup_platform:
		platform_driver->free(platform_data);
		return 1;
}
