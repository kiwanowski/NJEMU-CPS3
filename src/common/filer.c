/******************************************************************************

	filer.c

	File Browser

******************************************************************************/

#include <dirent.h>
#include <fcntl.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "emucfg.h"
#include "common/emulator_runtime.h"
#include "common/filer.h"
#include "common/game_metadata.h"
#include "common/input_driver.h"
#include "common/platform_driver.h"
#include "common/power_driver.h"
#include "common/runtime_paths.h"
#include "common/path_utils.h"
#include "common/ui_defs.h"
#include "common/ui_text.h"
#include "common/video_driver.h"
#include "common/video_geometry.h"

#include "common/ui_draw_driver.h"
#include "common/ui_layout.h"
#include "common/ui.h"
#include "common/ui_draw.h"
#include "common/config.h"


/******************************************************************************
	Always-compiled functions (no GUI dependency)
******************************************************************************/

/*--------------------------------------------------------
	Check if path is the top of a device (e.g. "ms0:", "host0:")
--------------------------------------------------------*/

static int is_bare_device(const char *path)
{
	const char *colon = strchr(path, ':');
	return (colon && *(colon + 1) == '\0');
}


/*--------------------------------------------------------
	Open Directory
--------------------------------------------------------*/

/* The PSP's C library takes "ms0:" for a name in the program's folder: the top
 * of the Memory Stick is "ms0:/". And its opendir() takes some of the
 * firmware's errors for success. */
static DIR *open_dir(const char *path)
{
	char top[PATH_MAX];
	DIR *dp;

	if (is_bare_device(path) && path_format(top, sizeof(top), "%s/", path))
		path = top;

	dp = opendir(path);
	if (dp != NULL && dirfd(dp) < 0)
	{
		closedir(dp);
		dp = NULL;
	}

	return dp;
}


/*--------------------------------------------------------
	Find a file matching a pattern in a directory
--------------------------------------------------------*/

char *find_file(char *pattern, char *path)
{
    static struct dirent file;
    DIR *dir;
    struct dirent *entry;
    int i, found, len1, len2;

    dir = open_dir(path);
    if (dir == NULL) {
        return NULL;
    }

    found = 0;
    len1 = strlen(pattern);

    while (!found && (entry = readdir(dir)) != NULL)
    {
        len2 = strlen(entry->d_name);

        for (i = 0; i < len2; i++)
        {
            if (strncasecmp(&entry->d_name[i], pattern, len1) == 0)
            {
                strcpy(file.d_name, entry->d_name);
                found = 1;
                break;
            }
        }
    }

    closedir(dir);

    return found ? file.d_name : NULL;
}


/*--------------------------------------------------------
	Delete Files Matching Specified Pattern
--------------------------------------------------------*/

void delete_files(const char *dirname, const char *pattern)
{
	DIR *dp;
	struct dirent *entry;
	int i, len1, len2;
	char path[PATH_MAX];

	sprintf(path, "%s%s", launchDir, dirname);

	dp = open_dir(path);
	if (dp == NULL) return;

	len1 = strlen(pattern);

	while ((entry = readdir(dp)) != NULL)
	{
		len2 = strlen(entry->d_name);

		for (i = 0; i < len2; i++)
		{
			if (strncasecmp(&entry->d_name[i], pattern, len1) == 0)
			{
				char path2[PATH_MAX];

				if (path_format(path2, sizeof(path2), "%s/%s", path, entry->d_name))
					remove(path2);
			}
		}
	}

	closedir(dp);
}


/*--------------------------------------------------------
	Search for State Files
--------------------------------------------------------*/



/******************************************************************************
	GUI File Browser (only compiled when GUI is enabled)
******************************************************************************/

#ifdef GUI

#include <ctype.h>
#include "common/memory_sizes.h"

#define MAX_ENTRY 1024
#define MAX_GAMES 512

#define GAME_NOT_WORK	0x01
#define GAME_BOOTLEG	0x02
#define GAME_HACK		0x04
#define GAME_BADROM		0x08
#define GAME_HAS_TITLE	0x10
#define GAME_IS_NEOCD	0x20

