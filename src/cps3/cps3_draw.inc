/******************************************************************************

	cps3_draw.inc

	The renderer's drawing functions, instantiated for 32-bit palette
	indexes and 16-bit output colours. Both CPUs read the same frame
	state, draw into separate targets and share character RAM row classes.

******************************************************************************/

/* Lines sub..sub+rows-1 of a 1:1 tile, at most a strip of them, as the
   screen shows it: 'cls' has the top line's class first and 'tile' carries
   the flips (1: x, 2: y) under the character RAM offset. */
static inline void DRAW(draw_tile_rows)(DRAW_PIXEL *dst, uint32_t tile, uint32_t pal,
	uint32_t cls, int sub, int rows, int pitch)
{
	uint32_t mask = (1u << (2 * rows)) - 1;
	uint32_t ctrl = ((uint32_t)rows << 2) | (tile & 3);
	const uint8_t *row = cps3.cram + (tile & ~0xffu) +
		(((tile & 2) ? 15 - sub : sub) << 4);

	cls = (cls >> (2 * sub)) & mask;
	if (cls == (ROW_ALL_OPAQUE & mask))
		DRAW(draw_rows16_opaque)(dst, row, pal, ctrl, pitch);
	else if (cls != (ROW_ALL_BLANK & mask))
		DRAW(draw_rows16_mixed)(dst, row, pal, ctrl, pitch, cls);
}

/* fast path for 1:1 unclipped sprites (TRANSPARENCY_PEN_INDEX, w=16, h=16,
   horizontally inside 0..gfx_max_x), pre-classified in emit_tile() */
static DRAW_CODE void DRAW(draw_tile_1x1)(const draw_target_t *target,
	const draw_cmd_t *c)
{
	int sy = c->sy;
	int y0 = sy > target->y0 ? sy : target->y0;
	int y1 = sy + 15 < target->y1 ? sy + 15 : target->y1;

	DRAW(draw_tile_rows)(DEST_ROW(y0) + c->sx,
		((uint32_t)c->code << 8) | (c->flags & (CMD_FLAG_FLIPX | CMD_FLAG_FLIPY)),
		c->u.fast.palv, c->u.fast.cls, y0 - sy, y1 - y0 + 1, target->pitch);
}

/* a strip's lines of a row of tilemap tiles (strip_plan()) */
static DRAW_CODE void DRAW(draw_map_part)(const draw_target_t *target, const map_part_t *g)
{
	const map_row_t *m = g->row;
	uint32_t columns = g->columns, opaque = g->opaque;
	uint32_t ctrl = (uint32_t)g->rows << 2, sub = g->sub;
	/* the first of the lines in a tile, and in one flipped vertically */
	const uint8_t *top = cps3.cram + (sub << 4), *top_flipped = cps3.cram + ((15 - sub) << 4);
	int col = g->col, xoff = g->xoff, pitch = target->pitch;
	DRAW_PIXEL *line = DEST_ROW(g->y) - xoff;

#if DRAW_RGB
	/* the framebuffer has no margins: clip the tiles across its edges */
	if (xoff) {
		uint32_t edges = columns & (0x80000000u | (0x80000000u >> (gfx_width >> 4)));

		columns &= ~edges;
		opaque &= ~edges;
		while (edges) {
			int x = __builtin_clz(edges), c = (col + x) & 63;
			uint32_t tile = m->at[c].tile;

			edges &= ~(0x80000000u >> x);
			rgb_map_edge(line + xoff, pitch, (x << 4) - xoff,
				cps3.cram + (tile & ~0xffu), m->at[c].pal,
				(int)(tile & 1), (int)(tile & 2), (int)sub, (int)g->rows);
		}
	}
#endif
	columns &= ~opaque;
	while (opaque) {
		int x = __builtin_clz(opaque), c = (col + x) & 63;
		uint32_t tile = m->at[c].tile;

		opaque &= ~(0x80000000u >> x);
		DRAW(draw_rows16_opaque)(line + (x << 4),
			((tile & 2) ? top_flipped : top) + (tile & ~0xffu),
			m->at[c].pal, ctrl | (tile & 3), pitch);
	}
	while (columns) {
		int x = __builtin_clz(columns), c = (col + x) & 63;
		uint32_t tile = m->at[c].tile;

		columns &= ~(0x80000000u >> x);
		DRAW(draw_rows16_mixed)(line + (x << 4),
			((tile & 2) ? top_flipped : top) + (tile & ~0xffu),
			m->at[c].pal, ctrl | (tile & 3), pitch, m->cls[c] >> (2 * sub));
	}
}

