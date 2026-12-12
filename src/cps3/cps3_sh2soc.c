/******************************************************************************

	cps3_sh2soc.c

	SH7604 on-chip peripherals at 0xfffffe00-0xffffffff: interrupt
	controller, division unit, DMA controller, free running timer and
	watchdog.  Ported from FinalBurn Neo's SH-2 core (MAME derived: Juergen
	Buchmueller, R. Belmont, Olivier Galibert et al.).

	Differences from the original: DMA transfers in auto-request mode are
	performed at once when started, and timer events are only evaluated when
	the registers are accessed (CPS-3 software does not depend on them).

******************************************************************************/

#include <string.h>

#include "cpu/sh2/compiler.h"
#include "cps3/cps3_int.h"

DRC_DECLARE_SR;

#define AM 0xc7ffffff

enum {
	ICF  = 0x00800000,
	OCFA = 0x00080000,
	OCFB = 0x00040000,
	OVF  = 0x00020000
};

static struct {
	uint32_t m[0x80];
	uint16_t frc, ocra, ocrb, icr;
	uint32_t frc_base;
	uint32_t wdt_csr, wdt_cnt, wdt_base;
	uint32_t cycles;          /* coarse cycle clock for the timers */
} soc;

static uint32_t soc_cycles(SH2 *sh2)
{
	(void)sh2;
	return cps3.frame_cycles;
}

static void recalc_irq(SH2 *sh2)
{
	int irq = 0, vector = -1, level;

	/* free running timer */
	if ((soc.m[4] >> 8) & soc.m[4] & (ICF | OCFA | OCFB | OVF)) {
		level = (soc.m[0x18] >> 24) & 15;
		if (level > irq) {
			int mask = (soc.m[4] >> 8) & soc.m[4];
			irq = level;
			if (mask & ICF)
				vector = (soc.m[0x19] >> 8) & 0x7f;
			else if (mask & (OCFA | OCFB))
				vector = soc.m[0x19] & 0x7f;
			else
				vector = (soc.m[0x1a] >> 24) & 0x7f;
		}
	}

	/* DMA */
	if ((soc.m[0x63] & 6) == 6) {
		level = (soc.m[0x38] >> 8) & 15;
		if (level > irq) {
			irq = level;
			vector = soc.m[0x68] & 0x7f;
		}
	}
	if ((soc.m[0x67] & 6) == 6) {
		level = (soc.m[0x38] >> 8) & 15;
		if (level > irq) {
			irq = level;
			vector = soc.m[0x6a] & 0x7f;
		}
	}

	/* watchdog interval timer */
	if ((soc.wdt_csr & 0xc0) == 0x80) {
		level = (soc.m[0x38] >> 4) & 15;
		if (level > irq) {
			irq = level;
			vector = (soc.m[0x39] >> 24) & 0x7f;
		}
	}

	/* division overflow interrupts are not raised (as in FBNeo) */

	if (irq > 0 && vector >= 0) {
		sh2_internal_irq(sh2, irq, vector);
	} else {
		sh2->pending_int_irq = 0;
		sh2->pending_level = sh2->pending_irl;
	}
	if (irq > 0 && (sh2->state & SH2_STATE_RUN) && irq > (int)((sh2->sr >> 4) & 15)) {
		DRC_SAVE_SR(sh2);
		sh2_end_run(sh2, 0);
		DRC_RESTORE_SR(sh2);
	}
}

int cps3_sh2soc_irq_callback(SH2 *sh2, int level)
{
	(void)level;
	return sh2->pending_int_vector;
}

static void timer_resync(SH2 *sh2)
{
	static const int div_tab[4] = { 3, 5, 7, 0 };
	int divider = div_tab[(soc.m[5] >> 8) & 3];
	uint32_t cur = soc_cycles(sh2);
	uint32_t add = (cur - soc.frc_base) >> divider;

	if (add > 0) {
		if (divider)
			soc.frc += add;
		soc.frc_base = cur;
	}
}

