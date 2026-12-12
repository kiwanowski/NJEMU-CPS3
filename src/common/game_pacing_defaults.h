#ifndef COMMON_GAME_PACING_DEFAULTS_H
#define COMMON_GAME_PACING_DEFAULTS_H

#include "common/emulator_options.h"

/* Adaptive VSync: wait for VBlank while the frame is on time, present a late
 * frame at once instead of holding it for a whole extra refresh (which would
 * halve the speed whenever a CPS-3 frame overruns 16.7 ms). No additional
 * software frame wait: the PSP's 60 Hz display paces the emulation.
 * These values apply only when creating/loading a game's default config. */
#define NJEMU_DEFAULT_VSYNC VSYNC_MODE_ADAPTIVE
#define NJEMU_DEFAULT_FRAME_LIMIT 0

#endif /* COMMON_GAME_PACING_DEFAULTS_H */