static DRAW_CODE void DRAW(drawgfx_zoom)(const draw_target_t *target,
	uint32_t code, uint32_t pal, int flipx, int flipy,
	int sx, int sy, int scalex, int scaley, int alpha, int transparency)
{
	uint32_t source_base;
	int sprite_screen_height, sprite_screen_width;

	if (!scalex || !scaley)
		return;

	source_base = (code * 256) & (CPS3_CRAM_SIZE - 1);
	sprite_screen_height = (scaley * 16 + 0x8000) >> 16;
	sprite_screen_width  = (scalex * 16 + 0x8000) >> 16;

	if (sprite_screen_width && sprite_screen_height) {
		int ex = sx + sprite_screen_width;
		int ey = sy + sprite_screen_height;
		int dx, dy, x_index_base, y_index, x, y;
		const uint8_t *cram = cps3.cram;
		uint32_t cls;

		/* nothing visible: skip the setup (most tiles of a large sprite) */
		if ((ex < gfx_max_x + 1 ? ex : gfx_max_x + 1) <= (sx < 0 ? 0 : sx) ||
		    (ey < target->y1 + 1 ? ey : target->y1 + 1) <= (sy < target->y0 ? target->y0 : sy))
			return;

		cls = cram_tile_class(source_base >> 8);
		if (cls == ROW_ALL_BLANK)
			return;

		/* table lookup replaces hardware divides on MIPS (w, h <= 129) */
		dx = inv16_step(sprite_screen_width);
		dy = inv16_step(sprite_screen_height);

		if (flipx) {
			x_index_base = (sprite_screen_width - 1) * dx;
			dx = -dx;
		} else {
			x_index_base = 0;
		}
		if (flipy) {
			y_index = (sprite_screen_height - 1) * dy;
			dy = -dy;
		} else {
			y_index = 0;
		}

		if (sx < 0) {
			int pixels = 0 - sx;
			sx += pixels;
			x_index_base += pixels * dx;
		}
		if (sy < target->y0) {
			int pixels = target->y0 - sy;
			sy += pixels;
			y_index += pixels * dy;
		}
		if (ex > gfx_max_x + 1)
			ex = gfx_max_x + 1;
		if (ey > target->y1 + 1)
			ey = target->y1 + 1;

		if (ex > sx) {
			uint32_t palv = (uint32_t)pal << alpha;
			if (transparency == TRANSPARENCY_PEN_INDEX &&
			    (dx == 0x10000 || dx == -0x10000) &&
			    (dy == 0x10000 || dy == -0x10000)) {
				/* 1:1 sprite: one source texel per pixel */
				int xs = x_index_base >> 16, xstep = dx >> 16;

				if (!target->strip && ex - sx == 16 && xs == (xstep < 0 ? 15 : 0)) {
					/* unclipped horizontally: whole 16 pixel rows (full-screen path only) */
					DRAW_PIXEL *dest = DEST_ROW(sy) + sx;
					const uint8_t *tile = cram + source_base;
					int fx = xstep < 0;
					if (cls == ROW_ALL_OPAQUE) {
						uint32_t ctrl = ((uint32_t)(ey - sy) << 2) |
							(dy < 0 ? 2u : 0u) | (fx ? 1u : 0u);
						DRAW(draw_rows16_opaque)(dest, tile + ((y_index >> 16) << 4),
							palv, ctrl, target->pitch);
					} else {
						for (y = sy; y < ey; y++, dest += target->pitch) {
							int tr = y_index >> 16;
							uint32_t rc = (cls >> (2 * tr)) & 3;
							if (rc == ROW_OPAQUE)
								DRAW(draw_row16_opaque)(dest, tile + (tr << 4), palv, fx);
							else if (rc == ROW_MIXED)
								DRAW(draw_row16_mixed)(dest, tile + (tr << 4), palv, fx);
							y_index += dy;
						}
					}
					return;
				}
				for (y = sy; y < ey; y++) {
					int tr = y_index >> 16;
					uint32_t rc = (cls >> (2 * tr)) & 3;
					y_index += dy;
					if (rc == ROW_BLANK)
						continue;
					{
						const uint8_t *row = cram + source_base + (tr << 4);
						DRAW_PIXEL *dest = DEST_ROW(y);
						int xi = xs;
						if (rc == ROW_OPAQUE) {
							for (x = sx; x < ex; x++, xi += xstep)
								dest[x] = DRAW_PEN(palv | row[MEM_BE2(xi)]);
						} else {
							for (x = sx; x < ex; x++, xi += xstep) {
								uint8_t c = row[MEM_BE2(xi)];
								if (c) dest[x] = DRAW_PEN(palv | c);
							}
						}
					}
				}
			} else if (DRAW_RGB || transparency == TRANSPARENCY_PEN_INDEX) {
				/* The texel indexes stay inside the tile, 0..15: a row of
				   16 bytes at a multiple of 16, which cannot reach past
				   character RAM, so FBNeo's address mask changes nothing
				   and the BE16 byte swap stays inside the row. */
				for (y = sy; y < ey; y++) {
					int tr = y_index >> 16;
					uint32_t rc = (cls >> (2 * tr)) & 3;
					y_index += dy;
					if (rc == ROW_BLANK)
						continue;
					{
						const uint8_t *row = cram + source_base + (tr << 4);
						DRAW_PIXEL *dest = DEST_ROW(y);
						int x_index = x_index_base;
						if (rc == ROW_OPAQUE) {
							for (x = sx; x < ex; x++) {
								dest[x] = DRAW_PEN(palv | row[MEM_BE2(x_index >> 16)]);
								x_index += dx;
							}
						} else {
							for (x = sx; x < ex; x++) {
								uint8_t c = row[MEM_BE2(x_index >> 16)];
								if (c) dest[x] = DRAW_PEN(palv | c);
								x_index += dx;
							}
						}
					}
				}
			} else {
				for (y = sy; y < ey; y++) {
					int tr = y_index >> 16;
					uint32_t rc = (cls >> (2 * tr)) & 3;
					y_index += dy;
					if (rc == ROW_BLANK)
						continue;
					{
						const uint8_t *row = cram + source_base + (tr << 4);
						DRAW_PIXEL *dest = DEST_ROW(y);
						int x_index = x_index_base;
						for (x = sx; x < ex; x++) {
							uint8_t c = row[MEM_BE2(x_index >> 16)];
							if (c) {
								if (alpha == 6)
									dest[x] |= (c & 0xf) << 13;
								else
									dest[x] |= ((c & 1) << 15) | ((pal & 0x1) << 16);
							}
							x_index += dx;
						}
					}
				}
			}
		}
	}
}

