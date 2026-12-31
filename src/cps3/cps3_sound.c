/******************************************************************************

	cps3_sound.c

	CPS-3 16 voice 8-bit PCM sound chip.

	Ported from FinalBurn Neo's cps3snd.cpp (sound emulation by Philip
	Bennett).  Samples are read from the graphics/sound flash.

******************************************************************************/

#include <stdlib.h>
#include <string.h>

#include "cps3/cps3_int.h"
#include "cps3/cps3_cache.h"

#define CPS3_VOICES 16

typedef struct {
	uint16_t regs[16];
	uint32_t pos;
	uint16_t frac;
	uint16_t step;       /* mix_changes(): the step inv is for */
	uint32_t inv;        /* samples per byte, 10.22 fixed point, rounded up */
} cps3_voice_t;

static struct {
	cps3_voice_t voice[CPS3_VOICES];
	uint16_t key;
} chip;

/* sample address range touched (diagnostics for flash paging) */
uint32_t cps3_sound_addr_min = 0xffffffff, cps3_sound_addr_max;

/* raised as cps3_sound_render() starts and as it ends: odd while the sound
   thread mixes (the paged flash lets go of the sound chip's pages only
   between two mixes, cps3_flash_service()) */
static volatile uint32_t render_seq;

/* a voice's sample range in the flash: [*lo, *hi) holds every byte it may
   read from its start on (its loop too, if it loops); 0 if it is not
   keyed on or has played to its end */
static int voice_range(int i, uint32_t *lo, uint32_t *hi)
{
	const cps3_voice_t *v = &chip.voice[i];
	uint32_t start, end, loop;

	if (!(chip.key & (1 << i)))
		return 0;
	start = ((v->regs[3] << 16) | v->regs[2]) - 0x400000;
	end   = ((v->regs[11] << 16) | v->regs[10]) - 0x400000;
	loop  = ((v->regs[9] << 16) | v->regs[7]) - 0x400000;
	if (!v->regs[5] && start + v->pos >= end)
		return 0;
	if (v->regs[5] && loop < start)
		start = loop;
	/* bytes are read at (address ^ 1), below the end */
	*lo = start & ~1u;
	*hi = (end | 1) + 1;
	return *hi > *lo;
}

void cps3_sound_init(void)
{
	memset(&chip, 0, sizeof(chip));
}

void cps3_sound_reset(void)
{
	memset(&chip, 0, sizeof(chip));
}

uint16_t cps3_sound_read16(uint32_t addr)
{
	addr &= 0x3ff;
	if (addr < 0x200)
		return chip.voice[addr >> 5].regs[(addr >> 1) & 0xf];
	if (addr == 0x200)
		return chip.key;
	return 0;
}

void cps3_sound_write16(uint32_t addr, uint16_t data)
{
	addr &= 0x3ff;
	if (addr < 0x200) {
		chip.voice[addr >> 5].regs[(addr >> 1) & 0xf] = data;
	} else if (addr == 0x200) {
		int i;
		for (i = 0; i < CPS3_VOICES; i++) {
			/* key off -> key on */
			if ((data & (1 << i)) && !(chip.key & (1 << i))) {
				chip.voice[i].frac = 0;
				chip.voice[i].pos = 0;
			}
		}
		chip.key = data;
		/* the pages of the voices just keyed on kept from now, so that the
		   first mix finds them (emulation thread) */
		for (i = 0; i < CPS3_VOICES; i++) {
			uint32_t lo, hi;

			if ((data & (1 << i)) && voice_range(i, &lo, &hi))
				cps3_flash_sound_keep(lo, hi);
		}
	}
}

/* emulation thread: whether a voice may read flash offsets [lo, hi) */
int cps3_sound_uses(uint32_t lo, uint32_t hi)
{
	int i;

	for (i = 0; i < CPS3_VOICES; i++) {
		uint32_t a, b;

		if (voice_range(i, &a, &b) && a < hi && b > lo)
			return 1;
	}
	return 0;
}

int cps3_sound_mixing(void)
{
	return render_seq & 1;
}

/* branch free: the Allegrex has min and max */
static inline int16_t clip16(int32_t v)
{
	v = v < -32768 ? -32768 : v;
	v = v > 32767 ? 32767 : v;
	return (int16_t)v;
}

/* While no sum can leave 16 bits, the mix is kept as its changes from one
   sample to the next. They are few: a voice changes it only where it goes on
   to its next byte, and most play a byte for 2 to 8 samples. A word holds the
   left change << 16 plus the right one, both signed (a negative right one
   borrows from the left). mix_sum() makes the samples of it. */
typedef uint32_t __attribute__((may_alias)) mix_t;

/* the most samples a voice plays in one run, see mix_changes() */
#define MIX_RUN  1000

typedef struct {
	int32_t left, right; /* volumes, the left one * 256 */
	uint32_t level;      /* what the voice added to the last sample */
	int32_t lo, hi;      /* its lowest and highest byte so far, or 0 */
} mix_voice_t;

