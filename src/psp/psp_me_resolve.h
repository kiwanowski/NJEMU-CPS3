/******************************************************************************

	psp_me_resolve.h

	The renderer's strips resolved on the Media Engine (psp_me_resolve.c).

******************************************************************************/

#ifndef PSP_ME_RESOLVE_H
#define PSP_ME_RESOLVE_H

#include "cps3/cps3.h"

/* want 1: the Media Engine, 2: a worker thread; NULL when it cannot be had */
const cps3_worker_t *psp_me_resolve_start(int want);
/* at a frame's end, and often while no frames are made: the ME given back for
   a sleep and taken again after it (psp_me_frame()) */
void psp_me_resolve_frame(void);
/* gives the ME back to the firmware */
void psp_me_resolve_stop(void);
const char *psp_me_resolve_state(void);

#endif /* PSP_ME_RESOLVE_H */
