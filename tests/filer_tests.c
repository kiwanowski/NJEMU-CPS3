/******************************************************************************

	filer_tests.c

	The file browser with a made-up Memory Stick and scripted buttons, and the
	settings file it leaves behind. Names and paths that are too long used to
	end or stop the program, the top of the Memory Stick had an empty list, the
	startup directory was forgotten, and a folder that could not be opened could
	end the program.

******************************************************************************/

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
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
	The Memory Stick
******************************************************************************/

#define LAUNCH_DIR	"ms0:/PSP/GAME/CPS3/"
#define INI_FILE	"filer_tests.ini"	/* njemu.ini, in the build folder */

typedef struct folder_t
{
	const char *path;
	const char *entries[12];	/* a folder ends with "/" */
} folder_t;

static char long_folder[4][264], long_zip[4][264], long_path[300];

static folder_t stick[] =
{
	{ "ms0:/", { "MUSIC/", "PSP/", "ROMS/", "MEMSTICK.IND" } },
	{ "ms0:/PSP", { "GAME/", "SAVEDATA/" } },
	{ "ms0:/PSP/GAME", { "CPS3/" } },
	{ "ms0:/PSP/GAME/CPS3", { "EBOOT.PBP", "cache/", "config/", "nvram/", "roms/" } },
	{ LAUNCH_DIR, { "EBOOT.PBP", "cache/", "config/", "nvram/", "roms/" } },
	{ "ms0:/PSP/GAME/CPS3/roms", { "jojo.zip" } },
	{ "ms0:/ROMS", { "Capcom = 1/", "sfiii3.zip", "unknown.zip" } },
	{ "ms0:/ROMS/Capcom = 1", { "redearth.zip" } },
	{ "ms0:/LONG", { long_folder[0], long_folder[1], long_folder[2], long_folder[3],
		long_zip[0], long_zip[1], long_zip[2], long_zip[3] } },
	{ long_path, { "sfiii.zip" } },
	{ "ef0:/", { "README.TXT" } },
	{ LAUNCH_DIR "ms0:x/..", { "EBOOT.PBP" } },	/* (that is the program's folder) */
	{ NULL, { NULL } }
};

static const folder_t *open_folder;
static int next_entry, removed;
static bool stick_away;
static int strange_errors;	/* what cannot be opened has an error code for its number, not NULL */
static int files_depth;		/* in files_begin() */
static bool no_titles;
static int open_folders, messages;
static struct dirent *entry_buffer;

static DIR *not_opened(void)
{
	open_folders += strange_errors;
	return strange_errors ? (DIR *)&strange_errors : NULL;
}

/* like the PSP's C library: without "ms0:/" it is a name in the program's folder */
static DIR *test_opendir(const char *path)
{
	const folder_t *f;
	char full[PATH_MAX + 32];

	snprintf(full, sizeof(full), "%s%s", strstr(path, ":/") ? "" : LAUNCH_DIR, path);
	if (stick_away)
		return not_opened();
	for (f = stick; f->path; f++)
		if (!strcmp(f->path, full))
		{
			open_folder = f;
			next_entry = 0;
			open_folders++;
			return (DIR *)stick;
		}
	return not_opened();
}

static int test_dirfd(DIR *dir)
{
	return dir == (DIR *)stick ? 3 : (int)0x80020321;
}

static struct dirent *test_readdir(DIR *dir)
{
	const char *name = open_folder->entries[next_entry];
	size_t length;

	assert(files_depth);
	assert(dir == (DIR *)stick);	/* (the C library would crash) */
	if (!name)
		return NULL;
	next_entry++;
	length = strlen(name);
	entry_buffer->d_type = name[length - 1] == '/' ? DT_DIR : DT_REG;
	memcpy(entry_buffer->d_name, name, length + 1);
	if (entry_buffer->d_type == DT_DIR)
		entry_buffer->d_name[length - 1] = '\0';
	return entry_buffer;
}