/* Keep line scroll out of the ordinary tilemap loop.
   Batches consecutive lines in the same 16-line tile row that share identical
   horizontal line-scroll (most non-floor bands in sfiii3/sfiii2), avoiding
   redundant maprow + cram_class lookups and calling draw_rows16_opaque once. */
static CPS3_NOINLINE void DRAW(draw_tilemap_linescroll)(const draw_target_t *target,
	int first, int count,
	int scrolly, uint32_t base_scrollx, uint32_t mapbase, uint32_t linebase,
	int columns, int last_line)
{
	const uint8_t *spr = cps3.spr;
	const uint8_t *cram = cps3.cram;
	int rpitch = target->pitch;
	int cy0 = target->y0;
	int yy = 0;

	while (yy < count) {
		int drawline = (first + yy) & 0x3ff;
		int line, sub, max_rows, rows, sx_col, xoff, x, r;
		uint32_t line_sx, scrollx;
		const uint8_t *maprow;
		DRAW_PIXEL *dst_base;

		if (drawline > last_line) {
			yy += 0x400 - drawline;
			continue;
		}
		if (drawline < cy0) {
			yy += cy0 - drawline;
			continue;
		}
		line = (drawline + scrolly) & 0x3ff;
		sub = line & 15;
		max_rows = 16 - sub;
		if (max_rows > count - yy)
			max_rows = count - yy;
		if (max_rows > last_line + 1 - drawline)
			max_rows = last_line + 1 - drawline;
		line_sx = (spr32(spr, linebase + ((line + 16) & 0x3ff)) >> 16) & 0x3ff;
		rows = 1;
		while (rows < max_rows &&
		       ((spr32(spr, linebase + ((line + rows + 16) & 0x3ff)) >> 16) & 0x3ff) == line_sx)
			rows++;
		scrollx = base_scrollx + line_sx;
		sx_col = (int)(scrollx >> 4);
		xoff = (int)(scrollx & 15);
		maprow = spr + (((mapbase + (((line >> 4) + 1) & 63) * 64) * 4) & (CPS3_SPR_SIZE - 1));
		dst_base = DEST_ROW(drawline);

		if (rows == 1) {
			for (x = 0; x < columns; x++) {
				uint32_t col = (uint32_t)(x + sx_col) & 63u;
#if CPU_IS_LE
				const uint16_t *cell = (const uint16_t *)(maprow + (col << 2));
				uint32_t tile = (cell[0] >> 1) & (CRAM_TILES - 1);
#else
				uint32_t dat = be16_rd32(maprow, col * 4);
				uint32_t tile = ((dat & 0xfffe0000) >> 17) & (CRAM_TILES - 1);
#endif
				uint32_t cls = cram_tile_class(tile);
				uint32_t lo, rc;
				int yflip, tr;

				if (cls == ROW_ALL_BLANK)
					continue;
#if CPU_IS_LE
				lo = cell[1];
#else
				lo = dat;
#endif
				yflip = (lo & 0x0800) >> 11;
				tr = yflip ? 15 - sub : sub;
				rc = (cls >> (2 * tr)) & 3;
				if (rc == ROW_BLANK)
					continue;
				{
					uint32_t colour = (lo & 0x01ff) << ((lo & 0x0200) ? 6 : 8);
					int xflip = (lo & 0x1000) >> 12;
					const uint8_t *row = cram + (tile << 8) + (tr << 4);
#if DRAW_RGB
					int sx = (x << 4) - xoff;
					if (sx < 0 || sx + 16 > gfx_width) {
						rgb_map_edge(dst_base, rpitch, sx, row, colour, xflip, 0, 0, 1);
						continue;
					}
#endif
					if (rc == ROW_OPAQUE)
						DRAW(draw_row16_opaque)(dst_base + ((x << 4) - xoff), row, colour, xflip);
					else
						DRAW(draw_row16_mixed)(dst_base + ((x << 4) - xoff), row, colour, xflip);
				}
			}
		} else {
			for (x = 0; x < columns; x++) {
				uint32_t col = (uint32_t)(x + sx_col) & 63u;
#if CPU_IS_LE
				const uint16_t *cell = (const uint16_t *)(maprow + (col << 2));
				uint32_t tile = (cell[0] >> 1) & (CRAM_TILES - 1);
#else
				uint32_t dat = be16_rd32(maprow, col * 4);
				uint32_t tile = ((dat & 0xfffe0000) >> 17) & (CRAM_TILES - 1);
#endif
				uint32_t cls = cram_tile_class(tile);
				uint32_t lo, colour;
				int yflip, xflip;
				DRAW_PIXEL *dst;
				const uint8_t *tbase;

				if (cls == ROW_ALL_BLANK)
					continue;
#if CPU_IS_LE
				lo = cell[1];
#else
				lo = dat;
#endif
				colour = (lo & 0x01ff) << ((lo & 0x0200) ? 6 : 8);
				yflip = (lo & 0x0800) >> 11;
				xflip = (lo & 0x1000) >> 12;
				tbase = cram + (tile << 8);
#if DRAW_RGB
				int sx = (x << 4) - xoff;
				if (sx < 0 || sx + 16 > gfx_width) {
					rgb_map_edge(dst_base, rpitch, sx, tbase, colour, xflip, yflip, sub, rows);
					continue;
				}
#endif
				dst = dst_base + ((x << 4) - xoff);

				if (cls == ROW_ALL_OPAQUE) {
					uint32_t ctrl = ((uint32_t)rows << 2) |
						(yflip ? 2u : 0u) | (xflip ? 1u : 0u);
					const uint8_t *row = tbase + ((yflip ? 15 - sub : sub) << 4);
					DRAW(draw_rows16_opaque)(dst, row, colour, ctrl, rpitch);
				} else {
					for (r = 0; r < rows; r++, dst += rpitch) {
						int s = sub + r, tr = yflip ? 15 - s : s;
						uint32_t rc = (cls >> (2 * tr)) & 3;
						if (rc == ROW_OPAQUE)
							DRAW(draw_row16_opaque)(dst, tbase + (tr << 4), colour, xflip);
						else if (rc == ROW_MIXED)
							DRAW(draw_row16_mixed)(dst, tbase + (tr << 4), colour, xflip);
					}
				}
			}
		}
		yy += rows;
	}
}

