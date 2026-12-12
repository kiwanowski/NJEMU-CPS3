/******************************************************************************

	cps3_video.c

	CPS-3 video: sprite list / tilemap renderer into a palette index buffer,
	full screen zoom and the SS (text) layer.

	Software renderer ported from FinalBurn Neo's DrvCps3Draw()
	(src/burn/drv/cps3/cps3run.cpp).

******************************************************************************/

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifndef __PSP__
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <time.h>
#endif

#include "cps3/cps3_cache.h"
#include "cps3/cps3_int.h"

/* index buffer row length: one 64-byte cache line more than 1024 entries,
   so consecutive rows do not map onto the same few sets of a small
   set-associative data cache (PSP: 16 KB, 2-way, 64-byte lines) */
#define SCREEN_PITCH   (1024 + 16)
#define SCREEN_ROWS    (224 * 2 + 32)

static uint32_t *screen_alloc;
static uint32_t *screen;                     /* "safe draw" origin */
static int gfx_width, gfx_height, gfx_max_x, gfx_max_y;
/* area of the index buffer known to be zero (cleared during the resolve) */
static int clean_w, clean_h;

/* Strip rendering (1:1 screens): the sprite list is recorded once, then
   replayed for each band of STRIP_ROWS lines into a small index buffer that
   stays in the CPU data cache, and each band is resolved right away. Every
   pixel receives the same draws in the same order as with the full-screen
   buffer, so the output is identical; only the memory traffic changes. */
#define STRIP_ROWS_MIN 2
#define STRIP_ROWS_MAX 8
#define STRIP_PITCH    (16 + 512 + 16)       /* columns -16..527, see draw_tilemap */
#define STRIP_PITCH_WIDE (16 + 1024)         /* -16..1023: zoomed out up to 2x */
#define MAX_STRIPS     ((CPS3_SCREEN_HEIGHT + STRIP_ROWS_MIN - 1) / STRIP_ROWS_MIN)
/* strip height 1 << strip_shift (cps3_set_strip_rows()): small enough that
   the strip's index lines and the tile data drawn into them share the
   PSP's 16 KB data cache */
static int strip_shift = 2;
/* this frame's strip lines: entries from one to the next, and the column
   after the last one drawn (the tilemaps reach up to 31 columns past the
   area): gfx_width + 16 for 1:1 frames */
static int strip_pitch = STRIP_PITCH, strip_end = CPS3_SCREEN_WIDTH + 16;
#define STRIP_ROWS     (1 << strip_shift)
/* who draws and resolves the strips: see cps3_set_resolve_variant() */
enum { RESOLVE_A, RESOLVE_M, RESOLVE_S, RESOLVE_VARIANTS };
static int resolve_variant = RESOLVE_A;
/* M, S: the second processor (cps3_set_worker()) */
static const cps3_worker_t *second_cpu;
static uint32_t *resolve_alloc;
static cps3_resolve_frame_t resolve_frame;
static const cps3_worker_t test_resolver;   /* CPS3_TEST_RESOLVER, below */

static uint32_t *strip_alloc;
static uint32_t *strip_buf;                  /* column 0 of the band's first line */
static int strips_disabled;                  /* CPS3_NO_STRIPS: full-screen path */
/* width of the last strip-rendered frame, 0 once the full-screen buffer
   has been brought up to date (see cps3_render) */
static int strip_frames_width;

/* where the drawing functions write: line y of the index buffer starts at
   DEST_ROW(y); lines clip_y0..clip_y1 may be drawn */
static uint32_t *row_base;
static int row_origin, row_pitch, clip_y0, clip_y1, strip_mode;
#define DEST_ROW(y)  (row_base + ((y) - row_origin) * row_pitch)

/* recorded draw of the sprite list (strip_mode) */
typedef struct draw_cmd
{
	uint32_t code;          /* tile number; tilemap number for tilemaps */
	int32_t sx, sy;         /* tilemaps: first line, line count */
	int32_t scalex, scaley;
	uint16_t pal;
	uint8_t flipx, flipy, alpha, trans, tilemap, s0, s1;  /* s0..s1: strips */
} draw_cmd_t;
static draw_cmd_t *cmds;
static uint32_t cmd_count, cmd_cap;
static uint32_t *bucket_items, bucket_cap;
static uint32_t bucket_start[MAX_STRIPS + 1];
static int recording;

/* The text layer in the strips of a 1:1 frame: text_record() lists the
   cells draw_ss_layer() would draw, in its order, and each strip draws
   those over its lines last (draw_text()), as the palette indexes whose
   colours draw_ss_layer() writes over the resolved frame: the resolve
   makes the same picture of them. Zoomed frames (whose text is not
   zoomed), the full-screen path and frames with more cells than fit draw
   the text over the frame as before. Rows are the layer's 8-line rows. */
#define TEXT_ROWS       (CPS3_SCREEN_HEIGHT / 8)
#define TEXT_CELLS_MAX  2048
typedef struct text_cell {
	int16_t x;              /* screen column of the cell's left edge */
	uint16_t code;          /* 64 bytes at cps3.ss + code * 64 */
	uint16_t pal;           /* pen p is palette index pal << 4 | p */
	uint16_t flip;          /* 1: flip x, 2: flip y */
} text_cell_t;
static text_cell_t text_cells[TEXT_CELLS_MAX];
static uint16_t text_row_start[TEXT_ROWS + 1];  /* row r: start[r]..start[r+1]-1 */
static int text_in_strips;                      /* this frame's text: in the strips */
static uint64_t text_strip_us;                  /* main CPU's draw_text() time */

/* character RAM row classes (see cps3_cram_invalidate) */
#define ROW_BLANK   1
#define ROW_OPAQUE  2
#define ROW_MIXED   3
#define CRAM_TILES  (CPS3_CRAM_SIZE >> 8)
/* on cache lines of its own: the second processor writes classes too */
static void *cram_class_alloc;
static uint32_t *cram_class;
/* when each tile was last written, on a clock every write advances: a
   character DMA repeated with nothing written over its output since can
   leave that output in place (cps3.c) */
static uint32_t *cram_stamp;
static uint32_t cram_clock;


cps3_profile_t cps3_profile;
uint64_t (*cps3_profile_clock)(void);

void cps3_set_profile_clock(uint64_t (*now_us)(void))
{
	cps3_profile_clock = now_us;
	memset(&cps3_profile, 0, sizeof(cps3_profile));
}

static uint16_t default_conv(int r, int g, int b)
{
	return (uint16_t)(((r >> 3) & 0x1f) | (((g >> 3) & 0x1f) << 5) | (((b >> 3) & 0x1f) << 10));
}

void cps3_set_color_converter(cps3_color_converter_t conv)
{
	cps3.color_conv = conv ? conv : default_conv;
	if (cps3.pal)
		cps3_palette_rebuild();
}

void cps3_palette_write(uint32_t index, uint16_t data)
{
	int r = (data & 0x001f) << 3;
	int g = (data & 0x03e0) >> 2;
	int b = (data & 0x7c00) >> 7;

	index &= CPS3_PAL_ENTRIES - 1;
	cps3.pal[index] = data;
	r |= r >> 5;
	g |= g >> 5;
	b |= b >> 5;
	cps3.pal_conv[index] = cps3.color_conv(r, g, b);
}

void cps3_palette_rebuild(void)
{
	uint32_t i;

	for (i = 0; i < CPS3_PAL_ENTRIES; i++)
		cps3_palette_write(i, cps3.pal[i]);
	cps3.pal_conv[CPS3_PAL_ENTRIES] = cps3.color_conv(0xff, 0x00, 0xff);
}

int cps3_set_strip_rows(int rows)
{
	if (rows == 2 || rows == 4 || rows == 8)
		strip_shift = rows == 2 ? 1 : rows == 4 ? 2 : 3;
	return STRIP_ROWS;
}

