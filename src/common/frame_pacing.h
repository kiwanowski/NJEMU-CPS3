#ifndef COMMON_FRAME_PACING_H
#define COMMON_FRAME_PACING_H

#include <stdbool.h>
#include <stdint.h>

#include "common/emulator_options.h"

/* Presentation and emulation pacing are independent controls:
 *
 *   VSync Triple:   triple buffering (video_driver_t::flipScreenQueued): a frame
 *                   is shown from the next VBlank and the next one is drawn
 *                   meanwhile, so neither a tear nor a late frame's wait; this
 *                   helper never asks for a synchronous flip in that mode
 *   VSync Off:      never wait for VBlank
 *   VSync On:       preserve the legacy behavior: always wait when uncapped, or use
 *                   VBlank only while safely ahead when the software limiter is on
 *   VSync Adaptive: wait for VBlank only while safely ahead of the emulated frame
 *                   deadline, even when the software limiter is off; without
 *                   the limiter a frame that has missed its refresh never waits
 *
 * Frame limiting remains independent: it controls only software sleeping. Adaptive
 * VSync therefore gives uncapped emulation a tear-free fast path without forcing a
 * late frame to wait for a whole extra refresh interval.
 */
#define FRAME_PACING_VSYNC_GUARD_US 100u

/* Without the limiter the display alone paces the emulation: each frame emulated
 * since the last flip, this one included, is due one refresh later. The deadline
 * cannot tell whether that refresh has passed, as it goes by the emulated
 * machine's own rate: with CPS-3's 59.6 Hz on a 59.94 Hz display it is 1.1 to
 * 2.2 ms after the refresh, and more after a late flip. */
static inline bool frame_pacing_refresh_missed(uint32_t frames_since_flip,
	uint32_t refreshes_since_flip)
{
	return refreshes_since_flip >= frames_since_flip;
}

/* Whether that shows: a frame finished in the vblank its refresh begins with
 * still appears whole and on time. */
static inline bool frame_pacing_shown_late(uint32_t frames_since_flip,
	uint32_t refreshes_since_flip, bool in_vblank)
{
	return refreshes_since_flip > frames_since_flip ||
		(refreshes_since_flip == frames_since_flip && !in_vblank);
}

static inline bool frame_pacing_should_sync_flip(bool limit_enabled,
		int vsync_mode, uint64_t now_us, uint64_t target_us, bool refresh_missed)
{
	if (vsync_mode == VSYNC_MODE_OFF)
		return false;
	if (vsync_mode != VSYNC_MODE_ON && vsync_mode != VSYNC_MODE_ADAPTIVE)
		return false;
	if (vsync_mode == VSYNC_MODE_ON && !limit_enabled)
		return true;
	if (!limit_enabled && refresh_missed)
		return false;
	if (target_us <= now_us)
		return false;
	return target_us - now_us > FRAME_PACING_VSYNC_GUARD_US;
}

static inline uint64_t frame_pacing_sleep_us(bool limit_enabled,
	uint64_t now_us, uint64_t target_us)
{
	if (!limit_enabled || target_us <= now_us)
		return 0;
	return target_us - now_us;
}

#endif /* COMMON_FRAME_PACING_H */
