/******************************************************************************

	sh2_types.h

	Basic types and portability macros required by the SH-2 interpreter and
	recompiler imported from PicoDrive (cpu/sh2, cpu/drc).  This replaces
	PicoDrive's pico/pico_types.h and pico/pico_port.h so that the CPU core
	can be built without the rest of PicoDrive.

	Original code: PicoDrive (C) notaz 2009-2013, irixxxx 2018-2024,
	MAME license.

******************************************************************************/

#ifndef SH2_TYPES_H
#define SH2_TYPES_H

#include <stdint.h>
#include <stdlib.h>
#include <stddef.h>
#include <string.h>

#ifndef __TAMTYPES_H__
#ifndef UTYPES_DEFINED
typedef uint8_t        u8;
typedef int8_t         s8;
typedef uint16_t       u16;
typedef int16_t        s16;
typedef uint32_t       u32;
typedef int32_t        s32;
typedef uint64_t       u64;
typedef int64_t        s64;
#endif
#endif

typedef uintptr_t      uptr;
typedef unsigned int   uint;
typedef unsigned long  ulong;

#if defined(__GNUC__) && defined(__i386__)
#define REGPARM(x) __attribute__((regparm(x)))
#else
#define REGPARM(x)
#endif

#ifdef __GNUC__
#define NOINLINE    __attribute__((noinline))
#define ALIGNED(n)  __attribute__((aligned(n)))
#define unlikely(x) __builtin_expect((x), 0)
#define likely(x)   __builtin_expect(!!(x), 1)
#else
#define NOINLINE
#define ALIGNED(n)
#define unlikely(x) (x)
#define likely(x) (x)
#endif

#if defined __BYTE_ORDER__
#define	CPU_IS_LE	(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#elif defined __BIG_ENDIAN__
#define	CPU_IS_LE	0
#else
#define	CPU_IS_LE	1
#endif

/*
 * SH-2 visible memory is stored as an array of host-endian 16-bit words in
 * big-endian word order ("BE16" layout).  Bytes are found at addr ^ 1 on
 * little-endian hosts and 32-bit values need their halves swapped.
 */
#if CPU_IS_LE
#define MEM_BE2(a)	((a)^1)
#define MEM_BE4(a)	((a)^3)
#define MEM_LE2(a)	(a)
#define MEM_LE4(a)	(a)
#define CPU_BE2(v)	((u32)((u64)(v)<<16)|((u32)(v)>>16))
#define CPU_BE4(v)	(((u32)(v)>>24)|(((v)>>8)&0x00ff00)| \
			(((v)<<8)&0xff0000)|(u32)((v)<<24))
#define CPU_LE2(v)	(v)
#define CPU_LE4(v)	(v)
#else
#define MEM_BE2(a)	(a)
#define MEM_BE4(a)	(a)
#define MEM_LE2(a)	((a)^1)
#define MEM_LE4(a)	((a)^3)
#define CPU_BE2(v)	(v)
#define CPU_BE4(v)	(v)
#define CPU_LE2(v)	((u32)((u64)(v)<<16)|((u32)(v)>>16))
#define CPU_LE4(v)	(((u32)(v)>>24)|(((v)>>8)&0x00ff00)| \
			(((v)<<8)&0xff0000)|(u32)((v)<<24))
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(x) (sizeof(x) / sizeof(x[0]))
#endif

static inline void memset32(void *dest, int c, int count)
{
	u32 *d = (u32 *)dest;
	while (count-- > 0)
		*d++ = (u32)c;
}

/* compare cycles, handling overflows */
#define CYCLES_GT(a, b) ((int)((a) - (b)) > 0)
#define CYCLES_GE(a, b) ((int)((a) - (b)) >= 0)

/* memory map granularity used by the recompiler (address >> shift): 8 MB,
   so that a CPS3 set with 8 MB of program flash maps just that (cps3.c) */
#define SH2_READ_SHIFT  23
#define SH2_WRITE_SHIFT 23

/* granularity of the "code present" marks for RAM and the data array */
#define SH2_DRCBLK_RAM_SHIFT 1
#define SH2_DRCBLK_DA_SHIFT  1

/* map entry: (membase >> 1) or ((handler >> 1) | MAP_FLAG) */
typedef struct {
	uptr addr;
	u32 mask;
} sh2_memmap;

#define MAP_FLAG ((uptr)1 << (sizeof(uptr) * 8 - 1))
#define map_flag_set(x) ((x) & MAP_FLAG)
#define MAP_MEMORY(m) ((uptr)(m) >> 1)
#define MAP_HANDLER(h) (((uptr)(h) >> 1) | MAP_FLAG)

/* logging */
#define EL_STATUS   0x00000001
#define EL_ANOMALY  0x00000002
#define EL_SVP      0x00000004
#define EL_32X      0x00000008
void sh2_host_log(int mask, const char *fmt, ...);
#define elprintf(mask, ...) sh2_host_log(mask, __VA_ARGS__)
#define elprintf_sh2(sh2, mask, ...) sh2_host_log(mask, __VA_ARGS__)

/* PicoDrive debugger hooks: not used */
#define pdb_register_cpu(a, b, c)
#define pdb_step(a, b) 0
#define pevt_log_sh2(sh2, e)
#define pevt_log_sh2_o(sh2, e)

#endif /* SH2_TYPES_H */
