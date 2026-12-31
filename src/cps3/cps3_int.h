/******************************************************************************

	cps3_int.h

	Internal state shared by the CPS-3 core modules.

******************************************************************************/

#ifndef CPS3_INT_H
#define CPS3_INT_H

#include <stdint.h>
#include "cpu/sh2/sh2_host.h"
#include "cps3/cps3.h"

#define CPS3_BIOS_SIZE   0x080000
#define CPS3_PRG_SIZE    0x1000000   /* the program flash's address space */
#define CPS3_PRG_HALF    0x800000    /* one program SIMM */
#define CPS3_RAM_SIZE    0x080000
#define CPS3_SPR_SIZE    0x080000
#define CPS3_CRAM_SIZE   0x800000
#define CPS3_SS_SIZE     0x010000
#define CPS3_PAL_ENTRIES 0x020000
#define CPS3_C000_SIZE   0x400

/* graphics/sound flash paging (cps3_flash.c) */
#define CPS3_FLASH_PAGE_SHIFT 16
#define CPS3_FLASH_PAGE_SIZE  (1u << CPS3_FLASH_PAGE_SHIFT)
#define CPS3_FLASH_PAGE_MASK  (CPS3_FLASH_PAGE_SIZE - 1)

/* SH-2 IRQ lines used by the board */
#define CPS3_IRQ_DMA     10
#define CPS3_IRQ_VBLANK  12

typedef struct cps3_flash_chip
{
	int32_t status;
	int32_t flash_mode;
	int32_t flash_master_lock;
} cps3_flash_chip_t;

typedef struct cps3_state
{
	const cps3_game_t *game;
	cps3_config_t cfg;

	/* memory (BE16 layout unless noted) */
	uint8_t *bios;
	uint8_t *prg;            /* decrypted program flash, prg_size bytes (but see prg_page) */
	uint32_t prg_size;       /* the set's program flash: 8 or 16 MB */
	uint32_t prg_held;       /* bytes of it in memory: prg_size, less when packed */
	uint8_t *prg_hi;         /* an 8 MB set's empty upper half, once made real */
	uint8_t *user;           /* gfx/sound flash, FBNeo byte layout */
	uint32_t user_size;
	uint8_t *ram;
	uint8_t *spr;
	uint8_t *sprlist;        /* sprite list latched by the sprite DMA */
	uint8_t *cram;           /* character RAM */
	uint8_t *ss;             /* SS RAM (text layer) */
	uint16_t *pal;           /* palette RAM, one native u16 per entry */
	uint16_t *pal_conv;      /* host colours, 0x20000 + 1 entries */
	uint16_t vreg[0x80];     /* video registers 0x040c0000-0x040c00ff */
	uint16_t vreg_buf[0x80];
	uint8_t c000[CPS3_C000_SIZE];
	uint8_t c000_d[CPS3_C000_SIZE];
	uint16_t eeprom[0x100];

	/* board registers */
	uint32_t ss_bank_base;
	uint32_t ss_pal_base;
	uint32_t cram_bank;
	uint16_t eeprom_read;
	uint32_t gfxflash_bank;
	uint32_t paldma_source, paldma_dest, paldma_fade, paldma_length;
	uint32_t chardma_source, chardma_table_address;
	int32_t dma_timer;
	uint16_t dma_status;
	uint16_t spritelist_dma, spritelist_dma_prev;
	int32_t int10_cnt;
	int32_t extra_cycles;
	cps3_flash_chip_t main_flash;

	/* char DMA decompressor state */
	int32_t last_normal_byte;
	uint16_t lastb, lastb2;

	/* interrupts and scheduling */
	uint32_t irq_lines;      /* asserted external IRQ lines (bit n = level n) */
	int sh2_idle;            /* burning cycles until the next interrupt */
	int poll_addr;
	int poll_cnt;
	uint32_t poll_cycles;
	uint32_t frame_cycles;   /* cycles executed in the current frame */

	cps3_color_converter_t color_conv;
	int palette_dirty;
} cps3_state_t;

extern cps3_state_t cps3;

/* BE16 helpers */
static inline uint32_t be16_rd32(const uint8_t *base, uint32_t off)
{
	const uint16_t *p = (const uint16_t *)(base + off);
	return ((uint32_t)p[0] << 16) | p[1];
}
static inline void be16_wr32(uint8_t *base, uint32_t off, uint32_t v)
{
	uint16_t *p = (uint16_t *)(base + off);
	p[0] = (uint16_t)(v >> 16);
	p[1] = (uint16_t)v;
}
static inline uint8_t be16_rd8(const uint8_t *base, uint32_t off)
{
	return base[MEM_BE2(off)];
}
static inline void be16_wr8(uint8_t *base, uint32_t off, uint8_t v)
{
	base[MEM_BE2(off)] = v;
}

