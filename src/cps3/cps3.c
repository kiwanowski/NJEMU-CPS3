/******************************************************************************

	cps3.c

	Capcom CPS-3 machine core: memory map, decryption, DMA engines, EEPROM,
	flash, interrupts and frame scheduling.

	Ported from FinalBurn Neo src/burn/drv/cps3/cps3run.cpp (OopsWare,
	MetalliC, barbudreadmon, iq_132 et al.) and the MAME CPS-3 driver
	(David Haywood, Andreas Naive, Tomasz Slanina, ElSemi, Philip Bennett).

******************************************************************************/

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu/sh2/compiler.h"
#include "cps3/cps3_cache.h"
#include "cps3/cps3_int.h"

/* with gcc the recompiler keeps SH-2 SR (and the cycle counter) in a host
   register; memory handlers access it through DRC_SAVE_SR/DRC_RESTORE_SR */
DRC_DECLARE_SR;

SH2 sh2s[2];
static struct sh2_drc_mem sh2_drc_mem_storage;
struct sh2_drc_mem *sh2_drc_mem = &sh2_drc_mem_storage;

cps3_state_t cps3;
uint16_t cps3_input[4];
uint8_t cps3_region;
cps3_stats_t cps3_stats;
int cps3_log_level = 0;

/* one entry per 8 MB of the SH-2's address space */
#define RMAP_ENTRIES (1u << (32 - SH2_READ_SHIFT))
#define WMAP_ENTRIES (1u << (32 - SH2_WRITE_SHIFT))
static sh2_memmap rmap8[RMAP_ENTRIES], rmap16[RMAP_ENTRIES], rmap32[RMAP_ENTRIES];
static void *wmap8[WMAP_ENTRIES], *wmap16[WMAP_ENTRIES], *wmap32[WMAP_ENTRIES];

/* interpreter speed hack (FBNeo "speedup" read) */
static uint32_t speedup_addr = 0xffffffff;
static uint32_t speedup_pc;

/* recompiler speed hack: the same check, from a hook before the load */
u32 sh2_host_hook_pc;
int sh2_host_hook_reg;
static uint32_t hook_ram_addr;
static uint32_t hook_load_pc;      /* the idle loop's load instruction */

/* direct (unchecked) program flash reads: required for recompiler speed */
static int prg_read_direct;
/* "special" sets (SFIII 2nd Impact) execute the decrypted program but read
   data from the flash as stored; the stored value is recomputed from the
   decrypted copy instead of keeping a second 16 MB image */
static int prg_split;

/* SFIII 2nd Impact's program flash has two erased stretches, 4.7 MB of its
   16 MB. Its data reads go through the handlers anyway (prg_split), so
   only the 64 KB pages that hold something are kept, packed in address
   order in cps3.prg (prg_pack()); prg_page[] points at each kept page,
   NULL where the flash is erased and not kept (a word stored there is
   0xffffffff). The first erased page after a run of pages that hold data
   is kept as well: the recompiler reads a block's code through one base
   pointer and may read past the code it translates. An erased page that
   is written, or whose code is fetched, is made real (prg_page_real()). */
#define PRG_PAGE_SHIFT 16
#define PRG_PAGE_SIZE  (1u << PRG_PAGE_SHIFT)
#define PRG_PAGES      (CPS3_PRG_SIZE >> PRG_PAGE_SHIFT)
static int prg_packed;
static uint8_t *prg_page[PRG_PAGES];
static uint8_t prg_page_own[PRG_PAGES];   /* made real later, a block of its own */

/* cps3.cram's block: character RAM starts on a cache line, as the character
   DMAs shared with the second processor need (split_plan() divides its
   offsets into lines); malloc() on the PSP aligns only to 8 bytes */
static void *cram_alloc;
static void *spr_alloc;
static void *sprlist_alloc;
static void *pal_conv_alloc;

/* Direct-mapped cache of encrypted (stored) program-ROM data words for
   split code/data games (sfiii2). Avoids recomputing crypt_mask_inline()
   on sequential byte/halfword reads and repeated table lookups. */
#define PRG_STORED_CACHE_SIZE 256
static struct {
	uint32_t offs;
	uint32_t val;
} prg_stored_cache[PRG_STORED_CACHE_SIZE];

static void prg_stored_cache_clear(void)
{
	uint32_t i;
	for (i = 0; i < PRG_STORED_CACHE_SIZE; i++)
		prg_stored_cache[i].offs = 0xffffffffu;
}