static uint32_t RL(SH2 *sh2, uint32_t a) { return sh2_host_read32(a, sh2); }
static uint32_t RW(SH2 *sh2, uint32_t a) { return sh2_host_read16(a, sh2) & 0xffff; }
static uint32_t RB(SH2 *sh2, uint32_t a) { return sh2_host_read8(a, sh2) & 0xff; }
static void WL(SH2 *sh2, uint32_t a, uint32_t d) { sh2_host_write32(a, d, sh2); }
static void WW(SH2 *sh2, uint32_t a, uint32_t d) { sh2_host_write16(a, d, sh2); }
static void WB(SH2 *sh2, uint32_t a, uint32_t d) { sh2_host_write8(a, d, sh2); }

/* run a whole auto-request transfer on channel 'dma' */
static void dmac_run(SH2 *sh2, int dma)
{
	static const uint32_t ssize[4] = { 1, 2, 4, 16 };
	static const uint32_t dsize[4] = { 1, 2, 4, 16 };
	uint32_t chcr = soc.m[0x63 + 4 * dma];
	uint32_t src = soc.m[0x60 + 4 * dma];
	uint32_t dst = soc.m[0x61 + 4 * dma];
	uint32_t count = soc.m[0x62 + 4 * dma] & 0xffffff;
	int ts = (chcr >> 10) & 3;
	int sm = (chcr >> 12) & 3;
	int dm = (chcr >> 14) & 3;

	if (!count)
		count = 0x1000000;

	while (count) {
		switch (ts) {
		case 0: WB(sh2, dst & AM, RB(sh2, src & AM)); break;
		case 1: WW(sh2, dst & AM, RW(sh2, src & AM)); break;
		case 2: WL(sh2, dst & AM, RL(sh2, src & AM)); break;
		case 3:
			WL(sh2, (dst +  0) & AM, RL(sh2, (src +  0) & AM));
			WL(sh2, (dst +  4) & AM, RL(sh2, (src +  4) & AM));
			WL(sh2, (dst +  8) & AM, RL(sh2, (src +  8) & AM));
			WL(sh2, (dst + 12) & AM, RL(sh2, (src + 12) & AM));
			break;
		}
		if (ts == 3) {
			src += 16;
			count = count > 4 ? count - 4 : 0;
		} else {
			if (sm == 1) src += ssize[ts];
			if (sm == 2) src -= ssize[ts];
			count--;
		}
		if (dm == 1) dst += dsize[ts];
		if (dm == 2) dst -= dsize[ts];
	}

	soc.m[0x60 + 4 * dma] = src;
	soc.m[0x61 + 4 * dma] = dst;
	soc.m[0x62 + 4 * dma] = 0;
	soc.m[0x63 + 4 * dma] |= 2;     /* TE */
	recalc_irq(sh2);
}

static void dmac_check(SH2 *sh2)
{
	int c;

	if ((soc.m[0x6c] & 7) != 1)     /* DME set, NMIF/AE clear */
		return;
	for (c = 0; c < 2; c++) {
		uint32_t chcr = soc.m[0x63 + 4 * c];
		if ((chcr & 3) == 1 && (chcr & 0x200))   /* DE, !TE, auto request */
			dmac_run(sh2, c);
	}
}

static void wdt_sync(SH2 *sh2)
{
	static const uint32_t wdt_div[8] = { 2, 64, 128, 256, 512, 1024, 4096, 8192 };
	uint32_t now = soc_cycles(sh2), div, ticks;

	if (~soc.wdt_csr & 0x20) {
		soc.wdt_base = now;
		return;
	}
	div = wdt_div[soc.wdt_csr & 7];
	ticks = (now - soc.wdt_base) / div;
	soc.wdt_base += ticks * div;
	if (soc.wdt_cnt + ticks > 0xff) {
		soc.wdt_csr |= 0x80;
		recalc_irq(sh2);
	}
	soc.wdt_cnt = (soc.wdt_cnt + ticks) & 0xff;
}