/* lines first, first+1, ... first+count-1 (mod 1024) of a tilemap, as the
   sprite list's tilemap entries request them. Every line and every tile
   column is written at most once, so drawing tile by tile instead of line
   by line gives the same result while decoding each tile once per block. */
static CPS3_NOINLINE void DRAW(draw_tilemap)(const draw_target_t *target,
	int first, int count, const uint16_t *vregs, int tilemapnum)
{
	uint32_t regs0 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 0);
	uint32_t regs1 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 1);
	uint32_t regs2 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 2);
	/* FBNeo draws one line below the screen; nothing ever reads it */
	int last_line = target->strip ? target->y1 : gfx_max_y + 1;
	int scrolly, columns, yy;
	uint32_t mapbase, base_scrollx;

	if (!(regs1 & 0x00008000))
		return;

	scrolly = ((regs0 & 0x0000ffff) >> 0) + 4;
	base_scrollx = (regs0 & 0xffff0000) >> 16;
	mapbase = ((regs2 & 0x007f0000) >> 16) << 10;
	columns = (gfx_max_x / 16) + 2;

	if (__builtin_expect((regs1 & 0x00004000) != 0, 0)) {
		uint32_t linebase = ((regs2 & 0x7f000000) >> 24) << 10;
		DRAW(draw_tilemap_linescroll)(target, first, count, scrolly, base_scrollx,
			mapbase, linebase, columns, last_line);
		return;
	}

	{
		const uint8_t *spr = cps3.spr;
		const uint8_t *cram = cps3.cram;
		int rpitch = target->pitch;
		int cy0 = target->y0;
		int sx_col = (int)(base_scrollx >> 4);
		int xoff = (int)(base_scrollx & 15);

		yy = 0;
		while (yy < count) {
			int drawline = (first + yy) & 0x3ff;
			int line, sub, rows, x, r;
			const uint8_t *maprow;
			DRAW_PIXEL *dst_base;

			if (drawline > last_line) {
				/* skip to the next visible line (the range may wrap to 0) */
				yy += 0x400 - drawline;
				continue;
			}
			if (drawline < cy0) {
				yy += cy0 - drawline;
				continue;
			}
			/* lines drawline.. that share one row of tiles */
			line = (drawline + scrolly) & 0x3ff;
			sub = line & 15;
			rows = 16 - sub;
			if (rows > count - yy)
				rows = count - yy;
			if (rows > last_line + 1 - drawline)
				rows = last_line + 1 - drawline;
			maprow = spr + (((mapbase + (((line >> 4) + 1) & 63) * 64) * 4) & (CPS3_SPR_SIZE - 1));
			dst_base = DEST_ROW(drawline);

			for (x = 0; x < columns; x++) {
				uint32_t col = (uint32_t)(x + sx_col) & 63u;
#if CPU_IS_LE
				const uint16_t *cell = (const uint16_t *)(maprow + (col << 2));
				uint32_t tile = (cell[0] >> 1) & (CRAM_TILES - 1);
#else
				uint32_t dat = be16_rd32(maprow, col * 4);
				uint32_t tile = ((dat & 0xfffe0000) >> 17) & (CRAM_TILES - 1);
#endif
				uint32_t cls = cram_tile_class(tile);
				uint32_t lo, colour;
				int yflip, xflip;
				DRAW_PIXEL *dst;
				const uint8_t *tbase;

				if (cls == ROW_ALL_BLANK)
					continue;
#if CPU_IS_LE
				lo = cell[1];
#else
				lo = dat;
#endif
				colour = (lo & 0x01ff) << ((lo & 0x0200) ? 6 : 8);
				yflip = (lo & 0x0800) >> 11;
				xflip = (lo & 0x1000) >> 12;
				tbase = cram + (tile << 8);
#if DRAW_RGB
				int sx = (x << 4) - xoff;
				if (sx < 0 || sx + 16 > gfx_width) {
					rgb_map_edge(dst_base, rpitch, sx, tbase, colour, xflip, yflip, sub, rows);
					continue;
				}
#endif
				dst = dst_base + ((x << 4) - xoff);

				if (cls == ROW_ALL_OPAQUE) {
					uint32_t ctrl = ((uint32_t)rows << 2) |
						(yflip ? 2u : 0u) | (xflip ? 1u : 0u);
					const uint8_t *row = tbase + ((yflip ? 15 - sub : sub) << 4);
					DRAW(draw_rows16_opaque)(dst, row, colour, ctrl, rpitch);
				} else {
					for (r = 0; r < rows; r++, dst += rpitch) {
						int s = sub + r, tr = yflip ? 15 - s : s;
						uint32_t rc = (cls >> (2 * tr)) & 3;
						if (rc == ROW_OPAQUE)
							DRAW(draw_row16_opaque)(dst, tbase + (tr << 4), colour, xflip);
						else if (rc == ROW_MIXED)
							DRAW(draw_row16_mixed)(dst, tbase + (tr << 4), colour, xflip);
					}
				}
			}
			yy += rows;
		}
	}
}

