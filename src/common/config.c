/******************************************************************************

	config.c

	Application Settings File Management

******************************************************************************/

#include <limits.h>
#include <fcntl.h>
#include <stdarg.h>
#include <strings.h>
#include "emucfg.h"
#include "common/emulator_options.h"
#include "common/game_pacing_defaults.h"
#include "common/emulator_runtime.h"
#include "common/filer.h"
#include "common/input_driver.h"
#include "common/power_driver.h"
#include "common/runtime_paths.h"
#include "common/path_utils.h"
#include "common/ui_text.h"

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "common/config.h"

/* Target-specific config fragments below reference target-owned settings and
 * input enums. Make that dependency explicit instead of relying on
 * emumain.h to inject the selected core umbrella header. */
#include <stdlib.h>
#include "cps3/cps3drv.h"

#define LINEBUF_SIZE	512

#define INIFILE_SIZE	8192

static char *inifile_text;	/* the file, while it is put together */
static int inifile_bytes;	/* so far */
static int inifile_failed;	/* a line did not fit */

/* Add a formatted string to the file: a line that fd_readline() can read again */
static void ini_printf(const char *fmt, ...)
{
	const int space = INIFILE_SIZE - inifile_bytes;
	va_list args;
	int n;
	va_start(args, fmt);
	n = vsnprintf(inifile_text + inifile_bytes, (size_t)space, fmt, args);
	va_end(args);
	if (n < 0 || n >= space || n >= LINEBUF_SIZE)
		inifile_failed = 1;
	else
		inifile_bytes += n;
}

/* Read one line from fd into buf (up to size-1 chars); returns bytes read, or 0 on EOF
   and if the line cannot be read to its end: half a number is another number, and with
   another INIFileVersion all scores and settings are deleted */
static ssize_t fd_readline(int fd, char *buf, size_t size)
{
	size_t i = 0;
	ssize_t n = 0;
	char c;
	while (i < size - 1) {
		n = read(fd, &c, 1);
		if (n <= 0) break;
		buf[i++] = c;
		if (c == '\n') break;
	}
	buf[i] = '\0';
	return n < 0 ? 0 : (ssize_t)i;
}


enum
{
	CFG_NONE = 0,
	CFG_INT,
	CFG_SIGNED_INT,
	CFG_BOOL,
	CFG_PAD,
	CFG_STR,
	CFG_VSYNC
};

enum
{
	PAD_NONE = 0,
	PAD_UP,
	PAD_DOWN,
	PAD_LEFT,
	PAD_RIGHT,
	PAD_BUTTON_1,
	PAD_BUTTON_2,
	PAD_BUTTON_3,
	PAD_BUTTON_4,
	PAD_SHOULDER_LEFT,
	PAD_SHOULDER_RIGHT,
	PAD_START,
	PAD_SELECT,
	PAD_MAX
};

typedef struct cfg_t
{
	int type;
	const char *name;
	int *value;
	int def;
	int max;
	uint32_t required_power_capabilities;
} cfg_type;

typedef struct cfg2_t
{
	int type;
	const char *name;
	char *value;
	int max_len;
} cfg2_type;


/******************************************************************************
	ローカル構造体/変数
******************************************************************************/

#define INIVERSION	23

static int ini_version;

#define INCLUDE_INIFILENAME

#include "common/config/cps3.c"

#undef INCLUDE_INIFILENAME

static cfg_type default_options[] =
{
	{ CFG_NONE,	"[System Settings]", 0, 0, 0, 0},
	{ CFG_INT,	"INIFileVersion",	&ini_version,	INIVERSION,		INIVERSION   , 0},
	{ CFG_NONE,	"[Video Backend]", 0, 0, 0, 0},
	{ CFG_INT,	"VideoBackend",	&option_video_backend,	VIDEO_BACKEND_AUTO,	VIDEO_BACKEND_COUNT - 1, 0},
	{ CFG_INT,	"VideoFilter",	&option_video_filter,	VIDEO_FILTER_NONE,	VIDEO_FILTER_COUNT - 1, 0},
	{ CFG_NONE,	"[FPS Overlay]", 0, 0, 0, 0},
	{ CFG_INT,	"FPSOffsetX",	&option_fps_offset_x,	0,	FPS_OVERLAY_OFFSET_MAX, 0},
	{ CFG_INT,	"FPSOffsetY",	&option_fps_offset_y,	0,	FPS_OVERLAY_OFFSET_MAX, 0},
	{ CFG_NONE, NULL, 0, 0, 0, 0}
};