static int test_closedir(DIR *dir)
{
	(void)dir;
	open_folders--;
	return 0;
}

static int test_mkdir(const char *path, mode_t mode)
{
	(void)path, (void)mode;
	return 0;
}

static int test_remove(const char *path)
{
	(void)path;
	removed++;
	return 0;
}

static int test_open(const char *path, int flags, ...)
{
	assert(!strcmp(path, LAUNCH_DIR "njemu.ini") && files_depth);
	return stick_away ? (int)0x80020321 : open(INI_FILE, flags, 0644);
}

static int reads_left = -1;	/* until the stick is taken out, or -1 */

static ssize_t test_read(int fd, void *data, size_t size)
{
	if (reads_left == 0)
		return strange_errors ? (int)0x80020321 : -1;
	reads_left -= reads_left > 0;
	return read(fd, data, size);
}

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wdeprecated-declarations"	/* (sprintf) */
#endif
#define opendir test_opendir
#define readdir test_readdir
#define closedir test_closedir
#undef dirfd
#define dirfd test_dirfd
#define mkdir test_mkdir
#define remove test_remove
#include "common/filer.c"
#define open test_open
#define read test_read
#include "common/config.c"
#undef open
#undef read

/******************************************************************************
	The rest of the program
******************************************************************************/

static ui_layout_metrics_t layout = { .logical_width = 480, .logical_height = 272 };
UI_PALETTE ui_palette[UI_PAL_MAX];
RECT full_rect;
void *video_data;
char launchDir[PATH_MAX] = LAUNCH_DIR, game_dir[PATH_MAX], game_name[16];
volatile int Loop;
int input_map[MAX_INPUTS];
int option_autoframeskip, option_controller, option_display_mode, option_fps_offset_x;
int option_fps_offset_y, option_frameskip, option_samplerate, option_showfps;
int option_sound_enable, option_sound_volume, option_speedlimit, option_video_backend;
int option_video_filter, option_vsync;

static void no_draw(void *data) { (void)data; }
static void no_flip(void *data, bool vsync) { (void)data, (void)vsync; }
static void no_fill(void *data, int frame, uint32_t color) { (void)data, (void)frame, (void)color; }
static void no_copy(void *data, int src, int dst, RECT *from, RECT *to)
{
	(void)data, (void)src, (void)dst, (void)from, (void)to;
}
static video_driver_t test_video_driver =
{
	.waitVsync = no_draw, .flipScreen = no_flip, .beginFrame = no_draw, .endFrame = no_draw,
	.clearScreen = no_draw, .fillFrame = no_fill, .copyRect = no_copy,
};
video_driver_t *video_driver = &test_video_driver;

const ui_layout_metrics_t *ui_layout_get(void) { return &layout; }
int ui_light_update(void) { return 0; }
int ui_show_popup(int draw) { (void)draw; return 0; }
void ui_popup_reset(void) {}
void load_background(int number) { (void)number; }
void show_background(void) {}
int draw_battery_status(int draw) { (void)draw; return 0; }
void draw_dialog(int sx, int sy, int ex, int ey) { (void)sx, (void)sy, (void)ex, (void)ey; }
void draw_scrollbar(int sx, int sy, int ex, int ey, int rows, int lines, int line)
{
	(void)sx, (void)sy, (void)ex, (void)ey, (void)rows, (void)lines, (void)line;
}
void boxfill(int sx, int sy, int ex, int ey, int r, int g, int b)
{
	(void)sx, (void)sy, (void)ex, (void)ey, (void)r, (void)g, (void)b;
}
void boxfill_gradation(int sx, int sy, int ex, int ey, int r1, int g1, int b1, int r2, int g2, int b2, int alpha, int dir)
{
	(void)sx, (void)sy, (void)ex, (void)ey, (void)r1, (void)g1, (void)b1;
	(void)r2, (void)g2, (void)b2, (void)alpha, (void)dir;
}
void small_icon(int sx, int sy, int r, int g, int b, int no)
{
	(void)sx, (void)sy, (void)r, (void)g, (void)b, (void)no;
}
void small_icon_shadow(int sx, int sy, int r, int g, int b, int no) { small_icon(sx, sy, r, g, b, no); }
void small_icon_light(int sx, int sy, int r, int g, int b, int no) { small_icon(sx, sy, r, g, b, no); }
void uifont_print(int sx, int sy, int r, int g, int b, const char *s)
{
	(void)sx, (void)sy, (void)r, (void)g, (void)b, (void)s;
}
void uifont_print_shadow(int sx, int sy, int r, int g, int b, const char *s) { uifont_print(sx, sy, r, g, b, s); }
void uifont_print_shadow_center(int sy, int r, int g, int b, const char *s) { uifont_print(0, sy, r, g, b, s); }

