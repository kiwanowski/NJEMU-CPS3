/*
 * PicoDrive
 * Copyright (C) 2009,2010 notaz
 *
 * This work is licensed under the terms of MAME license.
 * See COPYING file in the top-level directory.
 *
 * NJEMU: translation cache allocation, including W^X handling for
 * Apple Silicon (MAP_JIT + per-thread write protection).
 */
#include <stdio.h>

#include "../sh2_host.h"
#include "cmn.h"

#if defined(__APPLE__) && defined(__aarch64__)
#include <sys/mman.h>
#include <pthread.h>
#define SH2_JIT_MAP_JIT 1
#elif defined(__unix__) || defined(__APPLE__)
#if !defined(__psp__) && !defined(_EE)
#include <sys/mman.h>
#define SH2_JIT_MMAP 1
#endif
#endif

u8 *tcache;

#if !defined(SH2_JIT_MAP_JIT) && !defined(SH2_JIT_MMAP)
static u8 ALIGNED(64) tcache_default[DRC_TCACHE_SIZE];
#endif

void drc_cmn_init(void)
{
	if (tcache != NULL)
		return;
#if defined(SH2_JIT_MAP_JIT)
	tcache = mmap(NULL, DRC_TCACHE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
		MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
	if (tcache == MAP_FAILED)
		tcache = NULL;
	pthread_jit_write_protect_np(1);
#elif defined(SH2_JIT_MMAP)
	tcache = mmap(NULL, DRC_TCACHE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
		MAP_PRIVATE | MAP_ANON, -1, 0);
	if (tcache == MAP_FAILED)
		tcache = NULL;
#else
	tcache = tcache_default;
#endif
	elprintf(EL_STATUS, "drc_cmn_init: %p, %u bytes", tcache,
		(unsigned)DRC_TCACHE_SIZE);
}

void drc_cmn_cleanup(void)
{
}

static int jit_write_depth;

void sh2_drc_jit_write_begin(void)
{
#if defined(SH2_JIT_MAP_JIT)
	if (jit_write_depth++ == 0)
		pthread_jit_write_protect_np(0);
#else
	jit_write_depth++;
#endif
}

void sh2_drc_jit_write_end(void)
{
#if defined(SH2_JIT_MAP_JIT)
	if (--jit_write_depth == 0)
		pthread_jit_write_protect_np(1);
#else
	jit_write_depth--;
#endif
}
