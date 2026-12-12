/******************************************************************************

	ui_menu.c

	メニュー

******************************************************************************/

#include <limits.h>
#include <stdint.h>
#include "emucfg.h"
#include "common/memory_plan.h"
#include "common/config.h"
#include "common/dip_menu.h"
#include "common/emulator_options.h"
#include "common/emulator_runtime.h"
#include "common/input_driver.h"
#include "common/filer.h"
#include "common/power_driver.h"
#include "common/runtime_paths.h"
#include "common/path_utils.h"
#include "common/sound.h"
#include "common/ui_defs.h"
#include "common/ui_text.h"
#include "common/video_driver.h"
#include "common/ui_menu.h"
#include "sound/sndintrf.h"
#include <stdio.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "common/ui.h"
#include "common/ui_draw.h"
#include "common/ui_layout.h"
#include "common/icon/menu_extra.h"
#include "common/menu/section_rules.h"

/* The menu definitions below are target-domain code compiled into this common
 * UI shell.  Depend on the selected target explicitly instead of inheriting
 * its declarations transitively through emumain.h. */
#include "cps3/cps3drv.h"

#define MENU_BLANK	{ .label = LF }
#define MENU_BLANK_POWER(capability)	{ .label = LF, .required_power_capabilities = (capability) }
#define MENU_RETURN	{ .label = RETURN_TO_MAIN_MENU }
#define MENU_END	{ .label = EOM }

/*------------------------------------------------------
	エミュレーションリセット
------------------------------------------------------*/

static int menu_reset(void)
{
	if (messagebox(MB_RESETEMULATION))
	{
		video_driver->beginFrame(video_data);
		video_driver->clearScreen(video_data);
		video_driver->endFrame(video_data);
		video_driver->flipScreen(video_data, 1);
		Loop = LOOP_RESET;
		Sleep = 0;
		return 1;
	}
	return 0;
}


/*------------------------------------------------------
	エミュレーション再起動
------------------------------------------------------*/

static int menu_restart(void)
{
	if (messagebox(MB_RESTARTEMULATION))
	{
		video_driver->beginFrame(video_data);
		video_driver->clearScreen(video_data);
		video_driver->endFrame(video_data);
		video_driver->flipScreen(video_data, 1);
		Loop = LOOP_RESTART;
		Sleep = 0;
	}
	return 1;
}


/*------------------------------------------------------
	ファイルブラウザに戻る
------------------------------------------------------*/

static int menu_browser(void)
{
	if (messagebox(MB_RETURNTOFILEBROWSER))
	{
	Loop = LOOP_BROWSER;
	Sleep = 0;
	return 1;
	}
	return 0;
}


/*------------------------------------------------------
	エミュレータ終了
------------------------------------------------------*/

static int menu_exit(void)
{
	if (messagebox(MB_EXITEMULATION))
	{
		Loop = LOOP_EXIT;
		Sleep = 0;
		return 1;
	}
	return 0;
}


/*------------------------------------------------------
	コマンドリスト表示
------------------------------------------------------*/



/*------------------------------------------------------
	ゲーム設定メニュー
------------------------------------------------------*/

#define GAMECFG_MAX_ITEMS	32

typedef struct {
	const char *label;
	int *value;
	int enable;
	int flag;
	int old_value;
	int value_max;
	const char *values_label[12];
} gamecfg_t;

typedef struct {
	int label;
	int *value;
	int flag;
	int value_max;
	int values_label[12];
	uint32_t required_power_capabilities;
} gamecfg2_t;


#define CFG_CONTINUE	0
#define CFG_RESTART		1
#define CFG_RESET		2

#define INCLUDE_GAMECFG_STRUCT

#include "common/menu/cps3.c"

#undef INCLUDE_GAMECFG_STRUCT


/*------------------------------------------------------
	ボタン設定メニュー
------------------------------------------------------*/

#define KEYCFG_MAX_ITEMS	48

static const int button_value[13] =
{
	0,
	PLATFORM_PAD_UP,
	PLATFORM_PAD_DOWN,
	PLATFORM_PAD_LEFT,
	PLATFORM_PAD_RIGHT,
	PLATFORM_PAD_B1,
	PLATFORM_PAD_B2,
	PLATFORM_PAD_B3,
	PLATFORM_PAD_B4,
	PLATFORM_PAD_L,
	PLATFORM_PAD_R,
	PLATFORM_PAD_START,
	PLATFORM_PAD_SELECT
};