static cfg2_type default_options2[] =
{
#ifdef GUI
	{ CFG_NONE,	"[Directory Settings]", NULL, 0},
	{ CFG_STR,	"StartupDir",	startupDir,	PATH_MAX},
#endif
	{ CFG_NONE, NULL, NULL, 0}
};

#define INCLUDE_CONFIG_STRUCT

#include "common/config/cps3.c"

#undef INCLUDE_CONFIG_STRUCT

typedef struct padname_t
{
	int code;
	const char name[16];
} PADNAME;

static const PADNAME pad_name[13] =
{
	{ 0,					"NONE"		},
	{ PLATFORM_PAD_UP,			"UP"		},
	{ PLATFORM_PAD_DOWN,		"DOWN"		},
	{ PLATFORM_PAD_LEFT,		"LEFT"		},
	{ PLATFORM_PAD_RIGHT,		"RIGHT"		},
	{ PLATFORM_PAD_B2,		"BUTTON_2"		},
	{ PLATFORM_PAD_B1,		"BUTTON_1"	},
	{ PLATFORM_PAD_B3,		"BUTTON_3"	},
	{ PLATFORM_PAD_B4,	"BUTTON_4"	},
	{ PLATFORM_PAD_START,		"START"		},
	{ PLATFORM_PAD_SELECT,		"SELECT"	},
	{ PLATFORM_PAD_L,	"SHOULDER_LEFT"	},
	{ PLATFORM_PAD_R,	"SHOULDER_RIGHT"	}
};


/******************************************************************************
	ローカル関数
******************************************************************************/

/*------------------------------------------------------
	CFG_BOOLの値を読み込む
------------------------------------------------------*/

static int get_config_bool(char *str)
{
	if (!strcasecmp(str, "yes"))
		return 1;
	else
		return 0;
}

static int get_config_vsync(char *str)
{
	if (!strcasecmp(str, "adaptive"))
		return VSYNC_MODE_ADAPTIVE;
	if (!strcasecmp(str, "triple"))
		return VSYNC_MODE_TRIPLE;
	if (!strcasecmp(str, "yes") || !strcasecmp(str, "on"))
		return VSYNC_MODE_ON;
	return VSYNC_MODE_OFF;
}


/*------------------------------------------------------
	CFG_INTの値を読み込む
------------------------------------------------------*/

static int get_config_int(char *str, int maxval)
{
	int value = atoi(str);

	if (value < 0) value = 0;
	if (value > maxval) value = maxval;
	return value;
}

static int get_config_signed_int(char *str, int max_abs)
{
	int value = atoi(str);

	if (value < -max_abs) value = -max_abs;
	if (value > max_abs) value = max_abs;
	return value;
}


/*------------------------------------------------------
	CFG_PADの値を読み込む
------------------------------------------------------*/

/* A value is one button name or several joined by '+' (a combination,
   for example SHOULDER_LEFT+SHOULDER_RIGHT+START). An unknown name makes
   the whole value NONE. */
static int get_config_pad(char *str)
{
	int code = 0;

	while (*str)
	{
		char *end = strchr(str, '+');
		size_t len = end ? (size_t)(end - str) : strlen(str);
		int i, found = 0;

		for (i = PAD_NONE + 1; i < PAD_MAX; i++)
		{
			if (strlen(pad_name[i].name) == len &&
				strncmp(str, pad_name[i].name, len) == 0)
			{
				code |= pad_name[i].code;
				found = 1;
				break;
			}
		}
		if (!found)
			return pad_name[PAD_NONE].code;
		if (!end)
			break;
		str = end + 1;
	}

	return code;
}