/* the text layer's cells (text_record()) over the lines target->y0..target->y1,
   which lie in one row of cells, drawn after everything else as
   drawgfx_ss() draws them: pen 0 is clear. Kept out of line to limit the
   size of the strip loop on PSP. */
static DRAW_NOINLINE void DRAW(draw_text)(const draw_target_t *target)
{
	int first = target->y0 & 7, lines = target->y1 - target->y0 + 1, pitch = target->pitch;
	const text_cell_t *c = &text_cells[text_row_start[target->y0 >> 3]];
	const text_cell_t *end = &text_cells[text_row_start[(target->y0 >> 3) + 1]];
	DRAW_PIXEL *line = DEST_ROW(target->y0);
	const uint8_t *ss = cps3.ss;

/* pixel x from pen n of text_pens() */
#if DRAW_RGB
#define TEXT_PIXEL(n, x) do { \
		uint32_t pen_ = (pens >> (4 * (n))) & 15; \
		if (pen_) { \
			p = rgb_text_addr(p, pen_); \
			dst[x] = *(const uint16_t *)p; \
		} \
	} while (0)
#else
#define TEXT_PIXEL(n, x) do { \
		uint32_t pen_ = (pens >> (4 * (n))) & 15; \
		if (pen_) dst[x] = p | pen_; \
	} while (0)