static void internal_w(SH2 *sh2, uint32_t offset, uint32_t data, uint32_t mem_mask)
{
	uint32_t old = soc.m[offset];

	soc.m[offset] = (old & mem_mask) | (data & ~mem_mask);

	switch (offset) {
	case 0x04: /* TIER, FTCSR, FRC */
		if ((mem_mask & 0x00ffffff) != 0xffffff)
			timer_resync(sh2);
		soc.m[4] = (soc.m[4] & ~(ICF | OCFA | OCFB | OVF)) | (old & soc.m[4] & (ICF | OCFA | OCFB | OVF));
		soc.frc = (soc.frc & (mem_mask & 0xffff)) | (data & ~mem_mask & 0xffff);
		if (soc.m[4] & 0x8e000000)
			sh2_host_log(EL_ANOMALY, "sh2soc: FRT interrupts enabled (%08x), not emulated", soc.m[4]);
		recalc_irq(sh2);
		break;
	case 0x05: /* OCRx, TCR, TOCR */
		timer_resync(sh2);
		if (soc.m[5] & 0x10)
			soc.ocrb = (soc.ocrb & (mem_mask >> 16)) | ((data & ~mem_mask) >> 16);
		else
			soc.ocra = (soc.ocra & (mem_mask >> 16)) | ((data & ~mem_mask) >> 16);
		break;
	case 0x18: case 0x19: case 0x1a:
		recalc_irq(sh2);
		break;
	case 0x20: /* WTCNT, RSTCSR */
		if ((mem_mask & 0xffff0000) == 0) {
			uint32_t w = (data >> 16) & 0xffff;
			wdt_sync(sh2);
			if ((w >> 8) == 0xa5) {
				soc.wdt_csr = (soc.wdt_csr & w & 0x80) | (w & 0x67) | 0x18;
				soc.wdt_base = soc_cycles(sh2);
				if ((soc.wdt_csr & 0x60) == 0x20)
					sh2_host_log(EL_ANOMALY, "sh2soc: WDT interval timer started, not emulated");
				recalc_irq(sh2);
			} else if ((w >> 8) == 0x5a) {
				soc.wdt_cnt = w & 0xff;
				soc.wdt_base = soc_cycles(sh2);
			}
		}
		break;
	case 0x41: /* DVDNT: 32/32 division */
		{
			int32_t a = (int32_t)soc.m[0x41];
			int32_t b = (int32_t)soc.m[0x40];
			if (b && !(a == (int32_t)0x80000000 && b == -1)) {
				soc.m[0x45] = a / b;
				soc.m[0x44] = a % b;
			} else {
				soc.m[0x42] |= 0x00010000;
				soc.m[0x45] = 0x7fffffff;
				soc.m[0x44] = 0x7fffffff;
				recalc_irq(sh2);
			}
		}
		break;
	case 0x42: /* DVCR */
		soc.m[0x42] = (soc.m[0x42] & ~0x00001000) | (old & soc.m[0x42] & 0x00010000);
		recalc_irq(sh2);
		break;
	case 0x43: /* VCRDIV */
		recalc_irq(sh2);
		break;
	case 0x45: /* DVDNTL: 64/32 division */
		{
			int64_t a = (int64_t)(soc.m[0x45] | ((uint64_t)soc.m[0x44] << 32));
			int64_t b = (int32_t)soc.m[0x40];
			if (b) {
				int64_t q = a / b;
				if (q != (int32_t)q) {
					soc.m[0x42] |= 0x00010000;
					soc.m[0x45] = 0x7fffffff;
					soc.m[0x44] = 0x7fffffff;
					recalc_irq(sh2);
				} else {
					soc.m[0x45] = (uint32_t)q;
					soc.m[0x44] = (uint32_t)(a % b);
				}
			} else {
				soc.m[0x42] |= 0x00010000;
				soc.m[0x45] = 0x7fffffff;
				soc.m[0x44] = 0x7fffffff;
				recalc_irq(sh2);
			}
		}
		break;
	case 0x62: /* DTCR0 */
		soc.m[0x62] &= 0xffffff;
		break;
	case 0x63: /* CHCR0 */
		soc.m[0x63] = (soc.m[0x63] & ~2) | (old & soc.m[0x63] & 2);
		dmac_check(sh2);
		recalc_irq(sh2);
		break;
	case 0x66: /* DTCR1 */
		soc.m[0x66] &= 0xffffff;
		break;
	case 0x67: /* CHCR1 */
		soc.m[0x67] = (soc.m[0x67] & ~2) | (old & soc.m[0x67] & 2);
		dmac_check(sh2);
		recalc_irq(sh2);
		break;
	case 0x68: case 0x6a:
		recalc_irq(sh2);
		break;
	case 0x6c: /* DMAOR */
		soc.m[0x6c] = (soc.m[0x6c] & ~6) | (old & soc.m[0x6c] & 6);
		dmac_check(sh2);
		break;
	default:
		break;
	}
}