int cps3_video_init(void)
{
	if (!screen_alloc)    /* + one cache line to align the rows below */
		screen_alloc = calloc((size_t)SCREEN_PITCH * SCREEN_ROWS + 16, sizeof(uint32_t));
	if (!cram_class_alloc) {
		cram_class_alloc = calloc(1, CRAM_TILES * sizeof(*cram_class) + CPS3_CACHE_LINE);
		cram_class = cram_class_alloc ? (uint32_t *)(((uintptr_t)cram_class_alloc +
			CPS3_CACHE_LINE - 1) & ~(uintptr_t)(CPS3_CACHE_LINE - 1)) : NULL;
	}
	if (!cram_stamp)
		cram_stamp = calloc(CRAM_TILES, sizeof(*cram_stamp));
	cram_clock = 0;
	if (!screen_alloc || !cram_class || !cram_stamp)
		return 0;
	/* 64-byte aligned rows; the origin leaves 16 rows/columns for
	   sprites partly off the top/left edge */
	screen = (uint32_t *)(((uintptr_t)screen_alloc + 63) & ~(uintptr_t)63) +
		SCREEN_PITCH * 16 + 16;
	clean_w = clean_h = 0;
	if (!strip_alloc)
		strip_alloc = calloc((size_t)STRIP_PITCH_WIDE * STRIP_ROWS_MAX + 16, sizeof(uint32_t));
	if (!strip_alloc)
		return 0;
	/* 64-byte aligned lines, 16 columns of margin on the left */
	strip_buf = (uint32_t *)(((uintptr_t)strip_alloc + 63) & ~(uintptr_t)63) + 16;
	strip_frames_width = 0;
	strips_disabled = getenv("CPS3_NO_STRIPS") != NULL;
	if (getenv("CPS3_STRIP_ROWS"))
		cps3_set_strip_rows(atoi(getenv("CPS3_STRIP_ROWS")));
	if (getenv("CPS3_TEST_RESOLVER"))
		cps3_set_worker(&test_resolver);
	if (getenv("CPS3_RESOLVE"))
		cps3_set_resolve_variant(atoi(getenv("CPS3_RESOLVE")));
	gfx_width = CPS3_SCREEN_WIDTH;
	gfx_height = CPS3_SCREEN_HEIGHT;
	return 1;
}

void cps3_video_exit(void)
{
	free(screen_alloc);
	screen_alloc = NULL;
	free(strip_alloc);
	strip_alloc = NULL;
	strip_buf = NULL;
	free(resolve_alloc);
	resolve_alloc = NULL;
	second_cpu = NULL;
	free(cmds);
	cmds = NULL;
	cmd_count = cmd_cap = 0;
	free(bucket_items);
	bucket_items = NULL;
	bucket_cap = 0;
	free(cram_class_alloc);
	free(cram_stamp);
	cram_stamp = NULL;
	cram_class_alloc = NULL;
	cram_class = NULL;
	screen = NULL;
}

static inline uint32_t spr32(const uint8_t *base, uint32_t index)
{
	return be16_rd32(base, (index * 4) & (CPS3_SPR_SIZE - 1));
}

uint8_t cps3_ss_tile_state[0x10000 / 64];

/* SS layer: 8x8 4bpp tiles drawn straight onto the output */
static void drawgfx_ss(uint16_t *out, int pitch, uint32_t code, uint32_t pal,
	int flipx, int flipy, int x, int y)
{
	const uint8_t *src;
	const uint16_t *color;
	uint16_t *dst;
	int i, step;

	if (x > gfx_width - 8 || y > gfx_height - 8 || x < 0)
		return;

	src = cps3.ss + code * 64;
	if (cps3_ss_tile_state[code & 0x3ff] != 2) {
		/* most text cells hold a blank tile: remember which tiles are */
		if (cps3_ss_tile_state[code & 0x3ff] == 0) {
			uint32_t any = 0;
			for (i = 0; i < 64; i += 8)
				any |= src[i + MEM_BE2(1)] | src[i + MEM_BE2(3)] |
					src[i + MEM_BE2(5)] | src[i + MEM_BE2(7)];
			cps3_ss_tile_state[code & 0x3ff] = any ? 2 : 1;
		}
		if (cps3_ss_tile_state[code & 0x3ff] == 1)
			return;
	}
	color = cps3.pal_conv + ((pal << 4) & (CPS3_PAL_ENTRIES - 1));
	dst = out + y * pitch + x;
	step = pitch;
	if (flipy) {
		dst += pitch * 7;
		step = -pitch;
	}

	for (i = 0; i < 8; i++, dst += step, src += 8) {
		/* logical bytes 1,3,5,7 hold the row, low nibble first */
#if CPU_IS_LE
		/* they are host bytes 0,2,4,6: test the row with two word loads */
		uint32_t w0 = ((const uint32_t *)src)[0], w1 = ((const uint32_t *)src)[1];
		uint8_t b0, b1, b2, b3;

		if (!((w0 | w1) & 0x00ff00ff))
			continue;
		b0 = (uint8_t)w0; b1 = (uint8_t)(w0 >> 16);
		b2 = (uint8_t)w1; b3 = (uint8_t)(w1 >> 16);
#else
		uint8_t b0 = src[MEM_BE2(1)], b1 = src[MEM_BE2(3)];
		uint8_t b2 = src[MEM_BE2(5)], b3 = src[MEM_BE2(7)];

		if (!(b0 | b1 | b2 | b3))
			continue;
#endif
		uint8_t px[8];
		int k;

		px[0] = b0 & 0xf; px[1] = b0 >> 4;
		px[2] = b1 & 0xf; px[3] = b1 >> 4;
		px[4] = b2 & 0xf; px[5] = b2 >> 4;
		px[6] = b3 & 0xf; px[7] = b3 >> 4;
		if (flipx) {
			for (k = 0; k < 8; k++)
				if (px[k]) dst[7 - k] = color[px[k]];
		} else {
			for (k = 0; k < 8; k++)
				if (px[k]) dst[k] = color[px[k]];
		}
	}
}

/* one 16 pixel row of an 8bpp tile (row: 16-byte aligned character RAM);
   pen 0 is transparent. Shared by tilemaps and unclipped 1:1 sprites. */
static inline void draw_row16(uint32_t *dst, const uint8_t *row, uint32_t pal, int flipx)
{
	const uint32_t *w = (const uint32_t *)row;
	int k;

	if (!(w[0] | w[1] | w[2] | w[3]))
		return;                                  /* fully transparent */
	if (flipx) {
		for (k = 0; k < 16; k++) {
			uint8_t c = row[MEM_BE2(k)];
			if (c) dst[15 - k] = c | pal;
		}
	} else {
		for (k = 0; k < 16; k++) {
			uint8_t c = row[MEM_BE2(k)];
			if (c) dst[k] = c | pal;
		}
	}
}

/* Character RAM row classes: 2 bits for each 16-byte row of a 256-byte
   tile, 0 while the tile has not been classified. Fully opaque rows are
   drawn without per-pixel tests and blank rows are skipped. Every writer of
   character RAM calls cps3_cram_invalidate(). */
void cps3_cram_invalidate(uint32_t start, uint32_t len)
{
	uint32_t t, n;

	if (!cram_class || !cram_stamp || !len)
		return;
	if (++cram_clock == 0) {
		/* wrapped: every stamp from before counts as now */
		memset(cram_stamp, 0, CRAM_TILES * sizeof(*cram_stamp));
		cram_clock = 1;
	}
	if (len >= CPS3_CRAM_SIZE) {
		memset(cram_class, 0, CRAM_TILES * sizeof(*cram_class));
		for (t = 0; t < CRAM_TILES; t++)
			cram_stamp[t] = cram_clock;
		return;
	}
	start &= CPS3_CRAM_SIZE - 1;
	n = ((start + len - 1) >> 8) - (start >> 8) + 1;
	for (t = start >> 8; n--; t++) {
		cram_class[t & (CRAM_TILES - 1)] = 0;
		cram_stamp[t & (CRAM_TILES - 1)] = cram_clock;
	}
}

uint32_t cps3_cram_clock(void)
{
	return cram_clock;
}

uint32_t cps3_cram_newest(uint32_t start, uint32_t len)
{
	uint32_t t, n, newest = 0;

	if (!cram_stamp || !len)
		return 0xffffffff;
	start &= CPS3_CRAM_SIZE - 1;
	n = ((start + len - 1) >> 8) - (start >> 8) + 1;
	for (t = start >> 8; n--; t++)
		if (cram_stamp[t & (CRAM_TILES - 1)] > newest)
			newest = cram_stamp[t & (CRAM_TILES - 1)];
	return newest;
}

static uint32_t cram_classify(uint32_t tile)
{
	const uint32_t *w = (const uint32_t *)(cps3.cram + (tile << 8));
	uint32_t cls = 0;
	int r;

	for (r = 0; r < 16; r++, w += 4) {
		uint32_t a = w[0], b = w[1], c = w[2], d = w[3];
		/* nonzero when some byte of the row is zero (transparent) */
		uint32_t zero = (((a - 0x01010101u) & ~a) | ((b - 0x01010101u) & ~b) |
			((c - 0x01010101u) & ~c) | ((d - 0x01010101u) & ~d)) & 0x80808080u;
		uint32_t k = !(a | b | c | d) ? ROW_BLANK : zero ? ROW_MIXED : ROW_OPAQUE;
		cls |= k << (2 * r);
	}
	cram_class[tile] = cls;
	return cls;
}

