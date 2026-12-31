/******************************************************************************

	ui_draw_tests.c

	Text that does not fit on the screen. What the program said about a full
	Memory Stick was an empty box if the name of its folder was long: a centred
	line that is too wide has to show its beginning, and of a text that begins
	left of the screen the rest has to be drawn.

******************************************************************************/

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <string.h>

#include "common/input_driver.h"
#include "common/ui_draw.h"
#include "common/ui_draw_driver.h"
#include "common/ui_layout.h"
#include "common/video_driver.h"
#include "common/video_geometry.h"

static uint16_t texture[BUF_WIDTH * 48];
static int letters, first, last;	/* drawn; where the first one and the last one are */

static void *test_init(void *video)
{
	(void)video;
	return texture;
}

static void test_term(void *data)
{
	(void)data;
}

static void test_logical_size(void *data, int output_width, int output_height, int *width, int *height)
{
	(void)data;
	*width = output_width;
	*height = output_height;
}

static void test_clear(void *data, int slot, int w, int h, int pitch)
{
	(void)data, (void)slot, (void)w, (void)h, (void)pitch;
}

static uint16_t *test_base(void *data, int slot)
{
	(void)data;
	return slot == UI_TEXTURE_FONT ? texture : NULL;
}

static bool test_prepare(void *data, int slot, int su, int sv, int sw, int sh, ui_texture_draw_t *draw)
{
	(void)data, (void)slot, (void)su, (void)sv, (void)sw, (void)sh;
	memset(draw, 0, sizeof(*draw));
	return true;
}

static void test_finish(void *data, int slot)
{
	(void)data, (void)slot;
}

static const ui_draw_driver_t test_driver = {
	.init = test_init,
	.term = test_term,
	.getLogicalSize = test_logical_size,
	.clearTexture = test_clear,
	.getTextureBasePtr = test_base,
	.prepareTextureDraw = test_prepare,
	.finishTextureDraw = test_finish,
};
const ui_draw_driver_t *const ui_draw_driver = &test_driver;

static void test_output_size(void *data, int *width, int *height)
{
	(void)data;
	*width = SCR_WIDTH;
	*height = SCR_HEIGHT;
}

static void test_sprite(void *data, void *tex, int format, int swizzled, int tw, int th, int stride,
	int su, int sv, int sw, int sh, int x, int y, int w, int h, int blend)
{
	(void)data, (void)tex, (void)format, (void)swizzled, (void)tw, (void)th, (void)stride;
	(void)su, (void)sv, (void)sw, (void)sh, (void)y, (void)w, (void)h, (void)blend;
	if (!letters++)
		first = x;
	last = x;
}

static video_driver_t test_video_driver = {
	.getOutputSize = test_output_size,
	.drawUISprite = test_sprite,
};
video_driver_t *video_driver = &test_video_driver;

bool pad_accept_is_cross(void)
{
	return false;
}

int main(void)
{
	static const char fits[] = "CPS3: write error on ms0:/PSP/GAME/CPS3/cache/redearth.c3f.tmp";
	static const char wide[] = "CPS3: write error on ms0:/PSP/GAME/NJEMU CPS3 Street Fighter/cache/redearth.c3f.tmp";
	int n, end;

	assert(ui_init());

	assert(uifont_get_string_width(fits) < SCR_WIDTH);
	uifont_print_center(100, 255, 255, 255, fits);
	assert(letters == (int)strlen(fits) && first > 0 && last < SCR_WIDTH);

	/* too wide: from the first letter to the side of the screen */
	assert(uifont_get_string_width(wide) > SCR_WIDTH + 40);
	letters = 0;
	uifont_print(0, 100, 255, 255, 255, wide);
	assert(letters > 60 && letters < (int)strlen(wide) && first < 20 && last > SCR_WIDTH - 20);
	n = letters;
	end = last;
	letters = 0;
	uifont_print_center(100, 255, 255, 255, wide);
	assert(letters == n && first < 20 && last == end);

	/* the same with the shadow */
	letters = 0;
	uifont_print_shadow_center(100, 255, 255, 255, wide);
	assert(letters == 2 * n && last == end);

	/* a text that begins left of the screen: without the letters there */
	letters = 0;
	uifont_print(-40, 100, 255, 255, 255, wide);
	assert(letters > 60 && letters < (int)strlen(wide) && first < 20 && last > SCR_WIDTH - 20);
	n = letters;
	letters = 0;
	uifont_print_shadow(-40, 100, 255, 255, 255, wide);
	assert(letters == 2 * n);

	ui_exit();
	return 0;
}