/*------------------------------------------------------
	CFG_BOOLの値を保存する
------------------------------------------------------*/

static const char *set_config_bool(int value)
{
	if (value)
		return "yes";
	else
		return "no";
}

static const char *set_config_vsync(int value)
{
	if (value == VSYNC_MODE_ADAPTIVE)
		return "adaptive";
	if (value == VSYNC_MODE_TRIPLE)
		return "triple";
	return value == VSYNC_MODE_ON ? "yes" : "no";
}


/*------------------------------------------------------
	CFG_INTの値を保存する
------------------------------------------------------*/

static char *set_config_int(int value, int maxval)
{
	static char buf[16];

	if (value < 0) value = 0;
	if (value > maxval) value = maxval;

	sprintf(buf, "%d", value);

	return buf;
}

static char *set_config_signed_int(int value, int max_abs)
{
	static char buf[16];

	if (value < -max_abs) value = -max_abs;
	if (value > max_abs) value = max_abs;
	sprintf(buf, "%d", value);
	return buf;
}


/*------------------------------------------------------
	CFG_PADの値を保存する
------------------------------------------------------*/

static const char *set_config_pad(int value)
{
	/* indices into pad_name[] (whose order differs from the PAD_ enum):
	   combinations list the shoulder, START and SELECT buttons first */
	static const int order[PAD_MAX - 1] =
	{
		11, 12, 9, 10, 1, 2, 3, 4, 5, 6, 7, 8
	};
	static char buf[PAD_MAX * 16];
	int k, rest = value;

	buf[0] = '\0';
	for (k = 0; k < PAD_MAX - 1; k++)
	{
		int i = order[k];

		if (value & pad_name[i].code)
		{
			if (buf[0])
				strcat(buf, "+");
			strcat(buf, pad_name[i].name);
			rest &= ~pad_name[i].code;
		}
	}

	if (!buf[0] || rest)
		return pad_name[PAD_NONE].name;
	return buf;
}


/*------------------------------------------------------
	.iniファイルから設定を読み込む
------------------------------------------------------*/

static int load_inifile(const char *path, cfg_type *cfg, cfg2_type *cfg2)
{
	int fd;

	files_begin();
	fd = open(path, O_RDONLY);
	if (fd >= 0)
	{
		int i;
		char linebuf[LINEBUF_SIZE];

		while (1)
		{
			char *name, *value;

			memset(linebuf, 0, LINEBUF_SIZE);
			if (fd_readline(fd, linebuf, LINEBUF_SIZE) == 0)
				break;

			if (linebuf[0] == ';' || linebuf[0] == '[')
				continue;

			name = strtok(linebuf, " =\r\n");
			if (name == NULL)
				continue;

			value = strtok(NULL, " =\r\n");
			if (value == NULL)
				continue;

			/* check name and value */
			for (i = 0; cfg[i].name; i++)
			{
				if (cfg[i].required_power_capabilities != 0 &&
					!power_has_capability(cfg[i].required_power_capabilities))
					continue;

				if (!strcmp(name, cfg[i].name))
				{
					switch (cfg[i].type)
					{
					case CFG_INT:   *cfg[i].value = get_config_int(value, cfg[i].max); break;
					case CFG_SIGNED_INT: *cfg[i].value = get_config_signed_int(value, cfg[i].max); break;
					case CFG_BOOL:  *cfg[i].value = get_config_bool(value); break;
					case CFG_VSYNC: *cfg[i].value = get_config_vsync(value); break;
					case CFG_PAD:   *cfg[i].value = get_config_pad(value); break;
					}
				}
			}

		}

		if (cfg2)
		{
			lseek(fd, 0, SEEK_SET);

			while (1)
			{
				char *name, *value;
				char *p1, *p2, temp[LINEBUF_SIZE];

				memset(linebuf, 0, LINEBUF_SIZE);
				if (fd_readline(fd, linebuf, LINEBUF_SIZE) == 0)
					break;

				strcpy(temp, linebuf);

				if (linebuf[0] == ';' || linebuf[0] == '[')
					continue;

				name = strtok(linebuf, " =\r\n");
				if (name == NULL)
					continue;

				value = strtok(NULL, " =\r\n");
				if (value == NULL)
					continue;

				p1 = strchr(temp, '\"');
				if (p1)
				{
					p2 = strchr(p1 + 1, '\"');
					if (p2)
					{
						value = p1 + 1;
						*p2 = '\0';
					}
				}

				/* check name and value */
				for (i = 0; cfg2[i].name; i++)
				{
					if (!strcmp(name, cfg2[i].name))
					{
						if (cfg2[i].type == CFG_STR)
						{
							memset(cfg2[i].value, 0, cfg2[i].max_len);
							strncpy(cfg2[i].value, value, cfg2[i].max_len - 1);
						}
					}
				}
			}
		}

		close(fd);
		files_end();

		return 1;
	}
	files_end();

	return 0;
}


