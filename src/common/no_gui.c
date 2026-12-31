/******************************************************************************

	ui.c

	User Interface Processing

******************************************************************************/

#include "emucfg.h"
#include "common/emulator_runtime.h"
#include "common/path_utils.h"
#include "common/runtime_paths.h"
#include "common/ui_defs.h"

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void msg_printf(const char *text, ...) {
	// Let's use directly printf instead
	va_list args;
    va_start(args, text);

    vprintf(text, args);  // Use vprintf to handle variable arguments

    va_end(args);
}

void show_progress(const char *text)
{
	printf("show_progress: %s\n", text);
}

void init_progress(int total, const char *text)
{
	(void)total;
	(void)text;
}

void update_progress(void)
{
}

void showmenu(void)
{
}

int draw_battery_status(int draw) {
	(void)draw;
	return 0;	
}

void msg_screen_clear(void) {

}

void show_exit_screen(void) {

}

void load_background(int number)
{
	(void)number;

}

int ui_show_popup(int draw) {
	(void)draw;
	return 0;
}

int ui_popup_visible(void) {
	return 0;
}

void file_browser(void) {
	static const char *const dirs[] = { "config", "nvram" };
	char dir[PATH_MAX];
	size_t i;

	Loop = LOOP_EXEC;
	if (!path_format(game_dir, sizeof(game_dir), "%sroms", launchDir))
		return;
	/* as the browser does: settings and scores could not be saved without */
	files_begin();
	for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++)
		if (path_format(dir, sizeof(dir), "%s%s", launchDir, dirs[i]))
			mkdir(dir, 0777);
	files_end();
	// Get the game name from a file called game_name.ini
	{
		char path[PATH_MAX];
		int fd;

		if (!path_format(path, sizeof(path), "%sgame_name.ini", launchDir))
			return;
		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			ssize_t n = read(fd, game_name, sizeof(game_name) - 1);
			if (n > 0) {
				game_name[n] = '\0';
				char *nl = strchr(game_name, '\n');
				if (nl) *nl = '\0';
				char *cr = strchr(game_name, '\r');
				if (cr) *cr = '\0';
			}
			close(fd);
		}
	}
	emu_main();
}

void show_background(void) {

}

void ui_popup_reset(void) {

}

void draw_dialog(int sx, int sy, int ex, int ey) {
	(void)sx; (void)sy; (void)ex; (void)ey;

}

int save_png(const char *path) {
	(void)path;
	return 0;
}

void msg_screen_init(int wallpaper, int icon, const char *title) {
	(void)wallpaper; (void)icon; (void)title;

}

void draw_scrollbar(int sx, int sy, int ex, int ey, int disp_lines, int total_lines, int current_line) {
	(void)sx; (void)sy; (void)ex; (void)ey; (void)disp_lines; (void)total_lines; (void)current_line;

}

void ui_popup(const char *text, ...) {
	(void)text;

}

int help(int number) {
	(void)number;
	return 0;
}
