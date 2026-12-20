/******************************************************************************

	cps3_video.c

	CPS-3 video: sprite list / tilemap renderer, direct and indexed output,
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
   replayed for each band of STRIP_ROWS lines. Strips draw directly to the
   framebuffer unless blending, zoom or variant M needs palette indexes.
   Those strips use a small index buffer and are resolved right away. Every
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
static uint32_t *strip_buf;                  /* strip_buf[-16] is 64-byte aligned */
static int strips_disabled;                  /* CPS3_NO_STRIPS: full-screen path */
/* width of the last strip-rendered frame, 0 once the full-screen buffer
   has been brought up to date (see cps3_render) */
static int strip_frames_width;

typedef struct draw_target {
	void *base;
	int origin, pitch, y0, y1, strip;
} draw_target_t;
static draw_target_t main_target;
static uint8_t needs_index[MAX_STRIPS];

/* recorded draw of the sprite list in strips */
enum {
	CMD_TILE_ZOOM = 0,
	CMD_TILE_1X1  = 1,
	CMD_TILEMAP   = 2
};
#define CMD_FLAG_FLIPX  0x01
#define CMD_FLAG_FLIPY  0x02
#define CMD_FLAG_ALPHA6 0x04
#define CMD_FLAG_BLEND  0x08

typedef struct draw_cmd
{
	union {
		struct { int32_t scalex, scaley; } zoom;
		struct { uint32_t palv, cls; } fast;
	} u;
	int16_t sx, sy;         /* tilemaps: first line, line count */
	uint16_t code;          /* masked tile index or tilemap number */
	uint16_t pal;
	uint8_t kind, flags, s0, s1;  /* s0..s1: strips */
} draw_cmd_t;
static draw_cmd_t *cmds;
static uint32_t cmd_count, cmd_cap;
static uint16_t *bucket_items;
static uint32_t bucket_cap;
static uint32_t bucket_start[MAX_STRIPS + 1];
static int recording;

/* precomputed (16 << 16) / n for n = 1..131: removes hardware divides from
   drawgfx_zoom() on MIPS (sprite tile dimensions are at most 129) */
#define INV16_MAX 132
static uint32_t inv16_tab[INV16_MAX];

static inline int inv16_step(int n)
{
	return (unsigned)n < INV16_MAX ? (int)inv16_tab[n] : (16 << 16) / n;
}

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
#define ROW_BLANK       1
#define ROW_OPAQUE      2
#define ROW_MIXED       3
#define ROW_ALL_BLANK   0x55555555u
#define ROW_ALL_OPAQUE  0xaaaaaaaau
#define CRAM_TILES  (CPS3_CRAM_SIZE >> 8)

/* Group hot drawing functions and keep leaf row blitters and resolvers
   out of line and cache-line aligned on the PSP. Both processors run
   these routines, using their own target and stack. */
#ifdef __PSP__
#define CPS3_STRIP_CODE     __attribute__((section(".text.cps3_strip")))
#define CPS3_STRIP_NOINLINE __attribute__((noinline, section(".text.cps3_strip")))
#define CPS3_ME_CODE        __attribute__((section(".text.cps3_me")))
#define CPS3_LEAF_ATTR      __attribute__((noinline, aligned(64), section(".text.cps3_strip")))
#define CPS3_COLD_LEAF_ATTR __attribute__((noinline, aligned(64)))
#define CPS3_NOINLINE       __attribute__((noinline))
#else
#define CPS3_STRIP_CODE
#define CPS3_STRIP_NOINLINE
#define CPS3_ME_CODE
#define CPS3_LEAF_ATTR      inline
#define CPS3_COLD_LEAF_ATTR inline
#define CPS3_NOINLINE
#endif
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
	{
		int i;
		inv16_tab[0] = 0;
		for (i = 1; i < INV16_MAX; i++)
			inv16_tab[i] = (16u << 16) / (uint32_t)i;
	}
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

static __attribute__((noinline)) uint32_t cram_classify(uint32_t tile)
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

/* 16-pixel opaque row of a 16-byte aligned character RAM tile: 4 word loads
   on LE (BE16 byte layout: byte0=px1, byte1=px0, byte2=px3, byte3=px2).
   Non-flipped is ~90% of calls, so keep it first as a leaf with zero spills. */
static CPS3_LEAF_ATTR void draw_row16_opaque(uint32_t *dst, const uint8_t *row,
	uint32_t pal, int flipx)
{
#if CPU_IS_LE
	const uint32_t *w = (const uint32_t *)row;

	if (__builtin_expect(!flipx, 1)) {
		uint32_t v0 = w[0], v1 = w[1];
		dst[0]  = ((v0 >> 8) & 0xffu) | pal;
		dst[1]  = (v0 & 0xffu) | pal;
		dst[2]  = (v0 >> 24) | pal;
		dst[3]  = ((v0 >> 16) & 0xffu) | pal;
		dst[4]  = ((v1 >> 8) & 0xffu) | pal;
		dst[5]  = (v1 & 0xffu) | pal;
		dst[6]  = (v1 >> 24) | pal;
		dst[7]  = ((v1 >> 16) & 0xffu) | pal;
		v0 = w[2]; v1 = w[3];
		dst[8]  = ((v0 >> 8) & 0xffu) | pal;
		dst[9]  = (v0 & 0xffu) | pal;
		dst[10] = (v0 >> 24) | pal;
		dst[11] = ((v0 >> 16) & 0xffu) | pal;
		dst[12] = ((v1 >> 8) & 0xffu) | pal;
		dst[13] = (v1 & 0xffu) | pal;
		dst[14] = (v1 >> 24) | pal;
		dst[15] = ((v1 >> 16) & 0xffu) | pal;
	} else {
		uint32_t v0 = w[0], v1 = w[1];
		dst[15] = ((v0 >> 8) & 0xffu) | pal;
		dst[14] = (v0 & 0xffu) | pal;
		dst[13] = (v0 >> 24) | pal;
		dst[12] = ((v0 >> 16) & 0xffu) | pal;
		dst[11] = ((v1 >> 8) & 0xffu) | pal;
		dst[10] = (v1 & 0xffu) | pal;
		dst[9]  = (v1 >> 24) | pal;
		dst[8]  = ((v1 >> 16) & 0xffu) | pal;
		v0 = w[2]; v1 = w[3];
		dst[7]  = ((v0 >> 8) & 0xffu) | pal;
		dst[6]  = (v0 & 0xffu) | pal;
		dst[5]  = (v0 >> 24) | pal;
		dst[4]  = ((v0 >> 16) & 0xffu) | pal;
		dst[3]  = ((v1 >> 8) & 0xffu) | pal;
		dst[2]  = (v1 & 0xffu) | pal;
		dst[1]  = (v1 >> 24) | pal;
		dst[0]  = ((v1 >> 16) & 0xffu) | pal;
	}
#else
	int k;
	if (!flipx) {
		for (k = 0; k < 16; k++)
			dst[k] = row[MEM_BE2(k)] | pal;
	} else {
		for (k = 0; k < 16; k++)
			dst[15 - k] = row[MEM_BE2(k)] | pal;
	}
#endif
}