/*------------------------------------------------------
	.iniファイルに設定を保存
------------------------------------------------------*/

/* Written in one piece, only if something has changed, and without emptying the file first:
   if the Memory Stick is pulled out or the program is ended just then, the older settings are
   still there. What the older text has more becomes empty lines. */
static int write_inifile(const char *path)
{
	char *old = inifile_text + INIFILE_SIZE;
	int fd, bytes, ok, known = 0;

	fd = open(path, O_RDONLY);
	if (fd >= 0)
	{
		bytes = (int)lseek(fd, 0, SEEK_END);
		known = bytes >= 0 && bytes <= INIFILE_SIZE && lseek(fd, 0, SEEK_SET) == 0 &&
			read(fd, old, (size_t)bytes) == bytes;
		close(fd);
		if (known)
		{
			while (inifile_bytes < bytes)
				inifile_text[inifile_bytes++] = '\n';
			if (inifile_bytes == bytes && !memcmp(inifile_text, old, (size_t)bytes))
				return 1;
		}
	}
	/* (one that cannot be read, or is too long to be one of ours, is replaced) */
	fd = open(path, O_WRONLY | O_CREAT | (known ? 0 : O_TRUNC), 0644);
	if (fd < 0)
		return 0;
	ok = write(fd, inifile_text, (size_t)inifile_bytes) == inifile_bytes;
	return close(fd) >= 0 && ok;
}

/* 0: the settings are not in the file */
static int save_inifile(const char *path, cfg_type *cfg, cfg2_type *cfg2)
{
	int i, ok = 0;

	inifile_text = malloc(2 * INIFILE_SIZE);
	if (inifile_text)
	{
		inifile_failed = 0;
		inifile_bytes = 0;
		ini_printf(";-------------------------------------------\r\n");
		ini_printf("; " APPNAME_STR " " VERSION_STR "\r\n");
		ini_printf(";-------------------------------------------\r\n");

		for (i = 0; cfg[i].name; i++)
		{
			if (cfg[i].required_power_capabilities != 0 &&
				!power_has_capability(cfg[i].required_power_capabilities))
				continue;

			switch (cfg[i].type)
			{
			case CFG_NONE: if (cfg[i].name) ini_printf("\r\n%s\r\n", cfg[i].name); break;
			case CFG_INT:   ini_printf("%s = %s\r\n", cfg[i].name, set_config_int(*cfg[i].value, cfg[i].max)); break;
			case CFG_SIGNED_INT: ini_printf("%s = %s\r\n", cfg[i].name, set_config_signed_int(*cfg[i].value, cfg[i].max)); break;
			case CFG_BOOL:  ini_printf("%s = %s\r\n", cfg[i].name, set_config_bool(*cfg[i].value)); break;
			case CFG_VSYNC: ini_printf("%s = %s\r\n", cfg[i].name, set_config_vsync(*cfg[i].value)); break;
			case CFG_PAD:   ini_printf("%s = %s\r\n", cfg[i].name, set_config_pad(*cfg[i].value)); break;
			}
		}

		if (cfg2)
		{
			for (i = 0; cfg2[i].name; i++)
			{
				switch (cfg2[i].type)
				{
				case CFG_NONE: if (cfg2[i].name) ini_printf("\r\n%s\r\n", cfg2[i].name); break;
				case CFG_STR:  ini_printf("%s = \"%s\"\r\n", cfg2[i].name, cfg2[i].value); break;
				}
			}
		}

		files_begin();
		ok = write_inifile(path) && !inifile_failed;
		files_end();
		free(inifile_text);
		inifile_text = NULL;
	}

	return ok;
}