static uint32_t internal_r(SH2 *sh2, uint32_t offset)
{
	switch (offset) {
	case 0x04: /* TIER, FTCSR, FRC */
		timer_resync(sh2);
		return (soc.m[4] & 0xffff0000) | soc.frc;
	case 0x05: /* OCRx, TCR, TOCR */
		if (soc.m[5] & 0x10)
			return (soc.ocrb << 16) | (soc.m[5] & 0xffff);
		return (soc.ocra << 16) | (soc.m[5] & 0xffff);
	case 0x06: /* ICR */
		return soc.icr << 16;
	case 0x38: /* ICR, IPRA */
		return (soc.m[0x38] & 0x7fffffff) | 0x80000000;
	case 0x78: /* BCR1 */
		return soc.m[0x78] & 0x7fff;
	case 0x41: case 0x47:
		return soc.m[0x45];
	case 0x46:
		return soc.m[0x44];
	case 0x20: /* WTCSR, WTCNT, RSTCSR */
		wdt_sync(sh2);
		return (soc.wdt_csr << 24) | (soc.wdt_cnt << 16) | 0x1f;
	}
	return soc.m[offset];
}

void cps3_sh2soc_reset(SH2 *sh2)
{
	memset(&soc, 0, sizeof(soc));
	sh2->pending_int_irq = 0;
	sh2->pending_int_vector = 0;
	sh2->pending_level = sh2->pending_irl;
}

u32 REGPARM(2) cps3_sh2soc_read8(u32 a, SH2 *sh2)
{
	uint32_t v;
	DRC_SAVE_SR(sh2);
	v = internal_r(sh2, (a & 0x1fc) >> 2) >> (((~a) & 3) * 8);
	DRC_RESTORE_SR(sh2);
	return (s8)v;
}

u32 REGPARM(2) cps3_sh2soc_read16(u32 a, SH2 *sh2)
{
	uint32_t v;
	DRC_SAVE_SR(sh2);
	v = internal_r(sh2, (a & 0x1fc) >> 2) >> (((~a) & 2) * 8);
	DRC_RESTORE_SR(sh2);
	return (s16)v;
}

u32 REGPARM(2) cps3_sh2soc_read32(u32 a, SH2 *sh2)
{
	uint32_t v;
	DRC_SAVE_SR(sh2);
	v = internal_r(sh2, (a & 0x1fc) >> 2);
	DRC_RESTORE_SR(sh2);
	return v;
}

void REGPARM(3) cps3_sh2soc_write8(u32 a, u32 d, SH2 *sh2)
{
	int sh = ((~a) & 3) * 8;
	DRC_SAVE_SR(sh2);
	internal_w(sh2, (a & 0x1fc) >> 2, (d & 0xff) << sh, ~(0xffu << sh));
	DRC_RESTORE_SR(sh2);
}

void REGPARM(3) cps3_sh2soc_write16(u32 a, u32 d, SH2 *sh2)
{
	int sh = ((~a) & 2) * 8;
	DRC_SAVE_SR(sh2);
	internal_w(sh2, (a & 0x1fc) >> 2, (d & 0xffff) << sh, ~(0xffffu << sh));
	DRC_RESTORE_SR(sh2);
}

void REGPARM(3) cps3_sh2soc_write32(u32 a, u32 d, SH2 *sh2)
{
	DRC_SAVE_SR(sh2);
	internal_w(sh2, (a & 0x1fc) >> 2, d, 0);
	DRC_RESTORE_SR(sh2);
}