/* Multi-row 16-pixel opaque tile blitter: handles 1..16 consecutive rows in
   one call for ROW_ALL_OPAQUE tiles (the common case in draw_tilemap and
   draw_tile_1x1), amortizing call/flipx/loop overhead across the 4-line strip.
   ctrl = (rows << 2) | (flipy ? 2 : 0) | (flipx ? 1 : 0). */
static CPS3_LEAF_ATTR void draw_rows16_opaque(uint32_t *dst, const uint8_t *row,
	uint32_t pal, uint32_t ctrl, int pitch)
{
	int rows = (int)(ctrl >> 2);
	int step = (ctrl & 2) ? -16 : 16;
	int flipx = (int)(ctrl & 1);
#if CPU_IS_LE
	if (__builtin_expect(!flipx, 1)) {
		do {
			const uint32_t *w = (const uint32_t *)row;
			uint32_t v0 = w[0], v1 = w[1];
			dst[0]  = ((v0 >> 8) & 0xffu) | pal;
			dst[1]  = (v0 & 0xffu) | pal;
			dst[2]  = (v0 >> 24) | pal;
			dst[3]  = ((v0 >> 16) & 0xffu) | pal;
			dst[4]  = ((v1 >> 8) & 0xffu) | pal;
			dst[5]  = (v1 & 0xffu) | pal;
			dst[6]  = (v1 >> 24) | pal;
			dst[7]  = ((v1 >> 16) & 0xffu) | pal;
			v0 = w[2]; v1 = w[3];
			dst[8]  = ((v0 >> 8) & 0xffu) | pal;
			dst[9]  = (v0 & 0xffu) | pal;
			dst[10] = (v0 >> 24) | pal;
			dst[11] = ((v0 >> 16) & 0xffu) | pal;
			dst[12] = ((v1 >> 8) & 0xffu) | pal;
			dst[13] = (v1 & 0xffu) | pal;
			dst[14] = (v1 >> 24) | pal;
			dst[15] = ((v1 >> 16) & 0xffu) | pal;
			dst += pitch;
			row += step;
		} while (--rows > 0);
	} else {
		do {
			const uint32_t *w = (const uint32_t *)row;
			uint32_t v0 = w[0], v1 = w[1];
			dst[15] = ((v0 >> 8) & 0xffu) | pal;
			dst[14] = (v0 & 0xffu) | pal;
			dst[13] = (v0 >> 24) | pal;
			dst[12] = ((v0 >> 16) & 0xffu) | pal;
			dst[11] = ((v1 >> 8) & 0xffu) | pal;
			dst[10] = (v1 & 0xffu) | pal;
			dst[9]  = (v1 >> 24) | pal;
			dst[8]  = ((v1 >> 16) & 0xffu) | pal;
			v0 = w[2]; v1 = w[3];
			dst[7]  = ((v0 >> 8) & 0xffu) | pal;
			dst[6]  = (v0 & 0xffu) | pal;
			dst[5]  = (v0 >> 24) | pal;
			dst[4]  = ((v0 >> 16) & 0xffu) | pal;
			dst[3]  = ((v1 >> 8) & 0xffu) | pal;
			dst[2]  = (v1 & 0xffu) | pal;
			dst[1]  = (v1 >> 24) | pal;
			dst[0]  = ((v1 >> 16) & 0xffu) | pal;
			dst += pitch;
			row += step;
		} while (--rows > 0);
	}
#else
	do {
		draw_row16_opaque(dst, row, pal, flipx);
		dst += pitch;
		row += step;
	} while (--rows > 0);
#endif
}

/* 16-pixel mixed row: 4-pixel word loads with 4-pixel all-zero skip
   (~35% of mixed words are all-zero). Keeps code compact for PSP I-cache. */
static CPS3_LEAF_ATTR void draw_row16_mixed(uint32_t *restrict dst,
	const uint8_t *restrict row, uint32_t pal, int flipx)
{
#if CPU_IS_LE
	const uint32_t *w = (const uint32_t *)row;
	int j;

	if (__builtin_expect(!flipx, 1)) {
		uint32_t *d = dst;
		for (j = 0; j < 4; j++, d += 4) {
			uint32_t v = w[j], c;
			if (!v)
				continue;
			if ((c = (v >> 8) & 0xffu))  d[0] = c | pal;
			if ((c = v & 0xffu))         d[1] = c | pal;
			if ((c = v >> 24))           d[2] = c | pal;
			if ((c = (v >> 16) & 0xffu)) d[3] = c | pal;
		}
	} else {
		uint32_t *d = dst + 12;
		for (j = 0; j < 4; j++, d -= 4) {
			uint32_t v = w[j], c;
			if (!v)
				continue;
			if ((c = (v >> 8) & 0xffu))  d[3] = c | pal;
			if ((c = v & 0xffu))         d[2] = c | pal;
			if ((c = v >> 24))           d[1] = c | pal;
			if ((c = (v >> 16) & 0xffu)) d[0] = c | pal;
		}
	}
#else
	int k;
	if (!flipx) {
		for (k = 0; k < 16; k++) {
			uint8_t c = row[MEM_BE2(k)];
			if (c) dst[k] = c | pal;
		}
	} else {
		for (k = 0; k < 16; k++) {
			uint8_t c = row[MEM_BE2(k)];
			if (c) dst[15 - k] = c | pal;
		}
	}
#endif
}

enum {
	TRANSPARENCY_PEN_INDEX,
	TRANSPARENCY_PEN_INDEX_BLEND
};

/* With no blend operation in a strip, every visible pen replaces the
   previous one. Look up colours while drawing and write straight to the
   output, without clearing, reading or writing an intermediate index
   buffer. Use OR even for 6-bit palettes, just like the indexed path. */