/* video register as a 32-bit value (index in 32-bit units) */
static inline uint32_t cps3_vreg32(const uint16_t *regs, int i)
{
	return ((uint32_t)regs[i * 2] << 16) | regs[i * 2 + 1];
}

/* cps3_flash.c */
int  cps3_flash_init(const cps3_config_t *cfg);
int  cps3_flash_preload(void);
void cps3_flash_exit(void);
const uint8_t *cps3_flash_fault(uint32_t page);
const uint8_t *cps3_flash_sound_page(uint32_t page);
/* emulation thread, a voice keyed on: the pages of [lo, hi) kept for the
   sound chip (locked at once if in memory, else read) */
void cps3_flash_sound_keep(uint32_t lo, uint32_t hi);
void cps3_flash_service(void);
/* a resident page kept from eviction until cps3_flash_release(), for the
   second processor to read; NULL if it is not resident, or too many are
   held (emulation thread only) */
const uint8_t *cps3_flash_hold(uint32_t page);
void cps3_flash_release(void);
extern uint32_t cps3_flash_last_page;
extern const uint8_t *cps3_flash_last_ptr;

/* one byte of the graphics/sound flash (emulation thread only) */
static inline uint8_t cps3_user_rd(uint32_t offs)
{
	uint32_t page;

	if (offs >= cps3.user_size)
		return 0;
	if (cps3.user)
		return cps3.user[offs];
	page = offs >> CPS3_FLASH_PAGE_SHIFT;
	if (page != cps3_flash_last_page) {
		cps3_flash_last_ptr = cps3_flash_fault(page);
		cps3_flash_last_page = page;
	}
	return cps3_flash_last_ptr[offs & CPS3_FLASH_PAGE_MASK];
}

/* cps3_video.c: the second processor, if it takes jobs */
const struct cps3_worker *cps3_job_worker(void);

/* cps3.c */
void cps3_set_irq(int line, int asserted);
uint32_t cps3_crypt_mask(uint32_t address, uint32_t key1, uint32_t key2);

/* cps3_sh2soc.c: SH-2 on-chip peripherals at 0xfffffe00 */
void cps3_sh2soc_reset(SH2 *sh2);
u32 REGPARM(2) cps3_sh2soc_read8(u32 a, SH2 *sh2);
u32 REGPARM(2) cps3_sh2soc_read16(u32 a, SH2 *sh2);
u32 REGPARM(2) cps3_sh2soc_read32(u32 a, SH2 *sh2);
void REGPARM(3) cps3_sh2soc_write8(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) cps3_sh2soc_write16(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) cps3_sh2soc_write32(u32 a, u32 d, SH2 *sh2);
int  cps3_sh2soc_irq_callback(SH2 *sh2, int level);

/* cps3_video.c */
int  cps3_video_init(void);
void cps3_video_exit(void);
void cps3_palette_rebuild(void);
/* what the renderer knows of each 64 bytes of SS (text) RAM, a tile from
   0x200 on (SS_* in cps3_video.c): any write there resets it to 0 */
extern uint8_t cps3_ss_tile_state[0x10000 / 64];
/* character RAM [start, start + len) (mod 8 MB) has changed */
void cps3_cram_invalidate(uint32_t start, uint32_t len);
/* the clock cps3_cram_invalidate() advances, and the latest time any tile
   of [start, start + len) was written (0xffffffff if unknown) */
uint32_t cps3_cram_clock(void);
uint32_t cps3_cram_newest(uint32_t start, uint32_t len);
static inline void cps3_ss_written(uint32_t offs)
{
	cps3_ss_tile_state[(offs & 0xffff) >> 6] = 0;
}
void cps3_palette_write(uint32_t index, uint16_t data);

/* cps3_sound.c */
void cps3_sound_init(void);
void cps3_sound_reset(void);
uint16_t cps3_sound_read16(uint32_t offset);
void cps3_sound_write16(uint32_t offset, uint16_t data);
/* emulation thread: whether a voice keyed on may read flash offsets [lo, hi) */
int cps3_sound_uses(uint32_t lo, uint32_t hi);
/* whether the sound thread is in cps3_sound_render() */
int cps3_sound_mixing(void);

#endif /* CPS3_INT_H */
