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
	const int8_t *base = (const int8_t *)cps3.user;   /* NULL when paged */
	uint32_t user_size = cps3.user_size;
	uint32_t delta;
	int i;

	memset(buffer, 0, (size_t)samples * 2 * sizeof(int16_t));
	if (!user_size || rate <= 0)
		return;

	/* native rate -> output rate, 4.12 fixed point */
	delta = (uint32_t)(((double)CPS3_SOUND_CLOCK * 4096.0) / rate);

	for (i = 0; i < CPS3_VOICES; i++) {
		cps3_voice_t *v = &chip.voice[i];
		uint32_t start, end, loop, step, pos, frac;
		int32_t vol_l, vol_r;
		int16_t *out = buffer;
		/* the paged flash's current page: a voice reads about a byte a
		   sample, so it stays on a 64 KB page for thousands of samples.
		   A page the sound chip was given is never evicted. */
		uint32_t cur_page = UINT32_MAX;
		const int8_t *cur = NULL;
		int j;

		if (!(chip.key & (1 << i)))
			continue;

		start = ((v->regs[3] << 16) | v->regs[2]) - 0x400000;
		end   = ((v->regs[11] << 16) | v->regs[10]) - 0x400000;
		loop  = ((v->regs[9] << 16) | v->regs[7]) - 0x400000;
		step  = (v->regs[6] * delta) >> 12;
		vol_l = (int16_t)v->regs[15];
		vol_r = (int16_t)v->regs[14];
		pos = v->pos;
		frac = v->frac;

		if (start < cps3_sound_addr_min) cps3_sound_addr_min = start;
		if (end > cps3_sound_addr_max && end < user_size) cps3_sound_addr_max = end;

		j = 0;
		while (j < samples) {
			const int8_t *run;
			uint32_t a, lo, len;
			int32_t sample;

			/* one sample with every check: the end and the loop, the end
			   of the flash, another page */
			pos += (frac >> 12);
			frac &= 0xfff;

			if (start + pos >= end) {
				if (v->regs[5])
					pos = loop - start;
				else
					break;      /* don't force key off */
			}

			a = (start + pos) ^ 1;
			if (a >= user_size)
				sample = 0;
			else if (base)
				sample = base[a];
			else {
				if ((a >> CPS3_FLASH_PAGE_SHIFT) != cur_page || !cur) {
					cur_page = a >> CPS3_FLASH_PAGE_SHIFT;
					cur = (const int8_t *)cps3_flash_sound_page(cur_page);
					/* the next page asked for ahead of the voice */
					if (cur && end > (cur_page + 1) << CPS3_FLASH_PAGE_SHIFT)
						cps3_flash_sound_page(cur_page + 1);
				}
				sample = cur ? cur[a & CPS3_FLASH_PAGE_MASK] : 0;
			}
			frac += step;

			/* FBNeo routes regs[15] to its second output slot */
			out[0] = clip16(out[0] + ((sample * vol_r) >> 8));
			out[1] = clip16(out[1] + ((sample * vol_l) >> 8));
			j++;
			out += 2;

			/* then, while the voice stays before its end and inside the
			   memory at hand (the current page, or the whole unpaged
			   flash), the same steps with one check a sample; a sample
			   that leaves it goes round the loop above */
			if (base) {
				run = base;
				lo = 0;
				len = user_size;
			} else if (cur) {
				run = cur;
				lo = cur_page << CPS3_FLASH_PAGE_SHIFT;
				len = user_size - lo < CPS3_FLASH_PAGE_SIZE ? user_size - lo : CPS3_FLASH_PAGE_SIZE;
			} else {
				continue;
			}
			while (j < samples) {
				uint32_t np = pos + (frac >> 12);
				uint32_t na = (start + np) ^ 1;

				if (start + np >= end || na - lo >= len)
					break;
				pos = np;
				frac = (frac & 0xfff) + step;
				sample = run[na - lo];
				out[0] = clip16(out[0] + ((sample * vol_r) >> 8));
				out[1] = clip16(out[1] + ((sample * vol_l) >> 8));
				j++;
				out += 2;
			}
		}

		v->pos = pos;
		v->frac = (uint16_t)frac;
	}
}