void sh2_host_log(int mask, const char *fmt, ...)
{
	va_list ap;

	if (!(mask & (EL_STATUS | EL_ANOMALY)) && cps3_log_level < 2)
		return;
	if (cps3_log_level < 1 && !(mask & EL_STATUS))
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

/* debug log; sh2_host_log() is not format-checked, so 32-bit values print
   with %x on hosts where uint32_t is unsigned long (PSP newlib) */
#define LOG(...) do { if (cps3_log_level >= 2) sh2_host_log(EL_32X, __VA_ARGS__); } while (0)

/******************************************************************************
	Decryption (Andreas Naive)
******************************************************************************/

static inline uint16_t rotate_left(uint16_t value, int n)
{
	return (uint16_t)((value << n) | (value >> (16 - n)));
}

static inline uint16_t rotxor(uint16_t val, uint16_t x)
{
	uint16_t res;
	res = val + rotate_left(val, 2);
	res = rotate_left(res, 4) ^ (res & (val ^ x));
	return res;
}

static inline uint32_t crypt_mask_inline(uint32_t address, uint32_t key1, uint32_t key2)
{
	uint16_t val;
	address ^= key1;
	val = (address & 0xffff) ^ 0xffff;
	val = rotxor(val, key2 & 0xffff);
	val ^= (address >> 16) ^ 0xffff;
	val = rotxor(val, key2 >> 16);
	val ^= (address & 0xffff) ^ (key2 & 0xffff);
	return val | ((uint32_t)val << 16);
}

uint32_t cps3_crypt_mask(uint32_t address, uint32_t key1, uint32_t key2)
{
	return crypt_mask_inline(address, key1, key2);
}

/* convert big-endian bytes to the BE16 layout (in place) */
static void bytes_to_be16(uint8_t *p, uint32_t size)
{
#if CPU_IS_LE
	uint32_t i;
	for (i = 0; i < size; i += 2) {
		uint8_t t = p[i];
		p[i] = p[i + 1];
		p[i + 1] = t;
	}
#else
	(void)p; (void)size;
#endif
}

/* XOR a 32-bit value into BE16 memory */
static inline void be16_xor32(uint8_t *base, uint32_t off, uint32_t mask)
{
	uint16_t *p = (uint16_t *)(base + off);
	p[0] ^= (uint16_t)(mask >> 16);
	p[1] ^= (uint16_t)mask;
}

static void decrypt_bios(void)
{
	uint32_t i;
	const cps3_game_t *g = cps3.game;

	for (i = 0; i < 0x20000; i += 4) {
		/* don't decrypt the FLASH commands transferred by SH-2 DMA */
		if (i < 0x1ff00 || i > 0x1ff6b)
			be16_xor32(cps3.bios, i, cps3_crypt_mask(i, g->key1, g->key2));
	}
}

static void decrypt_game(void)
{
	uint32_t i, pg;
	const cps3_game_t *g = cps3.game;

	if (prg_packed) {
		for (pg = 0; pg < PRG_PAGES; pg++) {
			if (!prg_page[pg])
				continue;
			for (i = 0; i < PRG_PAGE_SIZE; i += 4)
				be16_xor32(prg_page[pg], i, cps3_crypt_mask((pg << PRG_PAGE_SHIFT) + i + 0x06000000,
					g->key1, g->key2));
		}
		return;
	}
	for (i = 0; i < cps3.prg_size; i += 4)
		be16_xor32(cps3.prg, i, cps3_crypt_mask(i + 0x06000000, g->key1, g->key2));
}

/* keeps only the program pages that hold something (see prg_page[]), once
   loaded and before decryption; the memory given back goes to the flash
   page pool (cps3_flash_grow()) */
static void prg_pack(void)
{
	uint8_t erased[PRG_PAGES], keep[PRG_PAGES];
	uint32_t pg, n = 0;
	uint8_t *p;

	prg_packed = 0;
	if (!prg_split || cps3.prg_size != CPS3_PRG_SIZE)
		return;
	for (pg = 0; pg < PRG_PAGES; pg++) {
		const uint32_t *w = (const uint32_t *)(cps3.prg + (pg << PRG_PAGE_SHIFT));
		uint32_t i, all = 0xffffffffu;

		for (i = 0; i < PRG_PAGE_SIZE / 4; i++)
			all &= w[i];
		erased[pg] = all == 0xffffffffu;
	}
	for (pg = 0; pg < PRG_PAGES; pg++) {
		keep[pg] = !erased[pg] || (pg && !erased[pg - 1]);
		n += keep[pg];
	}
	if (n == PRG_PAGES)
		return;
	n = 0;
	for (pg = 0; pg < PRG_PAGES; pg++) {
		if (!keep[pg])
			continue;
		if (n != pg)
			memmove(cps3.prg + (n << PRG_PAGE_SHIFT), cps3.prg + (pg << PRG_PAGE_SHIFT), PRG_PAGE_SIZE);
		n++;
	}
	p = realloc(cps3.prg, (size_t)n << PRG_PAGE_SHIFT);
	if (p)
		cps3.prg = p;
	cps3.prg_held = n << PRG_PAGE_SHIFT;
	n = 0;
	for (pg = 0; pg < PRG_PAGES; pg++)
		prg_page[pg] = keep[pg] ? cps3.prg + ((n++) << PRG_PAGE_SHIFT) : NULL;
	prg_packed = 1;
}

/******************************************************************************
	AMD/Fujitsu 29F016 flash (main program SIMMs)
******************************************************************************/

enum {
	FM_NORMAL, FM_READID, FM_READSTATUS, FM_WRITEPART1, FM_CLEARPART1,
	FM_SETMASTER, FM_READAMDID1, FM_READAMDID2, FM_READAMDID3, FM_ERASEAMD1,
	FM_ERASEAMD2, FM_ERASEAMD3, FM_ERASEAMD4, FM_BYTEPROGRAM
};

static void flash_init(cps3_flash_chip_t *chip)
{
	memset(chip, 0, sizeof(*chip));
	chip->status = 0x80;
	chip->flash_mode = FM_NORMAL;
}

static uint32_t flash_read(cps3_flash_chip_t *chip, uint32_t addr)
{
	switch (chip->flash_mode) {
	case FM_READAMDID3:
	case FM_READID:
		switch (addr & 0x7fffff) {
		case 0: return 0x04040404;
		case 4: return 0xadadadad;
		case 8: return 0x00000000;
		}
		return 0;
	case FM_ERASEAMD4:
		chip->status ^= (1 << 6) | (1 << 2);
		/* fall through */
	case FM_READSTATUS:
		return (chip->status << 0) | (chip->status << 8) | (chip->status << 16) | (chip->status << 24);
	case FM_NORMAL:
	default:
		return 0;
	}
}

static void flash_write(cps3_flash_chip_t *chip, uint32_t addr, uint32_t data)
{
	switch (chip->flash_mode) {
	case FM_NORMAL:
	case FM_READSTATUS:
	case FM_READID:
	case FM_READAMDID3:
		switch (data & 0xff) {
		case 0xf0:
		case 0xff: chip->flash_mode = FM_NORMAL; break;
		case 0x90: chip->flash_mode = FM_READID; break;
		case 0x40:
		case 0x10: chip->flash_mode = FM_WRITEPART1; break;
		case 0x50: chip->status = 0x80; chip->flash_mode = FM_READSTATUS; break;
		case 0x20: chip->flash_mode = FM_CLEARPART1; break;
		case 0x60: chip->flash_mode = FM_SETMASTER; break;
		case 0x70: chip->flash_mode = FM_READSTATUS; break;
		case 0xaa:
			if ((addr & 0xffff) == (0x555 << 2))
				chip->flash_mode = FM_READAMDID1;
			break;
		default:
			break;
		}
		break;
	case FM_READAMDID1:
		if ((addr & 0xffff) == (0x2aa << 2) && (data & 0xff) == 0x55)
			chip->flash_mode = FM_READAMDID2;
		else
			chip->flash_mode = FM_NORMAL;
		break;
	case FM_READAMDID2:
		if ((addr & 0xffff) == (0x555 << 2) && (data & 0xff) == 0x90)
			chip->flash_mode = FM_READAMDID3;
		else if ((addr & 0xffff) == (0x555 << 2) && (data & 0xff) == 0x80)
			chip->flash_mode = FM_ERASEAMD1;
		else if ((addr & 0xffff) == (0x555 << 2) && (data & 0xff) == 0xa0)
			chip->flash_mode = FM_BYTEPROGRAM;
		else
			chip->flash_mode = FM_NORMAL;
		break;
	}
}

/******************************************************************************
	Interrupts
******************************************************************************/

static int REGPARM(2) cps3_irq_callback(SH2 *sh2, int level)
{
	(void)level;
	if (sh2->pending_irl > sh2->pending_int_irq)
		return 64 + sh2->pending_irl / 2;           /* auto-vector */
	return cps3_sh2soc_irq_callback(sh2, level);
}

static void update_irl(void)
{
	SH2 *sh2 = &msh2;
	int level = 0, in_run = (sh2->state & SH2_STATE_RUN) != 0;
	uint32_t lines = cps3.irq_lines;

	while (lines >>= 1)
		level++;

	if (sh2_irl_irq(sh2, level, in_run) && in_run) {
		/* leave the recompiled code so the interrupt is taken promptly */
		DRC_SAVE_SR(sh2);
		sh2_end_run(sh2, 0);
		DRC_RESTORE_SR(sh2);
	}
}

void cps3_set_irq(int line, int asserted)
{
	uint32_t old = cps3.irq_lines;

	if (asserted) {
		cps3.irq_lines |= 1u << line;
		cps3.sh2_idle = 0;
	} else {
		cps3.irq_lines &= ~(1u << line);
	}
	if (old != cps3.irq_lines)
		update_irl();
}

static void sh2_stop_run(SH2 *sh2)
{
	DRC_SAVE_SR(sh2);
	sh2_end_run(sh2, 0);
	DRC_RESTORE_SR(sh2);
}

static void sh2_burn_until_int(SH2 *sh2)
{
	cps3.sh2_idle = 1;
	sh2_stop_run(sh2);
}

/******************************************************************************
	Character DMA (graphics flash -> character RAM, with RLE decompression)
******************************************************************************/

#define user_rd cps3_user_rd

/* Sequential reader over the graphics flash for the character DMAs: one
   page lookup per 64 KB window instead of one per byte. */
typedef struct
{
	const uint8_t *p;    /* next byte */
	uint32_t left;       /* bytes left in the window at p */
	uint32_t offs;       /* flash offset of *p */
} user_stream_t;

static void split_serve(void);

static void user_stream_fill(user_stream_t *s)
{
	static const uint8_t zero[256];

	if (s->offs >= cps3.user_size) {
		/* past the end the flash reads as 0 (as user_rd) */
		s->p = zero;
		s->left = sizeof(zero);
	} else if (cps3.user) {
		s->p = cps3.user + s->offs;
		s->left = cps3.user_size - s->offs;
	} else {
		uint32_t page = s->offs >> CPS3_FLASH_PAGE_SHIFT;
		const uint8_t *ptr;

		/* A mixed list can have a worker waiting for another page.
		   Only answer after consuming the previous window. */
		split_serve();
		ptr = cps3_flash_fault(page);
		cps3_flash_last_page = page;
		cps3_flash_last_ptr = ptr;
		s->p = ptr + (s->offs & CPS3_FLASH_PAGE_MASK);
		s->left = CPS3_FLASH_PAGE_SIZE - (s->offs & CPS3_FLASH_PAGE_MASK);
	}
}

static inline uint8_t user_stream_next(user_stream_t *s)
{
	if (!s->left)
		user_stream_fill(s);
	s->left--;
	s->offs++;
	return *s->p++;
}

static void user_stream_init(user_stream_t *s, uint32_t offs)
{
	s->left = 0;
	s->offs = offs;
}

/* Pre-classified 128-entry RLE dictionary (shared by main CPU and ME):
   pair[k] packs all metadata into ONE 32-bit load (512 bytes total):
     bits  0..15: pair_hw = (b0 << 8) | b1  (so bits 0..7 = b1, bits 8..15 = b0)
     bits 16..23: pair_len (fill length for LR_FUSE / RL / RR / LR_HI)
     bits 24..31: pair_kind
   skim[256] packs (len | (new_last << 8)) in 512 bytes for split_skim(). */
enum {
	DMA_PAIR_LL      = 0,     /* literal b0, literal b1 (bit 31 clear -> (int32_t)p >= 0) */
	DMA_PAIR_LR_FUSE = 0x81,  /* literal b0 (< 0x40), then RLE of b0 */
	DMA_PAIR_RL      = 0x82,  /* RLE of last, then literal b1 */
	DMA_PAIR_RR      = 0x83,  /* RLE + RLE of last */
	DMA_PAIR_LR_HI   = 0x84   /* literal b0 (>= 0x80), then RLE of b0 & 0x3f */
};

typedef struct dma_dict {
	uint32_t pair[128];
	uint16_t skim[256];       /* low byte: len, high byte: new last or 0xff */
	uint8_t table[256];
} dma_dict_t;

static dma_dict_t main_dma_dict;
static uint32_t dma_table_address = 0xffffffff;   /* none: addresses are even */

static void build_dma_dict(uint32_t a, dma_dict_t *dict)
{
	int i;

	for (i = 0; i < 256; i++)
		dict->table[i] = user_rd(a + i);
	for (i = 0; i < 64; i++)
		dict->skim[i] = (uint16_t)(1u | ((uint32_t)i << 8));
	for (i = 64; i < 128; i++)
		dict->skim[i] = (uint16_t)(((i & 0x3f) + 1) | 0xff00u);
	for (i = 0; i < 128; i++) {
		uint32_t b0 = dict->table[i * 2], b1 = dict->table[i * 2 + 1];
		uint32_t l0 = (b0 & 0x40) ? ((b0 & 0x3f) + 1) : 1;
		uint32_t l1 = (b1 & 0x40) ? ((b1 & 0x3f) + 1) : 1;
		uint32_t hw = (b0 << 8) | b1;
		uint32_t nl = !(b1 & 0x40) ? b1 : !(b0 & 0x40) ? b0 : 0xffu;
		uint32_t kind, plen;

		dict->skim[128 + i] = (uint16_t)((l0 + l1) | (nl << 8));
		if (!(b0 & 0x40)) {
			if (!(b1 & 0x40)) {
				kind = DMA_PAIR_LL;
				plen = 2;
			} else if (!(b0 & 0x80)) {
				kind = DMA_PAIR_LR_FUSE;
				plen = 1 + l1;
			} else {
				kind = DMA_PAIR_LR_HI;
				plen = l1;
			}
		} else {
			if (!(b1 & 0x40)) {
				kind = DMA_PAIR_RL;
				plen = l0;
			} else {
				kind = DMA_PAIR_RR;
				plen = l0 + l1;
			}
		}
		dict->pair[i] = hw | (plen << 16) | (kind << 24);
	}
}

static const dma_dict_t *read_dma_dict(void)
{
	uint32_t a = cps3.chardma_table_address;

	if (a != dma_table_address) {
		build_dma_dict(a, &main_dma_dict);
		dma_table_address = a;
	}
	return &main_dma_dict;
}

static const uint8_t *read_dma_table(void)
{
	return read_dma_dict()->table;
}

static uint32_t process_byte(uint8_t real_byte, uint32_t destination, int max_length)
{
	destination &= 0x7fffff;

	if (real_byte & 0x40) {
		int tranfercount = 0;
		int rle_length = (real_byte & 0x3f) + 1;
		while (rle_length) {
			be16_wr8(cps3.cram, (destination + tranfercount) & 0x7fffff, cps3.last_normal_byte & 0x3f);
			tranfercount++;
			rle_length--;
			max_length--;
			if ((destination + tranfercount) > 0x7fffff)
				return max_length;
		}
		return tranfercount;
	}

	be16_wr8(cps3.cram, destination & 0x7fffff, real_byte);
	cps3.last_normal_byte = real_byte;
	return 1;
}

/* do_char_dma() one byte at a time, as in FBNeo: kept for a destination
   past the end of character RAM, where it only writes one value */
static void do_char_dma_bytes(uint32_t real_source, uint32_t real_destination, uint32_t real_length)
{
	int length_remaining = real_length;
	const uint8_t *table = read_dma_table();
	user_stream_t src;

	user_stream_init(&src, real_source);
	cps3.last_normal_byte = 0;
	while (length_remaining) {
		uint8_t current_byte = user_stream_next(&src);
		uint32_t length_processed;

		if (current_byte & 0x80) {
			uint8_t real_byte;
			current_byte &= 0x7f;

			real_byte = table[current_byte * 2 + 0];
			length_processed = process_byte(real_byte, real_destination, length_remaining);
			length_remaining -= length_processed;
			real_destination += length_processed;
			if (real_destination > 0x7fffff) return;
			if (length_remaining <= 0) return;

			real_byte = table[current_byte * 2 + 1];
			length_processed = process_byte(real_byte, real_destination, length_remaining);
			length_remaining -= length_processed;
			real_destination += length_processed;
			if (real_destination > 0x7fffff) return;
			if (length_remaining <= 0) return;
		} else {
			length_processed = process_byte(current_byte, real_destination, length_remaining);
			length_remaining -= length_processed;
			real_destination += length_processed;
			if (real_destination > 0x7fffff) return;
			if (length_remaining <= 0) return;
		}
	}
}

/* the flash from 'offs' on as it is in memory: *len bytes at the result
   (zeros past the end of the flash, as user_rd) */
static const uint8_t *dma_window(uint32_t offs, uint32_t *len)
{
	static const uint8_t zero[256];

	if (offs >= cps3.user_size) {
		*len = sizeof(zero);
		return zero;
	}
	if (cps3.user) {
		*len = cps3.user_size - offs;
		return cps3.user + offs;
	} else {
		uint32_t page = offs >> CPS3_FLASH_PAGE_SHIFT;
		const uint8_t *ptr = cps3_flash_fault(page);

		cps3_flash_last_page = page;
		cps3_flash_last_ptr = ptr;
		*len = CPS3_FLASH_PAGE_SIZE - (offs & CPS3_FLASH_PAGE_MASK);
		return ptr + (offs & CPS3_FLASH_PAGE_MASK);
	}
}

/* character RAM offsets [d, end) set to v, end <= the RAM size. The BE16
   byte swap maps an even-aligned, even-length range onto itself, so only
   an odd first or last byte needs it; the rest is stored a halfword or a
   word at a time (every byte is v). Most runs are 2-9 bytes: up to four
   halfwords are stored without a loop, and the loop for longer runs is
   kept short (the build unrolls loops). */
static inline void dma_fill(uint8_t *cram, uint32_t d, uint32_t end, uint32_t v)
{
	uint16_t *q;
	uint32_t h, k;

	if (d & 1) {
		be16_wr8(cram, d, (uint8_t)v);
		d++;
	}
	if (end & 1) {
		end--;
		be16_wr8(cram, end, (uint8_t)v);
	}
	h = v * 0x0101u;
	q = (uint16_t *)(cram + d);
	k = (end - d) >> 1;
	if (k > 4) {
		uint32_t w = h | (h << 16), *p;

		if ((uintptr_t)q & 2) {
			*q++ = (uint16_t)h;
			k--;
		}
		p = (uint32_t *)q;
#pragma GCC unroll 0
		for (; k >= 2; k -= 2)
			*p++ = w;
		q = (uint16_t *)p;
	}
	switch (k) {
	case 4: q[3] = (uint16_t)h; /* fall through */
	case 3: q[2] = (uint16_t)h; /* fall through */
	case 2: q[1] = (uint16_t)h; /* fall through */
	case 1: q[0] = (uint16_t)h; /* fall through */
	default: break;
	}
}

/* The same decoder as do_char_dma_bytes() for a destination inside
   character RAM, with direct stores: a literal is one store, two literals
   of a dictionary entry at an even offset one halfword, a run one fill. A
   run that would reach the end of character RAM goes through
   process_byte(), whose return value differs there. FBNeo stops when the
   output passes the end of the RAM or the length (it counts 'remaining'
   down as the offset goes up, so the two always add up to destination +
   length): 'stop' is the lower of the two.

   The output is written in order and every byte of [destination,
   destination + length) is written, so the cache lines ahead of the
   output are taken without being read (cps3_cache.h), up to CHAR_DMA_TAKE bytes at
   a time and never the line the output is in. */
#define CHAR_DMA_TAKE  2048

/* where a part of an entry ended (char_dma_part()) */
typedef struct char_dma_state {
	uint32_t src, d, last;
} char_dma_state_t;

/* where a BE16 halfword has the byte of its even and of its odd offset */
#define BE2_EVEN  (CPU_IS_LE ? 1 : 0)
#define BE2_ODD   (CPU_IS_LE ? 0 : 1)

/* The most dma_fast() writes past its limit: a literal, a dictionary entry of
   a literal and a run of 64, and up to 7 bytes of padding, which later tokens
   replace. */
#define DMA_FAST_MARGIN (1 + 65 + 7)

/* n copies of the byte v, at least one, from the first byte of the halfword
   at dp on, or from its second (odd). Returns the address after them, not
   counting the byte swap: its lowest bit says which byte comes next. */
static inline __attribute__((always_inline)) uint8_t *dma_run(uint8_t *dp, uint32_t odd,
	uint32_t n, uint32_t v)
{
	uint16_t h = (uint16_t)(v * 0x101);
	uint8_t *end;

	if (odd) {
		dp[BE2_ODD] = (uint8_t)v;
		dp += 2;
		n--;
	}
	/* Half of the runs end in the first two halfwords. Longer ones go on
	   eight bytes at a time. */
	end = dp + n;
	((uint16_t *)dp)[0] = h;
	((uint16_t *)dp)[1] = h;
	if (n > 4) {
		dp += 4;
		/* PSP GCC 15 otherwise adds a second word-store loop and tests
		   its length and alignment on every run. */
#if defined(__PSP__) && defined(__GNUC__) && __GNUC__ >= 15
#pragma GCC novector
#endif
#pragma GCC unroll 0
		do {
			uint16_t *q = (uint16_t *)dp;
			q[0] = h; q[1] = h; q[2] = h; q[3] = h;
			dp += 8;
		} while (dp < end);
	}
	return end;
}

/* A token with a run in it, as dma_run(): the source byte b, and p if b is a
   dictionary entry. NULL, and nothing written, for the two kinds of entry
   that no game has. */
static inline __attribute__((always_inline)) uint8_t *dma_run_token(uint8_t *dp, uint32_t odd,
	uint32_t b, uint32_t p)
{
	/* A run repeats the low six bits of the last literal. The byte before
	   it has them: that is the literal itself or part of a run of it. */
	uint32_t last = dp[odd ? BE2_EVEN : BE2_ODD - 2] & 0x3f;
	uint8_t *end;

	if (b < 0x80)
		return dma_run(dp, odd, b - 0x3f, last);
	if ((p >> 24) == DMA_PAIR_LR_FUSE)
		return dma_run(dp, odd, (p >> 16) & 0xff, (p >> 8) & 0xff);
	if ((p >> 24) != DMA_PAIR_RL)
		return NULL;
	end = dma_run(dp, odd, (p >> 16) & 0xff, last);
	*(uint8_t *)MEM_BE2((uintptr_t)end) = (uint8_t)p;
	return end + 1;
}

/* The decoder away from the ends of its output and of its source. It returns
   when the output has reached 'limit' (it may write up to DMA_FAST_MARGIN
   more), when at most one source byte is left before 'send', or at a token
   it leaves to the caller. The byte before *offset must already be written.

   Even and odd output offsets have a path each, so that both know where in
   its halfword a byte goes: dp is the halfword, 'odd' says that its first
   byte is written. A single literal, the most frequent token, goes on from
   the even path to the odd one without a check in between.

   One comparison checks both the output and the source: each source byte
   makes at least one output byte. 'until' keeps one source byte in reserve,
   as the even path may use two. */
static inline __attribute__((always_inline)) void dma_fast(const dma_dict_t *dict,
	uint8_t *cram, uint32_t *offset, uint32_t *last_byte, const uint8_t **src,
	const uint8_t *send, uint32_t limit)
{
	const uint8_t *sp = *src;
	uint8_t *dp = cram + (*offset & ~1u), *end;
	uint32_t odd = *offset & 1;

	while (send - sp > 1 && dp < cram + limit) {
		uint32_t span = (uint32_t)(cram + limit - dp);
		uint32_t available = (uint32_t)(send - sp) - 1;
		const uint8_t *until = dp + (available < span ? available : span);

		do {
			uint32_t b, p = 0;

			if (!odd) {
				b = *sp++;
				if (__builtin_expect(b < 0x40, 1)) {
					dp[BE2_EVEN] = (uint8_t)b;
				} else if (b >= 0x80 && (int32_t)(p = dict->pair[b - 0x80]) >= 0) {
					*(uint16_t *)dp = (uint16_t)p;
					dp += 2;
					continue;
				} else {
					end = dma_run_token(dp, 0, b, p);
					if (!end) {
						sp--;
						goto out;
					}
					odd = (uint32_t)(uintptr_t)end & 1;
					dp = end - odd;
					continue;
				}
			}
			b = *sp++;
			if (__builtin_expect(b < 0x40, 1)) {
				dp[BE2_ODD] = (uint8_t)b;
				dp += 2;
				odd = 0;
			} else if (b >= 0x80 && (int32_t)(p = dict->pair[b - 0x80]) >= 0) {
				dp[BE2_ODD] = (uint8_t)(p >> 8);
				dp[BE2_EVEN + 2] = (uint8_t)p;
				dp += 2;
				odd = 1;
			} else {
				end = dma_run_token(dp, 1, b, p);
				if (!end) {
					sp--;
					odd = 1;
					goto out;
				}
				odd = (uint32_t)(uintptr_t)end & 1;
				dp = end - odd;
			}
		} while (dp < until);
	}
out:
	*offset = (uint32_t)(dp - cram) + odd;
	*last_byte = dp[odd ? BE2_EVEN : BE2_ODD - 2];
	*src = sp;
}

/* the decoder from source offset soffs and output offset d (in character
   RAM) on, with 'last' the last literal byte so far: the DMA's output ends
   at 'end' (destination + length). With 'part' it stops instead at the
   first boundary between two source bytes where the output has reached
   'end', and says where in *part (an entry decoded by both processors,
   split_plan()). */
static void char_dma_run(uint32_t soffs, uint32_t d,
	uint32_t end, uint32_t last, char_dma_state_t *part)
{
	uint8_t *cram = cps3.cram;
	const dma_dict_t *dict = read_dma_dict();
	const uint8_t *table = dict->table, *sp = NULL, *send = NULL;
	const uint32_t start = d;
	uint32_t stop, take, take_stop, safe_stop, fast_stop;
	/* the stop checked after a pair's first byte: never for a part */
	uint32_t stop_mid;

	stop = end;
	if (stop > 0x800000)
		stop = 0x800000;
	stop_mid = part ? 0xffffffff : stop;
	safe_stop = stop < 0x7fffff ? stop : 0x7fffff;
	fast_stop = safe_stop > DMA_FAST_MARGIN ? safe_stop - DMA_FAST_MARGIN : 0;
	/* away from the end of the RAM, where process_byte() takes over */
	take = d;
	take_stop = end;
	if (take_stop > 0x7fff00)
		take_stop = 0x7fff00;
	if (take_stop <= take)
		take = 0xffffffff;

	/* invariant at the top of the loop: d < stop */
#define CHAR_DMA_EMIT(byte, lim)                                               \
	do {                                                                       \
		uint32_t b_ = (byte);                                                  \
		if (b_ & 0x40) {                                                       \
			uint32_t n_ = (b_ & 0x3f) + 1;                                     \
			if (d + n_ <= 0x7fffff) {                                          \
				dma_fill(cram, d, d + n_, last & 0x3f);                        \
				d += n_;                                                       \
			} else {                                                           \
				uint32_t k_;                                                   \
				cps3.last_normal_byte = (uint8_t)last;                         \
				k_ = process_byte((uint8_t)b_, d, (int)(end - d));             \
				d += k_;                                                       \
			}                                                                  \
		} else {                                                               \
			cram[MEM_BE2(d)] = (uint8_t)b_;                                    \
			last = b_;                                                         \
			d++;                                                               \
		}                                                                      \
		if (d >= (lim))                                                        \
			goto done;                                                         \
	} while (0)

	for (;;) {
		uint32_t b, fast_lim;

		if (d >= take) {
			uint32_t to = (uint32_t)((((uintptr_t)(cram + d) + CHAR_DMA_TAKE) &
				~(uintptr_t)(CPS3_CACHE_LINE - 1)) - (uintptr_t)cram);

			if (to > take_stop)
				to = take_stop;
			cps3_lines_new(cram + d, cram + to);
			take = to < take_stop ? to : 0xffffffff;
		}
		if (sp == send) {
			uint32_t n;

			/* between pages: an ask of the second processor answered */
			split_serve();
			sp = dma_window(soffs, &n);
			send = sp + n;
			soffs += n;
		}
		fast_lim = take < fast_stop ? take : fast_stop;
		/* the first token below, as dma_fast() needs a byte before it */
		if (d < fast_lim && d != start) {
			dma_fast(dict, cram, &d, &last, &sp, send, fast_lim);
			if (d >= take || sp == send)
				continue;
		}
		b = *sp++;
		if (b & 0x80) {
			uint32_t k = b & 0x7f;
			uint32_t p = dict->pair[k];

			if ((p >> 24) == DMA_PAIR_LL && !(d & 1) && d + 2 <= stop) {
				/* two literals at an even offset: one BE16 word */
				*(uint16_t *)(cram + d) = (uint16_t)p;
				last = p & 0xff;
				d += 2;
				if (d >= stop)
					goto done;
			} else {
				CHAR_DMA_EMIT(table[k * 2], stop_mid);
				CHAR_DMA_EMIT(table[k * 2 + 1], stop);
			}
		} else {
			CHAR_DMA_EMIT(b, stop);
		}
	}
#undef CHAR_DMA_EMIT

done:
	cps3.last_normal_byte = (uint8_t)last;
	if (part) {
		part->src = soffs - (uint32_t)(send - sp);
		part->d = d;
		part->last = last;
	}
}

static void char_dma_from(uint32_t soffs, uint32_t d, uint32_t end, uint32_t last)
{
	char_dma_run(soffs, d, end, last, NULL);
}

static void char_dma_part(uint32_t soffs, uint32_t d, uint32_t end, uint32_t last,
	char_dma_state_t *part)
{
	char_dma_run(soffs, d, end, last, part);
}

static void do_char_dma(uint32_t real_source, uint32_t real_destination, uint32_t real_length)
{
	if (real_destination > 0x7fffff) {
		do_char_dma_bytes(real_source, real_destination, real_length);
		return;
	}
	char_dma_from(real_source, real_destination, real_destination + real_length, 0);
}

/* In 8bpp data two equal literals turn the next byte into a count.
   The count wraps to zero for 0xff. A run can cross the end of RAM. */
static void alt_fill(uint8_t *cram, uint32_t d, uint32_t n, uint32_t value)
{
	d &= CPS3_CRAM_SIZE - 1;
	if (d + n > CPS3_CRAM_SIZE) {
		dma_fill(cram, d, CPS3_CRAM_SIZE, value);
		n -= CPS3_CRAM_SIZE - d;
		d = 0;
	}
	if (n)
		dma_fill(cram, d, d + n, value);
}

static inline uint32_t alt_byte(uint8_t *cram, uint32_t d, uint32_t b,
	uint32_t *last, uint32_t *prev)
{
	if (*last == *prev) {
		uint32_t n = (b + 1) & 0xff;

		alt_fill(cram, d, n, *last);
		*prev = 0xffff;
		return d + n;
	}

	*prev = *last;
	*last = b;
	be16_wr8(cram, d & (CPS3_CRAM_SIZE - 1), (uint8_t)b);
	return d + 1;
}

static void do_alt_char_dma(uint32_t src_offs, uint32_t real_dest, uint32_t real_length)
{
	uint32_t d = real_dest, last = 0xfffe, prev = 0xffff;
	const dma_dict_t *dict = read_dma_dict();
	uint8_t *cram = cps3.cram;
	user_stream_t src;

	user_stream_init(&src, src_offs);

	for (;;) {
		uint8_t ctrl = user_stream_next(&src);
		int i;

		for (i = 0; i < 8; ++i) {
			uint8_t p = user_stream_next(&src);

			if (ctrl & 0x80) {
				uint32_t pair = dict->pair[p & 0x7f];
				uint32_t first = (pair >> 8) & 0xff, second = pair & 0xff;

				/* Neither byte is a count. Two literals in BE16 order
				   can be written together at an even destination. */
				if (!(d & 1) && last != prev && last != first) {
					*(uint16_t *)(cram + (d & (CPS3_CRAM_SIZE - 1))) = (uint16_t)pair;
					prev = first;
					last = second;
					d += 2;
				} else {
					d = alt_byte(cram, d, first, &last, &prev);
					d = alt_byte(cram, d, second, &last, &prev);
				}
			} else {
				d = alt_byte(cram, d, p, &last, &prev);
			}
			ctrl <<= 1;

			if (d - real_dest >= real_length) {
				cps3.lastb = (uint16_t)last;
				cps3.lastb2 = (uint16_t)prev;
				return;
			}
		}
	}
}

/* A large character DMA that repeats an earlier one (source, destination,
   length and dictionary) with nothing written over its output since, which
   cps3_cram_invalidate() stamps for every write, would write exactly what
   character RAM already holds: it is left in place (the row classes stay
   valid too) and only its last literal byte, the decoder's state, is set
   again. The games do this with whole sets of stage and character graphics
   at scene changes, up to a megabyte in a frame. */
#define DMA_REPEAT_MIN   0x4000
#define DMA_REPEAT_SLOTS 64
static struct dma_done
{
	uint32_t source, dest, length, table, when;
	uint8_t last, valid;
} dma_done[DMA_REPEAT_SLOTS];

static uint32_t dma_clock_seen;

/* the write clock went back (a new game, or it wrapped): forget them all */
static void dma_done_check_clock(void)
{
	uint32_t now = cps3_cram_clock();

	if (now < dma_clock_seen)
		memset(dma_done, 0, sizeof(dma_done));
	dma_clock_seen = now;
}

static struct dma_done *dma_done_slot(uint32_t source, uint32_t dest, uint32_t length)
{
	return &dma_done[((source >> 4) ^ (dest >> 8) ^ length) & (DMA_REPEAT_SLOTS - 1)];
}

static int dma_repeat_eligible(uint32_t dest, uint32_t length)
{
	return length >= DMA_REPEAT_MIN && dest <= 0x7fffff && dest + length + 0x400 <= 0x800000;
}

/* 1 if the DMA's output is already in place (and the decoder's state set) */
static int dma_already_done(uint32_t source, uint32_t dest, uint32_t length)
{
	const struct dma_done *d = dma_done_slot(source, dest, length);

	dma_done_check_clock();
	if (!dma_repeat_eligible(dest, length) || !d->valid || d->source != source ||
	    d->dest != dest || d->length != length || d->table != cps3.chardma_table_address ||
	    d->when > cps3_cram_clock() || cps3_cram_newest(dest, length + 0x400) > d->when)
		return 0;
	cps3.last_normal_byte = d->last;
	return 1;
}

/* after the DMA and its cps3_cram_invalidate() */
static void dma_note_done(uint32_t source, uint32_t dest, uint32_t length)
{
	struct dma_done *d = dma_done_slot(source, dest, length);

	dma_done_check_clock();
	if (!dma_repeat_eligible(dest, length))
		return;
	d->source = source;
	d->dest = dest;
	d->length = length;
	d->table = cps3.chardma_table_address;
	d->when = cps3_cram_clock();
	d->last = cps3.last_normal_byte;
	d->valid = 1;
}

/******************************************************************************
	Character DMA lists shared with the second processor

	At scene changes the games send lists of a few large compressed DMAs
	(stage and character sets of 280 KB to 1.4 MB, 1-2 MB a list) to
	destinations far apart. With a second processor that takes jobs
	(cps3_job_worker()), such a list is split: the entries whose output does
	not touch the others' are shared out by length, and the second
	processor decodes its share straight into character RAM while the main
	CPU decodes the rest, then the main CPU does what the list does for each
	of the second processor's entries as if it had decoded it there.

	- An entry's range includes its possible last run (64 bytes, or 256
	  for 8bpp data), rounded out to whole cache lines.
	  Entries whose ranges meet form a group that one side decodes in the
	  list's order; the two sides never write the same cache line.
	- The second processor gets entries that are not already in place
	  (dma_already_done()), whose dictionary and first source page are at
	  hand: the main CPU reads the dictionaries and holds the resident pages
	  from the source on (cps3_flash_hold()) until the list is done. A
	  compressed entry reads at most its length of source (each byte gives
	  at least one). For a page not held it asks the main CPU, which
	  answers when it holds no page of its own (between entries, at its own
	  page boundaries, while it waits: split_serve()): it reads and holds
	  the page and hands it over in a cache line the second processor has
	  not read. Should the main CPU refuse (too many held), the second
	  processor stops between two source bytes and the main CPU goes on
	  from there.
	- Posting writes the main CPU's data cache back; the second processor
	  empties its own before the job. It writes each entry's lines and
	  result back to memory before raising the job's counter; the main CPU
	  waits for that, drops its own copies of the lines, and then checks
	  whether the entry was already in place, invalidates its range and notes
	  it (dma_note_done()), in the list's order among those entries. Doing
	  that after its own entries only changes which tiles the DMA-skip
	  bookkeeping counts as written, never character RAM.
	- The main CPU keeps groups containing 8bpp entries. Lists with other
	  kinds of entries, entries near the end of character RAM or entries
	  over the list itself are not split.
******************************************************************************/

/* a list's bytes to decode (twice this), and the second processor's
   share. Small lists (8-32 KB) carry half or more of what the games
   decode, but sharing them from 4 KB on (19:09 build) saved the main CPU
   nothing on a PSP-3000: what it handed over cost as much as decoding it */
#define SPLIT_MIN        0x8000
#define SPLIT_ENTRIES    64
#define SPLIT_TABLES     4
#define SPLIT_PAGES      256
#define SPLIT_LIST_MAX   (0x1000 / 3 + 1)
#define SPLIT_RUN_OVER   64       /* a run ends less than this past the length */
#define SPLIT_ALT_OVER   256      /* 8bpp pair: at most one count and one literal */
#define SPLIT_ASKS       64       /* pages the second processor may ask for per list */

/* the words the job and the main CPU talk through (cps3_worker_t) */
enum {
	SPLIT_DONE,           /* job: entries done, results in memory */
	SPLIT_ASK_PAGE,       /* job: the page it asks for */
	SPLIT_ASK_SEQ,        /* job: raised with each ask */
	SPLIT_ANSWER,         /* main CPU: 1 + its slot in asked[], or 0: refused */
	SPLIT_ANSWER_SEQ      /* main CPU: the ask answered */
};

typedef dma_dict_t split_table_t;

typedef struct split_entry {
	uint32_t src, dest, len;
	uint32_t skip;        /* output bytes the main CPU decodes first (shared entry), or 0 */
	uint16_t table;       /* index into the job's tables */
	uint16_t page0;       /* index into the job's pages of the source's first page */
	uint16_t pages;       /* pages held from the source's page on */
} split_entry_t;

/* written by the second processor, one cache line each */
typedef struct __attribute__((aligned(CPS3_CACHE_LINE))) split_result {
	uint32_t end;         /* where its output ended; 0: it needed a page not held */
	uint32_t last;        /* the decoder's last literal byte */
	uint32_t at, src;     /* stopped: the output and source offsets it was at */
	uint32_t from;        /* shared entry: where its output began */
} split_result_t;

/* a page handed over on request, in a cache line the job has not read */
typedef struct __attribute__((aligned(CPS3_CACHE_LINE))) split_asked {
	const uint8_t *page;
} split_asked_t;

static struct __attribute__((aligned(CPS3_CACHE_LINE))) split_job {
	uint8_t *cram;
	const uint8_t *user;              /* the whole flash, when not paged */
	uint32_t user_size;
	uint32_t count;
	split_result_t *result;
	split_asked_t *asked;
	uint8_t *edge;                    /* split_edge */
	split_entry_t entry[SPLIT_ENTRIES];
	split_table_t tables[SPLIT_TABLES];
	const uint8_t *pages[SPLIT_PAGES];
} split_job;
static split_result_t split_result[SPLIT_ENTRIES];
static split_asked_t split_asked[SPLIT_ASKS];
/* a shared entry's bytes in the cache line where the main CPU's part ends
   (that line is the main CPU's), from the line's start on: the second
   processor's decoder may run up to 127 bytes past the line before it
   reaches a boundary between source bytes */
#define SPLIT_EDGE (3 * CPS3_CACHE_LINE)
static uint8_t split_edge[SPLIT_EDGE] __attribute__((aligned(CPS3_CACHE_LINE)));

/* the list as parsed for the split */
typedef struct split_item {
	uint32_t src, dest, len, table;
	uint32_t lo, hi;      /* the range, whole cache lines */
	uint16_t index;       /* in the list */
	uint16_t group;
	uint8_t decode;       /* not already in place */
	uint8_t alt;          /* 8bpp: main CPU only */
} split_item_t;
static split_item_t split_items[SPLIT_LIST_MAX];
static uint16_t split_order[SPLIT_LIST_MAX];
static uint8_t split_side[SPLIT_LIST_MAX];   /* by list index: 1 the job's, 2 shared */
static uint16_t split_slot[SPLIT_LIST_MAX];   /* by item: its job entry */
static uint32_t split_table_at[SPLIT_TABLES]; /* the job's dictionaries' addresses */
static volatile uint32_t *split_words;        /* the main CPU's view; NULL: no job */
static uint32_t split_served, split_nasked;
static uint32_t split_shared_skip;
static char_dma_state_t split_shared_part;  /* where the main CPU's part of it ended */
static int split_failed;
static int split_refuse;    /* CPS3_TEST_REFUSE=1: every ask refused (tests the hand-back) */

/* on the second processor: page p from the main CPU, NULL if refused */
static const uint8_t *split_ask(const struct split_job *j, volatile uint32_t *w, uint32_t p)
{
	uint32_t seq = w[SPLIT_ASK_SEQ] + 1, answer;
	int n;

	w[SPLIT_ASK_PAGE] = p;
	cps3_sync();
	w[SPLIT_ASK_SEQ] = seq;
	cps3_sync();
	/* polled now and then: each uncached read is a trip over the bus the
	   main CPU uses */
	while (w[SPLIT_ANSWER_SEQ] != seq)
		for (n = 0; n < 64; n++)
			cps3_sync();
	answer = w[SPLIT_ANSWER];
	return answer ? j->asked[answer - 1].page : NULL;
}

/* on the main CPU, holding no page of its own: an ask answered */
static void split_serve(void)
{
	volatile uint32_t *w = split_words;
	uint32_t seq, p, answer = 0;

	if (!w || (seq = w[SPLIT_ASK_SEQ]) == split_served)
		return;
	cps3_sync();
	p = w[SPLIT_ASK_PAGE];
	if (split_nasked < SPLIT_ASKS && !cps3.user && !split_refuse && cps3_flash_fault(p)) {
		const uint8_t *ptr = cps3_flash_hold(p);

		if (ptr) {
			split_asked_t *a = &split_asked[split_nasked];

			/* the page and its slot in memory: the reads may have left
			   lines of them in our cache */
			cps3_lines_flush_touching(ptr, ptr + CPS3_FLASH_PAGE_SIZE);
			a->page = ptr;
			cps3_lines_flush_touching(a, a + 1);
			answer = ++split_nasked;
		}
	}
	cps3_sync();
	w[SPLIT_ANSWER] = answer;
	cps3_sync();
	w[SPLIT_ANSWER_SEQ] = seq;
	split_served = seq;
}

/* on the second processor: the source of entry e from offset soffs on, as
   far as it is at hand (*wend: where that ends), or NULL at the end of the
   flash or if it needed a page not held and the main CPU refused it */
static const uint8_t *split_window(const struct split_job *j, volatile uint32_t *w,
	const split_entry_t *e, uint32_t soffs, const uint8_t **wend)
{
	const uint8_t *pg;
	uint32_t first_page, idx;

	/* past the flash (zeros, dma_window()): left to the main CPU */
	if (soffs >= j->user_size)
		return NULL;
	if (j->user) {
		*wend = j->user + j->user_size;
		return j->user + soffs;
	}
	first_page = e->src >> CPS3_FLASH_PAGE_SHIFT;
	idx = (soffs >> CPS3_FLASH_PAGE_SHIFT) - first_page;
	pg = idx < e->pages ? j->pages[e->page0 + idx] : split_ask(j, w, first_page + idx);
	if (!pg)
		return NULL;
	*wend = pg + CPS3_FLASH_PAGE_SIZE;
	return pg + (soffs & CPS3_FLASH_PAGE_MASK);
}

/* on the second processor: the decoder (as char_dma_run()) for entry e
   from output offset *pd and source offset *psrc on, *plast its last
   literal byte, writing to 'cram' (character RAM, or the edge buffer moved
   down to the line it stands for), until the output reaches 'stop', with
   'part' at the first boundary between two source bytes from there on.
   The lines ahead of the output are taken without reading them up to
   'take_stop'. Returns 0 if it needed a page not held: it stops before
   that page's first byte. The state where it stopped is left in *pd,
   *psrc and *plast. */
static int split_run(const struct split_job *j, volatile uint32_t *w, const split_entry_t *e,
	uint8_t *cram, uint32_t *pd, uint32_t *psrc, uint32_t *plast, uint32_t stop, int part,
	uint32_t take_stop)
{
	const split_table_t *t = &j->tables[e->table];
	const uint8_t *table = t->table, *sp = NULL, *send = NULL;
	const uint32_t start = *pd;
	uint32_t d = start, soffs = *psrc, last = *plast;
	uint32_t take = take_stop > d ? d : 0xffffffff, stop_mid = part ? 0xffffffff : stop;
	uint32_t fast_stop = stop > DMA_FAST_MARGIN ? stop - DMA_FAST_MARGIN : 0;
	int ok = 1;

#define SPLIT_EMIT(byte, lim)                                                  \
	do {                                                                       \
		uint32_t b_ = (byte);                                                  \
		if (b_ & 0x40) {                                                       \
			uint32_t n_ = (b_ & 0x3f) + 1;                                     \
			dma_fill(cram, d, d + n_, last & 0x3f);                            \
			d += n_;                                                           \
		} else {                                                               \
			cram[MEM_BE2(d)] = (uint8_t)b_;                                    \
			last = b_;                                                         \
			d++;                                                               \
		}                                                                      \
		if (d >= (lim))                                                        \
			goto done;                                                         \
	} while (0)

	for (;;) {
		uint32_t b, fast_lim;

		if (d >= take) {
			uint32_t to = (uint32_t)((((uintptr_t)(cram + d) + CHAR_DMA_TAKE) &
				~(uintptr_t)(CPS3_CACHE_LINE - 1)) - (uintptr_t)cram);

			if (to > take_stop)
				to = take_stop;
			cps3_lines_new(cram + d, cram + to);
			take = to < take_stop ? to : 0xffffffff;
		}
		if (sp == send) {
			sp = split_window(j, w, e, soffs, &send);
			if (!sp) {
				sp = send = NULL;
				ok = 0;
				goto done;
			}
			soffs += (uint32_t)(send - sp);
		}
		fast_lim = take < fast_stop ? take : fast_stop;
		if (d < fast_lim && d != start) {
			dma_fast(t, cram, &d, &last, &sp, send, fast_lim);
			if (d >= take || sp == send)
				continue;
		}
		b = *sp++;
		if (b & 0x80) {
			uint32_t k = b & 0x7f;
			uint32_t p = t->pair[k];

			if ((p >> 24) == DMA_PAIR_LL && !(d & 1) && d + 2 <= stop) {
				*(uint16_t *)(cram + d) = (uint16_t)p;
				last = p & 0xff;
				d += 2;
				if (d >= stop)
					goto done;
			} else {
				SPLIT_EMIT(table[k * 2], stop_mid);
				SPLIT_EMIT(table[k * 2 + 1], stop);
			}
		} else {
			SPLIT_EMIT(b, stop);
		}
	}
#undef SPLIT_EMIT
done:
	*pd = d;
	*psrc = soffs - (uint32_t)(send - sp);
	*plast = last;
	return ok;
}

/* on the second processor: the source of a shared entry read without
   output up to where the main CPU's part ends (char_dma_part(): the first
   boundary between two source bytes where the output reaches e->skip
   bytes), leaving the decoder's state there; 0 if it needed a page not
   held */
static int split_skim(const struct split_job *j, volatile uint32_t *w, const split_entry_t *e,
	uint32_t *pd, uint32_t *psrc, uint32_t *plast)
{
	const uint16_t *skim = j->tables[e->table].skim;
	const uint8_t *sp, *send;
	uint32_t d = e->dest, target = e->dest + e->skip, soffs = e->src, last = 0;

	while (d < target) {
		const uint8_t *first, *p;

		sp = split_window(j, w, e, soffs, &send);
		if (!sp)
			return 0;
		first = sp;
		/* Lengths are independent of the last literal. Each input byte
		   emits at most 128 bytes, so only the fourth can reach the
		   split point here. Never read beyond the held page. */
		while (send - sp >= 4 && d + 3 * 128 < target) {
			d += (skim[sp[0]] & 0xff) + (skim[sp[1]] & 0xff) +
			     (skim[sp[2]] & 0xff) + (skim[sp[3]] & 0xff);
			sp += 4;
		}
		while (sp < send && d < target)
			d += skim[*sp++] & 0xff;
		soffs += (uint32_t)(sp - first);
		/* Only the last literal in this window matters. A window of
		   runs inherits the previous window's value. */
		for (p = sp; p > first; ) {
			uint32_t nl = skim[*--p] >> 8;

			if (nl != 0xff) {
				last = nl;
				break;
			}
		}
	}
	*pd = d;
	*psrc = soffs;
	*plast = last;
	return 1;
}

/* on the second processor: one entry decoded into character RAM, as
   do_char_dma() does it, its source from the held pages; a shared entry
   (e->skip) from where the main CPU's part ends. Returns where its output
   ended, or 0 if it needed a page not held: it stops before that page's
   first byte, between two source bytes, with r->at and r->src where it
   was (its lines written back), and the main CPU goes on from there
   (char_dma_from()), or for a shared entry from where its own part
   ended. */
static uint32_t split_decode(const struct split_job *j, volatile uint32_t *w, const split_entry_t *e,
	split_result_t *r)
{
	uint8_t *cram = j->cram;
	uint32_t d = e->dest, src = e->src, last = 0, end = e->dest + e->len, wrote = e->dest;
	int ok = 1;

	if (e->skip) {
		ok = split_skim(j, w, e, &d, &src, &last);
		r->from = d;
		wrote = d;
		if (ok && (d & (CPS3_CACHE_LINE - 1))) {
			/* the line the main CPU's part ends in is its own: our bytes
			   of it go to the edge buffer, the bytes past it to character
			   RAM before the rest */
			uint32_t line = d & ~(uint32_t)(CPS3_CACHE_LINE - 1), x;

			wrote = line + CPS3_CACHE_LINE;
			ok = split_run(j, w, e, j->edge - line, &d, &src, &last, wrote, 1, 0);
			if (ok)
				for (x = wrote; x < d; x++)
					cram[x ^ 1] = j->edge[(x - line) ^ 1];
			cps3_lines_flush_touching(j->edge, j->edge + SPLIT_EDGE);
		}
	}
	if (ok)
		ok = split_run(j, w, e, cram, &d, &src, &last, end, 0, end);
	r->at = d;
	r->src = src;
	r->last = last;
	/* in memory before the main CPU hears of it: all the lines it may
	   have written or taken */
	cps3_lines_flush_touching(cram + wrote, cram + end + SPLIT_RUN_OVER);
	return ok ? d : 0;
}

/* the job: the entries in order, each result in memory before the counter
   says so. Once an entry stops at a page refused, the job leaves the rest
   to the main CPU (as stopped before their first byte): the next entries
   may share lines with it, which the main CPU then writes. */
static void split_work(void *arg, volatile uint32_t *w)
{
	const struct split_job *j = (const struct split_job *)arg;
	uint32_t k;
	int stopped = 0;

	for (k = 0; k < j->count; k++) {
		const split_entry_t *e = &j->entry[k];
		split_result_t *r = &j->result[k];

		r->at = r->from = e->dest;
		r->src = e->src;
		r->last = 0;
		r->end = stopped ? 0 : split_decode(j, w, e, r);
		if (!r->end)
			stopped = 1;
		cps3_lines_flush_touching(r, r + 1);
		cps3_sync();
		w[SPLIT_DONE] = k + 1;
		cps3_sync();
	}
}

/* the dictionary at a, pre-classified for split_run() and split_skim() */
static void split_read_table(uint32_t a, split_table_t *t)
{
	build_dma_dict(a, t);
}

/* would dma_already_done() leave this DMA in place (no side effects) */
static int dma_would_skip(uint32_t source, uint32_t dest, uint32_t length)
{
	const struct dma_done *d = dma_done_slot(source, dest, length);

	dma_done_check_clock();
	return dma_repeat_eligible(dest, length) && d->valid && d->source == source &&
		d->dest == dest && d->length == length && d->table == cps3.chardma_table_address &&
		d->when <= cps3_cram_clock() && cps3_cram_newest(dest, length + 0x400) <= d->when;
}

static int split_by_lo(const void *a, const void *b)
{
	const split_item_t *x = &split_items[*(const uint16_t *)a];
	const split_item_t *y = &split_items[*(const uint16_t *)b];

	return x->lo < y->lo ? -1 : x->lo > y->lo;
}

/* the list parsed, shared out and the second processor's job posted; 0:
   the main CPU does the whole list */
static int split_plan(uint32_t address)
{
	const cps3_worker_t *w = cps3_job_worker();
	uint32_t n = 0, i, g, groups, table = cps3.chardma_table_address, total = 0;
	uint32_t list_lo = (address * 4) & 0x7fffff, list_hi, main_load = 0, me_load = 0;
	uint32_t tables[SPLIT_TABLES], ntables = 0, npages = 0, count = 0;
	static uint32_t group_len[SPLIT_LIST_MAX];
	static uint16_t group_n[SPLIT_LIST_MAX];
	static uint8_t group_side[SPLIT_LIST_MAX], group_ok[SPLIT_LIST_MAX];
	static uint16_t by_size[SPLIT_LIST_MAX], group_last[SPLIT_LIST_MAX];
	uint32_t shared;   /* the shared entry's item, or n */

	if (!w || split_failed)
		return 0;
	for (i = 0; i < 0x1000; i += 3) {
		uint32_t dat1 = be16_rd32(cps3.cram, ((i + 0 + address) * 4) & 0x7fffff);
		uint32_t dat2 = be16_rd32(cps3.cram, ((i + 1 + address) * 4) & 0x7fffff);
		uint32_t dat3 = be16_rd32(cps3.cram, ((i + 2 + address) * 4) & 0x7fffff);
		uint32_t src = (dat3 << 1) - 0x400000, dest = dat2 << 3;
		uint32_t len = (((dat1 & 0x001fffff) + 1) << 3);
		uint32_t type = dat1 & 0x00e00000, over;
		split_item_t *it;

		split_side[i / 3] = 0;
		if (dat1 == 0x01000000)
			break;
		if (type == 0x00800000) {
			table = src;
			continue;
		}
		/* only lists of compressed DMAs well inside character RAM */
		if (type != 0x00400000 && type != 0x00600000)
			return 0;
		over = type == 0x00600000 ? SPLIT_ALT_OVER : SPLIT_RUN_OVER;
		if (dest >= 0x7fff00 || len + over > 0x7fff00 - dest)
			return 0;
		it = &split_items[n];
		it->alt = type == 0x00600000;
		it->src = src;
		it->dest = dest;
		it->len = len;
		it->table = table;
		it->lo = dest & ~(uint32_t)(CPS3_CACHE_LINE - 1);
		it->hi = (dest + len + over + CPS3_CACHE_LINE - 1) & ~(uint32_t)(CPS3_CACHE_LINE - 1);
		it->index = (uint16_t)(i / 3);
		/* Only the normal decoder has a repeat cache. */
		if (it->alt) {
			it->decode = 1;
		} else {
			uint32_t was = cps3.chardma_table_address;

			cps3.chardma_table_address = table;
			it->decode = !dma_would_skip(src, dest, len);
			cps3.chardma_table_address = was;
		}
		if (it->decode)
			total += len;
		split_order[n] = (uint16_t)n;
		n++;
	}
	if (total < 2 * SPLIT_MIN || i >= 0x1000)
		return 0;
	/* the list itself (and its end marker) must not be written */
	list_hi = list_lo + (i + 3) * 4;
	if (list_hi > 0x800000)
		return 0;
	for (i = 0; i < n; i++)
		if (split_items[i].lo < list_hi && split_items[i].hi > list_lo)
			return 0;

	/* groups of entries whose ranges meet */
	qsort(split_order, n, sizeof(split_order[0]), split_by_lo);
	groups = 0;
	{
		uint32_t hi = 0;

		for (i = 0; i < n; i++) {
			split_item_t *it = &split_items[split_order[i]];

			if (i == 0 || it->lo >= hi) {
				group_len[groups] = 0;
				group_n[groups] = 0;
				group_ok[groups] = 1;
				group_side[groups] = 0;
				groups++;
				hi = it->hi;
			} else if (it->hi > hi) {
				hi = it->hi;
			}
			it->group = (uint16_t)(groups - 1);
			group_n[groups - 1]++;
			if (it->decode)
				group_len[groups - 1] += it->len;
			/* what is in place stays with the main CPU, as does what
			   starts past the flash (the second processor stops where the
			   flash ends, split_window(), and the main CPU goes on) */
			if (it->alt || !it->decode || it->src >= cps3.user_size)
				group_ok[groups - 1] = 0;
		}
	}
	/* each group's last entry in the list's order */
	for (i = 0; i < n; i++)
		group_last[split_items[i].group] = (uint16_t)i;
	/* the largest groups first, each to the side with less to decode */
	for (g = 0; g < groups; g++) {
		by_size[g] = (uint16_t)g;
		if (!group_ok[g])
			main_load += group_len[g];
	}
	for (g = 1; g < groups; g++) {
		uint16_t v = by_size[g];
		uint32_t k = g;

		while (k > 0 && group_len[by_size[k - 1]] < group_len[v]) {
			by_size[k] = by_size[k - 1];
			k--;
		}
		by_size[k] = v;
	}
	/* Weight ME at ~3/5 of main CPU throughput on character DMA (ME must
	   writeback-flush every decoded CRAM line to RAM and runs at lower clock
	   when CFW overclocks main CPU), avoiding main-CPU stalls in split_take(). */
	for (g = 0; g < groups; g++) {
		uint32_t gi = by_size[g];

		if (!group_ok[gi])
			continue;
		if ((uint64_t)me_load * 5 < (uint64_t)main_load * 3) {
			group_side[gi] = 1;
			me_load += group_len[gi];
		} else {
			main_load += group_len[gi];
		}
	}
	/* Still far apart (often a list of one entry): the largest entry that
	   is the last in the list's order of a group the main CPU has is
	   shared, the main CPU decoding its start and the second processor the
	   rest, which first reads the start's source without output
	   (split_skim(), at about a quarter of the cost of decoding it). With s
	   bytes to the main CPU, balance the two estimates including the
	   worker's scan of the prefix. The group's other entries must
	   end before the second processor's lines (s grows to that); as they
	   come earlier in the list, doing its bookkeeping after them keeps the
	   list's order. */
	shared = n;
	if ((uint64_t)me_load * 3 < (uint64_t)(main_load + me_load)) {
		int64_t best_skip = 0;

		for (g = 0; g < groups; g++) {
			uint32_t x = group_last[g], k, reach = 0;
			int64_t len, skip;

			if (!group_ok[g] || group_side[g] ||
			    (shared < n && split_items[x].len <= split_items[shared].len))
				continue;
			if (group_n[g] > 1)
				for (k = 0; k < n; k++)
					if (k != x && split_items[k].group == g && split_items[k].hi > reach)
						reach = split_items[k].hi;
			len = split_items[x].len;
			/* With pages resident the main CPU rarely waited for the
			   large shared jobs. Estimate ME throughput at 9/10 for
			   these, retaining 3/5 for short jobs with more overhead.
			   r*(main - len + skip) = me + len - skip + skip/4. */
			if (len >= 256 * 1024)
				skip = ((int64_t)me_load * 10 + 19 * len - (int64_t)main_load * 9) * 2 / 33;
			else
				skip = ((int64_t)me_load * 5 + 8 * len - (int64_t)main_load * 3) * 4 / 27;
			if (skip > len - SPLIT_MIN)
				skip = len - SPLIT_MIN;
			if (skip < SPLIT_MIN)
				continue;
			if (split_items[x].dest + skip < reach) {
				skip = reach - split_items[x].dest;
				if (skip > len - SPLIT_MIN)
					continue;
			}
			shared = x;
			best_skip = skip;
		}
		if (shared < n) {
			uint32_t len = split_items[shared].len;

			group_side[split_items[shared].group] = 2;
			split_shared_skip = (uint32_t)best_skip;
			main_load -= len - (uint32_t)best_skip;
			me_load += len - (uint32_t)best_skip;
		}
	}
	if (me_load < SPLIT_MIN)
		return 0;
	/* an entry's side: its group's, but of a shared group only the shared
	   entry is the second processor's */
#define ITEM_SIDE(k) (group_side[split_items[k].group] == 2 ?                 \
	((k) == shared ? 2u : 0u) : (uint32_t)group_side[split_items[k].group])

	/* the second processor's entries in the list's order: dictionaries
	   first (reading them may evict pages), then the source pages held */
	for (i = 0; i < n; i++) {
		split_item_t *it = &split_items[i];
		uint32_t t;

		if (!ITEM_SIDE(i))
			continue;
		for (t = 0; t < ntables && tables[t] != it->table; t++)
			;
		if (t == ntables) {
			if (ntables == SPLIT_TABLES) {
				group_side[it->group] = 0;
				continue;
			}
			tables[ntables] = it->table;
			split_read_table(it->table, &split_job.tables[ntables]);
			ntables++;
		}
	}
	split_job.user = cps3.user;
	for (i = 0; i < n; i++) {
		split_item_t *it = &split_items[i];
		split_entry_t *e;
		uint32_t t, p, last_page;

		split_slot[i] = 0xffff;
		if (!ITEM_SIDE(i))
			continue;
		if (count == SPLIT_ENTRIES) {
			group_side[it->group] = 0;
			continue;
		}
		e = &split_job.entry[count];
		e->src = it->src;
		e->dest = it->dest;
		e->len = it->len;
		e->skip = ITEM_SIDE(i) == 2 ? split_shared_skip : 0;
		for (t = 0; tables[t] != it->table; t++)
			;
		e->table = (uint16_t)t;
		e->page0 = (uint16_t)npages;
		e->pages = 0;
		if (!cps3.user) {
			last_page = (it->src + it->len - 1) >> CPS3_FLASH_PAGE_SHIFT;
			for (p = it->src >> CPS3_FLASH_PAGE_SHIFT; p <= last_page && npages < SPLIT_PAGES; p++) {
				const uint8_t *ptr = cps3_flash_hold(p);

				if (!ptr)
					break;
				split_job.pages[npages++] = ptr;
				e->pages++;
			}
			/* its first source page is not at hand: the main CPU decodes
			   it, with the rest of its group */
			if (!e->pages) {
				group_side[it->group] = 0;
				continue;
			}
		}
		split_slot[i] = (uint16_t)count++;
	}
	/* the entries the second processor keeps, in the list's order */
	{
		uint32_t k = 0, kept_load = 0;

		for (i = 0; i < n; i++) {
			split_item_t *it = &split_items[i];

			if (!ITEM_SIDE(i) || split_slot[i] == 0xffff)
				continue;
			if (k != split_slot[i])
				split_job.entry[k] = split_job.entry[split_slot[i]];
			split_side[it->index] = (uint8_t)ITEM_SIDE(i);
			kept_load += it->len - split_job.entry[k].skip;
			k++;
		}
		if (kept_load < SPLIT_MIN) {
			for (i = 0; i < n; i++)
				split_side[split_items[i].index] = 0;
			cps3_flash_release();
			return 0;
		}
		count = k;
	}
	memcpy(split_table_at, tables, sizeof(tables[0]) * ntables);

	split_job.cram = cps3.cram;
	split_job.edge = split_edge;
	split_job.user_size = cps3.user_size;
	split_job.count = count;
	split_job.result = split_result;
	split_job.asked = split_asked;
	memset(split_result, 0, sizeof(split_result[0]) * count);
	split_refuse = getenv("CPS3_TEST_REFUSE") != NULL;
	split_served = 0;
	split_nasked = 0;
	if (!w->job_begin(w->ctx, split_work, &split_job, &split_words)) {
		split_words = NULL;
		for (i = 0; i < n; i++)
			split_side[split_items[i].index] = 0;
		cps3_flash_release();
		return 0;
	}
	return 1;
#undef ITEM_SIDE
}

