/******************************************************************************

	config/cps3.c

	Application Settings File Management (CPS3)

******************************************************************************/

#if defined(INCLUDE_INIFILENAME)

/******************************************************************************
	ini Filename
******************************************************************************/

static const char *inifile_name = "njemu.ini";

#elif defined(INCLUDE_CONFIG_STRUCT)
#include "common/display_mode_options.h"

#define DEFAULT_SAMPLERATE	2	// 44100Hz

/******************************************************************************
	Per-game settings
******************************************************************************/

static cfg_type gamecfg_cps3[] =
{
	{ CFG_NONE,	"[Video Settings]", 0, 0, 0, 0},
	{ CFG_INT,	"DisplayMode",		&option_display_mode,		1,	DISPLAY_MENU_MAX	, 0},
	{ CFG_VSYNC,	"VideoSync",			&option_vsync,			NJEMU_DEFAULT_VSYNC,	VSYNC_MODE_COUNT - 1, 0},
	{ CFG_BOOL,	"AutoFrameSkip",		&option_autoframeskip,	0,	1	, 0},
	{ CFG_INT,	"FrameSkipLevel",		&option_frameskip,		0,	11	, 0},
	{ CFG_BOOL,	"ShowFPS",				&option_showfps,		0,	1	, 0},
	{ CFG_BOOL,	"60FPSLimit",			&option_speedlimit,		NJEMU_DEFAULT_FRAME_LIMIT,	1	, 0},

	{ CFG_NONE,	"[Audio Settings]", 0, 0, 0, 0},
	{ CFG_BOOL,	"EnableSound",			&option_sound_enable,	1,	1	, 0},
	{ CFG_INT,	"SampleRate",			&option_samplerate,		DEFAULT_SAMPLERATE,	2	, 0},
	{ CFG_INT,	"SoundVolume",			&option_sound_volume,	10,	10	, 0},

	{ CFG_NONE,	"[Input Settings]", 0, 0, 0, 0},
	{ CFG_INT,	"Controller",			&option_controller,		0,	1	, 0},

	{ CFG_NONE,	"[CPS3 Settings]", 0, 0, 0, 0},
	{ CFG_PAD,	"Up",			&input_map[P1_UP],		PLATFORM_PAD_UP,		0	, 0},
	{ CFG_PAD,	"Down",			&input_map[P1_DOWN],	PLATFORM_PAD_DOWN,		0	, 0},
	{ CFG_PAD,	"Left",			&input_map[P1_LEFT],	PLATFORM_PAD_LEFT,		0	, 0},
	{ CFG_PAD,	"Right",		&input_map[P1_RIGHT],	PLATFORM_PAD_RIGHT,		0	, 0},
	{ CFG_PAD,	"LightPunch",	&input_map[P1_LP],		PLATFORM_PAD_B3,		0	, 0},
	{ CFG_PAD,	"MediumPunch",	&input_map[P1_MP],		PLATFORM_PAD_B4,		0	, 0},
	{ CFG_PAD,	"HeavyPunch",	&input_map[P1_HP],		PLATFORM_PAD_R,			0	, 0},
	{ CFG_PAD,	"LightKick",	&input_map[P1_LK],		PLATFORM_PAD_B2,		0	, 0},
	{ CFG_PAD,	"MediumKick",	&input_map[P1_MK],		PLATFORM_PAD_B1,		0	, 0},
	{ CFG_PAD,	"HeavyKick",	&input_map[P1_HK],		PLATFORM_PAD_L,			0	, 0},
	{ CFG_PAD,	"Start",		&input_map[P1_START],	PLATFORM_PAD_START,		0	, 0},
	{ CFG_PAD,	"Coin",			&input_map[P1_COIN],	PLATFORM_PAD_SELECT,	0	, 0},

	{ CFG_NONE,	"[System Key Settings]", 0, 0, 0, 0},
	{ CFG_PAD,	"ServiceSwitch",&input_map[SERV_SWITCH],	PLATFORM_PAD_L | PLATFORM_PAD_R | PLATFORM_PAD_START,	0	, 0},
	{ CFG_PAD,	"Snapshot",		&input_map[SNAPSHOT],		0,	0	, 0},
	{ CFG_PAD,	"SwitchPlayer",	&input_map[SWPLAYER],		0,	0	, 0},

	{ CFG_NONE, NULL, 0, 0, 0, 0}
};


#elif defined(INCLUDE_SETUP_CONFIG_STRUCT)

/******************************************************************************
	config Structure Settings
******************************************************************************/

	gamecfg = gamecfg_cps3;

#endif