/* Combinations a KEYCFG_COMBO row offers after the single buttons. None
   contains START + SELECT (the menu) or is part of L + R + SELECT (back to
   the file browser). L + START and R + START are part of L + R + START:
   while a bigger combination is held the smaller ones are not seen, but
   pressing L and START before R sets L + START off first. */
#define KEYCFG_COMBOS 7

static const int combo_value[KEYCFG_COMBOS] =
{
	PLATFORM_PAD_L | PLATFORM_PAD_R | PLATFORM_PAD_START,
	PLATFORM_PAD_L | PLATFORM_PAD_START,
	PLATFORM_PAD_R | PLATFORM_PAD_START,
	PLATFORM_PAD_SELECT | PLATFORM_PAD_UP,
	PLATFORM_PAD_SELECT | PLATFORM_PAD_DOWN,
	PLATFORM_PAD_SELECT | PLATFORM_PAD_LEFT,
	PLATFORM_PAD_SELECT | PLATFORM_PAD_RIGHT
};

#define KEYCFG_BUTTON_LAST 12
#define KEYCFG_COMBO_LAST  (KEYCFG_BUTTON_LAST + KEYCFG_COMBOS)

static int keycfg_value_code(int value)
{
	if (value > KEYCFG_BUTTON_LAST)
		return combo_value[value - KEYCFG_BUTTON_LAST - 1];
	return button_value[value];
}

typedef struct {
	const char *label;
	int type;
	int value;
	int code;
} keycfg_t;

typedef struct {
	int label;
	int type;
	int code;
} keycfg2_t;


#define KEYCFG_COMMENT 0
#define KEYCFG_BUTTON  1
#define KEYCFG_NUMBER  2
#define KEYCFG_ANALOG  3
#define KEYCFG_LAYOUT  4
#define KEYCFG_CONTROLLER 5
#define KEYCFG_ACTION  6
#define KEYCFG_COMBO   7	/* a button or a combination of buttons */

#define INCLUDE_KEYCFG_STRUCT

#include "common/menu/cps3.c"

#undef INCLUDE_KEYCFG_STRUCT