/* eight pixels a letter, and nothing for the first half of one */
int uifont_get_string_width(const char *s)
{
	int width = 0;

	for (; *s; s++)
		if ((*s & 0xc0) != 0x80 && ((*s & 0xc0) != 0xc0 || (s[1] & 0xc0) == 0x80))
			width += 8;
	return width;
}

int help(int number) { (void)number; return 0; }
void fatalerror(const char *text, ...) { (void)text; messages++; }
void show_fatal_error(void) {}
bool files_begin(void) { files_depth++; return !stick_away; }
void files_end(void) { files_depth--; }
bool emu_test_fast(void) { return false; }
void emu_test_apply_fast(void) {}
bool power_has_capability(uint32_t capability) { (void)capability; return false; }

const char *game_metadata_filename(void) { return "game_metadata.cps3"; }
game_metadata_core_t game_metadata_current_core(void) { return GAME_METADATA_CORE_CPS3; }
const char *game_metadata_error_string(game_metadata_error_t error) { (void)error; return ""; }
void game_metadata_unload(game_metadata_t *metadata) { metadata->data = NULL; }
game_metadata_error_t game_metadata_load(game_metadata_t *metadata, const char *path, game_metadata_core_t core)
{
	(void)core;
	assert(!metadata->data && !strcmp(path, LAUNCH_DIR "game_metadata.cps3"));
	if (stick_away || no_titles)
		return GAME_METADATA_ERROR_OPEN;
	metadata->data = (uint8_t *)stick;
	return GAME_METADATA_OK;
}
int game_metadata_find(const game_metadata_t *metadata, const char *name, game_metadata_entry_t *entry)
{
	memset(entry, 0, sizeof(*entry));
	strcpy(entry->name, name);
	return metadata->data && strcmp(name, "unknown") != 0;
}
const char *game_metadata_title(const game_metadata_entry_t *entry, game_metadata_language_t language)
{
	static char title[32];

	(void)language;
	snprintf(title, sizeof(title), "The game %s", entry->name);
	return title;
}

/******************************************************************************
	The user
******************************************************************************/

/* U, D, L (to the first entry), O (accept), S (START); at the end: leave. Between
 * them "-" and "+": the Memory Stick is away, and back */
static const char *buttons;
static char button, screen[PATH_MAX + 1024], started[PATH_MAX + 32], settings[4096];
static size_t settings_size;
static int answer = 1;	/* to a question */

static void read_settings(void)
{
	FILE *f = fopen(INI_FILE, "rb");

	assert(f);
	settings_size = fread(settings, 1, sizeof(settings) - 1, f);
	settings[settings_size] = '\0';
	fclose(f);
}

static void write_settings(int version, const char *line)
{
	FILE *f = fopen(INI_FILE, "wb");

	assert(f);
	fprintf(f, "INIFileVersion = %d\r\nFPSOffsetX = 7\r\n%s\r\n", version, line);
	fclose(f);
	removed = 0;
}