static inline uint32_t cram_tile_class(uint32_t tile)
{
	uint32_t cls = cram_class[tile];
	return cls ? cls : cram_classify(tile);
}

/* draw_row16() for a row whose class is known */
static inline void draw_row16_class(uint32_t *dst, const uint8_t *row, uint32_t pal,
	int flipx, uint32_t cls)
{
	int k;

	if (cls == ROW_OPAQUE) {
		if (flipx) {
			for (k = 0; k < 16; k++)
				dst[15 - k] = row[MEM_BE2(k)] | pal;
		} else {
			for (k = 0; k < 16; k++)
				dst[k] = row[MEM_BE2(k)] | pal;
		}
	} else if (cls == ROW_MIXED) {
		if (flipx) {
			for (k = 0; k < 16; k++) {
				uint8_t c = row[MEM_BE2(k)];
				if (c) dst[15 - k] = c | pal;
			}
		} else {
			for (k = 0; k < 16; k++) {
				uint8_t c = row[MEM_BE2(k)];
				if (c) dst[k] = c | pal;
			}
		}
	}
}

enum {
	TRANSPARENCY_PEN_INDEX,
	TRANSPARENCY_PEN_INDEX_BLEND
};

/* the drawing functions as the main CPU runs them */
#define DRAW(name) name
#include "cps3/cps3_draw.inc"
#undef DRAW

/* and as the second processor runs them for variant S, with state of its
   own in a cache line that only it touches */
static struct __attribute__((aligned(CPS3_CACHE_LINE))) worker_state {
	uint32_t *row_base;
	int row_origin, row_pitch, clip_y0, clip_y1;
} worker;

#define DRAW(name)  worker_##name
#define row_base    worker.row_base
#define row_origin  worker.row_origin
#define row_pitch   worker.row_pitch
#define clip_y0     worker.clip_y0
#define clip_y1     worker.clip_y1
#define strip_mode  1
#include "cps3/cps3_draw.inc"
#undef DRAW
#undef row_base
#undef row_origin
#undef row_pitch
#undef clip_y0
#undef clip_y1
#undef strip_mode

static draw_cmd_t *new_cmd(void)
{
	if (cmd_count == cmd_cap) {
		uint32_t cap = cmd_cap ? cmd_cap * 2 : 1024;
		draw_cmd_t *grown = realloc(cmds, cap * sizeof(*cmds));
		if (!grown)
			return NULL;
		cmds = grown;
		cmd_cap = cap;
	}
	return &cmds[cmd_count++];
}

/* strips holding lines first..first+count-1 (mod 1024) of a tilemap entry */
static int tilemap_in_strip(const draw_cmd_t *c, int a, int b)
{
	int d;

	if (c->sy >= 0x400)
		return 1;
	d = (a - c->sx) & 0x3ff;
	return d < c->sy || a + (0x400 - d) <= b;
}

static void emit_tilemap(int first, int count, int tilemapnum)
{
	draw_cmd_t *c;

	if (!recording) {
		uint64_t t0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		draw_tilemap(first, count, cps3.vreg, tilemapnum);
		if (cps3_profile_clock)
			cps3_profile.tilemap_us += cps3_profile_clock() - t0;
		return;
	}
	if (count <= 0 || !(c = new_cmd()))
		return;
	c->tilemap = 1;
	c->code = tilemapnum;
	c->sx = first;
	c->sy = count;
	c->s0 = 0;
	/* down to the area's last line: below the screen when zoomed out */
	c->s1 = (gfx_max_y > 0 ? gfx_max_y : 0) >> strip_shift;
}

static void emit_tile(uint32_t code, uint32_t pal, int flipx, int flipy,
	int sx, int sy, int scalex, int scaley, int alpha, int transparency)
{
	draw_cmd_t *c;
	int h, w, y0, y1;

	if (!recording) {
		drawgfx_zoom(code, pal, flipx, flipy, sx, sy, scalex, scaley, alpha, transparency);
		return;
	}
	/* the same visibility test as drawgfx_zoom(): invisible tiles draw nothing */
	if (!scalex || !scaley)
		return;
	h = (scaley * 16 + 0x8000) >> 16;
	w = (scalex * 16 + 0x8000) >> 16;
	if (!w || !h)
		return;
	y0 = sy < 0 ? 0 : sy;
	y1 = sy + h - 1 < gfx_max_y ? sy + h - 1 : gfx_max_y;
	if (y1 < y0 || sx + w <= 0 || sx > gfx_max_x)
		return;
	if (!(c = new_cmd()))
		return;
	c->tilemap = 0;
	c->code = code;
	c->pal = pal;
	c->flipx = flipx;
	c->flipy = flipy;
	c->sx = sx;
	c->sy = sy;
	c->scalex = scalex;
	c->scaley = scaley;
	c->alpha = alpha;
	c->trans = transparency;
	c->s0 = y0 >> strip_shift;
	c->s1 = y1 >> strip_shift;
}

static void draw_sprites(void)
{
	const uint8_t *src = cps3.cfg.sprite_lag_fix ? cps3.spr : cps3.sprlist;
	static const int tilestable[4] = { 8, 1, 2, 4 };
	static const int tilesshift[4] = { 3, 0, 1, 2 };   /* log2 of tilestable */
	int i;

	for (i = 0; i < 0x2000 / 4; i += 4) {
		uint32_t w0 = spr32(src, i + 0), w1, w2, start;
		int gscroll, length, xpos, ypos, whichbpp, whichpal;
		int global_xflip, global_yflip, global_alpha, global_bpp, global_pal;
		int gscrollx, gscrolly, j;

		if (w0 & 0x80000000)
			break;

		w1 = spr32(src, i + 1);
		w2 = spr32(src, i + 2);
		gscroll      = (w0 & 0x70000000) >> 28;
		length       = (w0 & 0x01ff0000) >> 14;
		start        = (w0 & 0x00007ff0) >> 4;
		xpos         = (w1 & 0x03ff0000) >> 16;
		ypos         = (w1 & 0x000003ff) >> 0;
		whichbpp     = (w2 & 0x40000000) >> 30;
		whichpal     = (w2 & 0x20000000) >> 29;
		global_xflip = (w2 & 0x10000000) >> 28;
		global_yflip = (w2 & 0x08000000) >> 27;
		global_alpha = (w2 & 0x04000000) >> 26;
		global_bpp   = (w2 & 0x02000000) >> 25;
		global_pal   = (w2 & 0x01ff0000) >> 16;
		gscrollx     = (cps3_vreg32(cps3.vreg_buf, gscroll) & 0x03ff0000) >> 16;
		gscrolly     = (cps3_vreg32(cps3.vreg_buf, gscroll) & 0x000003ff) >> 0;

		start = (start * 0x100) >> 2;

		for (j = 0; j < length; j += 4) {
			uint32_t value1 = spr32(src, start + j + 0);
			uint32_t value2 = spr32(src, start + j + 1);
			uint32_t value3 = spr32(src, start + j + 2);
			uint32_t tileno = (value1 & 0xfffe0000) >> 17;
			int flipx = (value1 & 0x00001000) >> 12;
			int flipy = (value1 & 0x00000800) >> 11;
			int alpha = (value1 & 0x00000400) >> 10;
			int bpp   = (value1 & 0x00000200) >> 9;
			int pal   = (value1 & 0x000001ff);
			int xpos2 = (value2 & 0x03ff0000) >> 16;
			int ypos2 = (value2 & 0x000003ff) >> 0;
			int ysizedraw2 = ((value3 & 0x7f000000) >> 24) + 1;
			int xsizedraw2 = ((value3 & 0x007f0000) >> 16) + 1;
			int ysize2 = ((value3 & 0x0000000c) >> 2);
			int xsize2 = ((value3 & 0x00000003) >> 0);
			int xx, yy;

			if (ysize2 == 0)
				continue;

			if (xsize2 == 0) {
				int tilemapnum = ((value3 & 0x00000030) >> 4);
				/* line for yy is ~(ypos2 + gscrolly - yy) - 18 (mod 1024),
				   for yy = 0..ysizedraw2 */
				emit_tilemap((-(ypos2 + gscrolly) - 19) & 0x3ff, ysizedraw2 + 1,
					tilemapnum);
			} else {
				uint32_t xinc, yinc, xscale, yscale;
				int actualpal, color_granularity, trans, count;

				/* sizes are powers of two: divide by shifting */
				xinc = (uint32_t)(xsizedraw2 << 16) >> tilesshift[xsize2];
				yinc = (uint32_t)(ysizedraw2 << 16) >> tilesshift[ysize2];
				ysize2 = tilestable[ysize2];
				xsize2 = tilestable[xsize2];
				xscale = xinc / 16;
				yscale = yinc / 16;
				/* round up to avoid holes between tiles */
				if (xscale & 0xffff) xscale += (1 << 16) / 16;
				if (yscale & 0xffff) yscale += (1 << 16) / 16;

				xsize2 -= 1;
				ysize2 -= 1;

				flipx ^= global_xflip;
				flipy ^= global_yflip;

				if (!flipx) xpos2 += (xsizedraw2 / 2);
				else xpos2 -= (xsizedraw2 / 2);
				ypos2 += (ysizedraw2 / 2);
				if (!flipx) xpos2 -= ((xsize2 + 1) * xinc) >> 16;
				else xpos2 += (xsize2 * xinc) >> 16;
				if (flipy) ypos2 -= (ysize2 * yinc) >> 16;

				actualpal = whichpal ? global_pal : pal;
				color_granularity = ((whichbpp ? global_bpp : bpp) ? 6 : 8);
				trans = (global_alpha || alpha) ? TRANSPARENCY_PEN_INDEX_BLEND : TRANSPARENCY_PEN_INDEX;

				count = 0;
				for (xx = 0; xx < xsize2 + 1; xx++) {
					int current_xpos;

					if (!flipx) current_xpos = (xpos + xpos2 + ((xx * xinc) >> 16));
					else current_xpos = (xpos + xpos2 - ((xx * xinc) >> 16));
					current_xpos += gscrollx;
					current_xpos += 1;
					current_xpos &= 0x3ff;
					if (current_xpos & 0x200) current_xpos -= 0x400;

					for (yy = 0; yy < ysize2 + 1; yy++) {
						int current_ypos;

						if (flipy) current_ypos = (ypos + ypos2 + ((yy * yinc) >> 16));
						else current_ypos = (ypos + ypos2 - ((yy * yinc) >> 16));
						current_ypos += gscrolly;
						current_ypos = 0x3ff - current_ypos;
						current_ypos -= 17;
						current_ypos &= 0x3ff;
						if (current_ypos & 0x200) current_ypos -= 0x400;

						emit_tile(tileno + count, actualpal, flipx, flipy,
							current_xpos, current_ypos, xscale, yscale,
							color_granularity, trans);
						count++;
					}
				}
			}
		}
	}
}