static inline void mix_byte(mix_voice_t *m, mix_t *d, int32_t s)
{
	uint32_t was = m->level;

	m->level = ((uint32_t)(s * m->left) & 0xffff0000u) + (uint32_t)((s * m->right) >> 8);
	*d += m->level - was;
	m->lo = s < m->lo ? s : m->lo;
	m->hi = s > m->hi ? s : m->hi;
}

/* the rest of a run of n samples, the first of which is mixed (at d[0]) and
   has the position pf, 20.12 fixed point, among the bytes at r (aligned to 2);
   the others follow it step apart */
static void mix_changes(cps3_voice_t *v, mix_voice_t *voice, mix_t *d, int n, const int8_t *r, uint32_t pf, uint32_t step)
{
	mix_voice_t m = *voice;

	if (step > 8 && step < 0x1000) {
		/* Byte k from here starts at the first sample to reach it, that is
		   at (0x1000 * k - f) / step rounded up, f being pf's fraction. In
		   10.22 fixed point that is kept a little too high, but by less
		   than 1 / step, so it never gets to the next sample (exact for
		   all steps and fractions, and runs of up to MIX_RUN samples). */
		const int8_t *p = r + (pf >> 12);
		const int8_t *last = r + ((pf + (uint32_t)(n - 1) * step) >> 12);
		uint32_t at, inv;

		if (v->step != step) {
			v->step = (uint16_t)step;
			v->inv = (uint32_t)((((uint64_t)1 << 34) + step - 1) / step);
		}
		inv = v->inv;
		at = (uint32_t)(((int64_t)((int32_t)step - 1 - (int32_t)(pf & 0xfff)) * (int32_t)inv) >> 12) + 2;
		while (p != last) {
			p++;
			at += inv;
			mix_byte(&m, d + (at >> 22), *(const int8_t *)((uintptr_t)p ^ 1));
		}
	} else {
		while (--n) {
			pf += step;
			mix_byte(&m, ++d, r[(pf >> 12) ^ 1]);
		}
	}
	*voice = m;
}

/* the samples, from their changes */
static void mix_sum(mix_t *d, int samples)
{
	const mix_t *end = d + samples;
	uint32_t sum = 0;

	do {
		sum += *d;
		*d++ = sum + ((sum & 0x8000) << 1);
	} while (d < end);
}

/* one byte into a sample, clipped. FBNeo routes regs[15] (left) to its second
   output slot */
static inline void mix_clipped(const mix_voice_t *m, int16_t *out, int32_t s)
{
	out[0] = clip16(out[0] + ((s * m->right) >> 8));
	out[1] = clip16(out[1] + ((s * m->left) >> 16));
}

static void render(int16_t *buffer, int samples, int rate);

void cps3_sound_render(int16_t *buffer, int samples, int rate)
{
	render_seq++;
	cps3_sync();
	render(buffer, samples, rate);
	cps3_sync();
	render_seq++;
}

