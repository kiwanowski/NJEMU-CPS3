/******************************************************************************

	cps3_cache.h

	Data cache hint for code that overwrites whole blocks of memory (the
	frame's resolve, character DMA, the sprite list copy).

	A store to memory that is not in the data cache first reads the whole
	64-byte line from memory. On the PSP, "cache 24" (the Allegrex's Create
	Dirty Exclusive) takes the line into the cache without that read. The
	line's old contents are lost, so it may only be used on lines that are
	completely written before anything reads them. CvS2's PSP port uses it
	the same way and checked it on hardware. PPSSPP ignores the instruction,
	and other hosts have no such hint: there these are plain stores.

******************************************************************************/

#ifndef CPS3_CACHE_H
#define CPS3_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CPS3_CACHE_LINE 64

/* 1 where another processor sharing memory has a data cache of its own
   (the PSP's Media Engine): data each processor writes must then not share
   cache lines */
#ifdef __PSP__
#define CPS3_SEPARATE_CACHES 1
#else
#define CPS3_SEPARATE_CACHES 0
#endif

/* the whole cache lines inside [from, to), taken without being read: every
   byte of them must be written before it is read */
static inline void cps3_lines_new(void *from, void *to)
{
#ifdef __PSP__
	uintptr_t a = ((uintptr_t)from + CPS3_CACHE_LINE - 1) & ~(uintptr_t)(CPS3_CACHE_LINE - 1);
	uintptr_t end = (uintptr_t)to & ~(uintptr_t)(CPS3_CACHE_LINE - 1);

	/* a short loop: the hot code is larger than the instruction cache */
#pragma GCC unroll 0
	for (; a < end; a += CPS3_CACHE_LINE)
		__asm__ volatile("cache 24, 0(%0)" : : "r"(a) : "memory");
#else
	(void)from;
	(void)to;
#endif
}

/* zeroes [from, to), both 64-byte aligned; on the PSP its lines are taken
   into the cache without being read */
static inline void cps3_lines_zero(void *from, void *to)
{
#ifdef __PSP__
	uint32_t *p = (uint32_t *)from, *end = (uint32_t *)to;

#pragma GCC unroll 0
	for (; p < end; p += CPS3_CACHE_LINE / 4) {
		__asm__ volatile("cache 24, 0(%0)" : : "r"(p) : "memory");
		p[0] = 0; p[1] = 0; p[2] = 0; p[3] = 0;
		p[4] = 0; p[5] = 0; p[6] = 0; p[7] = 0;
		p[8] = 0; p[9] = 0; p[10] = 0; p[11] = 0;
		p[12] = 0; p[13] = 0; p[14] = 0; p[15] = 0;
	}
#else
	memset(from, 0, (size_t)((uint8_t *)to - (uint8_t *)from));
#endif
}

/* the whole cache lines inside [from, to) dropped from the data cache
   without being written back ("cache 25", Hit Invalidate): for memory whose
   contents are dead. Memory keeps what it held before, so it must be
   rewritten before it is read again. Elsewhere nothing. */
static inline void cps3_lines_drop(void *from, void *to)
{
#ifdef __PSP__
	uintptr_t a = ((uintptr_t)from + CPS3_CACHE_LINE - 1) & ~(uintptr_t)(CPS3_CACHE_LINE - 1);
	uintptr_t end = (uintptr_t)to & ~(uintptr_t)(CPS3_CACHE_LINE - 1);

#pragma GCC unroll 0
	for (; a < end; a += CPS3_CACHE_LINE)
		__asm__ volatile("cache 25, 0(%0)" : : "r"(a) : "memory");
#else
	(void)from;
	(void)to;
#endif
}

/* the whole lines inside [from, to) written back to memory and dropped from
   the cache ("cache 27", Hit Writeback Invalidate): for data another
   processor reads next. Elsewhere nothing. */
static inline void cps3_lines_flush_drop(void *from, void *to)
{
#ifdef __PSP__
	uintptr_t a = ((uintptr_t)from + CPS3_CACHE_LINE - 1) & ~(uintptr_t)(CPS3_CACHE_LINE - 1);
	uintptr_t end = (uintptr_t)to & ~(uintptr_t)(CPS3_CACHE_LINE - 1);

#pragma GCC unroll 0
	for (; a < end; a += CPS3_CACHE_LINE)
		__asm__ volatile("cache 27, 0(%0)" : : "r"(a) : "memory");
#else
	(void)from;
	(void)to;
#endif
}

/* the lines touching [from, to) written back to memory and dropped
   ("cache 27"): for results another processor reads next. Elsewhere
   nothing. */
static inline void cps3_lines_flush_touching(const void *from, const void *to)
{
#ifdef __PSP__
	uintptr_t a = (uintptr_t)from & ~(uintptr_t)(CPS3_CACHE_LINE - 1);

#pragma GCC unroll 0
	for (; a < (uintptr_t)to; a += CPS3_CACHE_LINE)
		__asm__ volatile("cache 27, 0(%0)" : : "r"(a) : "memory");
#else
	(void)from;
	(void)to;
#endif
}

/* the lines touching [from, to) dropped from the cache: copies made stale by
   another processor's writes, which must not be dirty with data of ours */
static inline void cps3_lines_drop_touching(const void *from, const void *to)
{
#ifdef __PSP__
	uintptr_t a = (uintptr_t)from & ~(uintptr_t)(CPS3_CACHE_LINE - 1);

#pragma GCC unroll 0
	for (; a < (uintptr_t)to; a += CPS3_CACHE_LINE)
		__asm__ volatile("cache 25, 0(%0)" : : "r"(a) : "memory");
#else
	(void)from;
	(void)to;
#endif
}

/* earlier loads and stores done before later ones, as other processors see
   them */
static inline void cps3_sync(void)
{
#ifdef __PSP__
	__asm__ volatile("sync" : : : "memory");
#else
	__sync_synchronize();   /* the host test runs jobs on a thread */
#endif
}

/* memcpy whose destination lines are not read first, a kilobyte at a time
   so that the lines taken are written before they can leave the cache */
static inline void cps3_copy_new(void *dst, const void *src, size_t n)
{
	uint8_t *d = (uint8_t *)dst;
	const uint8_t *s = (const uint8_t *)src;

	while (n) {
		size_t k = n < 1024 ? n : 1024;

		cps3_lines_new(d, d + k);
		memcpy(d, s, k);
		d += k;
		s += k;
		n -= k;
	}
}

#endif /* CPS3_CACHE_H */
