/******************************************************************************

	psp_sh2_tests.c

	The SH-2 recompiler's tests as PSP programs, to run its MIPS back end in
	PPSSPP or on a PSP. They are not part of the emulator:

		cmake --build build_psp --target sh2_random_tests
		cmake --build build_psp --target cps3_ram_code_tests
		cmake --build build_psp --target cps3_drc_tests

	Each makes an EBOOT.PBP in a directory of its own name in the build
	directory. That runs for about a minute and leaves a text file of the
	same name next to it, which ends with "passed" or "failed":
	sh2_random_tests.txt has the output of -v of 1000 programs.

******************************************************************************/

#include <pspdebug.h>
#include <pspkernel.h>
#include <stdio.h>
#include <stdlib.h>

PSP_MODULE_INFO("sh2_tests", PSP_MODULE_USER, 1, 0);
PSP_HEAP_SIZE_KB(-2048);

/* the test's main() */
int sh2_test_main(int argc, char **argv);

/* Also for tests that end here by themselves. The toolchain's is made to be
   replaced; it doesn't write out what stdio still holds. */
void exit(int status)
{
	printf("%s\n", status ? "failed" : "passed");
	fclose(stdout);
	sceKernelExitGame();
	for (;;)
		sceKernelSleepThread();
}

int main(void)
{
	static char *args[] = { SH2_TEST_NAME, SH2_TEST_ARGUMENT, NULL };

	pspDebugScreenInit();
	pspDebugScreenPrintf("Running. The results go to %s.txt.\n", args[0]);
	if (freopen(SH2_TEST_NAME ".txt", "w", stdout) == NULL)
		sceKernelExitGame();
	stderr = stdout;
	exit(sh2_test_main(args[1][0] ? 2 : 1, args));
}