#endif
	for (; c < end; c++) {
		uint32_t flip = c->flip;
		const uint8_t *row = ss + (uint32_t)c->code * 64 + ((flip & 2) ? 7 - first : first) * 8;
		int step = (flip & 2) ? -8 : 8, n = lines;
		DRAW_PIXEL *dst = line + c->x;
#if DRAW_RGB
		uintptr_t p = (uintptr_t)(cps3.pal_conv + ((uint32_t)c->pal << 4));
#else
		uint32_t p = (uint32_t)c->pal << 4;
#endif

		do {
			uint32_t pens = text_pens(row);

			row += step;
			if (pens) {
				if (flip & 1) {
					TEXT_PIXEL(0, 7); TEXT_PIXEL(1, 6); TEXT_PIXEL(2, 3); TEXT_PIXEL(3, 2);
					TEXT_PIXEL(4, 5); TEXT_PIXEL(5, 4); TEXT_PIXEL(6, 1); TEXT_PIXEL(7, 0);
				} else {
					TEXT_PIXEL(0, 0); TEXT_PIXEL(1, 1); TEXT_PIXEL(2, 4); TEXT_PIXEL(3, 5);
					TEXT_PIXEL(4, 2); TEXT_PIXEL(5, 3); TEXT_PIXEL(6, 6); TEXT_PIXEL(7, 7);
				}
			}
			dst += pitch;
		} while (--n);
	}