/* the second processor's entry k, as the list would have done it */
static void split_take(uint32_t k)
{
	const cps3_worker_t *w = cps3_job_worker();
	const split_entry_t *e = &split_job.entry[k];
	split_result_t r;

	if (!split_failed && split_words[SPLIT_DONE] <= k) {
		uint64_t t0 = cps3_profile_clock ? cps3_profile_clock() : 0;
		int first = 1;

		while (split_words[SPLIT_DONE] <= k) {
			uint32_t served = split_served;

			split_serve();
			/* the time its page took to read, up to 5 s after the PSP has
			   slept, is not the job's */
			if (split_served != served)
				first = 1;
			if (!w || !w->job_pause(w->ctx, first)) {
				split_failed = 1;
				break;
			}
			first = 0;
		}
		if (cps3_profile_clock)
			cps3_profile.chardma_wait_us += cps3_profile_clock() - t0;
	}
	/* the other processor's lines and result, not our old copies; of a
	   shared entry, only from the line after the one our part ended in
	   (where it ended, char_dma_part(), is where its part began) */
	{
		uint32_t from = e->dest;

		if (e->skip) {
			from = (split_shared_part.d + CPS3_CACHE_LINE - 1) & ~(uint32_t)(CPS3_CACHE_LINE - 1);
			cps3_lines_drop_touching(split_edge, split_edge + SPLIT_EDGE);
		}
		cps3_lines_drop_touching(&split_result[k], &split_result[k] + 1);
		cps3_lines_drop_touching(cps3.cram + from, cps3.cram + e->dest + e->len + SPLIT_RUN_OVER);
	}
	r = split_result[k];
	cps3.chardma_table_address = split_table_at[e->table];
	/* the output made whole first: what the second processor left of an
	   entry it did not finish is not the output, even where the entry had
	   been in place */
	uint32_t there = 0;

	if (e->skip) {
		if (split_failed || !r.end) {
			/* the rest of it here, from where our part ended */
			char_dma_from(split_shared_part.src, split_shared_part.d, e->dest + e->len,
				split_shared_part.last);
		} else {
			/* its bytes of the line our part ended in */
			uint32_t line = r.from & ~(uint32_t)(CPS3_CACHE_LINE - 1), x;

			if (r.from != line)
				for (x = r.from; x < line + CPS3_CACHE_LINE; x++)
					cps3.cram[x ^ 1] = split_edge[(x - line) ^ 1];
			there = e->dest + e->len - r.from;
			cps3.last_normal_byte = (uint8_t)r.last;
		}
	} else if (split_failed) {
		do_char_dma(e->src, e->dest, e->len);
	} else if (!r.end) {
		/* it stopped at a page refused: the rest decoded here (what it
		   took ahead of its output is written over) */
		there = r.at - e->dest;
		char_dma_from(r.src, r.at, e->dest + e->len, r.last);
	} else {
		there = e->len;
		cps3.last_normal_byte = (uint8_t)r.last;
	}
	/* then the list's bookkeeping, as if it had been done in place */
	if (dma_already_done(e->src, e->dest, e->len)) {
		cps3_profile.chardma_skipped += e->len;
		return;
	}
	cps3_profile.chardma_decoded += e->len;
	cps3_profile.chardma_worker += there;
	cps3_cram_invalidate(e->dest, e->len + 0x400);
	dma_note_done(e->src, e->dest, e->len);
}

