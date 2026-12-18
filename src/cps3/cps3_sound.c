/******************************************************************************

	cps3_sound.c

	CPS-3 16 voice 8-bit PCM sound chip.

	Ported from FinalBurn Neo's cps3snd.cpp (sound emulation by Philip
	Bennett).  Samples are read from the graphics/sound flash.

******************************************************************************/

#include <string.h>

#include "cps3/cps3_int.h"
#include "cps3/cps3_cache.h"

#define CPS3_VOICES 16

typedef struct {
	uint16_t regs[16];
	uint32_t pos;
	uint16_t frac;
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
	int any_written = 0;
	int i;

	if (!user_size || rate <= 0 || samples <= 0) {
		if (samples > 0)
			memset(buffer, 0, (size_t)samples * 2 * sizeof(int16_t));
		return;
	}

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
		int16_t *out = buffer;
		/* the paged flash's current page: a voice reads about a byte a
		   sample, so it stays on a 64 KB page for thousands of samples.
		   A page the sound chip was given is never evicted. */
		uint32_t cur_page = UINT32_MAX;
		const int8_t *cur = NULL;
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

		j = 0;
		while (j < samples) {
			const int8_t *run;
			uint32_t a, lo, len, safe_end;
			int32_t sample;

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
			frac += step;

			if (!silent) {
				/* FBNeo routes regs[15] to its second output slot */
				if (!any_written) {
					out[0] = (int16_t)((sample * vol_r) >> 8);
					out[1] = (int16_t)((sample * vol_l) >> 8);
				} else {
					out[0] = clip16(out[0] + ((sample * vol_r) >> 8));
					out[1] = clip16(out[1] + ((sample * vol_l) >> 8));
				}
			}
			j++;
			out += 2;

			if (j >= samples)
				break;

			/* Fast path while the voice stays before end and inside a 64 KB
			   chunk of resident memory (so relative offset + 12 frac bits
			   always fits in one 32-bit fixed-point accumulator pf). */
			if (silent) {
				uint32_t next_addr = cur_addr + (frac >> 12);
				uint32_t next_frac = frac & 0xfff;
				uint32_t lim = end;
				int count = samples - j;

				/* when paged, still step across page boundaries to keep
				   cps3_flash_sound_page() prefetching identical */
				if (!base && cur_page != UINT32_MAX) {
					uint32_t pg_end = (cur_page + 1) << CPS3_FLASH_PAGE_SHIFT;
					if (pg_end < lim)
						lim = pg_end;
				}
				if (next_addr < lim) {
					uint32_t rem_dist = lim - next_addr;
					uint64_t last_adv = (uint64_t)next_frac + (uint64_t)(count - 1) * step;
					if (last_adv < ((uint64_t)rem_dist << 12)) {
						cur_addr = next_addr + (uint32_t)(last_adv >> 12);
						frac = (uint32_t)(last_adv & 0xfff) + step;
						j = samples;
						out += count * 2;
						break;
					}
				}
				continue;
			}

			if (base) {
				uint32_t next_addr = cur_addr + (frac >> 12);
				if (next_addr >= user_size || next_addr >= end)
					continue;
				lo = next_addr & ~0xffffu;
				run = base + lo;
				len = user_size - lo < 0x10000u ? user_size - lo : 0x10000u;
			} else if (cur) {
				run = cur;
				lo = cur_page << CPS3_FLASH_PAGE_SHIFT;
				len = user_size - lo < CPS3_FLASH_PAGE_SIZE ? user_size - lo : CPS3_FLASH_PAGE_SIZE;
			} else {
				continue;
			}
			/* len & ~1u ensures (a ^ 1) stays inside [lo, lo + len) */
			safe_end = lo + (len & ~1u);
			if (end < safe_end)
				safe_end = end;

			{
				uint32_t next_addr = cur_addr + (frac >> 12);
				uint32_t next_frac = frac & 0xfff;

				if (next_addr < lo || next_addr >= safe_end)
					continue;
				{
					int count = samples - j;
					uint32_t rem_dist = safe_end - next_addr;
					uint64_t last_adv = (uint64_t)next_frac + (uint64_t)(count - 1) * step;
					uint32_t pf = ((next_addr - lo) << 12) | next_frac;

					if (last_adv < ((uint64_t)rem_dist << 12)) {
						/* All remaining samples stay inside this resident page
						   and before end. Specialize outside the loop for
						   center/single-channel pan while keeping every inner
						   sample loop 100% branchless for MIPS Allegrex. */
						const int8_t *restrict r = run;
						int16_t *restrict o = out;
						int k;

						if (!any_written) {
							if (vol_l == vol_r) {
								for (k = 0; k < count; k++, o += 2) {
									int32_t v = (r[(pf >> 12) ^ 1] * vol_r) >> 8;
									pf += step;
									o[0] = (int16_t)v;
									o[1] = (int16_t)v;
								}
							} else {
								for (k = 0; k < count; k++, o += 2) {
									int32_t s = r[(pf >> 12) ^ 1];
									pf += step;
									o[0] = (int16_t)((s * vol_r) >> 8);
									o[1] = (int16_t)((s * vol_l) >> 8);
								}
							}
						} else if (vol_l == vol_r) {
							for (k = 0; k < count; k++, o += 2) {
								int32_t v = (r[(pf >> 12) ^ 1] * vol_r) >> 8;
								pf += step;
								o[0] = clip16(o[0] + v);
								o[1] = clip16(o[1] + v);
							}
						} else if (vol_l == 0) {
							for (k = 0; k < count; k++, o += 2) {
								int32_t v = (r[(pf >> 12) ^ 1] * vol_r) >> 8;
								pf += step;
								o[0] = clip16(o[0] + v);
							}
						} else if (vol_r == 0) {
							for (k = 0; k < count; k++, o += 2) {
								int32_t v = (r[(pf >> 12) ^ 1] * vol_l) >> 8;
								pf += step;
								o[1] = clip16(o[1] + v);
							}
						} else {
							for (k = 0; k < count; k++, o += 2) {
								int32_t s = r[(pf >> 12) ^ 1];
								pf += step;
								o[0] = clip16(o[0] + ((s * vol_r) >> 8));
								o[1] = clip16(o[1] + ((s * vol_l) >> 8));
							}
						}
						out = o;
						{
							uint32_t last_pf = pf - step;
							cur_addr = lo + (last_pf >> 12);
							frac = (last_pf & 0xfff) + step;
						}
						j = samples;
						break;
					} else {
						/* Crosses end or page boundary mid-buffer */
						uint32_t pf_limit = (safe_end - lo) << 12;
						int ran = 0;

						if (!any_written) {
							while (j < samples && pf < pf_limit) {
								int32_t s = run[(pf >> 12) ^ 1];
								pf += step;
								out[0] = (int16_t)((s * vol_r) >> 8);
								out[1] = (int16_t)((s * vol_l) >> 8);
								j++;
								out += 2;
								ran = 1;
							}
						} else {
							while (j < samples && pf < pf_limit) {
								int32_t s = run[(pf >> 12) ^ 1];
								pf += step;
								out[0] = clip16(out[0] + ((s * vol_r) >> 8));
								out[1] = clip16(out[1] + ((s * vol_l) >> 8));
								j++;
								out += 2;
								ran = 1;
							}
						}
						if (ran) {
							uint32_t last_pf = pf - step;
							cur_addr = lo + (last_pf >> 12);
							frac = (last_pf & 0xfff) + step;
						}
					}
				}
			}
		}

		if (!silent && !any_written && j > 0) {
			if (j < samples)
				memset(buffer + j * 2, 0, (size_t)(samples - j) * 2 * sizeof(int16_t));
			any_written = 1;
		}
		v->pos = cur_addr - start;
		v->frac = (uint16_t)frac;
	}

	if (!any_written)
		memset(buffer, 0, (size_t)samples * 2 * sizeof(int16_t));
}
