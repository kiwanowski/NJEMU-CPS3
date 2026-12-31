#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include "common/frame_pacing.h"

static void test_uncapped_unsynced(void)
{
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_OFF, 1000, 5000, false));
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_COUNT, 1000, 5000, false));
	/* triple buffering presents with a queued flip, never a synchronous one */
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_TRIPLE, 1000, 5000, false));
	assert(!frame_pacing_should_sync_flip(true, VSYNC_MODE_TRIPLE, 1000, 5000, false));
	assert(frame_pacing_sleep_us(false, 1000, 5000) == 0);
}

static void test_uncapped_vsync(void)
{
	assert(frame_pacing_should_sync_flip(false, VSYNC_MODE_ON, 1000, 5000, false));
	assert(frame_pacing_should_sync_flip(false, VSYNC_MODE_ON, 5100, 5000, false));
	assert(frame_pacing_sleep_us(false, 1000, 5000) == 0);
}

static void test_uncapped_adaptive_vsync(void)
{
	assert(frame_pacing_should_sync_flip(false, VSYNC_MODE_ADAPTIVE, 1000, 5000, false));
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_ADAPTIVE, 4900, 5000, false));
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_ADAPTIVE, 4950, 5000, false));
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_ADAPTIVE, 5000, 5000, false));
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_ADAPTIVE, 5100, 5000, false));
	assert(frame_pacing_sleep_us(false, 1000, 5000) == 0);
}

static void test_missed_refresh(void)
{
	/* every frame shown: due for the next refresh */
	assert(!frame_pacing_refresh_missed(1, 0));
	assert(frame_pacing_refresh_missed(1, 1));
	assert(frame_pacing_refresh_missed(1, 3));
	/* one before it was not drawn: due for the second refresh */
	assert(!frame_pacing_refresh_missed(2, 1));
	assert(frame_pacing_refresh_missed(2, 2));

	/* due in the refresh whose vblank it is: still shown whole and on time */
	assert(!frame_pacing_shown_late(1, 0, false));
	assert(!frame_pacing_shown_late(1, 0, true));
	assert(!frame_pacing_shown_late(1, 1, true));
	assert(frame_pacing_shown_late(1, 1, false));
	assert(frame_pacing_shown_late(1, 2, true));
	assert(!frame_pacing_shown_late(2, 2, true));
	assert(frame_pacing_shown_late(2, 2, false));

	/* a missed refresh is never waited for again, even ahead of the deadline;
	 * nor does one still to come hold up a frame behind it, which catches up */
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_ADAPTIVE, 1000, 5000, true));
	assert(!frame_pacing_should_sync_flip(false, VSYNC_MODE_ADAPTIVE, 5100, 5000, false));
	/* VSync On always waits; with the limiter the deadline alone decides */
	assert(frame_pacing_should_sync_flip(false, VSYNC_MODE_ON, 1000, 5000, true));
	assert(frame_pacing_should_sync_flip(true, VSYNC_MODE_ON, 1000, 5000, true));
	assert(frame_pacing_should_sync_flip(true, VSYNC_MODE_ADAPTIVE, 1000, 5000, true));
}

static void test_limited_unsynced(void)
{
	assert(!frame_pacing_should_sync_flip(true, VSYNC_MODE_OFF, 1000, 5000, false));
	assert(frame_pacing_sleep_us(true, 1000, 5000) == 4000);
	assert(frame_pacing_sleep_us(true, 5000, 5000) == 0);
	assert(frame_pacing_sleep_us(true, 6000, 5000) == 0);
}

static void test_limited_vsync(void)
{
	assert(frame_pacing_should_sync_flip(true, VSYNC_MODE_ON, 1000, 5000, false));
	assert(!frame_pacing_should_sync_flip(true, VSYNC_MODE_ON, 4900, 5000, false));
	assert(!frame_pacing_should_sync_flip(true, VSYNC_MODE_ON, 4950, 5000, false));
	assert(!frame_pacing_should_sync_flip(true, VSYNC_MODE_ON, 5000, 5000, false));
	assert(!frame_pacing_should_sync_flip(true, VSYNC_MODE_ON, 5100, 5000, false));
	assert(frame_pacing_should_sync_flip(true, VSYNC_MODE_ADAPTIVE, 1000, 5000, false));
	assert(!frame_pacing_should_sync_flip(true, VSYNC_MODE_ADAPTIVE, 5100, 5000, false));

	/* Most importantly, after a blocking VBlank advances the clock past the
	 * deadline, there must be no second software wait. */
	assert(frame_pacing_sleep_us(true, 5100, 5000) == 0);
	assert(frame_pacing_sleep_us(true, 4800, 5000) == 200);
}

int main(void)
{
	test_uncapped_unsynced();
	test_uncapped_vsync();
	test_uncapped_adaptive_vsync();
	test_missed_refresh();
	test_limited_unsynced();
	test_limited_vsync();
	return 0;
}
