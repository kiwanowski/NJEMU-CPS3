/******************************************************************************

	cps3_draw.inc

	The renderer's drawing functions, included twice by cps3_video.c: as the
	main CPU runs them, and as the second processor runs them for variant S
	(cps3_set_resolve_variant()), where DRAW() renames them and the state
	they draw with (row_base, row_origin, row_pitch, clip_y0, clip_y1,
	strip_mode) is the second processor's own. They read the frame's other
	state (gfx_max_x, gfx_max_y, character RAM, sprite RAM) and write only
	through DEST_ROW() and the row classes of character RAM.

******************************************************************************/

/* one line of a 16x16 tilemap tile */
static void DRAW(drawgfx_tile_line)(uint32_t code, uint32_t pal, int flipx, int flipy,
	int x, int y, int drawline)
{
	uint32_t base = (code * 256 + 16 * (flipy ? (15 - (drawline - y)) : (drawline - y))) & (CPS3_CRAM_SIZE - 1);

	draw_row16(DEST_ROW(drawline) + x, cps3.cram + base, pal, flipx);
}

static void DRAW(drawgfx_zoom)(uint32_t code, uint32_t pal, int flipx, int flipy,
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

		/* nothing visible: skip the setup (most tiles of a large sprite) */
		if ((ex < gfx_max_x + 1 ? ex : gfx_max_x + 1) <= (sx < 0 ? 0 : sx) ||
		    (ey < clip_y1 + 1 ? ey : clip_y1 + 1) <= (sy < clip_y0 ? clip_y0 : sy))
			return;
		/* 16 texels over 16 pixels is by far the common case */
		dx = sprite_screen_width == 16 ? 0x10000 : (16 << 16) / sprite_screen_width;
		dy = sprite_screen_height == 16 ? 0x10000 : (16 << 16) / sprite_screen_height;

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
		if (sy < clip_y0) {
			int pixels = clip_y0 - sy;
			sy += pixels;
			y_index += pixels * dy;
		}
		if (ex > gfx_max_x + 1)
			ex = gfx_max_x + 1;
		if (ey > clip_y1 + 1)
			ey = clip_y1 + 1;

		if (ex > sx) {
			uint32_t palv = (uint32_t)pal << alpha;
			if (transparency == TRANSPARENCY_PEN_INDEX &&
			    (dx == 0x10000 || dx == -0x10000) && (dy == 0x10000 || dy == -0x10000)) {
				/* 1:1 scale: one source texel per pixel */
				int xs = x_index_base >> 16, xstep = dx >> 16;

				if (ex - sx == 16 && xs == (xstep < 0 ? 15 : 0)) {
					/* unclipped horizontally: whole 16 pixel rows */
					uint32_t *dest = DEST_ROW(sy) + sx;
					const uint8_t *tile = cram + source_base;
					uint32_t cls = cram_tile_class(source_base >> 8);
					for (y = sy; y < ey; y++, dest += row_pitch) {
						int tr = y_index >> 16;
						draw_row16_class(dest, tile + tr * 16, palv, xstep < 0, (cls >> (2 * tr)) & 3);
						y_index += dy;
					}
					return;
				}
				for (y = sy; y < ey; y++) {
					const uint8_t *row = cram + source_base + (y_index >> 16) * 16;
					const uint32_t *w = (const uint32_t *)row;
					uint32_t *dest = DEST_ROW(y);
					int xi = xs;
					y_index += dy;
					if (!(w[0] | w[1] | w[2] | w[3]))
						continue;
					for (x = sx; x < ex; x++, xi += xstep) {
						uint8_t c = row[MEM_BE2(xi)];
						if (c) dest[x] = palv | c;
					}
				}
			} else if (transparency == TRANSPARENCY_PEN_INDEX) {
				/* The texel indexes stay inside the tile, 0..15: a row of
				   16 bytes at a multiple of 16, which cannot reach past
				   character RAM, so FBNeo's address mask changes nothing
				   and the BE16 byte swap stays inside the row. */
				for (y = sy; y < ey; y++) {
					const uint8_t *row = cram + source_base + (y_index >> 16) * 16;
					uint32_t *dest = DEST_ROW(y);
					int x_index = x_index_base;
					for (x = sx; x < ex; x++) {
						uint8_t c = row[MEM_BE2(x_index >> 16)];
						if (c) dest[x] = palv | c;
						x_index += dx;
					}
					y_index += dy;
				}
			} else {
				for (y = sy; y < ey; y++) {
					const uint8_t *row = cram + source_base + (y_index >> 16) * 16;
					uint32_t *dest = DEST_ROW(y);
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
					y_index += dy;
				}
			}
		}
	}
}

