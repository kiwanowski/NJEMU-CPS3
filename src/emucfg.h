/******************************************************************************

	emucfg.h

	Emulation Configuration

******************************************************************************/

#ifndef EMUCONFIG_H
#define EMUCONFIG_H

#define ALIGN16_DATA			__attribute__((aligned(16)))
#define TEXTURE_HEIGHT		512


/******************************************************************************
	CPS3 Settings
******************************************************************************/

#define APPNAME_STR				"NJEMU CPS3"
#define APPURL_STR				"https://github.com/kiwanowski/NJEMU-CPS3"
#define machine_main			cps3_main

#define SYSTEM_NAME				"CPS3"
#define FPS						59.59949
#define TICKS_PER_FRAME			16778.66
#define GULIST_SIZE				300*1024		// 300KB (UI box shadows emit large GU lists)

/* "x.y.z (<git sha>[, uncommitted changes], built <date> <time>)", generated
   by cmake/NJEMUBuildId.cmake */
extern const char njemu_build_id[];

#endif /* EMUCONFIG_H */