static int menu_keycfg(void)
{
	int sel = 0, prev_sel, rows = ui_layout_visible_rows(40, 17), top = 0;
	int i, j, arrowl, arrowr, update = 1;
	keycfg_t keycfg[KEYCFG_MAX_ITEMS];
	keycfg2_t *keycfg2;
	int keycfg_num;
	const char *button_name[KEYCFG_COMBO_LAST + 1];
	char combo_name[KEYCFG_COMBOS][64];
	const char *sensitivity[3];

#define INCLUDE_KEYCFG_MENU

#include "common/menu/cps3.c"

#undef INCLUDE_KEYCFG_MENU

	for (i = 0; i < 13; i++)
		button_name[i] = TEXT(NOT_USE + i);

	/* "L TRIGGER + R TRIGGER + START": shoulder, START and SELECT buttons
	   first, then the direction and face buttons */
	for (i = 0; i < KEYCFG_COMBOS; i++)
	{
		size_t len = 0;
		int k;

		combo_name[i][0] = '\0';
		for (k = 0; k < KEYCFG_BUTTON_LAST; k++)
		{
			j = (k + 8) % KEYCFG_BUTTON_LAST + 1;
			if ((combo_value[i] & button_value[j]) && len < sizeof(combo_name[i]))
			{
				int n = snprintf(combo_name[i] + len, sizeof(combo_name[i]) - len,
					"%s%s", len ? " + " : "", button_name[j]);
				if (n > 0)
					len += (size_t)n;
			}
		}
		button_name[KEYCFG_BUTTON_LAST + 1 + i] = combo_name[i];
	}

	sensitivity[0] = TEXT(SENSITIVITY_LOW);
	sensitivity[1] = TEXT(SENSITIVITY_NORMAL);
	sensitivity[2] = TEXT(SENSITIVITY_HIGH);


	i = 0;
	while (keycfg2[i].label)
	{
		keycfg[i].label = TEXT(keycfg2[i].label);
		keycfg[i].type  = keycfg2[i].type;
		keycfg[i].value = 0;
		keycfg[i].code  = keycfg2[i].code;

		switch (keycfg[i].type)
		{
		case KEYCFG_BUTTON:
		case KEYCFG_COMBO:
			{
				int code = input_map[keycfg[i].code];
				int last = keycfg[i].type == KEYCFG_COMBO ?
					KEYCFG_COMBO_LAST : KEYCFG_BUTTON_LAST;

				if (code)
				{
					for (j = 0; j <= last; j++)
					{
						if (code == keycfg_value_code(j))
						{
							keycfg[i].value = j;
							break;
						}
					}
				}
			}
			break;

		case KEYCFG_NUMBER:
			keycfg[i].value = af_interval;
			break;

		case KEYCFG_ANALOG:
			keycfg[i].value = analog_sensitivity;
			break;
		}
		i++;
	}
	keycfg_num = i;
	/* The player selector and command-list viewer are rows of Controls, not
	 * another submenu. Preserve the original game-specific button indices. */
	if (keycfg_num + 2 < KEYCFG_MAX_ITEMS)
	{
		keycfg_t back = keycfg[keycfg_num - 1];
		keycfg[keycfg_num - 1].label = TEXT(CONTROLLER);
		keycfg[keycfg_num - 1].type = KEYCFG_CONTROLLER;
		keycfg[keycfg_num - 1].value = option_controller;
		keycfg[keycfg_num - 1].code = 0;
		keycfg[keycfg_num++] = back;
	}


	pad_wait_clear();
	load_background(WP_KEYCFG);
	ui_popup_reset();

	do
	{
		if (update)
		{
			video_driver->beginFrame(video_data);
			show_background();

			small_icon_shadow(8, 3, UI_COLOR(UI_PAL_TITLE), ICON_KEYCONFIG);
			uifont_print_shadow(36, 5, UI_COLOR(UI_PAL_TITLE), TEXT(MENU_CONTROLS_SETTINGS));
			draw_scrollbar(ui_layout_right(10), 26, ui_layout_right(0),
				ui_layout_bottom(1), rows, keycfg_num, sel);

			arrowl = 0;
			arrowr = 0;
			if (keycfg[sel].type)
			{
				if (keycfg[sel].value > 0) arrowl = 1;
				if (keycfg[sel].type == KEYCFG_BUTTON && keycfg[sel].value < KEYCFG_BUTTON_LAST) arrowr = 1;
				if (keycfg[sel].type == KEYCFG_COMBO && keycfg[sel].value < KEYCFG_COMBO_LAST) arrowr = 1;
				if (keycfg[sel].type == KEYCFG_NUMBER && keycfg[sel].value < 10) arrowr = 1;
				if (keycfg[sel].type == KEYCFG_ANALOG && keycfg[sel].value < 2) arrowr = 1;
				if (keycfg[sel].type == KEYCFG_CONTROLLER &&
					keycfg[sel].value <
					1
					) arrowr = 1;
			}

			for (i = 0; i < rows; i++)
			{
				int value;
				char temp[16];
				const char *name;
				const char *label;

				if ((top + i) >= keycfg_num) break;
				value = keycfg[top + i].value;
				label = keycfg[top + i].label;

				if (label[0] == '\n')
					continue;

				switch (keycfg[top + i].type)
				{
				case KEYCFG_BUTTON:
				case KEYCFG_COMBO:
					name = button_name[value];
					break;

				case KEYCFG_NUMBER:
					if (value == 0)
						sprintf(temp, TEXT(xFRAME), value + 1);
					else
						sprintf(temp, TEXT(xFRAMES), value + 1);
					name = (const char *)temp;
					break;

				case KEYCFG_ANALOG:
					name = sensitivity[value];
					break;

				case KEYCFG_CONTROLLER:
					name = TEXT(CONTROLLER1 + value);
					break;


				default:
					temp[0] = '\0';
					name = temp;
					break;
				}

				if ((top + i) == sel)
				{
					uifont_print_shadow(16, 40 + i * 17, UI_COLOR(UI_PAL_SELECT), label);
					uifont_print_shadow(210, 40 + i * 17, UI_COLOR(UI_PAL_SELECT), name);

					if (arrowl)
					{
						uifont_print_shadow(190, 40 + i * 17, UI_COLOR(UI_PAL_SELECT), FONT_LEFTTRIANGLE);
					}
					if (arrowr)
					{
						int width = uifont_get_string_width(name);
						uifont_print_shadow(214 + width, 40 + i * 17, UI_COLOR(UI_PAL_SELECT), FONT_RIGHTTRIANGLE);
					}
				}
				else
				{
					uifont_print(16, 40 + i * 17, UI_COLOR(UI_PAL_NORMAL), label);
					uifont_print(210, 40 + i * 17, UI_COLOR(UI_PAL_NORMAL), name);
				}
			}

			update  = draw_battery_status(1);
			update |= ui_show_popup(1);
			video_driver->endFrame(video_data);
			video_driver->flipScreen(video_data, 1);
		}
		else
		{
			update  = draw_battery_status(0);
			update |= ui_show_popup(0);
			video_driver->waitVsync(video_data);
		}

		pad_update();
		prev_sel = sel;

		if (pad_pressed(PLATFORM_PAD_UP))
		{
			sel--;
			if (sel < 0) sel = keycfg_num - 1;
			if (keycfg[sel].label[0] == '\n') sel--;
		}
		else if (pad_pressed(PLATFORM_PAD_DOWN))
		{
			sel++;
			if (sel > keycfg_num - 1) sel = 0;
			if (keycfg[sel].label[0] == '\n') sel++;
		}
		else if (pad_pressed(PLATFORM_PAD_L))
		{
			sel -= rows;
			if (sel < 0) sel = 0;
			if (keycfg[sel].label[0] == '\n') sel--;
		}
		else if (pad_pressed(PLATFORM_PAD_R))
		{
			sel += rows;
			if (sel >= keycfg_num) sel = keycfg_num - 1;
			if (keycfg[sel].label[0] == '\n') sel++;
		}
		else if (pad_pressed(PLATFORM_PAD_LEFT))
		{
			if (keycfg[sel].type)
			{
				if (keycfg[sel].value > 0)
				{
					keycfg[sel].value--;
					update = 1;
				}
			}
		}
			else if (pad_pressed(PLATFORM_PAD_RIGHT))
		{
			if (keycfg[sel].type == KEYCFG_BUTTON || keycfg[sel].type == KEYCFG_COMBO)
			{
				int last = keycfg[sel].type == KEYCFG_COMBO ?
					KEYCFG_COMBO_LAST : KEYCFG_BUTTON_LAST;

				if (keycfg[sel].value < last)
				{
					keycfg[sel].value++;
					update = 1;
				}
			}
			else if (keycfg[sel].type == KEYCFG_NUMBER)
			{
				if (keycfg[sel].value < 10)
				{
					keycfg[sel].value++;
					update = 1;
				}
			}
			else if (keycfg[sel].type == KEYCFG_ANALOG)
			{
				if (keycfg[sel].value < 2)
				{
					keycfg[sel].value++;
					update = 1;
				}
			}
			else if (keycfg[sel].type == KEYCFG_CONTROLLER)
			{
				int max_controller = 1;
				if (keycfg[sel].value < max_controller)
				{
					keycfg[sel].value++;
					update = 1;
				}
			}
		}
		else if (pad_pressed(PLATFORM_PAD_B1))
		{
			if (sel == keycfg_num - 1)
				break;
		}
		else if (pad_pressed(PLATFORM_PAD_SELECT))
		{
			help(HELP_KEYCONFIG);
			update = 1;
		}

		if (top > keycfg_num - rows) top = keycfg_num - rows;
		if (top < 0) top = 0;
		if (sel >= keycfg_num) sel = 0;
		if (sel < 0) sel = keycfg_num - 1;
		if (sel >= top + rows) top = sel - rows + 1;
		if (sel < top) top = sel;

		if (prev_sel != sel) update = 1;


		if (Loop == LOOP_EXIT) break;

	} while (!pad_pressed(PLATFORM_PAD_B2));

	for (i = 0; i < keycfg_num; i++)
	{
		if (keycfg[i].type == KEYCFG_BUTTON || keycfg[i].type == KEYCFG_COMBO)
		{
			input_map[keycfg[i].code] = keycfg_value_code(keycfg[i].value);
		}
		else if (keycfg[i].type == KEYCFG_NUMBER)
		{
			af_interval = keycfg[i].value;
		}
		else if (keycfg[i].type == KEYCFG_ANALOG)
		{
			analog_sensitivity = keycfg[i].value;
		}
		else if (keycfg[i].type == KEYCFG_CONTROLLER)
		{
			option_controller = keycfg[i].value;
		}
	}

	return 0;
}