static void DRAW(draw_tilemapsprite_line)(int drawline, const uint16_t *vregs, int tilemapnum)
{
	uint32_t regs0 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 0);
	uint32_t regs1 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 1);
	uint32_t regs2 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 2);
	int scrolly = ((regs0 & 0x0000ffff) >> 0) + 4;
	int line = (drawline + scrolly) & 0x3ff;
	uint32_t mapbase, linebase;
	int linescroll_enable, scrollx, tileline, tilesubline, x;

	if (!(regs1 & 0x00008000))
		return;

	mapbase  = ((regs2 & 0x007f0000) >> 16) << 10;
	linebase = ((regs2 & 0x7f000000) >> 24) << 10;
	linescroll_enable = (regs1 & 0x00004000);
	tileline = (line / 16) + 1;
	tilesubline = line % 16;

	scrollx = (regs0 & 0xffff0000) >> 16;
	if (linescroll_enable)
		scrollx += (spr32(cps3.spr, linebase + ((line + 16) & 0x3ff)) >> 16) & 0x3ff;

	if (drawline > gfx_max_y + 4)
		return;

	for (x = 0; x < (gfx_max_x / 16) + 2; x++) {
		uint32_t dat = spr32(cps3.spr, mapbase + ((tileline & 63) * 64) + ((x + scrollx / 16) & 63));
		uint32_t tileno = (dat & 0xfffe0000) >> 17;
		uint32_t colour = (dat & 0x000001ff) >> 0;
		int bpp   = (dat & 0x00000200) >> 9;
		int yflip = (dat & 0x00000800) >> 11;
		int xflip = (dat & 0x00001000) >> 12;

		colour <<= bpp ? 6 : 8;
		DRAW(drawgfx_tile_line)(tileno, colour, xflip, yflip, (x * 16) - scrollx % 16,
			drawline - tilesubline, drawline);
	}
}

/* lines first, first+1, ... first+count-1 (mod 1024) of a tilemap, as the
   sprite list's tilemap entries request them. Every line and every tile
   column is written at most once, so drawing tile by tile instead of line
   by line gives the same result while decoding each tile once per block. */