static inline uintptr_t rgb_palette(uint32_t pal)
{
	return ((uintptr_t)cps3.pal_conv >> 1) + pal;
}

/* The base of pal_conv is a multiple of 256 halfwords. This is exactly
   pal_conv[pal | pen], with the addition outside the pixel loop. */
static inline uint16_t rgb_pen(uintptr_t palette, uint8_t pen)
{
	return *(const uint16_t *)((palette | pen) << 1);
}

static CPS3_LEAF_ATTR void rgb_draw_rows16_opaque(uint16_t *restrict dst, const uint8_t *row,
	uint32_t pal, uint32_t ctrl, int pitch)
{
	uintptr_t palette = rgb_palette(pal);
	int rows = (int)(ctrl >> 2);
	int step = (ctrl & 2) ? -16 : 16;
	int x;

	if (!(ctrl & 1)) {
		do {
#pragma GCC unroll 16
			for (x = 0; x < 16; x++)
				dst[x] = rgb_pen(palette, row[MEM_BE2(x)]);
			dst += pitch;
			row += step;
		} while (--rows);
	} else {
		do {
#pragma GCC unroll 16
			for (x = 0; x < 16; x++)
				dst[15 - x] = rgb_pen(palette, row[MEM_BE2(x)]);
			dst += pitch;
			row += step;
		} while (--rows);
	}
}

static inline void rgb_draw_row16_opaque(uint16_t *dst, const uint8_t *row,
	uint32_t pal, int flipx)
{
	rgb_draw_rows16_opaque(dst, row, pal, 4 | !!flipx, 0);
}

static CPS3_LEAF_ATTR void rgb_draw_row16_mixed(uint16_t *restrict dst, const uint8_t *row,
	uint32_t pal, int flipx)
{
	uintptr_t palette = rgb_palette(pal);
	int x, flip = flipx ? 15 : 0;

#pragma GCC unroll 4
	for (x = 0; x < 16; x++) {
		uint8_t c = row[MEM_BE2(x ^ flip)];
		if (c)
			dst[x] = rgb_pen(palette, c);
	}
}

/* Tilemaps can draw into both margins of the index buffer. There are no
   margins on the framebuffer, so clip the first and last columns. */
static CPS3_NOINLINE void rgb_map_edge(uint16_t *dst, int pitch, int sx,
	const uint8_t *tile, uint32_t pal, int flipx, int flipy, int sub, int rows)
{
	int start = sx < 0 ? -sx : 0;
	int end = gfx_width - sx < 16 ? gfx_width - sx : 16;
	int r, x;

	for (r = 0; r < rows; r++, dst += pitch) {
		int tr = flipy ? 15 - sub - r : sub + r;
		const uint8_t *row = tile + (tr << 4);
		for (x = start; x < end; x++) {
			uint8_t c = row[MEM_BE2(flipx ? 15 - x : x)];
			if (c)
				dst[sx + x] = cps3.pal_conv[pal | c];
		}
	}
}

/* Both processors use the same drawing functions, with separate targets.
   The indexed variant also draws zoomed and full-screen frames. */
#define DEST_ROW(y) ((DRAW_PIXEL *)target->base + ((y) - target->origin) * target->pitch)
#define DRAW(name)      name
#define DRAW_PIXEL      uint32_t
#define DRAW_PEN(i)     (i)
#define DRAW_RGB        0
#include "cps3/cps3_draw.inc"
#undef DRAW_RGB
#undef DRAW_PEN
#undef DRAW_PIXEL
#undef DRAW

#define DRAW(name)      rgb_##name
#define DRAW_PIXEL      uint16_t
#define DRAW_PEN(i)     cps3.pal_conv[i]
#define DRAW_RGB        1
#include "cps3/cps3_draw.inc"
#undef DRAW_RGB
#undef DRAW_PEN
#undef DRAW_PIXEL
#undef DRAW
#undef DEST_ROW

static CPS3_NOINLINE draw_cmd_t *grow_cmds(void)
{
	uint32_t cap = cmd_cap ? cmd_cap * 2 : 1024;
	draw_cmd_t *grown = realloc(cmds, cap * sizeof(*cmds));
	if (!grown)
		return NULL;
	cmds = grown;
	cmd_cap = cap;
	return &cmds[cmd_count++];
}

static inline draw_cmd_t *new_cmd(void)
{
	if (__builtin_expect(cmd_count == cmd_cap, 0))
		return grow_cmds();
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
		draw_tilemap(&main_target, first, count, cps3.vreg, tilemapnum);
		if (cps3_profile_clock)
			cps3_profile.tilemap_us += cps3_profile_clock() - t0;
		return;
	}
	if (count <= 0 || !(c = new_cmd()))
		return;
	c->kind = CMD_TILEMAP;
	c->code = (uint16_t)tilemapnum;
	c->sx = (int16_t)first;
	c->sy = (int16_t)count;
	c->s0 = 0;
	/* down to the area's last line: below the screen when zoomed out */
	c->s1 = (uint8_t)((gfx_max_y > 0 ? gfx_max_y : 0) >> strip_shift);
}