/* after the list: the second processor's entries done here in order, the
   job ended and the pages it read let go. last_worker: the list's last
   compressed DMA was one of them (else the decoder's last byte is the one
   the main CPU's last left, in *main_last) */
static void split_finish(int last_worker, uint8_t main_last)
{
	const cps3_worker_t *w = cps3_job_worker();
	uint32_t table = cps3.chardma_table_address, k;

	for (k = 0; k < split_job.count; k++)
		split_take(k);
	if (!last_worker)
		cps3.last_normal_byte = main_last;
	cps3.chardma_table_address = table;
	if (w && !split_failed && !w->job_end(w->ctx))
		split_failed = 1;
	split_words = NULL;
	cps3_flash_release();
}

/* uncompressed character DMA (Red Earth): 32-bit halfword byte-swap (Allegrex
   WSBH) directly over dma_window() when 4-byte aligned inside character RAM */
static void do_uncomp_char_dma(uint32_t real_source, uint32_t real_destination, uint32_t real_length)
{
#if CPU_IS_LE
	if (((real_source | real_destination | real_length) & 3) == 0 &&
	    real_destination + real_length <= 0x800000) {
		uint32_t rem = real_length, s = real_source, d = real_destination;
		while (rem) {
			uint32_t win, n, i;
			const uint8_t *sp = dma_window(s, &win);
			uint32_t *dp = (uint32_t *)(cps3.cram + d);

			n = win < rem ? win : rem;
			n &= ~3u;
			if (!n)
				break;
			cps3_lines_new(dp, (uint8_t *)dp + n);
			if (((uintptr_t)sp & 3) == 0) {
				const uint32_t *wp = (const uint32_t *)sp;
				for (i = 0; i < (n >> 2); i++) {
					uint32_t w = wp[i];
					dp[i] = ((w & 0x00ff00ffu) << 8) | ((w >> 8) & 0x00ff00ffu);
				}
			} else {
				for (i = 0; i < n; i += 4) {
					uint32_t w = (uint32_t)sp[i] | ((uint32_t)sp[i + 1] << 8) |
						((uint32_t)sp[i + 2] << 16) | ((uint32_t)sp[i + 3] << 24);
					dp[i >> 2] = ((w & 0x00ff00ffu) << 8) | ((w >> 8) & 0x00ff00ffu);
				}
			}
			s += n;
			d += n;
			rem -= n;
		}
		if (!rem)
			return;
		real_source = s;
		real_destination = d;
		real_length = rem;
	}
#endif
	{
		uint32_t j;
		for (j = 0; j < real_length; j++)
			be16_wr8(cps3.cram, ((real_destination + j) ^ 3) & 0x7fffff,
				user_rd((real_source + j) ^ 3));
	}
}