static void draw_ss_layer(uint16_t *out, int pitch)
{
	/* bank select? (sfiii2 intro) */
	int bank = (cps3.ss_bank_base & 0x01000000) ? 0x0000 : 0x0800;
	int prev_rowscroll = 0, line;

	for (line = 0; line < 224; line++) {
		int y = line / 8;
		int count = (y * 64) + bank;
		/* the JoJo games' combo meter uses rowscroll */
		int rowscroll = be16_rd32(cps3.ss, ((((line - 1) & 0x1ff) + 0x4000 / 4) * 4)) >> 16;
		int x, x_last;

		if (rowscroll == prev_rowscroll && (y * 8 != line))
			continue;
		prev_rowscroll = rowscroll;

		/* only cells that land fully on screen are drawn (drawgfx_ss) */
		x_last = (rowscroll + gfx_width - 8) >> 3;
		if (x_last > 63)
			x_last = 63;
		for (x = (rowscroll + 7) >> 3; x <= x_last; x++) {
			uint32_t data = be16_rd32(cps3.ss, ((count + x) * 4) & (CPS3_SS_SIZE - 1));
			uint32_t tile = (data >> 16) & 0x1ff;
			int pal, flipx, flipy;

			/* empty cell, or a tile known to have no pixels */
			if (tile == 0 || cps3_ss_tile_state[tile + 0x200] == 1)
				continue;
			pal = ((data & 0x003f) >> 1) + (cps3.ss_pal_base << 5);
			flipx = data & 0x0080;
			flipy = data & 0x0040;
			drawgfx_ss(out, pitch, tile + 0x200, pal, flipx, flipy, (x * 8) - rowscroll, y * 8);
		}
	}
}

/* the cells draw_ss_layer() would draw this frame, for the strips (the
   tiles' blank state worked out here, on the main CPU, as drawgfx_ss()
   does); 0 if there are more than TEXT_CELLS_MAX */
static int text_record(void)
{
	int bank = (cps3.ss_bank_base & 0x01000000) ? 0x0000 : 0x0800;
	int prev_rowscroll = 0, line;
	uint32_t n = 0;

	for (line = 0; line < TEXT_ROWS * 8; line++) {
		int y = line / 8;
		int count = (y * 64) + bank;
		int rowscroll = be16_rd32(cps3.ss, ((((line - 1) & 0x1ff) + 0x4000 / 4) * 4)) >> 16;
		int x, x_last;

		if ((line & 7) == 0)
			text_row_start[y] = (uint16_t)n;
		if (rowscroll == prev_rowscroll && (y * 8 != line))
			continue;
		prev_rowscroll = rowscroll;
		if (y * 8 > gfx_height - 8)
			continue;

		x_last = (rowscroll + gfx_width - 8) >> 3;
		if (x_last > 63)
			x_last = 63;
		for (x = (rowscroll + 7) >> 3; x <= x_last; x++) {
			uint32_t data = be16_rd32(cps3.ss, ((count + x) * 4) & (CPS3_SS_SIZE - 1));
			uint32_t tile = (data >> 16) & 0x1ff, code = tile + 0x200;
			int sx = (x * 8) - rowscroll;
			text_cell_t *c;

			if (tile == 0 || cps3_ss_tile_state[code] == 1)
				continue;
			if (sx > gfx_width - 8 || sx < 0)
				continue;
			if (cps3_ss_tile_state[code] == 0) {
				const uint8_t *src = cps3.ss + code * 64;
				uint32_t any = 0;
				int i;

				for (i = 0; i < 64; i += 8)
					any |= src[i + MEM_BE2(1)] | src[i + MEM_BE2(3)] |
						src[i + MEM_BE2(5)] | src[i + MEM_BE2(7)];
				cps3_ss_tile_state[code] = any ? 2 : 1;
				if (!any)
					continue;
			}
			if (n == TEXT_CELLS_MAX)
				return 0;
			c = &text_cells[n++];
			c->x = (int16_t)sx;
			c->code = (uint16_t)code;
			c->pal = (uint16_t)((((data & 0x003f) >> 1) + (cps3.ss_pal_base << 5)) & 0x1fff);
			c->flip = (uint16_t)(((data & 0x0080) ? 1 : 0) | ((data & 0x0040) ? 2 : 0));
		}
	}
	text_row_start[TEXT_ROWS] = (uint16_t)n;
	return 1;
}

/* resolve palette indices of lines y0..y1 (1:1) and clear them while they
   are in the cache. Every value drawn into the index buffer is below
   0x20000 (palette << 8 | pen, plus the blend bits 13-16), so FBNeo's
   "& 0x1ffff" is not needed here. Each output line is written whole, so
   its cache lines are taken without reading the old frame. */
static void resolve_lines(uint16_t *out, int pitch, int y0, int y1)
{
	const uint16_t *conv = cps3.pal_conv;
	int y, x;

	for (y = y0; y <= y1; y++) {
		uint32_t *row = DEST_ROW(y);
		uint16_t *dst = out + y * pitch;
		cps3_lines_new(dst, dst + gfx_width);
		for (x = 0; x < gfx_width; x++) {
			dst[x] = conv[row[x]];
			row[x] = 0;
		}
	}
}

/* The strip index buffer's lines are made zero at the start of each strip
   and dropped once resolved. On the PSP (cps3_cache.h) they are then never
   read from RAM nor written back: the old way, zeroing in the resolve, left
   dirty zero lines that the next strip's tile data pushed out to RAM and
   that were read back when drawn over, about two RAM transfers per line per
   strip. The zeroed span covers the 16-column margins that tilemaps overdraw;
   nothing visible reads the columns past it. */