static void emit_tile(uint32_t code, uint32_t pal, int flipx, int flipy,
	int sx, int sy, int scalex, int scaley, int w, int h, int alpha, int transparency)
{
	draw_cmd_t *c;
	int y0, y1;
	uint32_t tile, cls;

	if (!recording) {
		drawgfx_zoom(&main_target, code, pal, flipx, flipy, sx, sy, scalex, scaley, alpha, transparency);
		return;
	}
	/* the same visibility test as drawgfx_zoom(): invisible tiles draw nothing */
	y0 = sy < 0 ? 0 : sy;
	y1 = sy + h - 1 < gfx_max_y ? sy + h - 1 : gfx_max_y;
	if (y1 < y0)
		return;
	tile = code & (CRAM_TILES - 1);
	cls = cram_tile_class(tile);
	if (cls == ROW_ALL_BLANK)
		return;
	if (h == 16 && cls != ROW_ALL_OPAQUE) {
		/* tighten vertical span to the tile's first and last non-blank rows:
		   bit 2*r+1 of (cls & 0xaaaaaaaa) is 1 iff row r is non-blank */
		uint32_t nonblank = cls & 0xaaaaaaaau;
		if (!flipy) {
			uint32_t r0 = (uint32_t)(y0 - sy);
			uint32_t r1 = (uint32_t)(y1 - sy);
			uint32_t m = nonblank & (0xffffffffu << (r0 << 1)) &
				(0xffffffffu >> (30u - (r1 << 1)));
			if (!m)
				return;
			y0 = sy + (__builtin_ctz(m) >> 1);
			y1 = sy + ((31 - __builtin_clz(m)) >> 1);
		} else {
			uint32_t lo = (uint32_t)(15 - (y1 - sy));
			uint32_t hi = (uint32_t)(15 - (y0 - sy));
			uint32_t m = nonblank & (0xffffffffu << (lo << 1)) &
				(0xffffffffu >> (30u - (hi << 1)));
			if (!m)
				return;
			y0 = sy + 15 - ((31 - __builtin_clz(m)) >> 1);
			y1 = sy + 15 - (__builtin_ctz(m) >> 1);
		}
	}
	if (!(c = new_cmd()))
		return;
	c->code = (uint16_t)tile;
	c->pal = (uint16_t)pal;
	c->sx = (int16_t)sx;
	c->sy = (int16_t)sy;
	c->flags = (uint8_t)((flipx ? CMD_FLAG_FLIPX : 0) |
		(flipy ? CMD_FLAG_FLIPY : 0) |
		(alpha == 6 ? CMD_FLAG_ALPHA6 : 0) |
		(transparency != TRANSPARENCY_PEN_INDEX ? CMD_FLAG_BLEND : 0));
	c->s0 = (uint8_t)(y0 >> strip_shift);
	c->s1 = (uint8_t)(y1 >> strip_shift);
	if (transparency == TRANSPARENCY_PEN_INDEX && w == 16 && h == 16 &&
	    sx >= 0 && sx + 16 <= gfx_max_x + 1) {
		c->kind = CMD_TILE_1X1;
		c->u.fast.palv = pal << alpha;
		c->u.fast.cls = cls;
	} else {
		c->kind = CMD_TILE_ZOOM;
		c->u.zoom.scalex = scalex;
		c->u.zoom.scaley = scaley;
	}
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
			uint32_t value3 = spr32(src, start + j + 2);
			int ysize2 = ((value3 & 0x0000000c) >> 2);
			int xsize2;
			uint32_t value2;
			int ypos2, ysizedraw2;

			if (ysize2 == 0)
				continue;

			value2 = spr32(src, start + j + 1);
			ypos2 = (value2 & 0x000003ff) >> 0;
			ysizedraw2 = ((value3 & 0x7f000000) >> 24) + 1;
			xsize2 = ((value3 & 0x00000003) >> 0);

			if (xsize2 == 0) {
				int tilemapnum = ((value3 & 0x00000030) >> 4);
				/* line for yy is ~(ypos2 + gscrolly - yy) - 18 (mod 1024),
				   for yy = 0..ysizedraw2 */
				emit_tilemap((-(ypos2 + gscrolly) - 19) & 0x3ff, ysizedraw2 + 1,
					tilemapnum);
			} else {
				uint32_t value1 = spr32(src, start + j + 0);
				uint32_t tileno = (value1 & 0xfffe0000) >> 17;
				int flipx = ((value1 & 0x00001000) >> 12) ^ global_xflip;
				int flipy = ((value1 & 0x00000800) >> 11) ^ global_yflip;
				int alpha = (value1 & 0x00000400) >> 10;
				int bpp   = (value1 & 0x00000200) >> 9;
				int pal   = (value1 & 0x000001ff);
				int xpos2 = (value2 & 0x03ff0000) >> 16;
				int xsizedraw2 = ((value3 & 0x007f0000) >> 16) + 1;
				uint32_t xinc, yinc, xscale, yscale, xacc;
				int actualpal, color_granularity, trans, count, w, h;
				int base_x, base_y, xx, yy;

				/* sizes are powers of two: divide by shifting */
				xinc = (uint32_t)(xsizedraw2 << 16) >> tilesshift[xsize2];
				yinc = (uint32_t)(ysizedraw2 << 16) >> tilesshift[ysize2];
				ysize2 = tilestable[ysize2];
				xsize2 = tilestable[xsize2];
				xscale = xinc >> 4;
				yscale = yinc >> 4;
				/* round up to avoid holes between tiles */
				if (xscale & 0xffff) xscale += (1 << 16) / 16;
				if (yscale & 0xffff) yscale += (1 << 16) / 16;

				w = (int)((xscale * 16 + 0x8000) >> 16);
				h = (int)((yscale * 16 + 0x8000) >> 16);
				if (!xscale || !yscale || !w || !h)
					continue;

				xsize2 -= 1;
				ysize2 -= 1;

				if (!flipx) xpos2 += (xsizedraw2 / 2);
				else xpos2 -= (xsizedraw2 / 2);
				ypos2 += (ysizedraw2 / 2);
				if (!flipx) xpos2 -= ((xsize2 + 1) * xinc) >> 16;
				else xpos2 += (xsize2 * xinc) >> 16;
				if (flipy) ypos2 -= (ysize2 * yinc) >> 16;

				actualpal = whichpal ? global_pal : pal;
				color_granularity = ((whichbpp ? global_bpp : bpp) ? 6 : 8);
				trans = (global_alpha || alpha) ? TRANSPARENCY_PEN_INDEX_BLEND : TRANSPARENCY_PEN_INDEX;

				base_x = xpos + xpos2 + gscrollx + 1;
				base_y = 0x3ee - (ypos + ypos2 + gscrolly);
				count = 0;
				xacc = 0;
				for (xx = 0; xx <= xsize2; xx++, xacc += xinc) {
					int current_xpos = (!flipx ? base_x + (int)(xacc >> 16) : base_x - (int)(xacc >> 16));
					uint32_t yacc;

					current_xpos = ((current_xpos & 0x3ff) ^ 0x200) - 0x200;
					if (current_xpos + w <= 0 || current_xpos > gfx_max_x) {
						count += ysize2 + 1;
						continue;
					}

					yacc = 0;
					for (yy = 0; yy <= ysize2; yy++, yacc += yinc) {
						int current_ypos = (flipy ? base_y - (int)(yacc >> 16) : base_y + (int)(yacc >> 16));

						current_ypos = ((current_ypos & 0x3ff) ^ 0x200) - 0x200;
						emit_tile(tileno + count, actualpal, flipx, flipy,
							current_xpos, current_ypos, xscale, yscale, w, h,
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
static CPS3_NOINLINE int text_record(void)
{
	const uint8_t *ss = cps3.ss;
	uint8_t *state = cps3_ss_tile_state;
	uint32_t pal_base = (uint32_t)cps3.ss_pal_base << 5;
	int bank = (cps3.ss_bank_base & 0x01000000) ? 0x0000 : 0x0800;
	int width = gfx_width, height = gfx_height;
	int prev_rowscroll = 0, line;
	uint32_t n = 0;

	for (line = 0; line < TEXT_ROWS * 8; line++) {
		int y = line / 8;
		int count = (y * 64) + bank;
		int rowscroll = (int)(be16_rd32(ss, ((((line - 1) & 0x1ff) + 0x4000 / 4) * 4)) >> 16);
		int x, x_last;

		if ((line & 7) == 0)
			text_row_start[y] = (uint16_t)n;
		if (rowscroll == prev_rowscroll && (y * 8 != line))
			continue;
		prev_rowscroll = rowscroll;
		if (y * 8 > height - 8)
			continue;

		x_last = (rowscroll + width - 8) >> 3;
		if (x_last > 63)
			x_last = 63;
		for (x = (rowscroll + 7) >> 3; x <= x_last; x++) {
			const uint16_t *cell = (const uint16_t *)(ss +
				(((count + x) * 4) & (CPS3_SS_SIZE - 1)));
			uint32_t tile = cell[0] & 0x1ff, code = tile + 0x200;
			int sx;
			uint32_t lo;
			text_cell_t *c;

			if (tile == 0 || state[code] == 1)
				continue;
			if (state[code] == 0) {
				const uint8_t *src = ss + code * 64;
				uint32_t any = 0;
				int i;

				for (i = 0; i < 64; i += 8)
					any |= src[i + MEM_BE2(1)] | src[i + MEM_BE2(3)] |
						src[i + MEM_BE2(5)] | src[i + MEM_BE2(7)];
				state[code] = any ? 2 : 1;
				if (!any)
					continue;
			}
			if (n == TEXT_CELLS_MAX)
				return 0;
			sx = (x * 8) - rowscroll;
			lo = cell[1];
			c = &text_cells[n++];
			c->x = (int16_t)sx;
			c->code = (uint16_t)code;
			c->pal = (uint16_t)((((lo & 0x003f) >> 1) + pal_base) & 0x1fff);
			c->flip = (uint16_t)(((lo & 0x0080) ? 1 : 0) | ((lo & 0x0040) ? 2 : 0));
		}
	}
	text_row_start[TEXT_ROWS] = (uint16_t)n;
	return 1;
}

/* In widescreen (w = 496, pitch = 512), round the cache-24 pre-allocate
   width up to the end of the final 64-byte line (32 pixels) so the last 16
   pixels do not trigger a RAM read-allocate on every scanline. */
static inline int new_line_width(int w, int pitch)
{
	int aligned = (w + 31) & ~31;
	return pitch >= aligned ? aligned : w;
}

/* Pack two 16-bit RGB pixels into one LE 32-bit word (single Allegrex `ins`
   instruction on PSP instead of `sll` + `or`). */
static inline uint32_t pack_u16_pair(uint32_t lo, uint32_t hi)
{
#ifdef __PSP__
	__asm__("ins %0, %1, 16, 16" : "+r"(lo) : "r"(hi));
	return lo;
#else
	return lo | (hi << 16);
#endif
}

/* Resolve one 1:1 scanline from 32-bit palette indices to 16-bit RGB.
   Branchless 4-pixel unrolled loop with 32-bit packed writes: Allegrex has no
   dynamic branch predictor, so data-dependent run skips cost more in branch
   stalls and I-cache than they save in pal_conv[] hits. */
static CPS3_LEAF_ATTR void resolve_row_1x1(uint16_t *restrict dst,
	const uint32_t *restrict row, const uint16_t *restrict conv, int w)
{
	int x = 0;

#if CPU_IS_LE
	if (((uintptr_t)dst & 3) == 0) {
		uint32_t *d32 = (uint32_t *)dst;
		for (; x + 3 < w; x += 4, d32 += 2) {
			uint32_t c0 = conv[row[x]];
			uint32_t c1 = conv[row[x + 1]];
			uint32_t c2 = conv[row[x + 2]];
			uint32_t c3 = conv[row[x + 3]];
			d32[0] = pack_u16_pair(c0, c1);
			d32[1] = pack_u16_pair(c2, c3);
		}
		for (; x + 1 < w; x += 2, d32++) {
			uint32_t c0 = conv[row[x]];
			uint32_t c1 = conv[row[x + 1]];
			*d32 = pack_u16_pair(c0, c1);
		}
	}
#endif
	for (; x < w; x++)
		dst[x] = conv[row[x]];
}

/* Resolve one stretched scanline (fsz != 0x10000) with branchless 32-bit
   packed writes. Kept out of .text.cps3_strip so 1:1 frames don't pay I-cache
   sets for it. */
static CPS3_COLD_LEAF_ATTR void resolve_row_zoom(uint16_t *restrict dst,
	const uint32_t *restrict row, const uint16_t *restrict conv, int w, uint32_t fsz)
{
	uint32_t sx = 0;
	int x = 0;

#if CPU_IS_LE
	if (((uintptr_t)dst & 3) == 0) {
		uint32_t *d32 = (uint32_t *)dst;
		for (; x + 1 < w; x += 2, d32++) {
			uint32_t c0 = conv[row[sx >> 16]];
			uint32_t c1;
			sx += fsz;
			c1 = conv[row[sx >> 16]];
			sx += fsz;
			*d32 = pack_u16_pair(c0, c1);
		}
	}
#endif
	for (; x < w; x++, sx += fsz)
		dst[x] = conv[row[sx >> 16]];
}

/* resolve palette indices of lines y0..y1 (1:1) and clear them while they
   are in the cache. Every value drawn into the index buffer is below
   0x20000 (palette << 8 | pen, plus the blend bits 13-16), so FBNeo's
   "& 0x1ffff" is not needed here. Each output line is written whole, so
   its cache lines are taken without reading the old frame. */
static void resolve_lines(uint16_t *out, int pitch, int y0, int y1)
{
	const uint16_t *conv = cps3.pal_conv;
	int nw = new_line_width(gfx_width, pitch);
	int y;

	for (y = y0; y <= y1; y++) {
		uint32_t *row = screen + (size_t)y * SCREEN_PITCH;
		uint16_t *dst = out + (size_t)y * pitch;
		cps3_lines_new(dst, dst + nw);
		resolve_row_1x1(dst, row, conv, gfx_width);
		memset(row, 0, (size_t)gfx_width * sizeof(uint32_t));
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

static CPS3_STRIP_CODE void strip_clear_at(uint32_t *buf, int rows)
{
	size_t bytes = strip_span();
	size_t pitch_bytes = (size_t)strip_pitch * sizeof(uint32_t);
	uint8_t *line = (uint8_t *)(buf - 16);
	int r;

	for (r = 0; r < rows; r++, line += pitch_bytes)
		cps3_lines_zero(line, line + bytes);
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
	int y0 = k * f->strip_rows, y1 = y0 + f->strip_rows - 1, w = f->width, y;
	int nw = new_line_width(w, f->pitch);

	if (y1 > f->height - 1)
		y1 = f->height - 1;
	/* copies this processor may hold from the buffer's last strip */
	cps3_lines_drop_touching(buf - 16, buf - 16 + (size_t)(y1 - y0 + 1) * f->row_pitch);
	for (y = y0; y <= y1; y++) {
		const uint32_t *row = buf + (size_t)(y - y0) * f->row_pitch;
		uint16_t *dst = f->out + (size_t)y * f->pitch;

		cps3_lines_new(dst, dst + nw);
		resolve_row_1x1(dst, row, conv, w);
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

/* the output lines of strip y0..y1 (line y0 of the strip at buf, buf_pitch
   entries a line), stretched; with 'flush' left in memory */
static __attribute__((noinline)) void zoom_resolve(uint16_t *out, int pitch, const uint32_t *buf, int buf_pitch,
	int y0, int y1, int flush)
{
	const uint16_t *conv = cps3.pal_conv;
	uint32_t fsz = zoom_fsz;
	int r, r1 = zoom_first_line(y1 + 1), w = gfx_width;
	int nw = new_line_width(w, pitch);

	for (r = zoom_first_line(y0); r < r1; r++) {
		const uint32_t *row = buf + (size_t)((((uint32_t)r * fsz) >> 16) - y0) * buf_pitch;
		uint16_t *dst = out + (size_t)r * pitch;

		cps3_lines_new(dst, dst + nw);
		resolve_row_zoom(dst, row, conv, w, fsz);
		if (flush)
			cps3_lines_flush_touching(dst, dst + w);
	}
}

/* lines y0..y1 of a zoomed frame's strip (line y0 at buf) written into the
   full-screen buffer as FBNeo's full-screen path leaves them: the area as
   drawn on its cleared background, and outside it (the tilemaps' margins)
   only the pixels drawn this frame. Drawn pixels are never 0. */
static __attribute__((noinline)) void zoom_copy_back(const uint32_t *buf, int buf_pitch, int y0, int y1)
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

/* A and S, 1:1 strips without blending. The background is palette entry
   zero, which can be any colour. Each CPU writes only its own rows. */
static CPS3_STRIP_CODE void draw_direct(uint16_t *out, int pitch, int s, int y0, int y1, uint64_t *tm)
{
	draw_target_t target = { out, 0, pitch, y0, y1, 1 };
	uint16_t bg = cps3.pal_conv[0];
	int y, x, w = gfx_width;

	for (y = y0; y <= y1; y++) {
		uint16_t *dst = out + (size_t)y * pitch;
		cps3_lines_new(dst, dst + w);
		if (((uintptr_t)dst & 3) == 0) {
			uint32_t *d = (uint32_t *)dst;
			uint32_t pair = pack_u16_pair(bg, bg);

			/* Both screen widths are multiples of 16. */
#pragma GCC unroll 0
			for (x = 0; x < w / 2; x += 8) {
				d[x] = d[x + 1] = d[x + 2] = d[x + 3] = pair;
				d[x + 4] = d[x + 5] = d[x + 6] = d[x + 7] = pair;
			}
		} else {
			for (x = 0; x < w; x++)
				dst[x] = bg;
		}
	}
	rgb_draw_strip(&target, s, tm);
}

/* S on the second processor. Both paths write the finished framebuffer
   lines back to RAM before signalling completion. */
static CPS3_ME_CODE void worker_strip(int t)
{
	uint32_t *buf = resolve_frame.buffers[0];
	const uint16_t *conv = cps3.pal_conv;
	int y0 = t << strip_shift, y1 = y0 + STRIP_ROWS - 1, w = gfx_width, y;
	int nw = new_line_width(w, split.pitch);
	draw_target_t target;

	if (y1 > gfx_max_y)
		y1 = gfx_max_y;
	if (!needs_index[t]) {
		draw_direct(split.out, split.pitch, t, y0, y1, NULL);
		for (y = y0; y <= y1; y++) {
			uint16_t *dst = split.out + (size_t)y * split.pitch;
			cps3_lines_flush_touching(dst, dst + w);
		}
		cps3_sync();
		return;
	}
	target = (draw_target_t){ buf, y0, strip_pitch, y0, y1, 1 };
	strip_clear_at(buf, y1 - y0 + 1);
	draw_strip(&target, t, NULL);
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
	{
		const uint32_t *row = buf;
		uint16_t *dst = split.out + (size_t)y0 * split.pitch;
		int spitch = strip_pitch, opitch = split.pitch, se = strip_end;
		for (y = y0; y <= y1; y++, row += spitch, dst += opitch) {
			cps3_lines_new(dst, dst + nw);
			resolve_row_1x1(dst, row, conv, w);
			cps3_lines_flush_touching(dst, dst + w);
			cps3_lines_drop((void *)(row - 16), (void *)(row + se));
		}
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
CPS3_ME_CODE void cps3_split_work(const cps3_split_view_t *v)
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
static CPS3_STRIP_CODE int split_claim(int t)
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

/* zoomed strip resolve + copy-back, out of .text.cps3_strip so 1:1 frames
   do not pay I-cache lines for it */
static CPS3_NOINLINE void resolve_strip_zoom(uint16_t *out, int pitch, int y0, int y1)
{
	const uint32_t *row = main_target.base;
	int rpitch = main_target.pitch, se = strip_end, y;

	zoom_resolve(out, pitch, row, rpitch, y0, y1, 0);
	zoom_copy_back(row, rpitch, y0, y1);
	for (y = y0; y <= y1; y++, row += rpitch)
		cps3_lines_drop((void *)(row - 16), (void *)(row + se));
}

/* resolve palette indices of a strip's lines y0..y1 (1:1), then drop the
   lines: strip_clear() zeroes them before the next strip */
static CPS3_STRIP_CODE void resolve_strip(uint16_t *out, int pitch, int y0, int y1)
{
	const uint16_t *conv = cps3.pal_conv;
	const uint32_t *row;
	uint16_t *dst;
	int w = gfx_width, nw = new_line_width(w, pitch);
	int rpitch = main_target.pitch, se = strip_end, y;

	if (__builtin_expect(zoom_fsz != 0x10000, 0)) {
		resolve_strip_zoom(out, pitch, y0, y1);
		return;
	}
	row = main_target.base;
	dst = out + (size_t)y0 * pitch;
	for (y = y0; y <= y1; y++, row += rpitch, dst += pitch) {
		cps3_lines_new(dst, dst + nw);
		resolve_row_1x1(dst, row, conv, w);
		cps3_lines_drop((void *)(row - 16), (void *)(row + se));
	}
}

/* sort the recorded commands into per-strip lists, keeping their order */
static int bucket_commands(int strips)
{
	const draw_cmd_t *cmd_base = cmds;
	uint32_t total = 0, i, n = cmd_count;
	int s, last_s = strips - 1;

	if (n > 0xffffu)
		return 0;
	memset(needs_index, zoom_fsz != 0x10000, (size_t)strips);
	memset(bucket_start, 0, (size_t)(strips + 1) * sizeof(bucket_start[0]));
	for (i = 0; i < n; i++) {
		const draw_cmd_t *c = &cmd_base[i];
		int s0 = c->s0, s1 = c->s1 <= last_s ? c->s1 : last_s;
		if (s0 > s1)
			continue;
		if (__builtin_expect(c->kind == CMD_TILEMAP, 0)) {
			for (s = s0; s <= s1; s++) {
				if (!tilemap_in_strip(c, s * STRIP_ROWS,
						s * STRIP_ROWS + STRIP_ROWS - 1))
					continue;
				bucket_start[s + 1]++;
				total++;
			}
		} else {
			for (s = s0; s <= s1; s++)
				bucket_start[s + 1]++;
			if (c->flags & CMD_FLAG_BLEND)
				memset(needs_index + s0, 1, (size_t)(s1 - s0 + 1));
			total += (uint32_t)(s1 - s0 + 1);
		}
	}
	if (total > bucket_cap) {
		uint16_t *grown = realloc(bucket_items, total * sizeof(*bucket_items));
		if (!grown)
			return 0;
		bucket_items = grown;
		bucket_cap = total;
	}
	for (s = 0; s < strips; s++)
		bucket_start[s + 1] += bucket_start[s];
	{
		uint32_t fill[MAX_STRIPS];
		uint16_t *items = bucket_items;
		memcpy(fill, bucket_start, (size_t)strips * sizeof(fill[0]));
		for (i = 0; i < n; i++) {
			const draw_cmd_t *c = &cmd_base[i];
			int s0 = c->s0, s1 = c->s1 <= last_s ? c->s1 : last_s;
			if (s0 > s1)
				continue;
			if (__builtin_expect(c->kind == CMD_TILEMAP, 0)) {
				for (s = s0; s <= s1; s++) {
					if (!tilemap_in_strip(c, s * STRIP_ROWS,
							s * STRIP_ROWS + STRIP_ROWS - 1))
						continue;
					items[fill[s]++] = (uint16_t)i;
				}
			} else {
				for (s = s0; s <= s1; s++)
					items[fill[s]++] = (uint16_t)i;
			}
		}
	}
	return 1;
}

/* the main CPU's lines for strip s: main_target.y0..main_target.y1 */
static CPS3_STRIP_CODE void strip_lines(int s)
{
	main_target.y0 = s * STRIP_ROWS;
	main_target.y1 = main_target.y0 + STRIP_ROWS - 1;
	if (main_target.y1 > gfx_max_y)
		main_target.y1 = gfx_max_y;
	main_target.origin = main_target.y0;
}

/* S: the frame's lines must not share cache lines between the processors */
static int split_frame_fits(const uint16_t *out, int pitch)
{
	return !CPS3_SEPARATE_CACHES ||
		!(((uintptr_t)out | ((uintptr_t)pitch * sizeof(uint16_t))) & (CPS3_CACHE_LINE - 1));
}

/* S once-per-frame completion and cold fallback, outside the strip loop. */
static CPS3_NOINLINE void render_split_finish(uint16_t *out, int pitch, int strips,
	int stop, uint64_t *tm, uint64_t *rs)
{
	uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
	int ok = second_cpu->split_end(second_cpu->ctx) && !split_gone;
	int s, y;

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
			strip_clear(main_target.y1 - main_target.y0 + 1);
			draw_strip(&main_target, s, tm);
			resolve_strip(out, pitch, main_target.y0, main_target.y1);
		}
	}
	cps3_profile.split_frames++;
	cps3_profile.split_strips += (uint32_t)strips;
}

/* S on the main CPU, the second processor's job posted: strips from the
   top as A draws them until they meet the second processor's */
static CPS3_STRIP_NOINLINE void render_split(uint16_t *out, int pitch, int strips, uint64_t *tm, uint64_t *rs)
{
	int s;
	uint64_t u0;

	main_target.base = strip_buf;
	main_target.pitch = strip_pitch;
	for (s = 0; s < strips; s++) {
		u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		if (!split_claim(s))
			break;
		strip_lines(s);
		if (!needs_index[s]) {
			draw_direct(out, pitch, s, main_target.y0, main_target.y1, tm);
			continue;
		}
		strip_clear(main_target.y1 - main_target.y0 + 1);
		if (cps3_profile_clock)
			*rs += cps3_profile_clock() - u0;
		draw_strip(&main_target, s, tm);
		u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		resolve_strip(out, pitch, main_target.y0, main_target.y1);
		if (cps3_profile_clock)
			*rs += cps3_profile_clock() - u0;
	}
	render_split_finish(out, pitch, strips, s, tm, rs);
}

/* the tilemaps' line below a zoomed frame's area, which FBNeo's
   full-screen path draws into its buffer (the strips stop at the area) */
static __attribute__((noinline)) void zoom_line_below(uint64_t *tm)
{
	int y = gfx_max_y + 1;
	uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
	uint32_t i;

	main_target.base = screen;
	main_target.origin = 0;
	main_target.pitch = SCREEN_PITCH;
	main_target.y0 = main_target.y1 = y;
	for (i = 0; i < cmd_count; i++) {
		const draw_cmd_t *c = &cmds[i];
		if (c->kind == CMD_TILEMAP && tilemap_in_strip(c, y, y))
			draw_tilemap(&main_target, c->sx, c->sy, cps3.vreg, c->code);
	}
	if (cps3_profile_clock)
		*tm += cps3_profile_clock() - u0;
}

static int render_strips(uint16_t *out, int pitch)
{
	int strips = (gfx_max_y + STRIP_ROWS) >> strip_shift, s, offload;
	int zoomed = zoom_fsz != 0x10000;
	uint64_t t0 = 0, t1 = 0, tm = 0, rs = 0;

	if (cps3_profile_clock)
		t0 = cps3_profile_clock();
	cmd_count = 0;
	recording = 1;
	draw_sprites();
	recording = 0;
	if (cmd_count > 0xffffu)
		return 0;

	if (zoomed) {
		/* the full-screen buffer as FBNeo's path would find it: after 1:1
		   frames, lines 0..223 of their width zeroed by their resolve */
		uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		int y;

		if (strip_frames_width) {
			for (y = 0; y < 224; y++) {
				uint32_t *row = screen + (size_t)y * SCREEN_PITCH;
				cps3_lines_zero(row, row + strip_frames_width);
			}
			strip_frames_width = 0;
		}
		if (cps3_profile_clock) {
			u0 = cps3_profile_clock() - u0;
			cps3_profile.clear_us += u0;
			t0 += u0;
		}
		cps3_profile.zoom_strip_frames++;
	}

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
		main_target.strip = 1;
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

	main_target.strip = 1;
	main_target.base = offload ? resolve_frame.buffers[0] : strip_buf;
	main_target.pitch = strip_pitch;
	for (s = 0; s < strips; s++) {
		strip_lines(s);
		if (!offload && !needs_index[s]) {
			draw_direct(out, pitch, s, main_target.y0, main_target.y1, &tm);
			continue;
		}
		if (offload) {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;

			/* the buffer free again, its lines made zero */
			main_target.base = resolve_frame.buffers[s % CPS3_RESOLVE_BUFFERS];
			if (s >= CPS3_RESOLVE_BUFFERS)
				second_cpu->wait(second_cpu->ctx, s - CPS3_RESOLVE_BUFFERS);
			strip_clear_at(main_target.base, main_target.y1 - main_target.y0 + 1);
			if (cps3_profile_clock)
				rs += cps3_profile_clock() - u0;
		} else {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;
			strip_clear(main_target.y1 - main_target.y0 + 1);
			if (cps3_profile_clock)
				rs += cps3_profile_clock() - u0;
		}
		draw_strip(&main_target, s, &tm);
		if (offload) {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;

			strip_hand_over(main_target.base, main_target.y1 - main_target.y0 + 1);
			second_cpu->ready(second_cpu->ctx, s);
			if (cps3_profile_clock)
				rs += cps3_profile_clock() - u0;
		} else {
			uint64_t u0 = cps3_profile_clock ? cps3_profile_clock() : 0;

			resolve_strip(out, pitch, main_target.y0, main_target.y1);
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
		main_target.base = strip_buf;
		if (cps3_profile_clock)
			rs += cps3_profile_clock() - u0;
	}
drawn:
	if (zoomed) {
		zoom_line_below(&tm);
		main_target.base = strip_buf;
		main_target.pitch = strip_pitch;
		/* the full-screen buffer now holds this frame as FBNeo's path
		   leaves it */
		clean_w = clean_h = 0;
		strip_frames_width = 0;
	} else {
		strip_frames_width = gfx_width;
	}
	main_target.strip = 0;

	if (cps3_profile_clock) {
		t1 = cps3_profile_clock();
		cps3_profile.tilemap_us += tm;
		cps3_profile.resolve_us += rs;
		cps3_profile.text_us += text_strip_us;
		cps3_profile.sprite_us += (t1 - t0) - tm - rs - text_strip_us;
	}
	return 1;
}

int cps3_render(uint16_t *out, int pitch, int *width, int *height)
{
	uint32_t fullscreenzoom = cps3_vreg32(cps3.vreg, 6 * 4 + 3) & 0xff;
	uint32_t widecheck = cps3_vreg32(cps3.vreg, 6 * 4 + 1);
	uint32_t fsz, srcy = 0;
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
	if (zoom_fsz == fsz && strip_buf && !strips_disabled && render_strips(out, pitch)) {
		/* rendered in strips */
	} else {
		if (fsz != 0x10000)
			cps3_profile.zoom_full_frames++;
		/* full-screen index buffer: needed for the screen zoom */
		main_target.base = screen;
		main_target.origin = 0;
		main_target.pitch = SCREEN_PITCH;
		main_target.y0 = 0;
		main_target.y1 = gfx_max_y;

		if (cps3_profile_clock)
			t0 = cps3_profile_clock();
		/* A 1:1 frame drawn here would have left lines 0..223 of its width
		   zeroed by the resolve. Strip frames do not touch this buffer, so
		   recreate that state: the zoomed resolve below also samples the
		   line under gfx_max_y, which the clear does not cover. */
		if (strip_frames_width) {
			for (yy = 0; yy < 224; yy++) {
				uint32_t *row = screen + (size_t)yy * SCREEN_PITCH;
				cps3_lines_zero(row, row + strip_frames_width);
			}
			clean_w = strip_frames_width;
			clean_h = 224;
			strip_frames_width = 0;
		}
		if (clean_w < gfx_max_x + 1 || clean_h < gfx_max_y + 1) {
			for (yy = 0; yy <= gfx_max_y; yy++) {
				uint32_t *row = screen + (size_t)yy * SCREEN_PITCH;
				cps3_lines_new(row, row + gfx_max_x + 1);
				memset(row, 0, (size_t)(gfx_max_x + 1) * sizeof(uint32_t));
			}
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
			int nw = new_line_width(gfx_width, pitch);
			for (rendery = 0; rendery < 224; rendery++) {
				const uint32_t *srcrow = screen + (srcy >> 16) * SCREEN_PITCH;
				const uint16_t *conv = cps3.pal_conv;
				uint16_t *dst = out + (size_t)rendery * pitch;

				cps3_lines_new(dst, dst + nw);
				resolve_row_zoom(dst, srcrow, conv, gfx_width, fsz);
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
