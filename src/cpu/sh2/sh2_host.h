/******************************************************************************

	sh2_host.h

	Contract between the imported PicoDrive SH-2 core/recompiler and the
	emulated machine.  The machine (CPS3) implements the sh2_host_* hooks and
	fills the SH2 memory maps; the recompiler uses the region description
	below for self-modifying-code tracking and translation cache selection.

******************************************************************************/

#ifndef SH2_HOST_H
#define SH2_HOST_H

#include "sh2.h"

extern SH2 sh2s[2];
#define msh2 sh2s[0]
#define ssh2 sh2s[1]

/* --------------------------------------------------------------------------
   Region description used by the recompiler.

   RAM: writable memory that may contain code.  Blocks compiled from it are
   tracked and invalidated on writes (the machine's RAM write handlers must
   call sh2_drc_wcheck_ram() when the drcblk_ram mark for the address is set).
   DA:  the SH-2 on-chip data array / cache RAM at 0xc0000000.
   -------------------------------------------------------------------------- */
/* Translated code reads and writes work RAM inline instead of calling the
   memory handlers: RAM is the SH2_HOST_RAM_SIZE (512 KB) region where
   SH2_HOST_IS_RAM() holds, mapped at sh2->p_sdram in BE16 layout. The
   host's handlers for it must be plain loads, and plain stores followed by
   the self-modifying code check on drcblk_ram (sh2_drc_wcheck_ram). */
#ifndef SH2_HOST_RAM_FASTPATH
#define SH2_HOST_RAM_FASTPATH 1
#endif
/* The address bits that are decoded. The others select the cache-through area
   (0x20000000) or a mirror (0x08000000, 0x10000000) of the same memory. */
#define SH2_HOST_ADDR_MASK     0xc7ffffff
#define SH2_HOST_RAM_SIZE      0x80000              /* power of two */
#define SH2_HOST_RAM_MASK      (SH2_HOST_RAM_SIZE - 1)
#define SH2_HOST_IS_RAM(a)     (((a) & 0xc7f80000) == 0x02000000)
#define SH2_HOST_DA_SIZE       0x1000               /* power of two */
#define SH2_HOST_IS_DA(a)      (((a) & 0xfffff000) == 0xc0000000)

struct sh2_drc_mem
{
	unsigned char drcblk_ram[SH2_HOST_RAM_SIZE >> SH2_DRCBLK_RAM_SHIFT];
	unsigned char drclit_ram[SH2_HOST_RAM_SIZE >> SH2_DRCBLK_RAM_SHIFT];
	unsigned char drcblk_da[2][SH2_HOST_DA_SIZE >> SH2_DRCBLK_DA_SHIFT];
	unsigned char drclit_da[2][SH2_HOST_DA_SIZE >> SH2_DRCBLK_DA_SHIFT];
};
extern struct sh2_drc_mem *sh2_drc_mem;

/* --------------------------------------------------------------------------
   Memory hooks implemented by the machine
   -------------------------------------------------------------------------- */
u32 REGPARM(2) sh2_host_read8(u32 a, SH2 *sh2);
u32 REGPARM(2) sh2_host_read16(u32 a, SH2 *sh2);
u32 REGPARM(2) sh2_host_read32(u32 a, SH2 *sh2);
void REGPARM(3) sh2_host_write8(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) sh2_host_write16(u32 a, u32 d, SH2 *sh2);
void REGPARM(3) sh2_host_write32(u32 a, u32 d, SH2 *sh2);

/* opcode fetch; differs from sh2_host_read16 only where the code and data
   views of the same address differ: in the DA, which is fetched decrypted but
   read as stored, and in ROM if sh2_host_split_code_data is set */
u32 REGPARM(2) sh2_host_fetch16(u32 a, SH2 *sh2);
/* nonzero when data reads from ROM must not use the code view returned by
   sh2_host_get_mem_ptr (CPS3 sets whose program flash is fetched decrypted
   but read as stored) */
extern int sh2_host_split_code_data;

/* host pointer to directly mapped memory containing a, or (void *)-1.
   Used for code fetch, and for data except in the DA and, when
   sh2_host_split_code_data is set, in ROM */