/* Who draws and resolves the strips (cps3_set_resolve_variant(), which
   debug runs turn through to compare them on the hardware; the picture is
   the same):
   A  the main CPU, resolving each strip right after drawing it;
   M  the main CPU draws, a second processor (cps3_set_worker())
      resolves while the main CPU draws the next strips; the main CPU writes
      each strip's index lines back to memory for it;
   S  both draw and resolve, the main CPU from the top and the second
      processor from the bottom (split_claim()), each in its own data cache
      as A does: nothing is handed over but the finished lines.
   A PSP-3000 also tried zeroing the indexes in the resolve and keeping the
   lines in the cache (resolve faster, tilemaps 15-45 ms/s slower: the dirty
   zero lines went out to RAM and were read back when drawn over) and
   reading the colour table's lines for the next row ahead with "cache 30"
   (the resolve slower): neither beat A. */

int cps3_set_resolve_variant(int variant)
{
	if ((variant == RESOLVE_M && !second_cpu) ||
	    (variant == RESOLVE_S && (!second_cpu || !second_cpu->split_begin)))
		return resolve_variant;
	if (variant >= 0 && variant < RESOLVE_VARIANTS)
		resolve_variant = variant;
	return resolve_variant;
}

/* the bytes of a strip line that are cleared, and handed over in M: the
   resolved columns and the 16-column margins either side */
static size_t strip_span(void)
{
	return ((size_t)(strip_end + 16) * sizeof(uint32_t) + CPS3_CACHE_LINE - 1) &
		~(size_t)(CPS3_CACHE_LINE - 1);
}

static void strip_clear_at(uint32_t *buf, int rows)
{
	size_t bytes = strip_span();
	int r;

	for (r = 0; r < rows; r++) {
		uint8_t *line = (uint8_t *)(buf - 16 + (size_t)r * strip_pitch);
		cps3_lines_zero(line, line + bytes);
	}
}

static void strip_clear(int rows)
{
	strip_clear_at(strip_buf, rows);
}

/* M: a drawn strip's lines written to memory for the second processor */
static void strip_hand_over(uint32_t *buf, int rows)
{
	size_t bytes = strip_span();
	int r;

	for (r = 0; r < rows; r++) {
		uint8_t *line = (uint8_t *)(buf - 16 + (size_t)r * strip_pitch);
		cps3_lines_flush_drop(line, line + bytes);
	}
	cps3_sync();
}

void cps3_resolve_strip(const cps3_resolve_frame_t *f, int k)
{
	const uint16_t *conv = f->conv;
	const uint32_t *buf = f->buffers[k % CPS3_RESOLVE_BUFFERS];
	int y0 = k * f->strip_rows, y1 = y0 + f->strip_rows - 1, w = f->width, y, x;

	if (y1 > f->height - 1)
		y1 = f->height - 1;
	/* copies this processor may hold from the buffer's last strip */
	cps3_lines_drop_touching(buf - 16, buf - 16 + (size_t)(y1 - y0 + 1) * f->row_pitch);
	for (y = y0; y <= y1; y++) {
		const uint32_t *row = buf + (size_t)(y - y0) * f->row_pitch;
		uint16_t *dst = f->out + (size_t)y * f->pitch;

		cps3_lines_new(dst, dst + w);
		for (x = 0; x < w; x++)
			dst[x] = conv[row[x]];
		/* in memory before the strip is reported done */
		cps3_lines_flush_touching(dst, dst + w);
	}
	cps3_sync();
}

/* Zoomed frames (the full screen zoom below 1:1) are drawn in strips too:
   the area 0..gfx_max_x x 0..gfx_max_y as a 1:1 frame, then stretched by
   zoom_fsz, output line r showing source line (r * fsz) >> 16 and output
   column x source column (x * fsz) >> 16. FBNeo draws them into the
   full-screen buffer, whose state later frames see: at odd zooms up to 31
   (and some in widescreen) its stretch reads the line below (or the column
   right of) the area, which holds what earlier frames left there. Those
   zooms, and zoom 0, keep the full-screen path; so that it finds the buffer
   as FBNeo leaves it, each zoomed strip also writes its lines into it
   (zoom_copy_back()), and the tilemaps' line below the area is drawn into
   it (zoom_line_below()). */
static uint32_t zoom_fsz = 0x10000;   /* this frame's; 0x10000: 1:1 */

/* the first output line showing source line y or a later one (224: none) */
static int zoom_first_line(int y)
{
	uint32_t r = (((uint32_t)y << 16) + zoom_fsz - 1) / zoom_fsz;

	return r > 224 ? 224 : (int)r;
}

/* the output lines of strip y0..y1 (line y0 of the strip at buf, row_pitch
   entries a line), stretched; with 'flush' left in memory */
static void zoom_resolve(uint16_t *out, int pitch, const uint32_t *buf, int buf_pitch,
	int y0, int y1, int flush)
{
	const uint16_t *conv = cps3.pal_conv;
	uint32_t fsz = zoom_fsz;
	int r, r1 = zoom_first_line(y1 + 1), w = gfx_width, x;

	for (r = zoom_first_line(y0); r < r1; r++) {
		const uint32_t *row = buf + (size_t)((((uint32_t)r * fsz) >> 16) - y0) * buf_pitch;
		uint16_t *dst = out + (size_t)r * pitch;
		uint32_t sx = 0;

		cps3_lines_new(dst, dst + w);
		for (x = 0; x < w; x++, sx += fsz)
			dst[x] = conv[row[sx >> 16]];
		if (flush)
			cps3_lines_flush_touching(dst, dst + w);
	}
}

/* lines y0..y1 of a zoomed frame's strip (line y0 at buf) written into the
   full-screen buffer as FBNeo's full-screen path leaves them: the area as
   drawn on its cleared background, and outside it (the tilemaps' margins)
   only the pixels drawn this frame. Drawn pixels are never 0. */
static void zoom_copy_back(const uint32_t *buf, int buf_pitch, int y0, int y1)
{
	int a = gfx_max_x + 1, end = strip_end, y, x;

	for (y = y0; y <= y1; y++) {
		const uint32_t *src = buf + (size_t)(y - y0) * buf_pitch;
		uint32_t *dst = screen + (size_t)y * SCREEN_PITCH;

		for (x = -16; x < 0; x++)
			if (src[x])
				dst[x] = src[x];
		cps3_lines_new(dst, dst + a);
		memcpy(dst, src, (size_t)a * sizeof(uint32_t));
		for (x = a; x < end; x++)
			if (src[x])
				dst[x] = src[x];
	}
}

/* the full-screen buffer's lines y0..y1 (the columns the drawing reaches)
   dropped from this processor's cache: the other one wrote them */
static void zoom_drop_screen_lines(int y0, int y1)
{
	int y;

	for (y = y0; y <= y1; y++) {
		const uint32_t *row = screen + (size_t)y * SCREEN_PITCH;
		cps3_lines_drop_touching(row - 16, row + strip_end);
	}
}

/* S: the frame as the second processor reads it, written before
   split_begin() */
static struct __attribute__((aligned(CPS3_CACHE_LINE))) split_frame {
	uint16_t *out;
	int pitch;
	int strips;
} split;

/* S, on the second processor: strip t drawn into its buffer and resolved
   into the frame, the buffer's lines dropped and the frame's in memory */
static void worker_strip(int t)
{
	uint32_t *buf = resolve_frame.buffers[0];
	const uint16_t *conv = cps3.pal_conv;
	int y0 = t << strip_shift, y1 = y0 + STRIP_ROWS - 1, w = gfx_width, y, x;
	uint32_t k;

	if (y1 > gfx_max_y)
		y1 = gfx_max_y;
	worker.row_base = buf;
	worker.row_origin = y0;
	worker.row_pitch = strip_pitch;
	worker.clip_y0 = y0;
	worker.clip_y1 = y1;
	strip_clear_at(buf, y1 - y0 + 1);
	for (k = bucket_start[t]; k < bucket_start[t + 1]; k++) {
		const draw_cmd_t *c = &cmds[bucket_items[k]];
		if (c->tilemap)
			worker_draw_tilemap(c->sx, c->sy, cps3.vreg, c->code);
		else
			worker_drawgfx_zoom(c->code, c->pal, c->flipx, c->flipy, c->sx, c->sy,
				c->scalex, c->scaley, c->alpha, c->trans);
	}
	if (text_in_strips)
		worker_draw_text();
	if (zoom_fsz != 0x10000) {
		zoom_resolve(split.out, split.pitch, buf, strip_pitch, y0, y1, 1);
		zoom_copy_back(buf, strip_pitch, y0, y1);
		for (y = y0; y <= y1; y++) {
			const uint32_t *row = buf + (size_t)(y - y0) * strip_pitch;
			cps3_lines_drop((void *)(row - 16), (void *)(row + strip_end));
		}
		cps3_sync();
		return;
	}
	for (y = y0; y <= y1; y++) {
		const uint32_t *row = buf + (size_t)(y - y0) * strip_pitch;
		uint16_t *dst = split.out + (size_t)y * split.pitch;

		cps3_lines_new(dst, dst + w);
		for (x = 0; x < w; x++)
			dst[x] = conv[row[x]];
		cps3_lines_flush_touching(dst, dst + w);
		cps3_lines_drop((void *)(row - 16), (void *)(row + strip_end));
	}
	cps3_sync();
}