static void DRAW(draw_tilemap)(int first, int count, const uint16_t *vregs, int tilemapnum)
{
	uint32_t regs0 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 0);
	uint32_t regs1 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 1);
	uint32_t regs2 = cps3_vreg32(vregs, 8 + tilemapnum * 4 + 2);
	/* FBNeo draws one line below the screen; nothing ever reads it */
	int last_line = strip_mode ? clip_y1 : gfx_max_y + 1;
	int scrolly, scrollx, columns, xoff, yy;
	uint32_t mapbase;

	if (!(regs1 & 0x00008000))
		return;

	if (regs1 & 0x00004000) {
		/* line scroll: every line has its own horizontal offset */
		for (yy = 0; yy < count; yy++) {
			int drawline = (first + yy) & 0x3ff;
			if (drawline >= clip_y0 && drawline <= last_line)
				DRAW(draw_tilemapsprite_line)(drawline, vregs, tilemapnum);
		}
		return;
	}

	scrolly = ((regs0 & 0x0000ffff) >> 0) + 4;
	scrollx = (regs0 & 0xffff0000) >> 16;
	mapbase = ((regs2 & 0x007f0000) >> 16) << 10;
	columns = (gfx_max_x / 16) + 2;
	xoff = scrollx % 16;

	yy = 0;
	while (yy < count) {
		int drawline = (first + yy) & 0x3ff;
		int line, sub, rows, x, r;
		const uint8_t *maprow;

		if (drawline > last_line) {
			/* skip to the next visible line (the range may wrap to 0) */
			int skip = 0x400 - drawline;
			yy += skip;
			continue;
		}
		if (drawline < clip_y0) {
			yy += clip_y0 - drawline;
			continue;
		}
		/* lines drawline.. that share one row of tiles */
		line = (drawline + scrolly) & 0x3ff;
		sub = line % 16;
		rows = 16 - sub;
		if (rows > count - yy)
			rows = count - yy;
		if (rows > last_line + 1 - drawline)
			rows = last_line + 1 - drawline;
		maprow = cps3.spr + (((mapbase + (((line / 16) + 1) & 63) * 64) * 4) & (CPS3_SPR_SIZE - 1));

		for (x = 0; x < columns; x++) {
			uint32_t dat = be16_rd32(maprow, ((x + scrollx / 16) & 63) * 4);
			uint32_t tileno = (dat & 0xfffe0000) >> 17;
			uint32_t colour = (dat & 0x000001ff) >> 0;
			int bpp   = (dat & 0x00000200) >> 9;
			int yflip = (dat & 0x00000800) >> 11;
			int xflip = (dat & 0x00001000) >> 12;
			uint32_t *dst = DEST_ROW(drawline) + x * 16 - xoff;
			uint32_t tile = tileno & (CRAM_TILES - 1);
			const uint8_t *tbase = cps3.cram + (tile << 8);
			uint32_t cls = cram_tile_class(tile);

			colour <<= bpp ? 6 : 8;
			for (r = 0; r < rows; r++, dst += row_pitch) {
				int s = sub + r, tr = yflip ? 15 - s : s;
				draw_row16_class(dst, tbase + tr * 16, colour, xflip, (cls >> (2 * tr)) & 3);
			}
		}
		yy += rows;
	}
}

/* the text layer's cells (text_record()) over the lines clip_y0..clip_y1,
   drawn after everything else as drawgfx_ss() draws them: rows of 8 4-bit
   pixels in logical bytes 1, 3, 5 and 7, low nibble first, pen 0 clear */
static void DRAW(draw_text)(void)
{
	int r, r1 = clip_y1 >> 3;

	for (r = clip_y0 >> 3; r <= r1; r++) {
		int l0 = r * 8 > clip_y0 ? r * 8 : clip_y0;
		int l1 = r * 8 + 7 < clip_y1 ? r * 8 + 7 : clip_y1;
		uint32_t k;

		for (k = text_row_start[r]; k < text_row_start[r + 1]; k++) {
			const text_cell_t *c = &text_cells[k];
			const uint8_t *src = cps3.ss + (uint32_t)c->code * 64;
			uint32_t base = (uint32_t)c->pal << 4;
			int l;

			for (l = l0; l <= l1; l++) {
				int i = (c->flip & 2) ? 7 - (l - r * 8) : l - r * 8;
				const uint8_t *row = src + i * 8;
				uint32_t *dst = DEST_ROW(l) + c->x;
				uint8_t px[8];
				int b;

				if (!(row[MEM_BE2(1)] | row[MEM_BE2(3)] | row[MEM_BE2(5)] | row[MEM_BE2(7)]))
					continue;
				px[0] = row[MEM_BE2(1)] & 0xf; px[1] = row[MEM_BE2(1)] >> 4;
				px[2] = row[MEM_BE2(3)] & 0xf; px[3] = row[MEM_BE2(3)] >> 4;
				px[4] = row[MEM_BE2(5)] & 0xf; px[5] = row[MEM_BE2(5)] >> 4;
				px[6] = row[MEM_BE2(7)] & 0xf; px[7] = row[MEM_BE2(7)] >> 4;
				if (c->flip & 1) {
					for (b = 0; b < 8; b++)
						if (px[b]) dst[7 - b] = base | px[b];
				} else {
					for (b = 0; b < 8; b++)
						if (px[b]) dst[b] = base | px[b];
				}
			}
		}
	}
}