void *sh2_host_get_mem_ptr(u32 a, u32 *mask, SH2 *sh2);
/* nonzero if a is in read-only memory whose contents may be constant-folded */
int sh2_host_mem_is_rom(u32 a, SH2 *sh2);
/* optional hook run before the guest instruction at sh2_host_hook_pc
   (0: disabled; set before code at that address is translated). It gets
   the current value of guest register sh2_host_hook_reg: statically mapped
   registers (R0, R3, SP/R15) live in host registers, so sh2->r[] is not up
   to date inside translated code. */
extern u32 sh2_host_hook_pc;
extern int sh2_host_hook_reg;
void REGPARM(2) sh2_host_pc_hook(SH2 *sh2, u32 reg);
/* called by recompiled poll loops after reading memory */
u32 REGPARM(3) sh2_host_poll_memory8(u32 a, u32 d, SH2 *sh2);
u32 REGPARM(3) sh2_host_poll_memory16(u32 a, u32 d, SH2 *sh2);
u32 REGPARM(3) sh2_host_poll_memory32(u32 a, u32 d, SH2 *sh2);

/* the PicoDrive sources use the original 32X names */
#define p32x_sh2_read8         sh2_host_read8
#define p32x_sh2_read16        sh2_host_read16
#define p32x_sh2_read32        sh2_host_read32
#define p32x_sh2_write8        sh2_host_write8
#define p32x_sh2_write16       sh2_host_write16
#define p32x_sh2_write32       sh2_host_write32
#define p32x_sh2_get_mem_ptr   sh2_host_get_mem_ptr
#define p32x_sh2_mem_is_rom    sh2_host_mem_is_rom
#define p32x_sh2_poll_memory8  sh2_host_poll_memory8
#define p32x_sh2_poll_memory16 sh2_host_poll_memory16
#define p32x_sh2_poll_memory32 sh2_host_poll_memory32

/* --------------------------------------------------------------------------
   Cycle accounting helpers (valid inside memory handlers).  With DRC_SH2 the
   interpreter also packs the remaining cycles into SR bits 12..31 before
   calling handlers, so handlers can use the same macros in both modes.
   -------------------------------------------------------------------------- */
#ifndef DRC_SH2
# define sh2_end_run(sh2, after_) do { \
	if ((sh2)->icount > (after_)) { \
		(sh2)->cycles_timeslice -= (sh2)->icount - (after_); \
		(sh2)->icount = after_; \
	} \
} while (0)
# define sh2_cycles_left(sh2) (sh2)->icount
# define sh2_burn_cycles(sh2, n) (sh2)->icount -= n
# define sh2_pc(sh2) (sh2)->ppc
# define sh2_not_polling(sh2) (sh2)->no_polling
# define sh2_set_polling(sh2) (sh2)->no_polling = 0
#else
# define sh2_end_run(sh2, after_) do { \
	int left_ = ((signed int)(sh2)->sr >> 12) - (after_); \
	if (left_ > 0) { \
		(sh2)->cycles_timeslice -= left_; \
		(sh2)->sr -= (left_ << 12); \
	} \
} while (0)
# define sh2_cycles_left(sh2) ((signed int)(sh2)->sr >> 12)
# define sh2_burn_cycles(sh2, n) (sh2)->sr -= ((n) << 12)
# define sh2_pc(sh2) (sh2)->pc
# define sh2_not_polling(sh2) ((sh2)->sr & SH2_NO_POLLING)
# define sh2_set_polling(sh2) ((sh2)->sr &= ~SH2_NO_POLLING)
#endif

#define sh2_cycles_done(sh2) \
	(unsigned)((int)(sh2)->cycles_timeslice - sh2_cycles_left(sh2))

/* --------------------------------------------------------------------------
   W^X handling for hosts that require it (Apple Silicon MAP_JIT).
   -------------------------------------------------------------------------- */
void sh2_drc_jit_write_begin(void);
void sh2_drc_jit_write_end(void);

#endif /* SH2_HOST_H */