#define FTYPE_UPPERDIR	0
#define FTYPE_DIR		1
#define FTYPE_ZIP		2
#define FTYPE_FILE		3


/******************************************************************************
	Global Variables
******************************************************************************/

char startupDir[PATH_MAX];	/* saved in njemu.ini; "": none was chosen, roms/ */


/******************************************************************************
	Local Structures/Variables
******************************************************************************/

struct file_entry
{
	int type;
	int flag;
	char name[128];
	char title[128];
};

static struct file_entry *files[MAX_ENTRY];

static char curr_dir[PATH_MAX];
static int nfiles;


static game_metadata_t zip_metadata;




/******************************************************************************
	Local Functions (Non-NCDZPSP)
******************************************************************************/

/*--------------------------------------------------------
	Load generated game metadata used by the ROM browser
--------------------------------------------------------*/

#define EXT		"cps3"

static int load_game_metadata(void)
{
	char path[PATH_MAX];
	game_metadata_error_t error;

	if (!path_format(path, sizeof(path), "%s%s", launchDir, game_metadata_filename()))
		return 0;
	files_begin();
	error = game_metadata_load(&zip_metadata, path, game_metadata_current_core());
	files_end();
	if (error != GAME_METADATA_OK)
	{
		printf("game metadata: cannot load %s: %s\n", path,
			game_metadata_error_string(error));
		return 0;
	}
	return 1;
}


/*--------------------------------------------------------
	Free ZIP Filename Database
--------------------------------------------------------*/

static void free_game_metadata(void)
{
	game_metadata_unload(&zip_metadata);
}


/*--------------------------------------------------------
	Get Game Title from ZIP Filename
--------------------------------------------------------*/

static const char *get_game_title(const char *name, int *flag)
{
	int i, length;
	char fname[PATH_MAX];
	char *extension;
	game_metadata_entry_t entry;
	const char *title;

	if (strlen(name) >= sizeof(fname))
		return NULL;
	strcpy(fname, name);
	extension = strrchr(fname, '.');
	if (extension == NULL)
		return NULL;
	*extension = '\0';

	length = (int)strlen(fname);
	if (length >= GAME_METADATA_NAME_BYTES)
		return NULL;

	for (i = 0; i < length; i++)
		fname[i] = (char)tolower((unsigned char)fname[i]);

	if (!game_metadata_find(&zip_metadata, fname, &entry))
		goto not_found;
	title = game_metadata_title(&entry, GAME_METADATA_LANG_ENGLISH);
	if (title == NULL)
		goto not_found;
	*flag = entry.display_flags;
	return title;

not_found:
	*flag = 0;
	return NULL;
}



/******************************************************************************
	Local Functions (Common)
******************************************************************************/

/*--------------------------------------------------------
	Check if path has a device (e.g. "ms0:", "host0:/...")
--------------------------------------------------------*/

/* as the browser has it, without a "/" at the top */
static int is_full_path(const char *path)
{
	path += strcspn(path, ":/");
	return (path[0] == ':' && (path[1] == '/' || path[1] == '\0'));
}


/*--------------------------------------------------------
	Check Directory Existence
--------------------------------------------------------*/

/* Whether an entry read from `dir` is a directory: not every libc (VitaSDK's
 * newlib) reports d_type, fall back to stat() there. */
