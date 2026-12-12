/******************************************************************************

	psp_jit.c

	Cache maintenance for code generated at run time (CPS3 SH-2 recompiler).

	psp-gcc lowers __builtin___clear_cache() to a call to _flush_cache(),
	which the PSP C library does not provide. Write the data cache back and
	invalidate the instruction cache for the freshly emitted range.

******************************************************************************/

#include <pspkernel.h>

int _flush_cache(char *addr, const int size, const int op);

int _flush_cache(char *addr, const int size, const int op)
{
	(void)op;
	sceKernelDcacheWritebackRange(addr, size);
	sceKernelIcacheInvalidateRange(addr, size);
	return 0;
}