/******************************************************************************
	グローバル関数
******************************************************************************/

/*------------------------------------------------------
	Load Application Settings
------------------------------------------------------*/

void load_settings(void)
{
	int i;
	char path[PATH_MAX];

	for (i = 0; default_options[i].name; i++)
	{
		if (default_options[i].value)
			*default_options[i].value = default_options[i].def;
	}

	if (!path_format(path, sizeof(path), "%s%s", launchDir, inifile_name)) return;

	if (load_inifile(path, default_options, default_options2) == 0)
	{
		save_settings();
	}
	else if (ini_version != INIVERSION)
	{
		char inipath[PATH_MAX];

		for (i = 0; default_options[i].name; i++)
		{
			if (default_options[i].value)
				*default_options[i].value = default_options[i].def;
		}
		for (i = 0; default_options2[i].name; i++)
		{
			if (default_options2[i].value)
				*default_options2[i].value = '\0';
		}

		if (!path_format(inipath, sizeof(inipath), "%s%s", launchDir, inifile_name)) return;
		remove(inipath);
		delete_files("nvram", "nv");
		delete_files("config", "ini");

		save_settings();
	}
}


/*------------------------------------------------------
	Save Application Settings
------------------------------------------------------*/

void save_settings(void)
{
	char path[PATH_MAX];

	if (!path_format(path, sizeof(path), "%s%s", launchDir, inifile_name)) return;

	save_inifile(path, default_options, default_options2);
}


/*------------------------------------------------------
	ゲームの設定を読み込む
------------------------------------------------------*/

void load_gamecfg(const char *name)
{
	int i;
	char path[PATH_MAX];
	cfg_type *gamecfg;

	if (!path_format(path, sizeof(path), "%sconfig/%s.ini", launchDir, name)) return;

	memset(input_map, 0, sizeof(input_map));

#define INCLUDE_SETUP_CONFIG_STRUCT

#include "common/config/cps3.c"

#undef INCLUDE_SETUP_CONFIG_STRUCT

	for (i = 0; gamecfg[i].name; i++)
	{
		if (gamecfg[i].value)
			*gamecfg[i].value = gamecfg[i].def;
	}

#define INCLUDE_SETUP_DIPSWITCH


#undef INCLUDE_SETUP_DIPSWITCH


	if (load_inifile(path, gamecfg, NULL) == 0)
	{
			save_gamecfg(name);
	}
	emu_test_apply_fast();
}


/*------------------------------------------------------
	ゲームの設定を保存する
------------------------------------------------------*/

int save_gamecfg(const char *name)
{
	char path[PATH_MAX];
	cfg_type *gamecfg;

	/* Never persist the test overrides as the game's settings. */
	if (emu_test_fast()) return 1;
	if (!path_format(path, sizeof(path), "%sconfig/%s.ini", launchDir, name)) return 0;

#define INCLUDE_SETUP_CONFIG_STRUCT

#include "common/config/cps3.c"

#undef INCLUDE_SETUP_CONFIG_STRUCT

	return save_inifile(path, gamecfg, NULL);
}
