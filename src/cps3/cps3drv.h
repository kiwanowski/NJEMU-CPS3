/******************************************************************************

	cps3drv.h

	NJEMU front end for the CPS-3 core.

******************************************************************************/

#ifndef CPS3DRV_H
#define CPS3DRV_H

#include "cps3/cps3.h"

/* configurable inputs (common/config/cps3.c) */
enum
{
	P1_UP = 0,
	P1_DOWN,
	P1_LEFT,
	P1_RIGHT,
	P1_LP,
	P1_MP,
	P1_HP,
	P1_LK,
	P1_MK,
	P1_HK,
	P1_START,
	P1_COIN,
	SERV_SWITCH,
	SNAPSHOT,
	SWPLAYER,
	MAX_INPUTS
};

extern int input_map[MAX_INPUTS];
extern int option_controller;
extern int af_interval;
extern int analog_sensitivity;
void blit_clear_all_sprite(void);

enum TEXTURE_LAYER_INDEX {
	TEXTURE_LAYER_FRAME,
	TEXTURE_LAYER_COUNT
};

void cps3_main(void);

#endif /* CPS3DRV_H */