/* Which side draws strip t. The main CPU takes strips from the top, the
   second processor from the bottom; each asks for its next strip by
   writing its counter (top = t + 1, or bottom = t), then reads the other
   side's. Both reach the counters uncached, with a sync between the write
   and the read, so at least one of them sees the other's request: a side
   that sees none has the strip. Should both see the other's, the second
   processor gives way (bottom back to t + 1) and the main CPU, which sees
   bottom at t or below, waits until the second processor has either given
   way or committed to the strip. */
void cps3_split_work(const cps3_split_view_t *v)
{
	int t;

	for (t = split.strips - 1; t >= 0; t--) {
		*v->bottom = (uint32_t)t;
		cps3_sync();
		if (*v->top > (uint32_t)t) {
			*v->bottom = (uint32_t)t + 1;
			cps3_sync();
			break;
		}
		*v->committed = (uint32_t)t;
		cps3_sync();
		worker_strip(t);
	}
}

/* the main CPU's view of the counters this frame, and whether the second
   processor stopped answering (the main CPU then draws every strip left) */
static cps3_split_view_t split_main;
static int split_gone;

/* on the main CPU: 1 if strip t is its own, 0 if the second processor's
   (then so are the strips below it) */
static int split_claim(int t)
{
	const cps3_split_view_t *v = &split_main;
	int first = 1;

	if (split_gone)
		return 1;
	*v->top = (uint32_t)t + 1;
	cps3_sync();
	while (*v->bottom <= (uint32_t)t) {
		if (*v->committed <= (uint32_t)t)
			return 0;
		if (!second_cpu->split_pause(second_cpu->ctx, first)) {
			split_gone = 1;
			return 1;
		}
		first = 0;
	}
	return 1;
}

/* CPS3_TEST_RESOLVER=1: resolves on the main CPU as late as the protocol
   allows (a strip when its buffer is wanted again), so a buffer drawn over
   too early shows in the regression's frames */
static const cps3_resolve_frame_t *test_frame;
static int test_next;

static int test_begin(void *ctx, const cps3_resolve_frame_t *f)
{
	(void)ctx;
	test_frame = f;
	test_next = 0;
	return 1;
}

static void test_ready(void *ctx, int k)
{
	(void)ctx;
	(void)k;
}

static void test_wait(void *ctx, int k)
{
	(void)ctx;
	while (test_next <= k)
		cps3_resolve_strip(test_frame, test_next++);
}

static int test_end(void *ctx)
{
	(void)ctx;
	while (test_next < test_frame->strips)
		cps3_resolve_strip(test_frame, test_next++);
	return test_frame->strips;
}

/* S: the second processor's share drawn first, as if the main CPU had
   already asked for the strips above a point that moves each frame (from
   none of them to all), then the main CPU starts from the top */
static uint32_t test_top, test_bottom, test_committed;
static uint32_t test_split_frames;

static int test_split_begin(void *ctx, int strips, cps3_split_view_t *main)
{
	cps3_split_view_t v;

	(void)ctx;
	v.top = &test_top;
	v.bottom = &test_bottom;
	v.committed = &test_committed;
	test_top = (test_split_frames++ * 7) % (uint32_t)(strips + 1);
	test_bottom = test_committed = (uint32_t)strips;
	cps3_split_work(&v);
	test_top = 0;
	*main = v;
	return 1;
}

static int test_split_pause(void *ctx, int first)
{
	(void)ctx;
	(void)first;
	return 0;               /* never waits: the second processor is done */
}

static int test_split_end(void *ctx)
{
	(void)ctx;
	return 1;
}

/* jobs: run on a thread of their own (they talk to the main CPU while it
   works), started when the main CPU first waits for one, after the work it
   does itself (CPS3_TEST_JOB=early: when posted). Not on the PSP. */
#ifndef __PSP__
static pthread_t test_job_thread;
static int test_job_started;
static uint64_t test_job_t0;
static void (*test_job_fn)(void *arg, volatile uint32_t *words);
static void *test_job_arg;
static volatile uint32_t test_job_words[CPS3_JOB_WORDS];

static void *test_job_main(void *unused)
{
	(void)unused;
	test_job_fn(test_job_arg, test_job_words);
	return NULL;
}

static void test_job_start(void)
{
	if (!test_job_started) {
		test_job_started = 1;
		if (pthread_create(&test_job_thread, NULL, test_job_main, NULL) != 0) {
			test_job_started = 0;
			test_job_main(NULL);   /* no thread: run it here */
			test_job_started = 2;
		}
	}
}

static int test_job_begin(void *ctx, void (*fn)(void *arg, volatile uint32_t *words),
	void *arg, volatile uint32_t **main)
{
	const char *when = getenv("CPS3_TEST_JOB");
	int i;

	(void)ctx;
	test_job_fn = fn;
	test_job_arg = arg;
	for (i = 0; i < CPS3_JOB_WORDS; i++)
		test_job_words[i] = 0;
	*main = test_job_words;
	test_job_started = 0;
	cps3_sync();
	if (when && !strcmp(when, "early"))
		test_job_start();
	return 1;
}

static int test_job_pause(void *ctx, int first)
{
	struct timespec ts;
	uint64_t now;

	(void)ctx;
	test_job_start();
	clock_gettime(CLOCK_MONOTONIC, &ts);
	now = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
	if (first)
		test_job_t0 = now;
	else if (now - test_job_t0 > 30000000u) {
		fprintf(stderr, "cps3: test job stopped answering\n");
		return 0;
	}
	sched_yield();
	return 1;
}

static int test_job_end(void *ctx)
{
	(void)ctx;
	test_job_start();
	if (test_job_started == 1)
		pthread_join(test_job_thread, NULL);
	test_job_started = 0;
	return 1;
}
#define TEST_JOB_HOOKS test_job_begin, test_job_pause, test_job_end
#else
#define TEST_JOB_HOOKS NULL, NULL, NULL
#endif

static const cps3_worker_t test_resolver = {
	NULL, test_begin, test_ready, test_wait, test_end,
	test_split_begin, test_split_pause, test_split_end,
	TEST_JOB_HOOKS
};

const cps3_worker_t *cps3_job_worker(void)
{
	return second_cpu && second_cpu->job_begin ? second_cpu : NULL;
}

int cps3_set_worker(const cps3_worker_t *r)
{
	int i;

	if (r && !resolve_alloc) {
		size_t each = (size_t)STRIP_PITCH_WIDE * STRIP_ROWS_MAX;
		resolve_alloc = calloc(each * CPS3_RESOLVE_BUFFERS + 16, sizeof(uint32_t));
		if (!resolve_alloc)
			return 0;
		for (i = 0; i < CPS3_RESOLVE_BUFFERS; i++)
			resolve_frame.buffers[i] = (uint32_t *)(((uintptr_t)resolve_alloc + 63) &
				~(uintptr_t)63) + each * i + 16;
	}
	second_cpu = r;
	if ((!r && resolve_variant != RESOLVE_A) ||
	    (resolve_variant == RESOLVE_S && !r->split_begin))
		resolve_variant = RESOLVE_A;
	return 1;
}

/* resolve palette indices of a strip's lines y0..y1 (1:1), then drop the
   lines: strip_clear() zeroes them before the next strip */
static void resolve_strip(uint16_t *out, int pitch, int y0, int y1)
{
	const uint16_t *conv = cps3.pal_conv;
	int y, x;

	if (zoom_fsz != 0x10000) {
		zoom_resolve(out, pitch, DEST_ROW(y0), row_pitch, y0, y1, 0);
		zoom_copy_back(DEST_ROW(y0), row_pitch, y0, y1);
		for (y = y0; y <= y1; y++) {
			const uint32_t *row = DEST_ROW(y);
			cps3_lines_drop((void *)(row - 16), (void *)(row + strip_end));
		}
		return;
	}
	for (y = y0; y <= y1; y++) {
		const uint32_t *row = DEST_ROW(y);
		uint16_t *dst = out + y * pitch;
		cps3_lines_new(dst, dst + gfx_width);
		for (x = 0; x < gfx_width; x++)
			dst[x] = conv[row[x]];
		cps3_lines_drop((void *)(row - 16), (void *)(row + strip_end));
	}
}