static void process_character_dma(uint32_t address)
{
	int i, split = split_plan(address), last_worker = 0;
	uint32_t alt = 0;
	uint8_t main_last = cps3.last_normal_byte;

	for (i = 0; i < 0x1000; i += 3) {
		uint32_t dat1 = be16_rd32(cps3.cram, ((i + 0 + address) * 4) & 0x7fffff);
		uint32_t dat2 = be16_rd32(cps3.cram, ((i + 1 + address) * 4) & 0x7fffff);
		uint32_t dat3 = be16_rd32(cps3.cram, ((i + 2 + address) * 4) & 0x7fffff);
		uint32_t real_source      = (dat3 << 1) - 0x400000;
		uint32_t real_destination =  dat2 << 3;
		uint32_t real_length      = (((dat1 & 0x001fffff) + 1) << 3);

		if (dat1 == 0x01000000)
			break;  /* end of list marker */
		if (split)
			split_serve();

		switch (dat1 & 0x00e00000) {
		case 0x00800000:
			cps3.chardma_table_address = real_source;
			cps3_set_irq(CPS3_IRQ_DMA, 1);
			break;
		case 0x00400000:
			if (split && split_side[i / 3] == 2) {
				/* shared: its start here, the rest done after the list */
				last_worker = 1;
				char_dma_part(real_source, real_destination, real_destination + split_shared_skip, 0,
					&split_shared_part);
			} else if (split && split_side[i / 3]) {
				/* the second processor's: done after the list */
				last_worker = 1;
			} else {
				last_worker = 0;
				if (dma_already_done(real_source, real_destination, real_length)) {
					cps3_profile.chardma_skipped += real_length;
				} else {
					cps3_profile.chardma_decoded += real_length;
					do_char_dma(real_source, real_destination, real_length);
					/* RLE runs end less than 64 bytes past the length */
					cps3_cram_invalidate(real_destination, real_length + 0x400);
					dma_note_done(real_source, real_destination, real_length);
				}
				main_last = cps3.last_normal_byte;
			}
			cps3_stats.char_dma_bytes += real_length;
			cps3_set_irq(CPS3_IRQ_DMA, 1);
			break;
		case 0x00600000:
			/* 8bpp DMA decompression (SFIII NG Sean's stage) */
			alt += real_length;
			cps3_profile.chardma_decoded += real_length;
			do_alt_char_dma(real_source, real_destination, real_length);
			/* Include the last pair's possible extra output. */
			cps3_cram_invalidate(real_destination, real_length + 0x400);
			cps3_stats.char_dma_bytes += real_length;
			cps3_set_irq(CPS3_IRQ_DMA, 1);
			break;
		case 0x00000000:
			/* uncompressed transfer (Red Earth) */
			do_uncomp_char_dma(real_source, real_destination, real_length);
			cps3_cram_invalidate(real_destination & ~3u, real_length + 4);
			cps3_set_irq(CPS3_IRQ_DMA, 1);
			break;
		default:
			LOG("Character DMA unknown list command %08x", dat1);
			break;
		}
	}
	cps3_profile.chardma_alt += alt;
	if (split) {
		/* split_finish accounts for the bytes actually completed by the worker. */
		uint32_t before = cps3_profile.chardma_worker;
		split_finish(last_worker, main_last);
		if (alt)
			cps3_profile.chardma_mixed_worker += cps3_profile.chardma_worker - before;
	}
}

/******************************************************************************
	Palette DMA
******************************************************************************/

static inline uint8_t get_fade(int c, int f)
{
	/* bit 6 fade enable, bit 5 fade mode (invert), bits 4-0 fade value */
	if (f & 0x40)
		c = (f & 0x20) ? ((((c ^ 0x1f) * (~f & 0x1f)) >> 5) ^ 0x1f) : (c * (f & 0x1f) >> 5);
	return c;
}

static void palette_dma(SH2 *sh2)
{
	uint32_t i;

	for (i = 0; i < cps3.paldma_length; i++) {
		uint32_t src = (cps3.paldma_source - 0x200000 + i) * 2;
		uint16_t coldata = (uint16_t)((user_rd(src) << 8) | user_rd(src + 1));
		uint32_t r = (coldata & 0x001f) >> 0;
		uint32_t g = (coldata & 0x03e0) >> 5;
		uint32_t b = (coldata & 0x7c00) >> 10;
		uint32_t dst = (cps3.paldma_dest + i) & (CPS3_PAL_ENTRIES - 1);

		if (cps3.paldma_fade & 0x40400040) {
			r = get_fade(r, (cps3.paldma_fade & 0x7f000000) >> 24);
			g = get_fade(g, (cps3.paldma_fade & 0x007f0000) >> 16);
			b = get_fade(b, (cps3.paldma_fade & 0x0000007f) >> 0);
			coldata = (coldata & 0x8000) | (r << 0) | (g << 5) | (b << 10);
		}

		cps3.pal[dst] = coldata;
		cps3.pal_conv[dst] = cps3.color_conv(r << 3, g << 3, b << 3);
	}

	cps3.dma_status |= 4;
	cps3.dma_timer = (25000000 / 1000000) * 100;
	cps3_stats.pal_dma_count++;
	sh2_stop_run(sh2);
}

/******************************************************************************
	Sprite list DMA
******************************************************************************/

static void sprite_list_dma(void)
{
	const uint32_t *spr32 = (const uint32_t *)cps3.spr;
	uint32_t *list32 = (uint32_t *)cps3.sprlist;
	int i;

	for (i = 0; i < 0x2000 / 4; i += 4) {
		uint32_t w0 = spr32[i + 0];
		uint32_t w1 = spr32[i + 1];
		uint32_t w2 = spr32[i + 2];
		uint32_t w3 = spr32[i + 3];
		uint32_t dat, offs, length;

		list32[i + 0] = w0;
		list32[i + 1] = w1;
		list32[i + 2] = w2;
		list32[i + 3] = w3;
#if CPU_IS_LE
		dat = (w0 << 16) | (w0 >> 16);
#else
		dat = w0;
#endif
		if (dat & 0x80000000)
			break;
		offs   = (dat & 0x00007fff) << 2;
		length = (dat & 0x01ff0000) >> 16;
		if ((offs + length * 4) * 4 <= CPS3_SPR_SIZE)
			cps3_copy_new(list32 + offs, spr32 + offs, length * 16);
	}
	memcpy(cps3.vreg_buf, cps3.vreg, sizeof(cps3.vreg));
}

/******************************************************************************
	Board I/O (0x04000000 - 0x05ffffff)
******************************************************************************/

static uint16_t io_read16(uint32_t addr)
{
	switch (addr) {
	case 0x040c0000:
	case 0x040c0002:
	case 0x040c0004:
	case 0x040c0006:
		return 0;
	case 0x040c000c:
		return cps3.dma_status;
	case 0x040c000e:
		return 0;

	case 0x05000000: return ~cps3_input[1];
	case 0x05000002: return ~cps3_input[0];
	case 0x05000004: return ~cps3_input[3];
	case 0x05000006: return ~cps3_input[2];

	case 0x05140000:
	case 0x05140002:
		return 0;   /* CD-ROM */

	default:
		if (addr >= 0x05000a00 && addr < 0x05000a20)
			return 0xffff;
		if (addr >= 0x05001000 && addr < 0x05001204) {
			uint32_t o = addr - 0x05001000;
			if (o >= 0x100 && o < 0x180)
				cps3.eeprom_read = cps3.eeprom[(o - 0x100) >> 1];
			else if (o == 0x202)
				return cps3.eeprom_read;
			return 0;
		}
		LOG("io: read16 %08x", addr);
		break;
	}
	return 0;
}

static void io_write8(uint32_t addr, uint8_t data)
{
	switch (addr) {
	case 0x05050020: cps3.ss_bank_base = (cps3.ss_bank_base & 0x00ffffff) | (data << 24); break;
	case 0x05050021: cps3.ss_bank_base = (cps3.ss_bank_base & 0xff00ffff) | (data << 16); break;
	case 0x05050022: cps3.ss_bank_base = (cps3.ss_bank_base & 0xffff00ff) | (data <<  8); break;
	case 0x05050023: cps3.ss_bank_base = (cps3.ss_bank_base & 0xffffff00) | (data <<  0); break;
	case 0x05050024: cps3.ss_pal_base = (cps3.ss_pal_base & 0x00ff) | (data << 8); break;
	case 0x05050025: cps3.ss_pal_base = (cps3.ss_pal_base & 0xff00) | (data << 0); break;
	case 0x05050026:
	case 0x05050027:
		break;
	default:
		if (addr < 0x05050000 || addr >= 0x05060000)
			LOG("io: write8 %08x=%02x", addr, data);
		break;
	}
}

static void io_write16(uint32_t addr, uint16_t data, SH2 *sh2)
{
	switch (addr) {
	case 0x040c0080: break;
	case 0x040c0082:
		cps3.spritelist_dma_prev = cps3.spritelist_dma;
		cps3.spritelist_dma = data;
		if ((cps3.spritelist_dma & 9) == 8 && (cps3.spritelist_dma_prev & 9) == 9) {
			uint64_t t0 = cps3_profile_clock ? cps3_profile_clock() : 0;
			sprite_list_dma();
			if (cps3_profile_clock)
				cps3_profile.sprdma_us += cps3_profile_clock() - t0;
		}
		break;
	case 0x040c0084: break;
	case 0x040c0086:
		cps3.cram_bank = data & 7;
		break;
	case 0x040c0088:
		cps3.gfxflash_bank = data - 2;
		break;
	case 0x040c0096:
		cps3.chardma_source = data;
		break;
	case 0x040c0098:
		if (data & 0x0040) {
			uint64_t t0 = cps3_profile_clock ? cps3_profile_clock() : 0;
			process_character_dma(cps3.chardma_source | ((data & 0x003f) << 16));
			if (cps3_profile_clock)
				cps3_profile.chardma_us += cps3_profile_clock() - t0;
		}
		break;
	case 0x040c00a0: cps3.paldma_source = (cps3.paldma_source & 0x0000ffff) | (data << 16); break;
	case 0x040c00a2: cps3.paldma_source = (cps3.paldma_source & 0xffff0000) | (data <<  0); break;
	case 0x040c00a4: cps3.paldma_dest = (cps3.paldma_dest & 0x0000ffff) | (data << 16); break;
	case 0x040c00a6: cps3.paldma_dest = (cps3.paldma_dest & 0xffff0000) | (data <<  0); break;
	case 0x040c00a8: cps3.paldma_fade = (cps3.paldma_fade & 0x0000ffff) | (data << 16); break;
	case 0x040c00aa: cps3.paldma_fade = (cps3.paldma_fade & 0xffff0000) | (data <<  0); break;
	case 0x040c00ac: cps3.paldma_length = data; break;
	case 0x040c00ae:
		if (data & 0x0002) {
			uint64_t t0 = cps3_profile_clock ? cps3_profile_clock() : 0;
			palette_dma(sh2);
			if (cps3_profile_clock)
				cps3_profile.paldma_us += cps3_profile_clock() - t0;
		}
		break;

	case 0x04200554:
	case 0x04200aaa:
		break;   /* gfx flash commands */

	case 0x05050020: cps3.ss_bank_base = (cps3.ss_bank_base & 0x0000ffff) | (data << 16); break;
	case 0x05050022: cps3.ss_bank_base = (cps3.ss_bank_base & 0xffff0000) | (data <<  0); break;
	case 0x05050024: cps3.ss_pal_base = data; break;
	case 0x05050026: break;

	case 0x05100000:
		cps3_set_irq(CPS3_IRQ_VBLANK, 0);
		break;
	case 0x05110000:
		cps3_set_irq(CPS3_IRQ_DMA, 0);
		break;

	case 0x05140000:
	case 0x05140002:
		break;   /* CD-ROM */

	default:
		if (addr >= 0x040c0000 && addr < 0x040c0100) {
			cps3.vreg[(addr & 0xff) >> 1] = data;
		} else if (addr >= 0x05000000 && addr < 0x05001000) {
		} else if (addr >= 0x05001000 && addr < 0x05001204) {
			uint32_t o = addr - 0x05001000;
			if (o >= 0x080 && o < 0x100)
				cps3.eeprom[(o - 0x080) >> 1] = data;
		} else if (addr >= 0x05050000 && addr < 0x05060000) {
		} else {
			LOG("io: write16 %08x=%04x", addr, data);
		}
		break;
	}
}