static void render(int16_t *buffer, int samples, int rate)
{
	static int cached_rate;
	static uint32_t cached_delta;
	const int8_t *base = (const int8_t *)cps3.user;   /* NULL when paged */
	uint32_t user_size = cps3.user_size;
	uint32_t delta;
	mix_t *changes = (mix_t *)buffer;
	/* How far the sums so far stay below the limits of 16 bits at least.
	   From the first voice on that might not fit, buffer has the samples and
	   every sum is clipped (FBNeo clips after every voice): about one voice
	   in 20. */
	int32_t room_l = 32767, room_r = 32767;
	int clipping = 0, audible = 0;
	int i;

	if (samples <= 0)
		return;
	memset(buffer, 0, (size_t)samples * 2 * sizeof(int16_t));
	if (!user_size || rate <= 0)
		return;

	/* native rate -> output rate, 4.12 fixed point (integer math avoids
	   soft-float double division on PSP every audio callback) */
	if (rate != cached_rate) {
		cached_delta = (uint32_t)(((uint64_t)CPS3_SOUND_CLOCK << 12) / (uint32_t)rate);
		cached_rate = rate;
	}
	delta = cached_delta;

	for (i = 0; i < CPS3_VOICES; i++) {
		cps3_voice_t *v = &chip.voice[i];
		uint32_t start, end, loop, step, cur_addr, frac;
		int32_t vol_l, vol_r;
		/* the paged flash's current page: a voice reads about a byte a
		   sample, so it stays on a 64 KB page for thousands of samples.
		   A page the sound chip was given is never evicted. */
		uint32_t cur_page = UINT32_MAX;
		const int8_t *cur = NULL;
		mix_voice_t m;
		int silent, j;

		if (!(chip.key & (1 << i)))
			continue;

		start = ((v->regs[3] << 16) | v->regs[2]) - 0x400000;
		end   = ((v->regs[11] << 16) | v->regs[10]) - 0x400000;
		loop  = ((v->regs[9] << 16) | v->regs[7]) - 0x400000;
		step  = (v->regs[6] * delta) >> 12;
		vol_l = (int16_t)v->regs[15];
		vol_r = (int16_t)v->regs[14];
		cur_addr = start + v->pos;
		frac = v->frac;
		silent = (vol_l == 0 && vol_r == 0);

		if (start < cps3_sound_addr_min) cps3_sound_addr_min = start;
		if (end > cps3_sound_addr_max && end < user_size) cps3_sound_addr_max = end;

		if (!silent) {
			audible = 1;
			/* a byte is -128 at most */
			if (!clipping && ((abs(vol_l) + 1) >> 1 > room_l || (abs(vol_r) + 1) >> 1 > room_r)) {
				mix_sum(changes, samples);
				clipping = 1;
			}
		}
		m.left = vol_l * 256;
		m.right = vol_r;
		m.level = 0;
		m.lo = m.hi = 0;

		j = 0;
		while (j < samples) {
			const int8_t *run;
			uint32_t a, lo, len, safe_end, pf, last;
			int32_t sample;
			int n;

			/* one sample with every check: the end and the loop, the end
			   of the flash, another page */
			cur_addr += (frac >> 12);
			frac &= 0xfff;

			if (cur_addr >= end) {
				if (v->regs[5])
					cur_addr = loop;
				else
					break;      /* don't force key off */
			}

			a = cur_addr ^ 1;
			if (a >= user_size) {
				sample = 0;
			} else if (base) {
				sample = silent ? 0 : base[a];
			} else {
				if ((a >> CPS3_FLASH_PAGE_SHIFT) != cur_page || !cur) {
					cur_page = a >> CPS3_FLASH_PAGE_SHIFT;
					cur = (const int8_t *)cps3_flash_sound_page(cur_page);
					/* the next page asked for ahead of the voice */
					if (cur && end > (cur_page + 1) << CPS3_FLASH_PAGE_SHIFT)
						cps3_flash_sound_page(cur_page + 1);
				}
				sample = (!silent && cur) ? cur[a & CPS3_FLASH_PAGE_MASK] : 0;
			}

			if (silent) {
				uint32_t lim = end;
				uint64_t last_adv;

				/* to the end at once, if the voice plays on until then. When
				   paged, still step across page boundaries to keep
				   cps3_flash_sound_page() prefetching identical */
				if (!base && cur_page != UINT32_MAX) {
					uint32_t pg_end = (cur_page + 1) << CPS3_FLASH_PAGE_SHIFT;
					if (pg_end < lim)
						lim = pg_end;
				}
				n = 1;
				last_adv = (uint64_t)frac + (uint64_t)(samples - j - 1) * step;
				if (cur_addr < lim && last_adv < ((uint64_t)(lim - cur_addr) << 12))
					n = samples - j;
				else
					last_adv = frac;
				j += n;
				cur_addr += (uint32_t)(last_adv >> 12);
				frac = (uint32_t)(last_adv & 0xfff) + step;
				continue;
			}

			if (clipping)
				mix_clipped(&m, buffer + j * 2, sample);
			else
				mix_byte(&m, changes + j, sample);

			/* The run: the samples that follow while the voice stays before
			   its end and inside a 64 KB chunk of resident memory (so that
			   positions in it fit 20.12 fixed point). */
			if (base && a < user_size) {
				lo = cur_addr & ~0xffffu;
				run = base + lo;
				len = user_size - lo < 0x10000u ? user_size - lo : 0x10000u;
			} else if (cur) {
				run = cur;
				lo = cur_page << CPS3_FLASH_PAGE_SHIFT;
				len = user_size - lo < CPS3_FLASH_PAGE_SIZE ? user_size - lo : CPS3_FLASH_PAGE_SIZE;
			} else {
				run = NULL;
				lo = len = 0;
			}
			/* len & ~1u ensures (a ^ 1) stays inside [lo, lo + len) */
			safe_end = lo + (len & ~1u);
			if (end < safe_end)
				safe_end = end;
			if (cur_addr < lo || cur_addr >= safe_end) {
				j++;
				frac += step;
				continue;
			}

			n = samples - j < MIX_RUN ? samples - j : MIX_RUN;
			pf = ((cur_addr - lo) << 12) | frac;
			last = pf + (uint32_t)(n - 1) * step;
			if (last >= (safe_end - lo) << 12) {
				n = (int)((((safe_end - lo) << 12) - pf + step - 1) / step);
				last = pf + (uint32_t)(n - 1) * step;
			}
			if (!clipping) {
				mix_changes(v, &m, changes + j, n, run, pf, step);
			} else {
				int16_t *out = buffer + j * 2;
				int k;

				for (k = 1; k < n; k++) {
					pf += step;
					out += 2;
					mix_clipped(&m, out, run[(pf >> 12) ^ 1]);
				}
			}
			j += n;
			cur_addr = lo + (last >> 12);
			frac = (last & 0xfff) + step;
		}

		if (!clipping) {
			int32_t peak = m.hi > -m.lo ? m.hi : -m.lo;

			if (j < samples)
				changes[j] -= m.level;      /* it ended here */
			room_l -= (peak * abs(vol_l) + 255) >> 8;
			room_r -= (peak * abs(vol_r) + 255) >> 8;
		}
		v->pos = cur_addr - start;
		v->frac = (uint16_t)frac;
	}

	if (audible && !clipping)
		mix_sum(changes, samples);
}