/* sort the recorded commands into per-strip lists, keeping their order */
static int bucket_commands(int strips)
{
	uint32_t total = 0, i;
	int s;

	memset(bucket_start, 0, sizeof(bucket_start));
	for (i = 0; i < cmd_count; i++) {
		const draw_cmd_t *c = &cmds[i];
		for (s = c->s0; s <= c->s1 && s < strips; s++) {
			if (c->tilemap && !tilemap_in_strip(c, s * STRIP_ROWS,
					s * STRIP_ROWS + STRIP_ROWS - 1))
				continue;
			bucket_start[s + 1]++;
			total++;
		}
	}
	if (total > bucket_cap) {
		uint32_t *grown = realloc(bucket_items, total * sizeof(*bucket_items));
		if (!grown)
			return 0;
		bucket_items = grown;
		bucket_cap = total;
	}
	for (s = 0; s < strips; s++)
		bucket_start[s + 1] += bucket_start[s];
	{
		uint32_t fill[MAX_STRIPS];
		memcpy(fill, bucket_start, sizeof(fill));
		for (i = 0; i < cmd_count; i++) {
			const draw_cmd_t *c = &cmds[i];
			for (s = c->s0; s <= c->s1 && s < strips; s++) {
				if (c->tilemap && !tilemap_in_strip(c, s * STRIP_ROWS,
						s * STRIP_ROWS + STRIP_ROWS - 1))
					continue;
				bucket_items[fill[s]++] = i;
			}
		}
	}
	return 1;
}

/* the main CPU: the recorded commands of strip s, into the strip set up */
static void draw_strip(int s, uint64_t *tm)
{
	uint32_t k;

	for (k = bucket_start[s]; k < bucket_start[s + 1]; k++) {
		const draw_cmd_t *c = &cmds[bucket_items[k]];
		if (c->tilemap) {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
			draw_tilemap(c->sx, c->sy, cps3.vreg, c->code);
			if (cps3_profile_clock)
				*tm += cps3_profile_clock() - u0;
		} else {
			drawgfx_zoom(c->code, c->pal, c->flipx, c->flipy, c->sx, c->sy,
				c->scalex, c->scaley, c->alpha, c->trans);
		}
	}
	if (text_in_strips &&
	    text_row_start[clip_y0 >> 3] != text_row_start[(clip_y1 >> 3) + 1]) {
		uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		draw_text();
		if (cps3_profile_clock)
			text_strip_us += cps3_profile_clock() - u0;
	}
}

/* the main CPU's lines for strip s: clip_y0..clip_y1 */
static void strip_lines(int s)
{
	clip_y0 = s * STRIP_ROWS;
	clip_y1 = clip_y0 + STRIP_ROWS - 1;
	if (clip_y1 > gfx_max_y)
		clip_y1 = gfx_max_y;
	row_origin = clip_y0;
}

/* S: the frame's lines must not share cache lines between the processors */
static int split_frame_fits(const uint16_t *out, int pitch)
{
	return !CPS3_SEPARATE_CACHES ||
		!(((uintptr_t)out | ((uintptr_t)pitch * sizeof(uint16_t))) & (CPS3_CACHE_LINE - 1));
}

/* S on the main CPU, the second processor's job posted: strips from the
   top as A draws them until they meet the second processor's */
static void render_split(uint16_t *out, int pitch, int strips, uint64_t *tm, uint64_t *rs)
{
	int s, stop, ok, y;
	uint64_t u0;

	row_base = strip_buf;
	row_pitch = strip_pitch;
	for (s = 0; s < strips; s++) {
		u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		if (!split_claim(s))
			break;
		strip_lines(s);
		strip_clear(clip_y1 - clip_y0 + 1);
		if (cps3_profile_clock)
			*rs += cps3_profile_clock() - u0;
		draw_strip(s, tm);
		u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		resolve_strip(out, pitch, clip_y0, clip_y1);
		if (cps3_profile_clock)
			*rs += cps3_profile_clock() - u0;
	}
	stop = s;

	u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
	ok = second_cpu->split_end(second_cpu->ctx) && !split_gone;
	if (ok) {
		/* the main CPU's old copies of the lines the second processor
		   wrote: the text layer is drawn over them next (and, zoomed, the
		   full-screen buffer's lines are read by later frames) */
		for (y = zoom_first_line(stop * STRIP_ROWS); y < 224; y++)
			cps3_lines_drop_touching(out + (size_t)y * pitch, out + (size_t)y * pitch + gfx_width);
		if (zoom_fsz != 0x10000)
			zoom_drop_screen_lines(stop * STRIP_ROWS, gfx_max_y);
		cps3_profile.worker_strips += (uint32_t)(strips - stop);
	}
	if (cps3_profile_clock)
		*rs += cps3_profile_clock() - u0;
	if (!ok) {
		/* it stopped answering: whatever it had is drawn again here */
		for (s = stop; s < strips; s++) {
			strip_lines(s);
			strip_clear(clip_y1 - clip_y0 + 1);
			draw_strip(s, tm);
			resolve_strip(out, pitch, clip_y0, clip_y1);
		}
	}
	cps3_profile.split_frames++;
	cps3_profile.split_strips += (uint32_t)strips;
}

/* the tilemaps' line below a zoomed frame's area, which FBNeo's
   full-screen path draws into its buffer (the strips stop at the area) */
static void zoom_line_below(uint64_t *tm)
{
	int y = gfx_max_y + 1;
	uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
	uint32_t i;

	row_base = screen;
	row_origin = 0;
	row_pitch = SCREEN_PITCH;
	clip_y0 = clip_y1 = y;
	for (i = 0; i < cmd_count; i++) {
		const draw_cmd_t *c = &cmds[i];
		if (c->tilemap && tilemap_in_strip(c, y, y))
			draw_tilemap(c->sx, c->sy, cps3.vreg, c->code);
	}
	if (cps3_profile_clock)
		*tm += cps3_profile_clock() - u0;
}