#undef TEXT_PIXEL
}

static DRAW_NOINLINE void DRAW(draw_tile_zoom)(const draw_target_t *target, const draw_cmd_t *c)
{
	DRAW(drawgfx_zoom)(target, c->code, c->pal,
		c->flags & CMD_FLAG_FLIPX, c->flags & CMD_FLAG_FLIPY,
		c->sx, c->sy, c->u.zoom.scalex, c->u.zoom.scaley,
		(c->flags & CMD_FLAG_ALPHA6) ? 6 : 8,
		(c->flags & CMD_FLAG_BLEND) ? TRANSPARENCY_PEN_INDEX_BLEND : TRANSPARENCY_PEN_INDEX);
}

/* The commands of a strip or band, all of them in list order: zoomed
   frames, and those too full for strip_plan(). Only the main CPU passes a
   timer. The worker never calls the clock or updates the profiling
   counters. */
static CPS3_NOINLINE void DRAW(draw_strip)(const draw_target_t *target, uint64_t *tm)
{
	const uint16_t *items = bucket_items;
	const draw_cmd_t *cmd_base = cmds;
	int band = target->y0 >> BAND_SHIFT;
	int s0 = target->y0 >> strip_shift, s1 = target->y1 >> strip_shift;
	uint32_t k, k_end = bucket_start[band + 1];

	for (k = bucket_start[band]; k < k_end; k++) {
		const draw_cmd_t *c = &cmd_base[items[k]];

		if (c->s0 > s1 || c->s1 < s0)
			continue;
		if (c->kind == CMD_TILE_1X1) {
			DRAW(draw_tile_1x1)(target, c);
		} else if (c->kind == CMD_TILEMAP) {
			uint64_t u0 = tm && cps3_profile_clock ? cps3_profile_clock() : 0;
			DRAW(draw_tilemap)(target, c->sx, c->sy, cps3.vreg, c->code);
			if (tm && cps3_profile_clock)
				*tm += cps3_profile_clock() - u0;
		} else {
			DRAW(draw_tile_zoom)(target, c);
		}
	}
}

/* the 'n' draws strip_plan() left, from the back to the front */
static DRAW_CODE void DRAW(draw_plan)(const draw_target_t *target, const strip_state_t *st,
	int n, uint64_t *tm)
{
	while (n-- > 0) {
		uintptr_t item = st->plan[n];

		if (item & 1) {
			uint64_t u0 = tm && cps3_profile_clock ? cps3_profile_clock() : 0;
			DRAW(draw_map_part)(target, (const map_part_t *)(item - 1));
			if (tm && cps3_profile_clock)
				*tm += cps3_profile_clock() - u0;
		} else if (((const draw_cmd_t *)item)->kind == CMD_TILE_1X1) {
			DRAW(draw_tile_1x1)(target, (const draw_cmd_t *)item);
		} else {
			DRAW(draw_tile_zoom)(target, (const draw_cmd_t *)item);
		}
	}
}

/* the strip's part of the text layer, over everything else */
static inline void DRAW(draw_strip_text)(const draw_target_t *target, uint64_t *tm)
{
	if (text_in_strips &&
	    text_row_start[target->y0 >> 3] != text_row_start[(target->y0 >> 3) + 1]) {
		uint64_t u0 = tm && cps3_profile_clock ? cps3_profile_clock() : 0;
		DRAW(draw_text)(target);
		if (tm && cps3_profile_clock)
			text_strip_us += cps3_profile_clock() - u0;
	}
}