/* direct RAM-like sub regions of the I/O area: returns base, NULL if none */
static inline uint8_t *io_ram_ptr(uint32_t addr, uint32_t *offs)
{
	if ((addr & 0xfff80000u) == 0x04000000u) {
		*offs = addr & (CPS3_SPR_SIZE - 1);
		return cps3.spr;
	}
	if ((addr & 0xfff00000u) == 0x04100000u) {
		*offs = (cps3.cram_bank << 20) | (addr & 0xfffff);
		return cps3.cram;
	}
	if ((addr & 0xffff0000u) == 0x05040000u) {
		*offs = addr & (CPS3_SS_SIZE - 1);
		return cps3.ss;
	}
	return NULL;
}

static u32 REGPARM(2) io_r8(u32 a, SH2 *sh2)
{
	uint32_t addr = a & 0x07ffffff, offs;
	uint8_t *p = io_ram_ptr(addr, &offs);
	(void)sh2;

	if (p)
		return (s8)be16_rd8(p, offs);
	if ((addr >> 18) == (0x04080000 >> 18))
		return (s8)be16_rd8((uint8_t *)cps3.pal, addr & 0x3ffff);
	LOG("io: read8 %08x", addr);
	return 0;
}

static u32 REGPARM(2) io_r16(u32 a, SH2 *sh2)
{
	uint32_t addr = a & 0x07ffffff, offs;
	uint8_t *p = io_ram_ptr(addr, &offs);
	(void)sh2;

	if (p)
		return (s16)*(uint16_t *)(p + (offs & ~1));
	if ((addr >> 18) == (0x04080000 >> 18))
		return (s16)cps3.pal[(addr & 0x3ffff) >> 1];
	if ((addr >> 16) == 0x40e)
		return (s16)cps3_sound_read16(addr & 0x3ff);
	return (s16)io_read16(addr & ~1);
}

static u32 REGPARM(2) io_r32(u32 a, SH2 *sh2)
{
	uint32_t addr = a & 0x07ffffff, offs;
	uint8_t *p = io_ram_ptr(addr, &offs);
	(void)sh2;

	if (p)
		return be16_rd32(p, offs & ~3);
	if ((addr >> 18) == (0x04080000 >> 18))
		return be16_rd32((uint8_t *)cps3.pal, addr & 0x3fffc);
	if ((addr >> 16) == 0x40e) {
		LOG("snd: read32 %08x", addr);
		return 0;
	}
	if (addr == 0x04200000)
		return 0x0404adad;    /* GFX flash ID */
	LOG("io: read32 %08x", addr);
	return 0;
}

static void REGPARM(3) io_w8(u32 a, u32 d, SH2 *sh2)
{
	uint32_t addr = a & 0x07ffffff, offs;
	uint8_t *p = io_ram_ptr(addr, &offs);
	(void)sh2;

	if (p) {
		be16_wr8(p, offs, d);
		if (p == cps3.ss)
			cps3_ss_written(offs);
		else if (p == cps3.cram)
			cps3_cram_invalidate(offs, 1);
		return;
	}
	if ((addr >> 18) == (0x04080000 >> 18) || (addr >> 16) == 0x40e) {
		LOG("io: write8 %08x=%02x (palette/sound)", addr, d & 0xff);
		return;
	}
	io_write8(addr, d);
}

static void REGPARM(3) io_w16(u32 a, u32 d, SH2 *sh2)
{
	uint32_t addr = a & 0x07ffffff, offs;
	uint8_t *p = io_ram_ptr(addr, &offs);

	if (p) {
		*(uint16_t *)(p + (offs & ~1)) = d;
		if (p == cps3.ss)
			cps3_ss_written(offs);
		else if (p == cps3.cram)
			cps3_cram_invalidate(offs, 1);
		return;
	}
	if ((addr >> 18) == (0x04080000 >> 18)) {
		cps3_palette_write((addr & 0x3ffff) >> 1, d);
		return;
	}
	if ((addr >> 16) == 0x40e) {
		cps3_sound_write16(addr & 0x3ff, d);
		return;
	}
	io_write16(addr & ~1, d, sh2);
}

static void REGPARM(3) io_w32(u32 a, u32 d, SH2 *sh2)
{
	uint32_t addr = a & 0x07ffffff, offs;
	uint8_t *p = io_ram_ptr(addr, &offs);
	(void)sh2;

	if (p) {
		be16_wr32(p, offs & ~3, d);
		if (p == cps3.ss)
			cps3_ss_written(offs);
		else if (p == cps3.cram)
			cps3_cram_invalidate(offs, 1);
		return;
	}
	/* palette/sound/registers ignore 32-bit writes (as FBNeo) */
	if (addr != 0x040e0210)
		LOG("io: write32 %08x=%08x", addr, d);
}

/******************************************************************************
	Work RAM, BIOS, program flash, cache RAM, unmapped
******************************************************************************/

static inline void ram_check(u32 a, unsigned len, SH2 *sh2)
{
#ifdef DRC_SH2
	const u8 *p = sh2->p_drcblk_ram;
	if (unlikely(p != NULL)) {
		u32 a1 = a & (CPS3_RAM_SIZE - 1);
		u32 t = p[a1 >> SH2_DRCBLK_RAM_SHIFT];
		if (len == 4)
			t |= p[(a1 + 2) >> SH2_DRCBLK_RAM_SHIFT];
		if (unlikely(t & 0x7f))
			sh2_drc_wcheck_ram(a & ~1, len, sh2);
	}
#else
	(void)a; (void)len; (void)sh2;
#endif
}

static void REGPARM(3) ram_w8(u32 a, u32 d, SH2 *sh2)
{
	cps3.ram[MEM_BE2(a & (CPS3_RAM_SIZE - 1))] = d;
	ram_check(a, 2, sh2);
}

static void REGPARM(3) ram_w16(u32 a, u32 d, SH2 *sh2)
{
	*(uint16_t *)(cps3.ram + (a & (CPS3_RAM_SIZE - 2))) = d;
	ram_check(a, 2, sh2);
}

static void REGPARM(3) ram_w32(u32 a, u32 d, SH2 *sh2)
{
	be16_wr32(cps3.ram, a & (CPS3_RAM_SIZE - 4), d);
	ram_check(a, 4, sh2);
}

static void REGPARM(3) ignore_w(u32 a, u32 d, SH2 *sh2)
{
	(void)a; (void)d; (void)sh2;
}

/* Sets with one program SIMM (8 MB: sfiii, Red Earth) keep only that: the
   empty upper half of the 16 MB program flash reads as FBNeo's zeroed and
   decrypted 16 MB image does, a zero word stored, so its decrypted value is
   the crypt mask itself. It goes through the handlers below (one entry of
   the SH-2 map covers 8 MB), and is made real (prg_upper_real()) only if
   it is written or code runs there. */
static void setup_memory_map(void);

static int prg_upper_real(void)
{
	uint32_t i;

	if (cps3.prg_hi)
		return 1;
	if (cps3.prg_size >= CPS3_PRG_SIZE)
		return 0;
	cps3.prg_hi = malloc(CPS3_PRG_HALF);
	if (!cps3.prg_hi) {
		LOG("prg: no memory for the empty upper half");
		return 0;
	}
	for (i = 0; i < CPS3_PRG_HALF; i += 4)
		be16_wr32(cps3.prg_hi, i, cps3_crypt_mask(i + 0x06000000 + CPS3_PRG_HALF,
			cps3.game->key1, cps3.game->key2));
	setup_memory_map();
	return 1;
}

/* the decrypted program flash word at offs (< 16 MB, a multiple of 4) */
static inline uint32_t prg_word(uint32_t offs)
{
	if (prg_packed) {
		const uint8_t *p = prg_page[offs >> PRG_PAGE_SHIFT];

		if (p)
			return be16_rd32(p, offs & (PRG_PAGE_SIZE - 1));
		/* erased: 0xffffffff stored */
		return ~cps3_crypt_mask(offs + 0x06000000, cps3.game->key1, cps3.game->key2);
	}
	if (offs < cps3.prg_size)
		return be16_rd32(cps3.prg, offs);
	if (cps3.prg_hi)
		return be16_rd32(cps3.prg_hi, offs - CPS3_PRG_HALF);
	return cps3_crypt_mask(offs + 0x06000000, cps3.game->key1, cps3.game->key2);
}

/* the decrypted halfword at offs, as the code fetch reads it */
static inline uint16_t prg_code16(uint32_t offs)
{
	offs &= 0xfffffe;
	if (prg_packed) {
		const uint8_t *p = prg_page[offs >> PRG_PAGE_SHIFT];

		if (p)
			return *(const uint16_t *)(p + (offs & (PRG_PAGE_SIZE - 1)));
	} else if (offs < cps3.prg_size) {
		return *(const uint16_t *)(cps3.prg + offs);
	}
	return (uint16_t)(prg_word(offs & ~3u) >> ((offs & 2) ? 0 : 16));
}

/* a packed set's page pg in memory, an erased one made real: a block
   holding it and a copy of the next page, which code running off its end
   reads (NULL if there is no memory for it) */
static uint8_t *prg_page_real(uint32_t pg)
{
	uint8_t *p;
	uint32_t i;

	if (prg_page[pg])
		return prg_page[pg];
	p = malloc(2 * PRG_PAGE_SIZE);
	if (!p) {
		LOG("prg: no memory for erased page %02x", (unsigned)pg);
		return NULL;
	}
	for (i = 0; i < 2 * PRG_PAGE_SIZE; i += 4)
		be16_wr32(p, i, prg_word(((pg << PRG_PAGE_SHIFT) + i) & (CPS3_PRG_SIZE - 1)));
	prg_page[pg] = p;
	prg_page_own[pg] = 1;
	cps3.prg_held += 2 * PRG_PAGE_SIZE;
	return p;
}

/* program flash read handlers, used by the interpreter (flash status and the
   ROM test hack need to see every access) */
/* program flash word as stored (encrypted), cold miss path kept out of line
   so prg_r8/prg_r16/prg_r32 stay compact in the PSP instruction cache */
static __attribute__((noinline)) uint32_t prg_stored32_miss(uint32_t offs)
{
	uint32_t w, val;
	uint32_t slot = (offs >> 2) & (PRG_STORED_CACHE_SIZE - 1);

	if (prg_packed) {
		const uint8_t *p = prg_page[offs >> PRG_PAGE_SHIFT];
		if (!p)
			return 0xffffffffu;
		w = be16_rd32(p, offs & (PRG_PAGE_SIZE - 1));
	} else if (offs < cps3.prg_size) {
		w = be16_rd32(cps3.prg, offs);
	} else if (cps3.prg_hi) {
		w = be16_rd32(cps3.prg_hi, offs - CPS3_PRG_HALF);
	} else {
		return 0;
	}
	val = w ^ crypt_mask_inline(offs + 0x06000000, cps3.game->key1, cps3.game->key2);
	prg_stored_cache[slot].offs = offs;
	prg_stored_cache[slot].val = val;
	return val;
}

static inline uint32_t prg_stored32(uint32_t offs)
{
	uint32_t slot = (offs >> 2) & (PRG_STORED_CACHE_SIZE - 1);
	if (likely(prg_stored_cache[slot].offs == offs))
		return prg_stored_cache[slot].val;
	return prg_stored32_miss(offs);
}

/* what a data read of the program flash returns */
static inline uint32_t prg_data32(uint32_t offs)
{
	return prg_split ? prg_stored32(offs) : prg_word(offs);
}

static u32 REGPARM(2) prg_r8(u32 a, SH2 *sh2)
{
	uint32_t offs = a & 0xffffff;

	(void)sh2;
	if (prg_split || offs >= cps3.prg_size)
		return (s8)(prg_data32(offs & ~3u) >> (24 - 8 * (a & 3)));
	return (s8)be16_rd8(cps3.prg, offs);
}

static u32 REGPARM(2) prg_r16(u32 a, SH2 *sh2)
{
	uint32_t offs = a & 0xfffffe;

	(void)sh2;
	if (prg_split || offs >= cps3.prg_size)
		return (s16)(prg_data32(offs & ~3u) >> ((a & 2) ? 0 : 16));
	return (s16)*(uint16_t *)(cps3.prg + offs);
}

static u32 REGPARM(2) prg_r32(u32 a, SH2 *sh2)
{
	uint32_t offs = a & 0xfffffc;

	if (likely(cps3.main_flash.flash_mode == FM_NORMAL)) {
		if (prg_split)
			return prg_stored32(offs);
		{
			uint32_t pc = sh2->ppc + 2;
			if (pc == cps3.game->bios_test_hack || pc == cps3.game->game_test_hack)
				/* the ROM checksum test reads undecrypted data */
				return prg_stored32(offs);
		}
		return prg_word(offs);
	}
	return flash_read(&cps3.main_flash, a);
}

static void REGPARM(3) prg_w8(u32 a, u32 d, SH2 *sh2)
{
	(void)sh2;
	LOG("prg: write8 %08x=%02x", a, d & 0xff);
}

static void REGPARM(3) prg_w16(u32 a, u32 d, SH2 *sh2)
{
	(void)sh2;
	LOG("prg: write16 %08x=%04x", a, d & 0xffff);
}

static void REGPARM(3) prg_w32(u32 a, u32 d, SH2 *sh2)
{
	uint32_t offs = a & 0xfffffc;

	flash_write(&cps3.main_flash, a & 0xffffff, d);
	if (cps3.main_flash.flash_mode == FM_NORMAL) {
		LOG("prg: write32 %08x=%08x", a, d);
		prg_stored_cache[(offs >> 2) & (PRG_STORED_CACHE_SIZE - 1)].offs = 0xffffffffu;
		d ^= cps3_crypt_mask(offs + 0x06000000, cps3.game->key1, cps3.game->key2);
		if (prg_packed) {
			uint8_t *p = prg_page_real(offs >> PRG_PAGE_SHIFT);

			if (p)
				be16_wr32(p, offs & (PRG_PAGE_SIZE - 1), d);
		} else if (offs < cps3.prg_size)
			be16_wr32(cps3.prg, offs, d);
		else if (prg_upper_real())
			be16_wr32(cps3.prg_hi, offs - CPS3_PRG_HALF, d);
#ifdef DRC_SH2
		if (cps3.cfg.use_drc) {
			sh2_drc_flush_all();
			/* the code that did this is still running: leave it, and what
			   it is linked to, at the next block */
			sh2_stop_run(sh2);
		}
#endif
	}
}

static void REGPARM(3) c000_w8(u32 a, u32 d, SH2 *sh2)
{
	(void)sh2;
	LOG("c0: write8 %08x=%02x", a, d & 0xff);
}

static void REGPARM(3) c000_w16(u32 a, u32 d, SH2 *sh2)
{
	(void)sh2;
	LOG("c0: write16 %08x=%04x", a, d & 0xffff);
}

static void REGPARM(3) c000_w32(u32 a, u32 d, SH2 *sh2)
{
	if ((a & 0xfffffc00) == 0xc0000000) {
		uint32_t offs = a & 0x3fc;
		be16_wr32(cps3.c000, offs, d);
		be16_wr32(cps3.c000_d, offs, d ^ cps3_crypt_mask(a & ~3, cps3.game->key1, cps3.game->key2));
#ifdef DRC_SH2
		{
			const u8 *p = sh2_drc_mem->drcblk_da[0];
			if (p[offs >> SH2_DRCBLK_DA_SHIFT] | p[(offs + 2) >> SH2_DRCBLK_DA_SHIFT])
				sh2_drc_wcheck_da(a, 4, sh2);
		}
#endif
		return;
	}
	LOG("c0: write32 %08x=%08x", a, d);
}

static u32 REGPARM(2) unmapped_r8(u32 a, SH2 *sh2)
{
	(void)sh2;
	LOG("unmapped read8 %08x", a);
	return 0;
}

static u32 REGPARM(2) unmapped_r16(u32 a, SH2 *sh2)
{
	(void)sh2;
	LOG("unmapped read16 %08x", a);
	return 0;
}

static u32 REGPARM(2) unmapped_r32(u32 a, SH2 *sh2)
{
	(void)sh2;
	LOG("unmapped read32 %08x", a);
	return 0;
}

static void REGPARM(3) unmapped_w(u32 a, u32 d, SH2 *sh2)
{
	(void)sh2;
	LOG("unmapped write %08x=%08x", a, d);
}

/******************************************************************************
	Memory map
******************************************************************************/

static void map_mem(int idx, void *mem, u32 mask)
{
	rmap8[idx].addr = rmap16[idx].addr = rmap32[idx].addr = MAP_MEMORY(mem);
	rmap8[idx].mask = mask;
	rmap16[idx].mask = mask & ~1;
	rmap32[idx].mask = mask & ~3;
}

static void map_rhandler(int idx, void *h8, void *h16, void *h32)
{
	rmap8[idx].addr = MAP_HANDLER(h8);
	rmap16[idx].addr = MAP_HANDLER(h16);
	rmap32[idx].addr = MAP_HANDLER(h32);
	rmap8[idx].mask = rmap16[idx].mask = rmap32[idx].mask = 0;
}