void pad_update(void)
{
	int i;

	assert(!files_depth);
	for (; *buttons == '-' || *buttons == '+'; buttons++)
		stick_away = *buttons == '-';
	button = *buttons ? *buttons++ : 'T';
	if (button == 'T')
	{
		snprintf(screen, sizeof(screen), "%s:", curr_dir);
		for (i = 0; i < nfiles; i++)
		{
			strcat(screen, " ");
			strcat(screen, files[i]->title);
		}
		read_settings();	/* (as they are before the program ends) */
	}
}

bool pad_pressed(uint32_t code)
{
	switch (button)
	{
	case 'U': return code == PLATFORM_PAD_UP;
	case 'D': return code == PLATFORM_PAD_DOWN;
	case 'L': return code == PLATFORM_PAD_LEFT;
	case 'O': return code == PLATFORM_PAD_B1;
	case 'S': return code == PLATFORM_PAD_START;
	default:  return code == PLATFORM_PAD_B4;
	}
}

void pad_wait_clear(void) {}
void pad_wait_press(int msec) { (void)msec; }
int messagebox(int number) { return number == MB_EXITEMULATION || answer; }

void emu_main(void)
{
	snprintf(started, sizeof(started), "%s %s", game_dir, game_name);
	Loop = LOOP_BROWSER;
}

/* the program from its start to its end */
static void run(const char *script)
{
	buttons = script;
	stick_away = no_titles = false;
	started[0] = '\0';
	memset(startupDir, 0, sizeof(startupDir));
	memset(curr_dir, 0, sizeof(curr_dir));
	load_settings();
	file_browser();
	assert(Loop == LOOP_EXIT && !open_folders && !files_depth && !messages);
}

/******************************************************************************
	Tests
******************************************************************************/

/* a name with this many letters, for the folder's "/" or with ".zip" */
static void make_name(char *name, int length, char letter, const char *end)
{
	memset(name, letter, (size_t)length);
	strcpy(name + length - (end[0] == '/' ? 0 : strlen(end)), end);
}

static void test_long_names(void)
{
	static const int length[4] = { 126, 127, 128, 255 };
	int i;

	for (i = 0; i < 4; i++)
	{
		make_name(long_folder[i], length[i], 'a' + i, "/");
		make_name(long_zip[i], length[i], 'e' + i, ".zip");
	}
	for (i = 0; i < MAX_ENTRY; i++)
		files[i] = malloc(sizeof(*files[i]));
	getDir("ms0:/LONG");

	/* the way up, then the folder and the ZIP file with 126 letters */
	assert(nfiles == 3);
	assert(files[0]->type == FTYPE_UPPERDIR);
	assert(files[1]->type == FTYPE_DIR && !strcmp(files[1]->title, long_folder[0]));
	assert(files[2]->type == FTYPE_ZIP && !strcmp(files[2]->name, long_zip[0]));
	for (i = 0; i < MAX_ENTRY; i++)
		free(files[i]);
}

static void test_display_path(void)
{
	char path[PATH_MAX], org[PATH_MAX];
	int i;

	strcpy(org, "ms0:/PSP/GAME/CPS3/roms");
	modify_display_path(path, org, 368);
	assert(!strcmp(path, "ms0:/PSP/GAME/CPS3/roms/"));

	strcat(org, "/Street Fighter III/3rd Strike");
	modify_display_path(path, org, 368);
	assert(!strcmp(path, "ms0:/PSP/GAME/CPS3/roms/.../3rd Strike/"));

	/* the last name alone is too wide: its beginning, in whole letters */
	strcpy(org, "ms0:/PSP/GAME/CPS3/roms/");
	for (i = 0; i < 60; i++)
		strcat(org, "\xc3\xa9");
	modify_display_path(path, org, 368);
	assert(uifont_get_string_width(path) == 368);
	assert(!strncmp(path, ".../\xc3\xa9", 6) && !strcmp(path + strlen(path) - 5, "\xc3\xa9..."));
}

