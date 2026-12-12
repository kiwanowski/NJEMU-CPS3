/******************************************************************************

	menu/cps3.c

	Per-game menus (CPS3)

******************************************************************************/

#if defined(INCLUDE_GAMECFG_STRUCT)
#include "common/display_mode_options.h"

/*-----------------------------------------------------------------------------
	gamecfg
-----------------------------------------------------------------------------*/

static gamecfg2_t gamecfg_cps3[] =
{
	{ DISPLAY_MODE,   &option_display_mode,  CFG_CONTINUE, DISPLAY_MENU_MAX, DISPLAY_MENU_VALUES, 0},
	{ VIDEO_SYNC,     &option_vsync,         CFG_CONTINUE, 3,  { OFF, ON, ADAPTIVE, TRIPLE_BUFFER } , 0},
	{ AUTO_FRAMESKIP, &option_autoframeskip, CFG_CONTINUE, 1,  { DISABLE, ENABLE } , 0},
	{ FRAMESKIP,      &option_frameskip,     CFG_CONTINUE, 11, { OFF,SKIP1,SKIP2,SKIP3,SKIP4,SKIP5,SKIP6,SKIP7,SKIP8,SKIP9,SKIP10,SKIP11 } , 0},
	{ SHOW_FPS,       &option_showfps,       CFG_CONTINUE, 1,  { OFF, ON } , 0},
	{ FRAME_LIMIT,    &option_speedlimit,    CFG_CONTINUE, 1,  { OFF, ON } , 0},
	MENU_BLANK,
	{ ENABLE_SOUND,   &option_sound_enable,  CFG_RESTART,  1,  { NO, YES } , 0},
	{ SOUND_VOLUME,   &option_sound_volume,  CFG_CONTINUE, 10, { VOL0,VOL10,VOL20,VOL30,VOL40,VOL50,VOL60,VOL70,VOL80,VOL90,VOL100 } , 0},
	MENU_BLANK,
	{ CONTROLLER,     &option_controller,    CFG_CONTINUE, 1,  { CONTROLLER1,CONTROLLER2 } , 0},
	MENU_BLANK,
	MENU_RETURN,
	MENU_END
};

#elif defined(INCLUDE_GAMECFG_MENU)

	gamecfg2 = gamecfg_cps3;

#elif defined(INCLUDE_KEYCFG_STRUCT)

/*-----------------------------------------------------------------------------
	keycfg: six button layout (LP MP HP / LK MK HK)
-----------------------------------------------------------------------------*/

static keycfg2_t keycfg_cps3[] =
{
	{ INPUT_UP,         KEYCFG_BUTTON, P1_UP       },
	{ INPUT_DOWN,       KEYCFG_BUTTON, P1_DOWN     },
	{ INPUT_LEFT,       KEYCFG_BUTTON, P1_LEFT     },
	{ INPUT_RIGHT,      KEYCFG_BUTTON, P1_RIGHT    },
	{ INPUT_BUTTON_1,   KEYCFG_BUTTON, P1_LP       },
	{ INPUT_BUTTON_2,   KEYCFG_BUTTON, P1_MP       },
	{ INPUT_BUTTON_3,   KEYCFG_BUTTON, P1_HP       },
	{ INPUT_BUTTON_4,   KEYCFG_BUTTON, P1_LK       },
	{ INPUT_BUTTON_5,   KEYCFG_BUTTON, P1_MK       },
	{ INPUT_BUTTON_6,   KEYCFG_BUTTON, P1_HK       },
	{ INPUT_START,      KEYCFG_BUTTON, P1_START    },
	{ INPUT_COIN,       KEYCFG_BUTTON, P1_COIN     },
	MENU_BLANK,
	{ INPUT_SERVSWITCH, KEYCFG_COMBO,  SERV_SWITCH },
	MENU_BLANK,
	{ SAVE_SCREENSHOT,  KEYCFG_COMBO,  SNAPSHOT    },
	{ SWITCH_PLAYER,    KEYCFG_COMBO,  SWPLAYER    },
	MENU_BLANK,
	MENU_RETURN,
	MENU_END
};

#elif defined(INCLUDE_KEYCFG_MENU)

	keycfg2 = keycfg_cps3;

#endif