static void map_whandler(int idx, void *h8, void *h16, void *h32)
{
	wmap8[idx] = h8;
	wmap16[idx] = h16;
	wmap32[idx] = h32;
}

static void setup_memory_map(void)
{
	int i, base;

	for (i = 0; i < (int)RMAP_ENTRIES; i++) {
		map_rhandler(i, unmapped_r8, unmapped_r16, unmapped_r32);
		map_whandler(i, unmapped_w, unmapped_w, unmapped_w);
	}

	/* user space 0x00000000-0x07ffffff, mirrored by A27-A29; entry i is the
	   8 MB from i << SH2_READ_SHIFT */
	for (i = 0; i < (int)(0x40000000u >> SH2_READ_SHIFT); i++) {
		uint32_t a = (uint32_t)i << SH2_READ_SHIFT;

		base = (a >> 25) & 3;
		switch (base) {
		case 0:   /* BIOS */
			map_mem(i, cps3.bios, CPS3_BIOS_SIZE - 1);
			map_whandler(i, ignore_w, ignore_w, ignore_w);
			break;
		case 1:   /* work RAM */
			map_mem(i, cps3.ram, CPS3_RAM_SIZE - 1);
			map_whandler(i, ram_w8, ram_w16, ram_w32);
			break;
		case 2:   /* board I/O, video, sound */
			map_rhandler(i, io_r8, io_r16, io_r32);
			map_whandler(i, io_w8, io_w16, io_w32);
			break;
		case 3:   /* program flash (16 MB, mirrored) */
			if (prg_read_direct && (a & 0xffffff) < cps3.prg_size)
				map_mem(i, cps3.prg, cps3.prg_size - 1);
			else if (prg_read_direct && cps3.prg_hi)
				map_mem(i, cps3.prg_hi, CPS3_PRG_HALF - 1);
			else
				map_rhandler(i, prg_r8, prg_r16, prg_r32);
			map_whandler(i, prg_w8, prg_w16, prg_w32);
			break;
		}
	}

	/* SH-2 cache RAM used as on-chip RAM, 0xc0000000-0xdfffffff */
	for (i = 0xc0000000u >> SH2_READ_SHIFT; i < (int)(0xe0000000u >> SH2_READ_SHIFT); i++) {
		map_mem(i, cps3.c000, CPS3_C000_SIZE - 1);
		map_whandler(i, c000_w8, c000_w16, c000_w32);
	}

	/* SH-2 on-chip peripherals, 0xe0000000-0xffffffff */
	for (i = 0xe0000000u >> SH2_READ_SHIFT; i < (int)RMAP_ENTRIES; i++) {
		map_rhandler(i, cps3_sh2soc_read8, cps3_sh2soc_read16, cps3_sh2soc_read32);
		map_whandler(i, cps3_sh2soc_write8, cps3_sh2soc_write16, cps3_sh2soc_write32);
	}

	msh2.read8_map = rmap8;
	msh2.read16_map = rmap16;
	msh2.read32_map = rmap32;
	msh2.write8_tab = (const void **)(void *)wmap8;
	msh2.write16_tab = (const void **)(void *)wmap16;
	msh2.write32_tab = (const void **)(void *)wmap32;

	msh2.p_bios = cps3.bios;
	msh2.p_da = NULL;
	msh2.p_sdram = cps3.ram;
	/* no direct data reads from the decrypted copy when data must come from
	   the stored image */
	msh2.p_rom = prg_split ? NULL : cps3.prg;
	msh2.p_dram = cps3.spr;
#ifdef DRC_SH2
	sh2_drc_mem_setup(&msh2);
#endif
}

/* ---- hooks used by the interpreter and the recompiler ---- */

u32 REGPARM(2) sh2_host_read8(u32 a, SH2 *sh2)
{
	const sh2_memmap *m = &rmap8[a >> SH2_READ_SHIFT];
	uptr p = m->addr;

	if (unlikely(a == speedup_addr) && sh2->pc == speedup_pc)
		sh2_burn_until_int(sh2);
	if (!map_flag_set(p))
		return *(s8 *)((p << 1) + MEM_BE2(a & m->mask));
	return ((u32 REGPARM(2) (*)(u32, SH2 *))(p << 1))(a, sh2);
}

u32 REGPARM(2) sh2_host_read16(u32 a, SH2 *sh2)
{
	const sh2_memmap *m = &rmap16[a >> SH2_READ_SHIFT];
	uptr p = m->addr;

	if (unlikely(a == speedup_addr) && sh2->pc == speedup_pc)
		sh2_burn_until_int(sh2);
	if (!map_flag_set(p))
		return *(s16 *)((p << 1) + (a & m->mask));
	return ((u32 REGPARM(2) (*)(u32, SH2 *))(p << 1))(a, sh2);
}

u32 REGPARM(2) sh2_host_read32(u32 a, SH2 *sh2)
{
	const sh2_memmap *m = &rmap32[a >> SH2_READ_SHIFT];
	uptr p = m->addr;

	if (unlikely(a == speedup_addr) && sh2->pc == speedup_pc)
		sh2_burn_until_int(sh2);
	if (!map_flag_set(p)) {
		u32 *pd = (u32 *)((p << 1) + (a & m->mask));
		return CPU_BE2(*pd);
	}
	return ((u32 REGPARM(2) (*)(u32, SH2 *))(p << 1))(a, sh2);
}

void REGPARM(3) sh2_host_write8(u32 a, u32 d, SH2 *sh2)
{
	((void REGPARM(3) (*)(u32, u32, SH2 *))wmap8[a >> SH2_WRITE_SHIFT])(a, d, sh2);
}

void REGPARM(3) sh2_host_write16(u32 a, u32 d, SH2 *sh2)
{
	((void REGPARM(3) (*)(u32, u32, SH2 *))wmap16[a >> SH2_WRITE_SHIFT])(a, d, sh2);
}

void REGPARM(3) sh2_host_write32(u32 a, u32 d, SH2 *sh2)
{
	((void REGPARM(3) (*)(u32, u32, SH2 *))wmap32[a >> SH2_WRITE_SHIFT])(a, d, sh2);
}

int sh2_host_split_code_data;

/* "special" sets (SFIII 2nd Impact) execute the decrypted program but read
   data from the flash as stored; every set does so in the cache RAM */
u32 REGPARM(2) sh2_host_fetch16(u32 a, SH2 *sh2)
{
	if (prg_split && a < 0x40000000 && ((a >> 25) & 3) == 3)
		return prg_code16(a);
	if (unlikely((a & 0xf0000000) == 0xc0000000))
		return *(uint16_t *)(cps3.c000_d + (a & (CPS3_C000_SIZE - 2)));
	return sh2_host_read16(a, sh2);
}

void *sh2_host_get_mem_ptr(u32 a, u32 *mask, SH2 *sh2)
{
	(void)sh2;
	if (a < 0x20000000 || (a >= 0x20000000 && a < 0x40000000)) {
		switch ((a >> 25) & 3) {
		case 0: *mask = CPS3_BIOS_SIZE - 1; return cps3.bios;
		case 1: *mask = CPS3_RAM_SIZE - 1; return cps3.ram;
		case 3:   /* code fetch: decrypted */
			if (prg_packed) {
				uint32_t pg = (a & 0xffffff) >> PRG_PAGE_SHIFT;
				uint8_t *p = prg_page_real(pg);

				if (!p)
					return (void *)-1;
				/* the base for which base + (a & mask) is the code at a; the
				   page is followed by the next kept one or a copy of the next */
				*mask = CPS3_PRG_SIZE - 1;
				return (void *)((uintptr_t)p - (pg << PRG_PAGE_SHIFT));
			}
			if ((a & 0xffffff) < cps3.prg_size) {
				*mask = cps3.prg_size - 1;
				return cps3.prg;
			}
			if (!prg_upper_real())
				return (void *)-1;
			*mask = CPS3_PRG_HALF - 1;
			return cps3.prg_hi;
		default: break;
		}
	} else if ((a & 0xf0000000) == 0xc0000000) {
		*mask = CPS3_C000_SIZE - 1;
		return cps3.c000_d;                                 /* code fetch: decrypted */
	}
	return (void *)-1;
}

int sh2_host_mem_is_rom(u32 a, SH2 *sh2)
{
	(void)sh2;
	if (a >= 0x40000000 || ((a >> 25) & 3) != 3)
		return 0;
	if (prg_read_direct)
		return (a & 0xffffff) < cps3.prg_size;
	return prg_split && cps3.cfg.use_drc && cps3.main_flash.flash_mode == FM_NORMAL;
}

/* FBNeo's idle detection for the recompiler: the hooked instruction is the
   load at speedup_code - 2; when it reads speedup_ram the game is waiting
   for the next interrupt */
void REGPARM(2) sh2_host_pc_hook(SH2 *sh2, u32 rm)
{
	uint16_t op = prg_code16(hook_load_pc);
	uint32_t addr;

	/* rm: the load's address register (sh2_host_hook_reg) */
	if ((op & 0xf000) == 0x6000 && (op & 0xf) <= 2)          /* MOV.x @Rm,Rn */
		addr = rm;
	else if ((op & 0xf000) == 0x5000)                          /* MOV.L @(d,Rm),Rn */
		addr = rm + (op & 15) * 4;
	else
		return;
	if ((addr & 0xc7ffffff) != hook_ram_addr)
		return;

	cps3.sh2_idle = 1;
	DRC_SAVE_SR(sh2);
	sh2_end_run(sh2, 0);
	DRC_RESTORE_SR(sh2);
}

/* FBNeo's speedup fires on a read of speedup_ram while the SH-2 PC register
   holds speedup_code: either the load just before speedup_code, or the load
   in the delay slot of a branch to speedup_code (Red Earth), where the PC
   already holds the branch target. Returns where the recompiler must run
   the check - the load itself, or the branch, whose delay slot's address
   register is already set - and the load's address in *load_pc. */
static int is_idle_load(uint16_t op)
{
	return ((op & 0xf000) == 0x6000 && (op & 0xf) <= 2) ||    /* MOV.x @Rm,Rn */
	       (op & 0xf000) == 0x5000;                             /* MOV.L @(d,Rm),Rn */
}

static uint32_t find_idle_hook(uint32_t code, uint32_t *load_pc)
{
	uint32_t pc;

	*load_pc = 0;
	if (!code)
		return 0;
	if (is_idle_load(prg_code16(code - 2))) {
		*load_pc = code - 2;
		return code - 2;
	}
	for (pc = code - 0x1000; pc != code + 0x1000; pc += 2) {
		uint16_t op = prg_code16(pc);
		int32_t disp;

		if ((op & 0xe000) == 0xa000)                     /* BRA, BSR */
			disp = (int32_t)((op & 0xfff) << 20) >> 20;
		else if ((op & 0xfd00) == 0x8d00)                /* BT/S, BF/S */
			disp = (int8_t)(op & 0xff);
		else
			continue;
		if (pc + 4 + disp * 2 == code &&
		    is_idle_load(prg_code16(pc + 2))) {
			*load_pc = pc + 2;
			return pc;
		}
	}
	return 0;
}

/* poll loop detection: the recompiler calls these after each read in a
   detected busy-wait loop over directly mapped memory, but not for constant
   addresses in work RAM, which it reads in line. The first read after the
   loop was entered has the flag for "not polling" set, and starts the count
   of its turns. A turn takes nothing over from the one before but the value
   read and T, Q and M of SR, so once eight have read the same address and not
   left the loop, it repeats until an interrupt changes something. */
static void poll_detect(u32 a, SH2 *sh2)
{
	u32 cycles_done = sh2_cycles_done(sh2);

	if (sh2_not_polling(sh2) || a != (u32)cps3.poll_addr || cycles_done - cps3.poll_cycles > 20) {
		cps3.poll_cnt = 0;
		cps3.poll_addr = a;
	} else if (++cps3.poll_cnt >= 8) {
		cps3.poll_cnt = 0;
		cps3.sh2_idle = 1;
		sh2_end_run(sh2, 0);
	}
	cps3.poll_cycles = cycles_done;
	sh2_set_polling(sh2);
}

u32 REGPARM(3) sh2_host_poll_memory8(u32 a, u32 d, SH2 *sh2)
{
	DRC_SAVE_SR(sh2);
	poll_detect(a, sh2);
	DRC_RESTORE_SR(sh2);
	return d;
}

u32 REGPARM(3) sh2_host_poll_memory16(u32 a, u32 d, SH2 *sh2)
{
	DRC_SAVE_SR(sh2);
	poll_detect(a, sh2);
	DRC_RESTORE_SR(sh2);
	return d;
}

u32 REGPARM(3) sh2_host_poll_memory32(u32 a, u32 d, SH2 *sh2)
{
	DRC_SAVE_SR(sh2);
	poll_detect(a, sh2);
	DRC_RESTORE_SR(sh2);
	return d;
}

/******************************************************************************
	ROM loading
******************************************************************************/

int cps3_game_rom_layout(const cps3_game_t *g, int index, cps3_rom_layout_t *layout)
{
	uint32_t bios_off = 0, prg_off = 0, gfx_off = 0;
	int i, prg_n = 0, gfx_n = 0;

	if (!g || index < 0 || index >= g->rom_count)
		return 0;

	for (i = 0; i <= index; i++) {
		const cps3_rom_t *r = &g->roms[i];
		layout->dst = NULL;
		layout->offset = 0;
		layout->stride = 1;
		layout->type = r->type;
		switch (r->type) {
		case CPS3_ROM_BIOS:
			layout->offset = bios_off;
			bios_off += r->size;
			break;
		case CPS3_ROM_PRG:
			if (r->size == 0x800000) {
				layout->offset = prg_off;
				prg_off += r->size;
			} else {
				layout->offset = prg_off + (prg_n & 3);
				layout->stride = 4;
				if ((prg_n & 3) == 3)
					prg_off += r->size * 4;
				prg_n++;
			}
			break;
		case CPS3_ROM_GFX:
			if (r->size == 0x800000) {
				layout->offset = gfx_off;
				gfx_off += r->size;
			} else {
				layout->offset = gfx_off + (gfx_n & 1);
				layout->stride = 2;
				if (gfx_n & 1)
					gfx_off += r->size * 2;
				gfx_n++;
			}
			break;
		}
	}
	return 1;
}

int cps3_rom_layout(int index, cps3_rom_layout_t *layout)
{
	if (!cps3_game_rom_layout(cps3.game, index, layout))
		return 0;
	switch (layout->type) {
	case CPS3_ROM_BIOS: layout->dst = cps3.bios; break;
	case CPS3_ROM_PRG:  layout->dst = cps3.prg; break;
	case CPS3_ROM_GFX:  layout->dst = cps3.user; break;   /* NULL when paged */
	}
	return 1;
}

uint32_t cps3_game_user_size(const cps3_game_t *g)
{
	uint32_t size = 0;
	int i;

	for (i = 0; i < g->rom_count; i++)
		if (g->roms[i].type == CPS3_ROM_GFX)
			size += g->roms[i].size;
	return size;
}

void cps3_rom_place(int index, const uint8_t *data, uint32_t size)
{
	cps3_rom_layout_t l;
	uint32_t i;

	if (!cps3_rom_layout(index, &l) || !l.dst)
		return;
	if (l.stride == 1) {
		memcpy(l.dst + l.offset, data, size);
	} else {
		uint8_t *d = l.dst + l.offset;
		for (i = 0; i < size; i++, d += l.stride)
			*d = data[i];
	}
}

/******************************************************************************
	Init / reset / frame
******************************************************************************/

/******************************************************************************
	Recompiler warm-up
******************************************************************************/

/* The start of each block the recompiler translates in the BIOS or program
   flash (read-only code), in order and once: the front end keeps the list
   for the game's next session and has those blocks translated before the
   emulation starts (cps3_drc_pretranslate()), so that code the game ran
   before is not translated in the middle of a scene. */
#define DRC_LIST_MAX CPS3_DRC_LIST_MAX
static uint32_t drc_list[DRC_LIST_MAX], drc_list_count;
static uint32_t drc_seen[2 * DRC_LIST_MAX];   /* pc + 1; 0: empty */

static int drc_code_is_rom(uint32_t pc)
{
	uint32_t region = (pc >> 25) & 3;

	return pc < 0x40000000 && !(pc & 1) && (region == 0 || region == 3);
}

#ifdef DRC_SH2
static void drc_note(u32 pc)
{
	uint32_t mask = 2 * DRC_LIST_MAX - 1, h = ((pc >> 1) * 2654435761u) & mask;

	if (!drc_code_is_rom(pc) || drc_list_count == DRC_LIST_MAX)
		return;
	for (; drc_seen[h]; h = (h + 1) & mask)
		if (drc_seen[h] == pc + 1)
			return;
	drc_seen[h] = pc + 1;
	drc_list[drc_list_count++] = pc;
}
#endif

/* the list file: "NJDRC" 1 0 0, the set's name in 16 bytes, the count and
   the addresses, little-endian words */
static const uint8_t drc_magic[8] = { 'N', 'J', 'D', 'R', 'C', 1, 0, 0 };

static int drc_get32(FILE *f, uint32_t *v)
{
	uint8_t b[4];

	if (fread(b, 1, 4, f) != 4)
		return 0;
	*v = b[0] | (b[1] << 8) | (b[2] << 16) | ((uint32_t)b[3] << 24);
	return 1;
}

static int drc_put32(FILE *f, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };

	return fwrite(b, 1, 4, f) == 4;
}