/*------------------------------------------------------
	ディップスイッチ設定メニュー
------------------------------------------------------*/

/*------------------------------------------------------
	セーブ/ロードステート
------------------------------------------------------*/



/* Category rows share the existing per-core configuration declarations. */
#include "common/menu/settings_page.inc"

/*------------------------------------------------------
	メインメニュー
------------------------------------------------------*/

#define MENU_MAX_ITEMS	16

typedef struct
{
	const char *label;
	int (*menu_func)(void);
	int icon;
	const char *help;
} menu_t;

typedef struct
{
	int label;
	int (*menu_func)(void);
	int icon;
	int help;
} menu2_t;

static int menu_video_section(void)
{
    return menu_settings_page(MENU_CFG_VIDEO, MENU_VIDEO_DISPLAY, ICON_VIDEO);
}
static int menu_audio_section(void)
{
    return menu_settings_page(MENU_CFG_AUDIO, MENU_AUDIO_SETTINGS, ICON_AUDIO);
}
static int menu_controls_section(void)
{
    return menu_keycfg();
}
static const menu2_t mainmenu2[] = {
    { MENU_RETURN_TO_GAME, NULL, ICON_RETURN, MENUHELP_RETURN_TO_GAME },
    { MENU_VIDEO_DISPLAY, menu_video_section, ICON_VIDEO, MENUHELP_VIDEO_DISPLAY },
    { MENU_AUDIO_SETTINGS, menu_audio_section, ICON_AUDIO, MENUHELP_AUDIO_SETTINGS },
    { MENU_CONTROLS_SETTINGS, menu_controls_section, ICON_KEYCONFIG, MENUHELP_CONTROLS_SETTINGS },
    { MENU_RESET_EMULATION, menu_reset, ICON_SYSTEM, RESET_EMULATION },
    { MENU_RETURN_TO_BROWSER, menu_browser, ICON_FOLDER, MENUHELP_RETURN_TO_BROWSER },
    { MENU_EXIT_EMULATOR, menu_exit, ICON_EXIT, MENUHELP_EXIT_EMULATOR },
    MENU_END
};