static void test_top_of_the_stick(void)
{
	static const char roms[] = "ms0:/ROMS: .. Capcom = 1/ The game sfiii3 unknown.zip";

	/* up to the top, and down again on another way */
	run("LOLOLOLO");
	assert(!strcmp(screen, "ms0:: .. MUSIC/ PSP/ ROMS/"));
	run("LOLOLOLO" "DO");
	assert(!strcmp(screen, roms));
	run("LOLOLOLO" "O");
	assert(!strcmp(screen, "ms0:/PSP: .. GAME/ SAVEDATA/"));

	/* the stick is out: ".." reads the list again, also a complete one */
	run("LOLOLO" "-LO");
	assert(!strcmp(screen, "ms0:: .."));
	run("LOLOLO" "-LO" "+LO");
	assert(!strcmp(screen, "ms0:: .. MUSIC/ PSP/ ROMS/"));
	run("LOLOLOLO" "-LO");
	assert(!strcmp(screen, "ms0:: .."));

	/* a game from there, and back to the list. What is no game cannot be started */
	run("LOLOLOLO" "DO" "DDO");
	assert(!strcmp(started, "ms0:/ROMS sfiii3"));
	assert(!strcmp(screen, roms));
	run("LOLOLOLO" "DO" "DDDO");
	assert(!started[0] && !strcmp(screen, roms));

	/* the stick was out when the game was left: the games are known again, and can
	   be started, as soon as they are in the list again */
	run("LOLOLOLO" "DO" "DD-O");
	assert(!strcmp(started, "ms0:/ROMS sfiii3") && !strcmp(screen, "ms0:/ROMS: .."));
	run("LOLOLOLO" "DO" "DD-O" "+LO" "O");
	assert(!strcmp(screen, roms));
	run("LOLOLOLO" "DO" "DD-O" "+LO" "O" "DO" "DO");
	assert(!strcmp(started, "ms0:/ROMS/Capcom = 1 redearth"));
}

static void test_startup_directory(void)
{
	static const char roms[] = "ms0:/PSP/GAME/CPS3/roms: .. The game jojo";
	static const char capcom[] = "ms0:/ROMS/Capcom = 1: .. The game redearth";
	const char *path;

	/* the first start */
	unlink(INI_FILE);
	run("");
	assert(!strcmp(screen, roms) && strstr(settings, "\r\nStartupDir = \"\"\r\n"));

	/* a settings file from before the startup directory is kept, and the browser
	   begins in roms/ (another INIVERSION would also throw away the scores) */
	write_settings(23, "");
	run("");
	assert(!strcmp(screen, roms) && !removed && option_fps_offset_x == 7);
	run("");
	assert(!strcmp(screen, roms) && !removed && option_fps_offset_x == 7);

	/* START and "no" */
	answer = 0;
	run("LOLOLOLO" "DO" "DS");
	answer = 1;
	run("");
	assert(!strcmp(screen, roms));

	/* chosen with START: saved at once, and there again in the next session */
	run("LOLOLOLO" "DO" "DS");
	assert(!strncmp(screen, "ms0:/ROMS:", 10));
	assert(strstr(settings, "\r\nStartupDir = \"ms0:/ROMS/Capcom = 1\"\r\n"));
	run("");
	assert(!strcmp(screen, capcom) && option_fps_offset_x == 7);
	run("");
	assert(!strcmp(screen, capcom));

	/* after a game the browser is where it was, not in the startup directory */
	run("LO" "DO");
	assert(!strcmp(started, "ms0:/ROMS sfiii3") && !strncmp(screen, "ms0:/ROMS:", 10));
	run("");
	assert(!strcmp(screen, capcom));

	/* not there now: roms/ for the time being */
	path = stick[7].path;
	stick[7].path = "";
	run("");
	assert(!strcmp(screen, roms));
	stick[7].path = path;
	run("");
	assert(!strcmp(screen, capcom));

	/* as long as a path on a PSP can be */
	strcpy(long_path, "ms0:/ROMS/");
	make_name(long_path + 10, 243, 'x', "");
	strcpy(startupDir, long_path);
	save_settings();
	run("");
	assert(!strncmp(screen, long_path, 253) && !strcmp(screen + 253, ": .. The game sfiii"));

	/* a path that no line can hold is left out: roms/ after that */
	memset(startupDir, 'y', sizeof(startupDir) - 1);
	save_settings();
	read_settings();
	assert(!strstr(settings, "StartupDir") && strstr(settings, "\r\nFPSOffsetX = 7\r\n"));
	run("");
	assert(!strcmp(screen, roms));

	/* written by hand: too many "/", the top of the stick, a device with nothing to show */
	write_settings(INIVERSION, "StartupDir = \"ms0:///ROMS//Capcom = 1//\"");
	run("");
	assert(!strcmp(screen, capcom));
	run("LOLO");
	assert(!strcmp(screen, "ms0:: .. MUSIC/ PSP/ ROMS/"));
	write_settings(INIVERSION, "StartupDir = \"ms0:/\"");
	run("");
	assert(!strcmp(screen, "ms0:: .. MUSIC/ PSP/ ROMS/"));
	write_settings(INIVERSION, "StartupDir = ms0:");
	run("LO" "DDDO");
	assert(!strncmp(screen, "ms0:/ROMS:", 10));
	write_settings(INIVERSION, "StartupDir = ef0:/");
	run("OSDUO");
	assert(!strcmp(screen, "ef0:: ..") && !started[0]);

	/* and not a full path */
	write_settings(INIVERSION, "StartupDir = \"roms\"");
	run("LO");
	assert(!strncmp(screen, "ms0:/PSP/GAME/CPS3: ", 20));
	write_settings(INIVERSION, "StartupDir = \"/\"");
	run("");
	assert(!strcmp(screen, roms));
	write_settings(INIVERSION, "StartupDir = \"ms0:x/..\"");
	run("");
	assert(!strcmp(screen, roms) && !removed);

	/* the settings of another version are not used, as before */
	write_settings(INIVERSION - 1, "StartupDir = \"ms0:/ROMS\"");
	run("");
	assert(!strcmp(screen, roms) && removed && option_fps_offset_x == 0);
	assert(strstr(settings, "\r\nStartupDir = \"\"\r\n"));
}