static void render_strips(uint16_t *out, int pitch)
{
	int strips = (gfx_max_y + STRIP_ROWS) >> strip_shift, s, offload;
	int zoomed = zoom_fsz != 0x10000;
	uint64_t t0 = 0, t1 = 0, tm = 0, rs = 0;

	if (cps3_profile_clock)
		t0 = cps3_profile_clock();
	if (zoomed) {
		/* the full-screen buffer as FBNeo's path would find it: after 1:1
		   frames, lines 0..223 of their width zeroed by their resolve */
		uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		int y;

		if (strip_frames_width) {
			for (y = 0; y < 224; y++)
				memset(screen + y * SCREEN_PITCH, 0, strip_frames_width * sizeof(uint32_t));
			strip_frames_width = 0;
		}
		if (cps3_profile_clock) {
			u0 = cps3_profile_clock() - u0;
			cps3_profile.clear_us += u0;
			t0 += u0;
		}
		cps3_profile.zoom_strip_frames++;
	}

	cmd_count = 0;
	recording = 1;
	draw_sprites();
	recording = 0;
	if (!bucket_commands(strips)) {
		cmd_count = 0;
		memset(bucket_start, 0, sizeof(bucket_start));
	}
	/* the text layer's cells, before the second processor is told of the
	   frame (it reads them) */
	text_strip_us = 0;
	if (!zoomed) {
		uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;

		text_in_strips = text_record();
		if (cps3_profile_clock)
			text_strip_us += cps3_profile_clock() - u0;
	}

	/* S: the second processor told of the frame, drawing from the bottom */
	if (resolve_variant == RESOLVE_S && second_cpu && split_frame_fits(out, pitch)) {
		split.out = out;
		split.pitch = pitch;
		split.strips = strips;
		split_gone = 0;
		strip_mode = 1;
		if (second_cpu->split_begin(second_cpu->ctx, strips, &split_main)) {
			render_split(out, pitch, strips, &tm, &rs);
			goto drawn;
		}
	}

	/* M: the second processor told of the frame (else it is drawn as A;
	   M does not stretch zoomed frames) */
	offload = 0;
	if (resolve_variant == RESOLVE_M && second_cpu && !zoomed) {
		cps3_resolve_frame_t *f = &resolve_frame;

		f->out = out;
		f->pitch = pitch;
		f->width = gfx_width;
		f->height = gfx_max_y + 1;
		f->strip_rows = STRIP_ROWS;
		f->strips = strips;
		f->row_pitch = strip_pitch;
		f->conv = cps3.pal_conv;
		offload = second_cpu->begin(second_cpu->ctx, f);
	}

	/* A: the first strip's lines, each resolve clears the next strip's;
	   M: each strip's lines in turn, below */
	if (!offload) {
		uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;

		strip_clear(STRIP_ROWS < gfx_max_y + 1 ? STRIP_ROWS : gfx_max_y + 1);
		if (cps3_profile_clock) {
			u0 = cps3_profile_clock() - u0;
			cps3_profile.clear_us += u0;
			t0 += u0;
		}
	}

	strip_mode = 1;
	row_base = strip_buf;
	row_pitch = strip_pitch;
	for (s = 0; s < strips; s++) {
		strip_lines(s);
		if (offload) {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;

			/* the buffer free again, its lines made zero */
			row_base = resolve_frame.buffers[s % CPS3_RESOLVE_BUFFERS];
			if (s >= CPS3_RESOLVE_BUFFERS)
				second_cpu->wait(second_cpu->ctx, s - CPS3_RESOLVE_BUFFERS);
			strip_clear_at(row_base, clip_y1 - clip_y0 + 1);
			if (cps3_profile_clock)
				rs += cps3_profile_clock() - u0;
		}
		draw_strip(s, &tm);
		if (offload) {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;

			strip_hand_over(row_base, clip_y1 - clip_y0 + 1);
			second_cpu->ready(second_cpu->ctx, s);
			if (cps3_profile_clock)
				rs += cps3_profile_clock() - u0;
		} else {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
			int next = (s + 1) * STRIP_ROWS;

			resolve_strip(out, pitch, clip_y0, clip_y1);
			if (next <= gfx_max_y)
				strip_clear(next + STRIP_ROWS - 1 <= gfx_max_y ? STRIP_ROWS : gfx_max_y + 1 - next);
			if (cps3_profile_clock)
				rs += cps3_profile_clock() - u0;
		}
	}
	if (offload) {
		uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		int done = second_cpu->end(second_cpu->ctx), last, y;

		/* the main CPU's old copies of the lines the other processor wrote:
		   the text layer is drawn over them next */
		last = done * STRIP_ROWS < gfx_max_y + 1 ? done * STRIP_ROWS : gfx_max_y + 1;
		for (y = 0; y < last; y++)
			cps3_lines_drop_touching(out + (size_t)y * pitch, out + (size_t)y * pitch + gfx_width);
		row_base = strip_buf;
		if (cps3_profile_clock)
			rs += cps3_profile_clock() - u0;
	}
drawn:
	if (zoomed) {
		zoom_line_below(&tm);
		row_base = strip_buf;
		row_pitch = strip_pitch;
		/* the full-screen buffer now holds this frame as FBNeo's path
		   leaves it */
		clean_w = clean_h = 0;
		strip_frames_width = 0;
	} else {
		strip_frames_width = gfx_width;
	}
	strip_mode = 0;

	if (cps3_profile_clock) {
		t1 = cps3_profile_clock();
		cps3_profile.tilemap_us += tm;
		cps3_profile.resolve_us += rs;
		cps3_profile.text_us += text_strip_us;
		cps3_profile.sprite_us += (t1 - t0) - tm - rs - text_strip_us;
	}
}

int cps3_render(uint16_t *out, int pitch, int *width, int *height)
{
	uint32_t fullscreenzoom = cps3_vreg32(cps3.vreg, 6 * 4 + 3) & 0xff;
	uint32_t widecheck = cps3_vreg32(cps3.vreg, 6 * 4 + 1);
	uint32_t fsz, srcx, srcy = 0;
	int yy, rendery;
	uint64_t t0 = 0, t1 = 0, tm0 = cps3_profile.tilemap_us;

	if (((widecheck & 0xffff0000) >> 16) == 0x0265 || (cps3.game->flags & CPS3_FLAG_WIDE))
		gfx_width = CPS3_SCREEN_WIDE_WIDTH;
	else
		gfx_width = CPS3_SCREEN_WIDTH;
	gfx_height = CPS3_SCREEN_HEIGHT;
	if (width) *width = gfx_width;
	if (height) *height = gfx_height;

	if (fullscreenzoom > 0x80)
		fullscreenzoom = 0x80;
	fsz = fullscreenzoom << (16 - 6);

	gfx_max_x = ((gfx_width * fsz) >> 16) - 1;
	gfx_max_y = ((gfx_height * fsz) >> 16) - 1;
	text_in_strips = 0;

	/* this frame's strip lines, and zoomed frames in strips unless the
	   stretch reads outside the area or the area does not fit the strips */
	strip_end = gfx_width + 16;
	if (gfx_max_x >= 0 && ((gfx_max_x >> 4) + 2) * 16 > strip_end)
		strip_end = ((gfx_max_x >> 4) + 2) * 16;
	strip_pitch = strip_end + 16 <= STRIP_PITCH ? STRIP_PITCH : STRIP_PITCH_WIDE;
	zoom_fsz = 0x10000;
	if (fsz != 0x10000 && fsz && strip_buf && !strips_disabled &&
	    ((223u * fsz) >> 16) <= (uint32_t)gfx_max_y &&
	    (((uint32_t)gfx_width - 1) * fsz >> 16) <= (uint32_t)gfx_max_x &&
	    strip_end + 16 <= STRIP_PITCH_WIDE &&
	    ((gfx_max_y + STRIP_ROWS) >> strip_shift) <= MAX_STRIPS)
		zoom_fsz = fsz;
	if (zoom_fsz == fsz && strip_buf && !strips_disabled) {
		render_strips(out, pitch);
	} else {
		if (fsz != 0x10000)
			cps3_profile.zoom_full_frames++;
		/* full-screen index buffer: needed for the screen zoom */
		row_base = screen;
		row_origin = 0;
		row_pitch = SCREEN_PITCH;
		clip_y0 = 0;
		clip_y1 = gfx_max_y;

		if (cps3_profile_clock)
			t0 = cps3_profile_clock();
		/* A 1:1 frame drawn here would have left lines 0..223 of its width
		   zeroed by the resolve. Strip frames do not touch this buffer, so
		   recreate that state: the zoomed resolve below also samples the
		   line under gfx_max_y, which the clear does not cover. */
		if (strip_frames_width) {
			for (yy = 0; yy < 224; yy++)
				memset(screen + yy * SCREEN_PITCH, 0, strip_frames_width * sizeof(uint32_t));
			clean_w = strip_frames_width;
			clean_h = 224;
			strip_frames_width = 0;
		}
		if (clean_w < gfx_max_x + 1 || clean_h < gfx_max_y + 1) {
			for (yy = 0; yy <= gfx_max_y; yy++)
				memset(screen + yy * SCREEN_PITCH, 0, (gfx_max_x + 1) * sizeof(uint32_t));
		}
		clean_w = clean_h = 0;
		if (cps3_profile_clock) {
			t1 = cps3_profile_clock();
			cps3_profile.clear_us += t1 - t0;
			t0 = t1;
		}

		draw_sprites();
		if (cps3_profile_clock) {
			t1 = cps3_profile_clock();
			cps3_profile.sprite_us += (t1 - t0) - (cps3_profile.tilemap_us - tm0);
			t0 = t1;
		}

		/* resolve with the full screen zoom */
		if (fsz == 0x10000) {
			resolve_lines(out, pitch, 0, 223);
			clean_w = gfx_width;
			clean_h = 224;
		} else {
			for (rendery = 0; rendery < 224; rendery++) {
				const uint32_t *srcrow = screen + (srcy >> 16) * SCREEN_PITCH;
				const uint16_t *conv = cps3.pal_conv;
				uint16_t *dst = out + rendery * pitch;
				int renderx;

				cps3_lines_new(dst, dst + gfx_width);
				srcx = 0;
				for (renderx = 0; renderx < gfx_width; renderx++) {
					dst[renderx] = conv[srcrow[srcx >> 16]];
					srcx += fsz;
				}
				srcy += fsz;
			}
		}
		if (cps3_profile_clock) {
			t1 = cps3_profile_clock();
			cps3_profile.resolve_us += t1 - t0;
		}
	}

	if (!text_in_strips) {
		cps3_profile.text_over_frames++;
		if (cps3_profile_clock)
			t0 = cps3_profile_clock();
		draw_ss_layer(out, pitch);
		if (cps3_profile_clock)
			cps3_profile.text_us += cps3_profile_clock() - t0;
	}
	return 1;
}