void showmenu(void)
{
	static int sel = 0, prev_sel = 0, top = 0;
	int rows = ui_layout_visible_rows(40, 32);
	int i, source, update = 1;
	int mainmenu_num = 0;
	menu_t mainmenu[MENU_MAX_ITEMS];
	/* A sampled menu tap must not be replayed as an attack after closing the
	 * menu; short-press edge capture is intended for emulated gameplay. */
	set_gamepad_edge_capture(false);



	sound_mute(1);
	/* Some platforms require explicit device discovery (for example PS2
	 * multitaps). Keep that potentially blocking work in the paused UI path,
	 * never in the per-frame gameplay controller-count query. */
	refresh_gamepads();

	i = 0;
	source = 0;
	while (mainmenu2[source].label)
	{
		mainmenu[i].label     = TEXT(mainmenu2[source].label);
		mainmenu[i].menu_func = mainmenu2[source].menu_func;
		mainmenu[i].icon      = mainmenu2[source].icon;
		mainmenu[i].help      = TEXT(mainmenu2[source].help);
		source++;
		i++;
	}
	mainmenu_num = i;

	video_driver->beginFrame(video_data);
	video_driver->clearScreen(video_data);
	video_driver->endFrame(video_data);
	load_background(WP_LOGO);
	ui_popup_reset();
	pad_wait_clear();

	do
	{
		if (update & UI_FULL_REFRESH)
		{
			video_driver->beginFrame(video_data);
			show_background();

			uifont_print_shadow(8, 5, UI_COLOR(UI_PAL_TITLE), TEXT(MAIN_MENU));
				draw_scrollbar(ui_layout_right(10), 26, ui_layout_right(0),
					ui_layout_bottom(1), rows, mainmenu_num, sel);

			for (i = 0; i < rows; i++)
			{
				if ((top + i) >= mainmenu_num) break;

				if (mainmenu[top + i].label[0] == '\n')
					continue;

				if (top + i == sel)
				{
					large_icon_light(12, 40 + i * 32, UI_COLOR(UI_PAL_SELECT), mainmenu[sel].icon);
					uifont_print_shadow(54, 37 + i * 32, UI_COLOR(UI_PAL_SELECT), mainmenu[sel].label);
					uifont_print_shadow(54, 56 + i * 32, UI_COLOR(UI_PAL_SELECT), mainmenu[sel].help);

					hline_gradation(54, ui_layout_right(19), 53 + i * 32,
						UI_COLOR(UI_PAL_NORMAL), UI_COLOR(UI_PAL_SELECT), 14);
					hline_gradation(55, ui_layout_right(18), 54 + i * 32,
						COLOR_BLACK, COLOR_BLACK, 8);
				}
				else
				{
					small_icon(16, 42 + i * 32, UI_COLOR(UI_PAL_NORMAL), mainmenu[top + i].icon);
					uifont_print(56, 44 + i * 32, UI_COLOR(UI_PAL_NORMAL), mainmenu[top + i].label);
				}
			}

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

			large_icon_light(12, 40 + i * 32, UI_COLOR(UI_PAL_SELECT), mainmenu[sel].icon);

			x = 12;
			y = 40 + i * 32;
			w = 32 + 8;
			h = 24 + 8;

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

			update  = draw_battery_status(0);
			update |= ui_show_popup(0);
			video_driver->endFrame(video_data);
			video_driver->flipScreen(video_data, 1);
		}
		else
		{
			update  = draw_battery_status(0);
			update |= ui_show_popup(0);
			video_driver->waitVsync(video_data);
		}

		update |= ui_light_update();
		pad_update();
		prev_sel = sel;

		if (pad_pressed(PLATFORM_PAD_UP))
		{
			sel--;
			if (sel < 0) sel = mainmenu_num - 1;
		}
		else if (pad_pressed(PLATFORM_PAD_DOWN))
		{
			sel++;
			if (sel >= mainmenu_num) sel = 0;
		}
		else if (pad_pressed(PLATFORM_PAD_B1))
		{
			if (mainmenu[sel].menu_func)
			{
				int res = mainmenu[sel].menu_func();

					if (res == 0)
					{
						pad_wait_clear();
						load_background(WP_LOGO);
						/* A submenu can rebuild the video/UI geometry (PS2 output-mode
						 * switching does exactly that). Refresh the parent menu's row
						 * count immediately so its selection window stays focused on the
						 * current item instead of using the previous resolution's density. */
						rows = ui_layout_visible_rows(40, 32);
						update = 1;
					}
				else break;
			}
			else break;
		}
		else if (pad_pressed(PLATFORM_PAD_SELECT))
		{
			help(HELP_MAINMENU);
			update = 1;
		}
		update = 1;

		if (top > mainmenu_num - rows) top = mainmenu_num - rows;
		if (top < 0) top = 0;
		if (sel >= mainmenu_num) sel = 0;
		if (sel < 0) sel = mainmenu_num - 1;
		if (sel >= top + rows) top = sel - rows + 1;
		if (sel < top) top = sel;

		if (prev_sel != sel) update |= 1;

		if (Loop == LOOP_EXIT) break;

	} while (!pad_pressed(PLATFORM_PAD_B2));

	autoframeskip_reset();
	blit_clear_all_sprite();



	pad_wait_clear();
	ui_popup_reset();
	video_driver->beginFrame(video_data);
	video_driver->clearScreen(video_data);
	video_driver->clearFrame(video_data, COMMON_GRAPHIC_OBJECTS_SCREEN_BITMAP);
	video_driver->endFrame(video_data);
	sound_set_samplerate();

	set_gamepad_edge_capture(true);


	if (Loop == LOOP_EXEC)
	{
		sound_thread_set_volume();
		sound_mute(0);
	}
	else
	{
		sound_mute(1);
	}
}
