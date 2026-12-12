/******************************************************************************

	psp_sampler.h

	Sampling profiler for debug runs (psp_sampler.c).

******************************************************************************/

#ifndef PSP_SAMPLER_H
#define PSP_SAMPLER_H

#include <stdbool.h>
#include <stdint.h>

#include "common/ticker_driver.h"

bool psp_sampler_start(const ticker_sampling_t *setup);
void psp_sampler_frame(uint32_t frame_us, bool discard);
bool psp_sampler_report(void);
/* cancels the alarm; any thread, any number of times (the exit callback
   calls it before sceKernelExitGame) */
void psp_sampler_stop(void);
/* stops and frees the profiler (main thread) */
void psp_sampler_free(void);

#endif /* PSP_SAMPLER_H */
