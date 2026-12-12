#include <assert.h>

#include "common/game_pacing_defaults.h"

int main(void)
{
    /* Adaptive VSync on the PSP's 60 Hz display, no second software
     * throttle: a late frame must not wait for a whole extra refresh. */
    assert(NJEMU_DEFAULT_VSYNC == VSYNC_MODE_ADAPTIVE);
    assert(NJEMU_DEFAULT_FRAME_LIMIT == 0);
    return 0;
}
