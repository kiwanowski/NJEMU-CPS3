/* Compare direct output against variant M, which always uses palette
   indexes. No ROMs needed. Guard the edges and padding of every frame. */
#include <stdio.h>
#include <string.h>

#include "cps3/cps3_int.h"

cps3_state_t cps3;
static cps3_game_t game;
static uint16_t colours[CPS3_PAL_ENTRIES] __attribute__((aligned(512)));
static uint8_t tiles[4 * 256], map[CPS3_SPR_SIZE], list[512], text[CPS3_SS_SIZE];

#define GUARD 16
#define MAX_WORDS (2 * GUARD + 1 + 512 * CPS3_SCREEN_HEIGHT)
static uint16_t reference[MAX_WORDS], actual[MAX_WORDS];

static void scene(void)
{
	unsigned i;

	cps3.game = &game;
	cps3.cram = tiles;
	cps3.spr = map;
	cps3.sprlist = list;
	cps3.ss = text;
	cps3.pal_conv = colours;
	for (i = 0; i < CPS3_PAL_ENTRIES; i++)
		colours[i] = (uint16_t)((i * 43) ^ (i >> 7) ^ 0x7c00);

	/* Opaque, mixed and blank tiles. High pen bits overlap the palette
	   for 6-bit tiles, so replacing OR with addition would show up. */
	for (i = 0; i < 256; i++) {
		tiles[256 + i] = (uint8_t)(1 + i % 255);
		tiles[512 + i] = (uint8_t)(i % 3 ? 255 - i : 0);
	}
	for (i = 0; i < 64 * 64; i++) {
		unsigned tile = 1 + (i % 3);
		unsigned flags = ((i & 3) << 11) | ((i & 4) << 7);
		be16_wr32(map, 4 * i, (tile << 17) | flags | 0x1fd);
	}
	/* Line scroll table in bank 4, with single lines and repeated rows. */
	for (i = 0; i < 1024; i++)
		be16_wr32(map, 0x4000 + 4 * i, ((i < 64 ? i : i / 8) & 15) << 16);
	cps3.vreg[27 * 2 + 1] = 0x40;  /* 1:1 */
	cps3.vreg[10 * 2] = 0x0400;
	be16_wr32(list, 0, 0x00010010); /* one entry at 0x100 */
	be16_wr32(list, 16, 0x80000000);
	be16_wr32(list, 0x104, 0x3ed); /* first line 0 */
	be16_wr32(list, 0x108, 0x7f000004); /* tilemap 0 */
}

int main(void)
{
	int i, variant, w, h;

	scene();
	if (!cps3_video_init())
		return 1;
	for (i = 0; i < 64; i++) {
		int width = (i & 16) ? CPS3_SCREEN_WIDE_WIDTH : CPS3_SCREEN_WIDTH;
		int pitch = width + (i % 3);
		int offset = GUARD + (i & 1);

		game.flags = (i & 16) ? CPS3_FLAG_WIDE : 0;
		cps3.vreg[8 * 2] = i & 15;
		cps3.vreg[9 * 2 + 1] = (i & 32) ? 0xc000 : 0x8000;
		cps3_set_strip_rows(2 << (i % 3));
		memset(reference, 0xa5, sizeof(reference));
		if (cps3_set_resolve_variant(1) != 1 ||
		    !cps3_render(reference + offset, pitch, &w, &h) ||
		    w != width || h != CPS3_SCREEN_HEIGHT ||
		    reference[offset + pitch * 200] != colours[0])
			return 1;
		/* Reject an empty scene even if both paths drew it identically. */
		int x;
		for (x = 0; x < width && reference[offset + x] == colours[0]; x++)
			;
		if (x == width)
			return 1;
		for (variant = 0; variant <= 2; variant += 2) {
			memset(actual, 0xa5, sizeof(actual));
			if (cps3_set_resolve_variant(variant) != variant ||
			    !cps3_render(actual + offset, pitch, &w, &h) ||
			    memcmp(actual, reference, sizeof(actual))) {
				fprintf(stderr, "strip output differs in case %d, variant %d\n", i, variant);
				return 1;
			}
		}
	}
	cps3_video_exit();
	return 0;
}