uint32_t cps3_drc_list_load(const char *path, const char *set, uint32_t *pcs, uint32_t max)
{
	uint8_t magic[8];
	char name[16];
	uint32_t count, i;
	FILE *f = fopen(path, "rb");

	if (!f)
		return 0;
	if (fread(magic, 1, 8, f) != 8 || memcmp(magic, drc_magic, 8) ||
	    fread(name, 1, 16, f) != 16 || strncmp(name, set, 16) ||
	    !drc_get32(f, &count) || count > max) {
		fclose(f);
		return 0;
	}
	for (i = 0; i < count; i++)
		if (!drc_get32(f, &pcs[i]) || !drc_code_is_rom(pcs[i]))
			break;
	fclose(f);
	return i == count ? count : 0;
}

/* Older builds could save the previous game's PCs under the next game's
   name after a failed load. Even after playing, those PCs stay at the
   front of the list. Compare boot addresses, ignoring ordering. The
   three SFIII seeds share only 18 of their first 128 addresses. */
uint32_t cps3_drc_list_seed(const char *path, const char *set, uint32_t *pcs,
	uint32_t max, uint32_t loaded)
{
	enum { BOOT = 128 };
	uint32_t *seed, n, i, j, matches = 0;

	if (!loaded)
		return cps3_drc_list_load(path, set, pcs, max);
	if (loaded < BOOT || max < BOOT || max > DRC_LIST_MAX)
		return 0;
	/* A missing or incomplete seed must leave the personal list intact. */
	seed = malloc(max * sizeof(*seed));
	if (!seed)
		return 0;
	n = cps3_drc_list_load(path, set, seed, max);
	if (n >= BOOT) {
		for (i = 0; i < BOOT; i++)
			for (j = 0; j < BOOT; j++)
				if (pcs[i] == seed[j]) {
					matches++;
					break;
				}
	}
	if (n >= BOOT && matches < BOOT / 4)
		memcpy(pcs, seed, n * sizeof(*pcs));
	else
		n = 0;
	free(seed);
	return n;
}

int cps3_drc_list_save(const char *path, const char *set)
{
	char name[16];
	uint32_t i;
	int ok;
	FILE *f;

	if (!drc_list_count || !cps3.game || strcmp(set, cps3.game->name))
		return 0;
	f = fopen(path, "wb");
	if (!f)
		return 0;
	memset(name, 0, sizeof(name));
	strncpy(name, set, sizeof(name) - 1);
	ok = fwrite(drc_magic, 1, 8, f) == 8 && fwrite(name, 1, 16, f) == 16 &&
		drc_put32(f, drc_list_count);
	for (i = 0; ok && i < drc_list_count; i++)
		ok = drc_put32(f, drc_list[i]);
	if (fclose(f) != 0)
		ok = 0;
	return ok;
}

const uint32_t *cps3_drc_blocks(uint32_t *count)
{
	*count = drc_list_count;
	return drc_list;
}

/* Translating ahead: the list's blocks one at a time, in its order,
   skipping those already translated, until 85% of a ring is in use: the
   rest is left for what the session translates itself (a session adds a
   few hundred blocks to a list; blocks past a full ring push the oldest
   out). */
static const uint32_t *ahead_pcs;
static uint32_t ahead_count, ahead_next;

void cps3_drc_ahead_begin(const uint32_t *pcs, uint32_t count)
{
	ahead_pcs = pcs;
	ahead_count = count;
	ahead_next = 0;
#ifdef DRC_SH2
	{
		uint32_t i;

		if (!cps3.cfg.use_drc) {
			ahead_count = 0;
			return;
		}
		/* the whole list kept, also what is not translated */
		for (i = 0; i < count; i++)
			drc_note(pcs[i]);
	}
#endif
}

int cps3_drc_ahead(void)
{
#ifdef DRC_SH2
	while (ahead_next < ahead_count) {
		uint32_t pc = ahead_pcs[ahead_next++];
		int cu = 0, cs = 0, b = 0, bm = 0, e = 0, em = 0;

		if (!drc_code_is_rom(pc))
			continue;
		sh2_drc_get_stats(0, &cu, &cs, &b, &bm, &e, &em);
		if (cu > cs / 20 * 17 || b > bm / 20 * 17 || e > em / 20 * 17) {
			ahead_next = ahead_count;
			break;
		}
		if (sh2_drc_pretranslate(&msh2, pc))
			return 1;
	}
#endif
	return 0;
}

uint32_t cps3_drc_ahead_left(void)
{
	return ahead_count - ahead_next;
}

uint32_t cps3_drc_pretranslate(const uint32_t *pcs, uint32_t count)
{
	uint32_t done = 0;

	cps3_drc_ahead_begin(pcs, count);
	while (cps3_drc_ahead())
		done++;
	return done;
}

int cps3_init(const cps3_game_t *game, const cps3_config_t *config)
{
	int i;

	memset(&cps3, 0, sizeof(cps3));
	cps3.game = game;
	if (config)
		cps3.cfg = *config;
	if (!cps3.cfg.cycles_per_frame)
		cps3.cfg.cycles_per_frame = (uint32_t)(CPS3_SH2_CLOCK / CPS3_FPS);
	cps3_region = game->default_region;

	cps3.user_size = 0;
	for (i = 0; i < game->rom_count; i++)
		if (game->roms[i].type == CPS3_ROM_GFX)
			cps3.user_size += game->roms[i].size;

	/* the program SIMMs the set has: 8 or 16 MB */
	cps3.prg_size = CPS3_PRG_HALF;
	cps3.prg_hi = NULL;
	for (i = 0; i < game->rom_count; i++) {
		cps3_rom_layout_t l;

		if (game->roms[i].type == CPS3_ROM_PRG && cps3_game_rom_layout(game, i, &l) &&
		    l.offset + (game->roms[i].size - 1) * l.stride + 1 > CPS3_PRG_HALF)
			cps3.prg_size = CPS3_PRG_SIZE;
	}

	cps3.bios    = calloc(1, CPS3_BIOS_SIZE);
	cps3.prg     = calloc(1, cps3.prg_size);
	cps3.prg_held = cps3.prg_size;
	cps3.ram     = calloc(1, CPS3_RAM_SIZE);
	prg_stored_cache_clear();
	spr_alloc     = calloc(1, CPS3_SPR_SIZE + CPS3_CACHE_LINE);
	cps3.spr      = spr_alloc ? (uint8_t *)(((uintptr_t)spr_alloc + CPS3_CACHE_LINE - 1) &
		~(uintptr_t)(CPS3_CACHE_LINE - 1)) : NULL;
	sprlist_alloc = calloc(1, CPS3_SPR_SIZE + CPS3_CACHE_LINE);
	cps3.sprlist  = sprlist_alloc ? (uint8_t *)(((uintptr_t)sprlist_alloc + CPS3_CACHE_LINE - 1) &
		~(uintptr_t)(CPS3_CACHE_LINE - 1)) : NULL;
	cram_alloc   = calloc(1, CPS3_CRAM_SIZE + CPS3_CACHE_LINE);
	cps3.cram    = cram_alloc ? (uint8_t *)(((uintptr_t)cram_alloc + CPS3_CACHE_LINE - 1) &
		~(uintptr_t)(CPS3_CACHE_LINE - 1)) : NULL;
	cps3.ss      = calloc(1, CPS3_SS_SIZE);
	cps3.pal     = calloc(CPS3_PAL_ENTRIES, sizeof(uint16_t));
	/* Align the converted palette to 256 colours so rgb_pen() can OR
	   an eight-bit pen directly into a palette's halfword address. */
	pal_conv_alloc = calloc(CPS3_PAL_ENTRIES + 2 + 255, sizeof(uint16_t));
	cps3.pal_conv = pal_conv_alloc ? (uint16_t *)(((uintptr_t)pal_conv_alloc + 511) &
		~(uintptr_t)511) : NULL;

	/* fixed allocations first; the flash page pool takes what is left */
	if (!cps3_video_init() || sh2_init(&msh2, 0, &ssh2) != 0) {
		cps3_exit();
		return 0;
	}
	if (!cps3_flash_init(&cps3.cfg) ||
	    !cps3.bios || !cps3.prg || !cps3.ram || !cps3.spr ||
	    !cps3.sprlist || !cps3.cram || !cps3.ss || !cps3.pal || !cps3.pal_conv) {
		cps3_exit();
		return 0;
	}
	return 1;
}

static void patch_region(void)
{
	const cps3_game_t *g = cps3.game;

	if (g->region_address) {
		uint32_t ra = g->region_address ^ 3;
		uint8_t v = be16_rd8(cps3.bios, ra);
		be16_wr8(cps3.bios, ra, (v & 0xf0) | (cps3_region & 0x7f));
		if (g->ncd_address) {
			uint32_t na = g->ncd_address ^ 3;
			v = be16_rd8(cps3.bios, na);
			if (cps3_region & 0x10)
				v |= 0x01;
			else
				v &= 0xfe;
			be16_wr8(cps3.bios, na, v);
		}
	}
}

static uint32_t fnv32(const uint8_t *p, uint32_t n)
{
	uint32_t h = 2166136261u;
	while (n--)
		h = (h ^ *p++) * 16777619u;
	return h;
}

int cps3_finish_load(void)
{
	if (getenv("CPS3_DEBUG_HASH"))
		fprintf(stderr, "cps3: bios %08x prg %08x user %08x (%u bytes)\n",
			(unsigned)fnv32(cps3.bios, CPS3_BIOS_SIZE), (unsigned)fnv32(cps3.prg, cps3.prg_size),
			(unsigned)(cps3.user ? fnv32(cps3.user, cps3.user_size) : 0), (unsigned)cps3.user_size);
	if (!cps3_flash_preload())
		fprintf(stderr, "cps3: warning: failed to read the flash image\n");
	bytes_to_be16(cps3.bios, CPS3_BIOS_SIZE);
	decrypt_bios();
	bytes_to_be16(cps3.prg, cps3.prg_size);
	prg_split = cps3.game->is_special;
	prg_pack();
	decrypt_game();

	if (!cps3.color_conv)
		cps3_set_color_converter(NULL);
	cps3_sound_init();

	/* the recompiler needs direct (inlined) program flash reads */
	prg_read_direct = cps3.cfg.use_drc && !prg_split;
	sh2_host_split_code_data = prg_split;
	speedup_addr = cps3.cfg.use_drc ? 0xffffffff : cps3.game->speedup_ram;
	speedup_pc = cps3.game->speedup_code;
	hook_ram_addr = cps3.game->speedup_ram;
	sh2_host_hook_pc = 0;
	if (cps3.cfg.use_drc && !getenv("CPS3_NO_SPEEDHACK"))
		sh2_host_hook_pc = find_idle_hook(cps3.game->speedup_code, &hook_load_pc);
	if (sh2_host_hook_pc)
		sh2_host_hook_reg = (prg_code16(hook_load_pc) >> 4) & 15;

	msh2.irq_callback = cps3_irq_callback;
	setup_memory_map();
	sh2_execute_prepare(&msh2, cps3.cfg.use_drc);
	drc_list_count = 0;
	memset(drc_seen, 0, sizeof(drc_seen));
#ifdef DRC_SH2
	sh2_drc_translated = cps3.cfg.use_drc ? drc_note : NULL;
#endif

	cps3_reset();
	return 1;
}

void cps3_exit(void)
{
	uint32_t i;

	drc_list_count = 0;
	ahead_count = ahead_next = 0;
	ahead_pcs = NULL;
#ifdef DRC_SH2
	sh2_drc_translated = NULL;
	sh2_finish(&msh2);
#endif
	free(cps3.bios);
	free(cps3.prg);
	free(cps3.prg_hi);
	cps3.prg_hi = NULL;
	for (i = 0; i < PRG_PAGES; i++) {
		if (prg_page_own[i])
			free(prg_page[i]);
		prg_page_own[i] = 0;
		prg_page[i] = NULL;
	}
	prg_packed = 0;
	if (cps3_flash_is_paged())
		cps3.user = NULL;
	free(cps3.user);
	cps3_flash_exit();
	cps3_video_exit();
	free(cps3.ram);
	free(spr_alloc);
	spr_alloc = NULL;
	free(sprlist_alloc);
	sprlist_alloc = NULL;
	free(cram_alloc);
	cram_alloc = NULL;
	free(cps3.ss);
	free(cps3.pal);
	free(pal_conv_alloc);
	pal_conv_alloc = NULL;
	memset(&cps3, 0, sizeof(cps3));
}

void cps3_reset(void)
{
	uint16_t *e = cps3.eeprom;

	memset(cps3.ram, 0, CPS3_RAM_SIZE);
	memset(cps3.spr, 0, CPS3_SPR_SIZE);
	memset(cps3.sprlist, 0, CPS3_SPR_SIZE);
	memset(cps3.cram, 0, CPS3_CRAM_SIZE);
	cps3_cram_invalidate(0, CPS3_CRAM_SIZE);
	memset(dma_done, 0, sizeof(dma_done));
	dma_table_address = 0xffffffff;
	prg_stored_cache_clear();
	split_failed = 0;
	/* the reset empties the recompiler's cache: the front end begins
	   translating ahead again */
	ahead_count = ahead_next = 0;
	memset(cps3.ss, 0, CPS3_SS_SIZE);
	memset(cps3_ss_tile_state, 0, sizeof(cps3_ss_tile_state));
	memset(cps3.pal, 0, CPS3_PAL_ENTRIES * sizeof(uint16_t));
	memset(cps3.vreg, 0, sizeof(cps3.vreg));
	memset(cps3.vreg_buf, 0, sizeof(cps3.vreg_buf));
	memset(cps3.c000, 0, sizeof(cps3.c000));
	memset(cps3.c000_d, 0, sizeof(cps3.c000_d));
	be16_wr32(cps3.sprlist, 0, 0x80000000);
	cps3_palette_rebuild();

	patch_region();
	flash_init(&cps3.main_flash);

	/* FBNeo boots every set directly into the game code */
	sh2_reset(&msh2);
	msh2.pc = prg_data32(0);
	msh2.r[15] = prg_data32(4);
	msh2.vbr = 0x06000000;
	cps3_sh2soc_reset(&msh2);

	/* the monitor type (widescreen in the high byte) the games keep in the
	   EEPROM; FBNeo's words 0x11/0x29 are our words 0x10/0x28, as FBNeo
	   stores it in 32-bit swapped order on little-endian hosts. FBNeo sets
	   it from its "Widescreen" DIP at every reset; without that DIP here
	   (no set has bit 0x80) the game's own setting, saved in nvram/, stays */
	if (cps3_region & 0x80) {
		e[0x10] = 0x100 + (e[0x10] & 0xff);
		e[0x28] = 0x100 + (e[0x28] & 0xff);
	}

	cps3.ss_bank_base = 0;
	cps3.ss_pal_base = 0;
	cps3.cram_bank = 0;
	cps3.eeprom_read = 0;
	cps3.gfxflash_bank = 0;
	cps3.paldma_source = cps3.paldma_dest = cps3.paldma_fade = cps3.paldma_length = 0;
	cps3.chardma_source = cps3.chardma_table_address = 0;
	cps3.dma_timer = -1;
	cps3.dma_status = 0;
	cps3.spritelist_dma = cps3.spritelist_dma_prev = 0;
	cps3.int10_cnt = 0;
	cps3.extra_cycles = 0;
	cps3.irq_lines = 0;
	cps3.sh2_idle = 0;
	cps3.poll_addr = cps3.poll_cnt = 0;
	cps3.poll_cycles = 0;

	cps3_sound_reset();
#ifdef DRC_SH2
	if (cps3.cfg.use_drc)
		sh2_drc_flush_all();
#endif
}

static int sh2_run(int cycles)
{
	int done;

	if (cycles <= 0)
		return 0;
	if (cps3.sh2_idle) {
		cps3_stats.sh2_cycles_idle += cycles;
		return cycles;
	}
	msh2.state |= SH2_STATE_RUN;
	done = sh2_execute(&msh2, cycles);
	msh2.state &= ~SH2_STATE_RUN;
	cps3_stats.sh2_cycles_run += done;
	return done;
}

void cps3_run_frame(void)
{
	int32_t total = (int32_t)cps3.cfg.cycles_per_frame;
	int32_t done = cps3.extra_cycles;
	int i;

	uint64_t t0 = cps3_profile_clock ? cps3_profile_clock() : 0;

	cps3_stats.sh2_cycles_run = 0;
	cps3_stats.sh2_cycles_idle = 0;
	cps3_flash_service();

	for (i = 0; i < 4; i++) {
		int32_t target = (int32_t)((int64_t)total * (i + 1) / 4);

		while (done < target) {
			if (cps3.dma_timer > 0) {
				int n = cps3.dma_timer;
				cps3.dma_timer = -1;
				done += sh2_run(n);
				cps3.dma_status &= ~6;
				cps3_set_irq(CPS3_IRQ_DMA, 1);
				continue;
			}
			done += sh2_run(target - done);
		}

		if (cps3.int10_cnt >= 2) {
			cps3.int10_cnt = 0;
			cps3_set_irq(CPS3_IRQ_DMA, 1);
		} else {
			cps3.int10_cnt++;
		}
	}
	cps3_set_irq(CPS3_IRQ_VBLANK, 1);

	cps3.extra_cycles = done - total;
	cps3_stats.frames++;
	if (cps3_profile_clock)
		cps3_profile.sh2_us += cps3_profile_clock() - t0;
}

uint8_t *cps3_eeprom_data(void)
{
	return (uint8_t *)cps3.eeprom;
}

uint32_t cps3_eeprom_size(void)
{
	return sizeof(cps3.eeprom);
}

uint32_t cps3_program_held(void)
{
	return cps3.prg_held;
}

uint32_t cps3_debug_pc(void)
{
	return msh2.pc;
}

uint32_t cps3_user_size(void)
{
	return cps3.user_size;
}