/* The stick is taken out while the settings are read. Half a version number would be another
   version, whose scores and settings are deleted */
static void test_settings_cut_off(void)
{
	int n;

	for (n = 0; n < 200; n++)
	{
		write_settings(INIVERSION, "");
		reads_left = n;
		load_settings();
		assert(!removed && ini_version == INIVERSION);
		assert(option_fps_offset_x == 0 || option_fps_offset_x == 7);
		if (reads_left > 0)
			break;
	}
	assert(n > 40 && n < 200 && option_fps_offset_x == 7);
	reads_left = -1;
}

/* What could not be saved when it was chosen is saved at the end of the program */
static void test_saved_at_the_end(void)
{
	write_settings(INIVERSION, "");
	run("LOLOLOLO" "-S" "+U");
	assert(strstr(settings, "StartupDir") == NULL);
	run("");
	assert(!strcmp(screen, "ms0:/PSP: .. GAME/ SAVEDATA/"));
}

/* The program cannot do without them, and says so */
static void test_missing_titles(void)
{
	run("");
	no_titles = true;
	file_browser();
	assert(messages == 1 && !open_folders && !files_depth);
	messages = 0;
}

int main(void)
{
	alarm(20);	/* (a browser that hangs) */
	entry_buffer = malloc(sizeof(*entry_buffer) + 256);
	assert(entry_buffer);

	test_long_names();
	test_display_path();
	for (strange_errors = 0; strange_errors < 2; strange_errors++)
	{
		unlink(INI_FILE);
		test_top_of_the_stick();
		test_startup_directory();
		test_settings_cut_off();
		test_saved_at_the_end();
		test_missing_titles();
	}

	unlink(INI_FILE);
	free(entry_buffer);
	puts("filer_tests: all passed");
	return 0;
}