static int entry_is_dir(const char *dir, const struct dirent *entry)
{
#if defined(DT_DIR) && defined(DT_UNKNOWN)
	if (entry->d_type != DT_UNKNOWN)
		return entry->d_type == DT_DIR;
#endif
	char path[PATH_MAX];
	struct stat st;
	size_t len = strlen(dir);

	if (snprintf(path, sizeof(path), "%s%s%s", dir,
			(len != 0 && dir[len - 1] != '/') ? "/" : "", entry->d_name) >= (int)sizeof(path))
		return 0;
	return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static void checkDir(const char *name)
{
	DIR *dp;
	struct dirent *entry;
	int found = 0;
	char path[PATH_MAX];

	dp = open_dir(launchDir);

	if (dp != NULL)
	{
		while (!found)
		{
			if ((entry = readdir(dp)) == NULL) break;

			if (entry_is_dir(launchDir, entry))
				if (strcasecmp(entry->d_name, name) == 0)
					found = 1;
		}

		closedir(dp);
	}

	if (!found)
	{
		sprintf(path, "%s%s", launchDir, name);
		mkdir(path, 0777);
	}
}


/*--------------------------------------------------------
	Create Directory and Check Startup Directory
--------------------------------------------------------*/

static void checkStartupDir(void)
{
	DIR *dp = NULL;
	char *src, *dst;

	files_begin();
	checkDir("roms");
	checkDir("config");
//	checkDir("snap");
	checkDir("nvram");

	/* it may have been written into njemu.ini by hand: the browser has no "//",
	   and no "/" at the end */
	for (src = dst = startupDir; *src; src++)
		if (*src != '/' || (src[1] != '/' && src[1] != '\0'))
			*dst++ = *src;
	*dst = '\0';

	/* one that is not there stays chosen: another Memory Stick may be in */
	if (is_full_path(startupDir))
		dp = open_dir(startupDir);
	if (dp != NULL)
	{
		strcpy(curr_dir, startupDir);
		closedir(dp);
	}
	files_end();
}


/*--------------------------------------------------------
	Set File Flags
--------------------------------------------------------*/

static int set_file_flags(const char *path, int number)
{
	(void)path;
	if (files[number]->type == FTYPE_ZIP)
	{
		const char *title;

		if ((title = get_game_title(files[number]->name, &files[number]->flag)) == NULL)
		{
			files[number]->flag = GAME_BADROM;
			strcpy(files[number]->title, files[number]->name);
		}
		else
		{
			strcpy(files[number]->title, title);
		}
#if RELEASE
		if (files[nfiles]->flag & GAME_BOOTLEG)
		{
			return 0;
		}
#endif
	}
	else
	{
		files[number]->flag = 0;
		strcpy(files[number]->title, files[number]->name);
		strcat(files[nfiles]->title, "/");
	}

	return 1;
}


/*--------------------------------------------------------
	Get Directory Entries
--------------------------------------------------------*/

static void getDir(const char *path)
{
	int i, j, type;
	DIR *dp;
	struct dirent *entry;

	files_begin();

	/* not there yet if the memory stick was out when the last game ended */
	if (zip_metadata.data == NULL)
		load_game_metadata();

	nfiles = 0;

	/* always, also at the top of a device: the list is never empty */
	strcpy(files[nfiles]->name, "..");
	strcpy(files[nfiles]->title, "..");
	files[nfiles]->type = FTYPE_UPPERDIR;
	files[nfiles]->flag = 0;
	nfiles++;

	dp = open_dir(path);

	if (dp != NULL)
	{
		while (nfiles < MAX_ENTRY)
		{
			char *ext;

			if ((entry = readdir(dp)) == NULL)
			{
				break;
			}
			if (entry->d_name[0] == '.')
			{
				continue;
			}
			/* no set has a name that does not fit; a folder's gets a "/" */
			if (strlen(entry->d_name) > sizeof(files[nfiles]->name) - 2)
			{
				continue;
			}
			if ((ext = strrchr(entry->d_name, '.')) != NULL)
			{
				if (strcasecmp(ext, ".zip") == 0)
				{
					strcpy(files[nfiles]->name, entry->d_name);
					files[nfiles]->type = FTYPE_ZIP;
					if (set_file_flags(path, nfiles))
					{
						nfiles++;
					}
					continue;
				}
			}
			if (entry_is_dir(path, entry))
			{
				if (strcasecmp(entry->d_name, "config") == 0) continue;
//				if (strcasecmp(entry->d_name, "snap") == 0) continue;
				if (strcasecmp(entry->d_name, "nvram") == 0) continue;
				strcpy(files[nfiles]->name, entry->d_name);
				files[nfiles]->type = FTYPE_DIR;
				set_file_flags(path, nfiles);
				nfiles++;
			}
		}

		closedir(dp);
	}
	files_end();

	for (i = 0; i < nfiles - 1; i++)
	{
		for (j = i + 1; j < nfiles; j++)
		{
			if (files[i]->type > files[j]->type)
			{
				struct file_entry tmp;

				tmp = *files[i];
				*files[i] = *files[j];
				*files[j] = tmp;
			}
		}
	}

	for (type = 1; type < 4; type++)
	{
		int start = nfiles, end = 0;

		for (i = 0; i < nfiles; i++)
		{
			if (files[i]->type == type)
			{
				start = i;
				break;
			}
		}
		for (; i < nfiles; i++)
		{
			if (files[i]->type != type)
			{
				end = i;
				break;
			}
		}

		if (start == nfiles) continue;
		if (end == 0) end = nfiles;

		for (i = start; i < end - 1; i++)
		{
			for (j = i + 1; j < end; j++)
			{
				if (strcmp(files[i]->title, files[j]->title) > 0)
				{
					struct file_entry tmp;

					tmp = *files[i];
					*files[i] = *files[j];
					*files[j] = tmp;
				}
			}
		}
	}
}


/*--------------------------------------------------------
	Adjust Path String to Fit Display Area
--------------------------------------------------------*/

static void modify_display_path(char *path, char *org_path, int max_width)
{
	strcpy(path, org_path);
	strcat(path, "/");

	if (uifont_get_string_width(path) > max_width)
	{
		int i, j, num_dir = 0;
		char temp[PATH_MAX], *dir[256];

		strcpy(temp, path);

		dir[num_dir++] = strtok(temp, "/");

		while ((dir[num_dir] = strtok(NULL, "/")) != NULL)
			num_dir++;

		j = num_dir - 1;

		do
		{
			j--;

			path[0] = '\0';

			for (i = 0; i < j; i++)
			{
				strcat(path, dir[i]);
				strcat(path, "/");
			}

			strcat(path, ".../");
			strcat(path, dir[num_dir - 1]);
			strcat(path, "/");

		} while (j > 0 && uifont_get_string_width(path) > max_width);

		/* the last folder's name alone may be too wide: cut it */
		i = strlen(path);
		while (i > 0 && uifont_get_string_width(path) > max_width)
		{
			if ((path[--i] & 0xc0) != 0x80)		/* not within a UTF-8 letter */
				strcpy(&path[i], "...");
		}
	}
}


/******************************************************************************
	Global Functions
******************************************************************************/

/*--------------------------------------------------------
	Display Application Exit Screen
--------------------------------------------------------*/

void show_exit_screen(void)
{
	if (Loop == LOOP_EXIT)
	{
		video_driver->beginFrame(video_data);
		video_driver->clearScreen(video_data);
		boxfill(0, 0, ui_layout_right(0), ui_layout_bottom(0), COLOR_DARKGRAY);
		uifont_print_shadow_center(ui_layout_center_y() - FONTSIZE / 2,
			COLOR_WHITE, TEXT(PLEASE_WAIT));
		video_driver->endFrame(video_data);
		video_driver->flipScreen(video_data, 1);
	}
}


/*--------------------------------------------------------
	Execute File Browser
--------------------------------------------------------*/

void file_browser(void)
{
	int i, sel = 0, rows = ui_layout_visible_rows(37, 20), top = 0;
	int run_emulation = 0, update = 1, prev_sel = 0;
	char *p;

	Loop = LOOP_BROWSER;

	for (i = 0; i < MAX_ENTRY; i++)
		files[i] = (struct file_entry *)malloc(sizeof(struct file_entry));

	free_game_metadata();

	strcpy(curr_dir, launchDir);
	strcat(curr_dir, "roms");
	video_driver->beginFrame(video_data);
	ui_fill_frame(UI_PAL_BG2);
	video_driver->endFrame(video_data);

	load_background(WP_LOGO);
	video_driver->beginFrame(video_data);
	show_background();
	uifont_print_shadow(8, 5, UI_COLOR(UI_PAL_TITLE), APPNAME_STR);

	{
		char version_line[64];
		const char *splash_lines[] = {
			version_line,
			APPURL_STR
		};

		snprintf(version_line, sizeof(version_line), "%s %s", APPNAME_STR, VERSION_STR);
		int splash_width = 0;
		int dialog_half_width;

		for (i = 0; i < (int)(sizeof(splash_lines) / sizeof(splash_lines[0])); i++) {
			int width = uifont_get_string_width(splash_lines[i]);
			if (width > splash_width)
				splash_width = width;
		}

		/* Leave a comfortable text margin while keeping the dialog inside the
		 * responsive logical canvas on narrow outputs such as the PSP. */
		dialog_half_width = (splash_width + 32) / 2;
		if (dialog_half_width > ui_layout_center_x() - 12)
			dialog_half_width = ui_layout_center_x() - 12;

		draw_dialog(ui_layout_center_x() - dialog_half_width,
			ui_layout_center_y() - 32,
			ui_layout_center_x() + dialog_half_width,
			ui_layout_center_y() + 32);
	}
	uifont_print_shadow_center(ui_layout_center_y() - 20,
		255,255,120, APPNAME_STR " " VERSION_STR);
	uifont_print_shadow_center(ui_layout_center_y() + 6,
		200,200,200, APPURL_STR);
	video_driver->endFrame(video_data);
	video_driver->flipScreen(video_data, 1);

	if (!load_game_metadata())
	{
		fatalerror(TEXT(COULD_NOT_OPEN_GAME_METADATA), EXT);
		show_fatal_error();
		show_exit_screen();
		goto error;
	}
	checkStartupDir();
	getDir(curr_dir);


//	pad_wait_press(3000);
	pad_wait_press(PAD_WAIT_INFINITY);


	ui_popup_reset();
	load_background(WP_FILER);

	while (Loop)
	{
		int icon[4] = { ICON_UPPERDIR, ICON_FOLDER, ICON_ZIPFILE, ICON_COMMANDDAT };

		if (run_emulation)
		{
			run_emulation = 0;
			Loop = LOOP_EXEC;

			strcpy(game_dir, curr_dir);
			/* (only a known set can be started: its name fits without ".zip") */
			for (i = 0; files[sel]->name[i] != '.'; i++)
				game_name[i] = tolower((unsigned char)files[sel]->name[i]);
			game_name[i] = '\0';
			free_game_metadata();

			for (i = 0; i < MAX_ENTRY; i++)
			{
				free(files[i]);
				files[i] = NULL;
			}

				emu_main();


			if (Loop)
			{
				for (i = 0; i < MAX_ENTRY; i++)
					files[i] = (struct file_entry *)malloc(sizeof(struct file_entry));

				/* the switch may have been used while the game was
				   saved: the PSP sleeps first */
				files_begin();
				load_game_metadata();
				load_background(WP_FILER);
				getDir(curr_dir);
				files_end();
				update = 1;
			}
			else break;
		}

		if (update & UI_FULL_REFRESH)
		{
			char path[PATH_MAX];

			modify_display_path(path, curr_dir,
				ui_layout_get()->logical_width - 112);

			video_driver->beginFrame(video_data);
			show_background();
			small_icon_shadow(6, 3, UI_COLOR(UI_PAL_TITLE), ICON_MEMSTICK);
			uifont_print_shadow(32, 5, UI_COLOR(UI_PAL_TITLE), path);

			for (i = 0; i < rows; i++)
			{
				if (top + i >= nfiles) break;

				if (top + i == sel)
				{
					boxfill_gradation(4, 37 + i * 20, ui_layout_right(15),
						56 + i * 20, UI_COLOR(UI_PAL_FILESEL1),
						UI_COLOR(UI_PAL_FILESEL2), 8, 0);
					small_icon_light(6, 38 + i * 20, UI_COLOR(UI_PAL_SELECT), icon[files[sel]->type]);

					if (files[sel]->flag & GAME_BADROM)
						uifont_print_shadow(36, 40 + i * 20, COLOR_RED, files[sel]->title);
					else if (files[sel]->flag & GAME_NOT_WORK)
						uifont_print_shadow(36, 40 + i * 20, COLOR_GRAY, files[sel]->title);
					else if (files[sel]->flag & GAME_BOOTLEG)
						uifont_print_shadow(36, 40 + i * 20, COLOR_YELLOW, files[sel]->title);
					else if (files[sel]->flag & GAME_HACK)
						uifont_print_shadow(36, 40 + i * 20, COLOR_GREEN, files[sel]->title);
					else
						uifont_print_shadow(36, 40 + i * 20, UI_COLOR(UI_PAL_SELECT), files[sel]->title);

				}
				else
				{
					small_icon(6, 38 + i * 20, UI_COLOR(UI_PAL_NORMAL), icon[files[top + i]->type]);

					if (files[top + i]->flag & GAME_BADROM)
						uifont_print(36, 40 + i * 20, COLOR_DARKRED, files[top + i]->title);
					else if (files[top + i]->flag & GAME_NOT_WORK)
						uifont_print(36, 40 + i * 20, COLOR_DARKGRAY, files[top + i]->title);
					else if (files[top + i]->flag & GAME_BOOTLEG)
						uifont_print(36, 40 + i * 20, COLOR_DARKYELLOW, files[top + i]->title);
					else if (files[top + i]->flag & GAME_HACK)
						uifont_print(36, 40 + i * 20, COLOR_DARKGREEN, files[top + i]->title);
					else
						uifont_print(36, 40 + i * 20, UI_COLOR(UI_PAL_NORMAL), files[top + i]->title);
				}
			}

			draw_scrollbar(ui_layout_right(10), 26, ui_layout_right(0),
				ui_layout_bottom(1), rows, nfiles, sel);

			update  = draw_battery_status(1);
			update |= ui_show_popup(1);
			video_driver->endFrame(video_data);
			video_driver->flipScreen(video_data, 1);
		}
		else if (update & UI_PARTIAL_REFRESH)
		{
			int x, y, w, h;
			RECT clip1, clip2;

			video_driver->beginFrame(video_data);
			show_background();

			for (i = 0; i < rows; i++)
				if (top + i == sel) break;

			boxfill_gradation(4, 37 + i * 20, ui_layout_right(15),
				56 + i * 20, UI_COLOR(UI_PAL_FILESEL1),
				UI_COLOR(UI_PAL_FILESEL2), 8, 0);
			small_icon_light(6, 38 + i * 20, UI_COLOR(UI_PAL_SELECT), icon[files[sel]->type]);

			x = 4;
			y = 38 + i * 20;
			w = 24 + 8;
			h = 18 + 8;

			clip1.left   = x - 4;
			clip1.top    = y - 4;
			clip1.right  = clip1.left + w;
			clip1.bottom = clip1.top  + h;

			clip2.left   = 0;
			clip2.top    = 112;
			clip2.right  = clip2.left + w;
			clip2.bottom = clip2.top  + h;

			video_driver->copyRect(video_data, COMMON_GRAPHIC_OBJECTS_DRAW_FRAME_BUFFER, COMMON_GRAPHIC_OBJECTS_INITIAL_TEXTURE_LAYER, &clip1, &clip2);
			video_driver->copyRect(video_data, COMMON_GRAPHIC_OBJECTS_SHOW_FRAME_BUFFER, COMMON_GRAPHIC_OBJECTS_DRAW_FRAME_BUFFER, &full_rect, &full_rect);
			video_driver->copyRect(video_data, COMMON_GRAPHIC_OBJECTS_INITIAL_TEXTURE_LAYER, COMMON_GRAPHIC_OBJECTS_DRAW_FRAME_BUFFER, &clip2, &clip1);
			video_driver->endFrame(video_data);

			update = draw_battery_status(0);
			update |= ui_show_popup(0);
			video_driver->flipScreen(video_data, 1);
		}
		else
		{
			update = draw_battery_status(0);
			update |= ui_show_popup(0);
			video_driver->waitVsync(video_data);
		}

		update |= ui_light_update();
		pad_update();
		prev_sel = sel;

		if (pad_pressed(PLATFORM_PAD_UP))
		{
			sel--;
		}
		else if (pad_pressed(PLATFORM_PAD_DOWN))
		{
			sel++;
		}
		else if (pad_pressed(PLATFORM_PAD_LEFT))
		{
			sel -= rows;
			if (sel < 0) sel = 0;
		}
		else if (pad_pressed(PLATFORM_PAD_RIGHT))
		{
			sel += rows;
			if (sel >= nfiles) sel = nfiles - 1;
		}
		else if (pad_pressed(PLATFORM_PAD_B1))
		{

			switch (files[sel]->type)
			{
			case FTYPE_UPPERDIR:
				if (is_bare_device(curr_dir))
				{
					/* nothing is above it: read it again, the Memory Stick
					   may have been changed */
					getDir(curr_dir);
					update = UI_FULL_REFRESH;
				}
				else
				{
					char old_dir[PATH_MAX];

					p = strrchr(curr_dir, '/');
					strcpy(old_dir, p + 1);
					*p = '\0';

					getDir(curr_dir);
					update = UI_FULL_REFRESH;
					sel = 0;
					prev_sel = -1;

					for (i = 0; i < nfiles; i++)
					{
						if (!strcmp(old_dir, files[i]->name))
						{
							sel = i;
							top = sel - 3;
							break;
						}
					}
				}
				break;

			case FTYPE_DIR:
				strcat(curr_dir, "/");
				strcat(curr_dir, files[sel]->name);
				getDir(curr_dir);
				update = UI_FULL_REFRESH;
				{
					sel = 0;
					prev_sel = -1;
					pad_wait_clear();
				}
				break;


			case FTYPE_ZIP:
				if (!(files[sel]->flag & GAME_BADROM))
				{
					if (files[sel]->flag & GAME_NOT_WORK)
					{
						messagebox(MB_GAMENOTWORK);
					}
					else if (messagebox(MB_STARTEMULATION))
					{
						run_emulation = 1;
					}
				}
				update = 1;
				break;
			}
			pad_wait_clear();
		}
		/* Press Triangle / platform B4 to exit the file browser. */
		else if (pad_pressed(PLATFORM_PAD_B4))
		{
			if (messagebox(MB_EXITEMULATION))
			{
				Loop = LOOP_EXIT;
				show_exit_screen();
				break;
			}
			update = 1;
			pad_wait_clear();
		}
		else if (pad_pressed(PLATFORM_PAD_START))
		{
			if (files[sel]->type == FTYPE_DIR)
			{
				if (messagebox(MB_SETSTARTUPDIR))
				{
					path_format(startupDir, sizeof(startupDir), "%s/%s", curr_dir, files[sel]->name);
					save_settings();
				}
			}
		}
		else if (pad_pressed(PLATFORM_PAD_SELECT))
		{
			help(HELP_FILEBROWSER);
			update = 1;
		}

		{
			if (top > nfiles - rows) top = nfiles - rows;
			if (top < 0) top = 0;
			if (sel >= nfiles) sel = 0;
			if (sel < 0) sel = nfiles - 1;
			if (sel >= top + rows) top = sel - rows + 1;
			if (sel < top) top = sel;

			if (prev_sel != sel)
			{
				update = UI_FULL_REFRESH;
			}
		}

	}

	save_settings();
error:
	for (i = 0; i < MAX_ENTRY; i++)
	{
		if (files[i]) free(files[i]);
	}
	free_game_metadata();
}

#endif /* GUI */
