/******************************************************************************

	psp.c

	PSP�ᥤ��

******************************************************************************/

#include <pspkernel.h>
#include <psploadexec.h>
#include <psppower.h>
#include <pspsdk.h>
#include <kubridge.h>
#include <systemctrl.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "emucfg.h"
#include "common/emulator_runtime.h"
#include "common/platform_driver.h"
#include "common/runtime_paths.h"
#include "common/sound.h"
#include "psp/psp_me.h"
#include "psp/psp_me_resolve.h"
#include "psp/psp_sampler.h"

#if NJEMU_SOUND_THREAD_PRIORITY <= NJEMU_MAIN_THREAD_PRIORITY
#error "PSP sound thread must run below the main emulation thread"
#endif


#ifdef KERNEL_MODE
PSP_MODULE_INFO(TARGET_STR, PSP_MODULE_KERNEL, VERSION_MAJOR, VERSION_MINOR);
PSP_MAIN_THREAD_PRIORITY(NJEMU_MAIN_THREAD_PRIORITY);
PSP_MAIN_THREAD_ATTR(0);
#else
PSP_MODULE_INFO(TARGET_STR, PSP_MODULE_USER, VERSION_MAJOR, VERSION_MINOR);
PSP_MAIN_THREAD_PRIORITY(NJEMU_MAIN_THREAD_PRIORITY);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER);
#endif

/******************************************************************************
	�����`�Х��v��
******************************************************************************/

/******************************************************************************
	���`�����v��
******************************************************************************/

/*--------------------------------------------------------
	Exit Callback
--------------------------------------------------------*/

/* how long HOME's quit waits for the emulator to leave by itself. The time it
   is at its files does not count, they may have to wait for a sleep to end and
   for the Memory Stick; the second limit is for all of it. */
#define EXIT_WAIT_US  (5 * 1000 * 1000)
#define EXIT_FILES_US (20 * 1000 * 1000)
#define EXIT_POLL_US  10000

static volatile int exit_leaving;   /* psp_free(): the program is ending */
static volatile int worker_stopping;    /* psp_stopWorker() is at it */
static volatile int keeping_awake;      /* psp_keepAwake(): files are in use */

/* HOME's quit: the emulator is asked to leave as through its own menu
   (Loop), which saves the game's EEPROM (nvram/), its settings and the
   recompiler's list, and ends the program itself (psp_free()). Should it
   not have done so within a few seconds (a screen waiting for a button),
   it is ended here. */
static int ExitCallback(int arg1, int arg2, void *common)
{
	int waited, in_all;

	(void)arg1;
	(void)arg2;
	(void)common;

	for (waited = in_all = 0; !exit_leaving && waited < EXIT_WAIT_US &&
		in_all < EXIT_FILES_US; in_all += EXIT_POLL_US)
	{
		/* again and again: a game that has just been started or an error
		   message that has been closed sets it to something else */
		Loop = LOOP_EXIT;
		sceKernelDelayThread(EXIT_POLL_US);
		if (!keeping_awake)
			waited += EXIT_POLL_US;
	}
	/* a second more, should those have ended just while the Media Engine
	   is given back */
	for (waited = 0; waited < 1000 * 1000 && worker_stopping; waited += EXIT_POLL_US)
		sceKernelDelayThread(EXIT_POLL_US);

	/* a kernel alarm left running would call into unloaded code; the
	   Media Engine goes back to the firmware */
	psp_sampler_stop();
	psp_me_resolve_stop();
	sceKernelExitGame();
	return 0;
}

/*--------------------------------------------------------
	Power Callback
--------------------------------------------------------*/

/* The switch's flag is there for as long as it is held, also by who wakes the
   PSP with it: only a new press counts, and none told together with "resume
   complete" (if it was one, "suspending" follows). "Suspending" with "resume
   complete" is the next sleep. */
static SceKernelCallbackFunction PowerCallback(int unknown, int pwrflags, void *arg)
{
	static int was_held;
	int pressed = (pwrflags & PSP_POWER_CB_POWER_SWITCH) && !was_held;

	(void)unknown;
	(void)arg;

	was_held = (pwrflags & PSP_POWER_CB_POWER_SWITCH) != 0;
	if (pwrflags & PSP_POWER_CB_SUSPENDING)
		sleep_count++;
	if (pwrflags & PSP_POWER_CB_RESUME_COMPLETE)
	{
		if (Sleep)
			sound_thread_notify_power_event(0);
		Sleep = 0;
		pressed = 0;
	}
	if (pressed || (pwrflags & PSP_POWER_CB_SUSPENDING))
	{
		if (!Sleep)
			sound_thread_notify_power_event(1);
		Sleep = 1;
	}

	return 0;
}

/*--------------------------------------------------------
	���`��Хå�����å�����
--------------------------------------------------------*/

static int CallbackThread(SceSize args, void *argp)
{
	int cbid;
	(void)args;
	(void)argp;

	cbid = sceKernelCreateCallback("Exit Callback", ExitCallback, NULL);
	if (cbid >= 0)
		sceKernelRegisterExitCallback(cbid);

	cbid = sceKernelCreateCallback("Power Callback", (void *)PowerCallback, NULL);
	if (cbid >= 0)
		scePowerRegisterCallback(0, cbid);

	sceKernelSleepThreadCB();

	return 0;
}


/*--------------------------------------------------------
	���`��Хå�����å��O��
--------------------------------------------------------*/

static int SetupCallbacks(void)
{
	SceUID thread_id = 0;

	thread_id = sceKernelCreateThread("Update Thread", CallbackThread, 0x12, 0xFA0, 0, NULL);
	if (thread_id >= 0)
	{
		sceKernelStartThread(thread_id, 0, 0);
	}

	Loop  = LOOP_EXIT;
	Sleep = 0;

	return thread_id;
}


/*--------------------------------------------------------
	Kernel��`�� main()
--------------------------------------------------------*/

// #ifdef KERNEL_MODE
// int main(int argc, char *argv[])
// {
// 	SceUID main_thread;

// 	pspSdkInstallNoPlainModuleCheckPatch();
// 	pspSdkInstallKernelLoadModulePatch();

// #ifdef ADHOC
// 	pspSdkLoadAdhocModules();
// #endif

// 	main_thread = sceKernelCreateThread(
// 						"User Mode Thread",
// 						user_main,
// 						0x11,
// 						256 * 1024,
// 						PSP_THREAD_ATTR_USER,
// 						NULL
// 					);

// 	sceKernelStartThread(main_thread, 0, 0);
// 	sceKernelWaitThreadEnd(main_thread, NULL);

// 	sceKernelExitGame();

// 	return 0;
// }
// #endif

static void *psp_init(void) {
	return calloc(1, 1);
}

static void psp_free(void *data) {
	exit_leaving = 1;
#ifdef KERNEL_MODE
	sceKernelExitThread(0);
#else
	sceKernelExitGame();
#endif

	free(data);
}

static void psp_main(void *data, int argc, char *argv[]) {
	(void)data;

	// Override launchDir from argv[0] for PPSSPP compatibility.
	// getcwd() may return "umd0:" which is not browsable, but argv[0]
	// contains the full path to EBOOT.PBP on the memory stick.
	if (argc > 0 && argv[0]) {
		char *last_slash = strrchr(argv[0], '/');
		if (last_slash) {
			size_t len = last_slash - argv[0] + 1;
			strncpy(launchDir, argv[0], len);
			launchDir[len] = '\0';
		}
	}

	strcat(screenshotDir, "ms0:/PICTURE/CPS3");

	SetupCallbacks();
}

/* "PSP-3000 (03g), firmware 6.61, SystemControl 2.3": the model from
   kubridge (ARK, PRO), the firmware from the kernel, and the custom
   firmware's own version numbers (ARK 5.2.3 reports 2 and 3). Without
   kubridge or SystemControl those calls fail or return 0. */
static bool psp_describeDevice(void *data, char *out, size_t size) {
	static const char *const names[] = {
		"PSP-1000", "PSP-2000", "PSP-3000", "PSP-3000", "PSP Go", "PSP Go",
		"PSP-3000", "PSP-3000", "PSP-3000", "PSP-3000", "PSP Street (E1000)"
	};
	int model = kuKernelGetModel();
	int firmware = sceKernelDevkitVersion();
	int major = sctrlHENGetVersion(), minor = sctrlHENGetMinorVersion();
	size_t n;
	(void)data;

	if (!out || size == 0)
		return false;
	if (model >= 0 && model < (int)(sizeof(names) / sizeof(names[0])))
		n = (size_t)snprintf(out, size, "%s (%02dg)", names[model], model + 1);
	else
		n = (size_t)snprintf(out, size, "unknown model (%d)", model);
	if (n < size && firmware > 0)
		n += (size_t)snprintf(out + n, size - n, ", firmware %d.%d%d",
			(firmware >> 24) & 0xf, (firmware >> 16) & 0xf, (firmware >> 8) & 0xf);
	if (n < size && major >= 0 && major < 100 && minor >= 0 && minor < 100 && (major || minor))
		snprintf(out + n, size - n, ", SystemControl %d.%d", major, minor);
	return true;
}

static const struct cps3_worker *psp_startWorker(void *data, int mode) {
	(void)data;
	return psp_me_resolve_start(mode);
}

/* Not once the game is being left: it is saved first, and the PSP can only
   sleep when psp_stopWorker() has given the Media Engine back. */
static void psp_workerFrame(void *data) {
	(void)data;
	if (Loop == LOOP_EXEC)
		psp_me_resolve_frame();
}

static void psp_stopWorker(void *data) {
	(void)data;
	worker_stopping = 1;
	psp_me_resolve_stop();
	worker_stopping = 0;
}

/* in libpsppower, but not in psppower.h: above 0 from when a sleep is asked for
   (the switch let go, the battery empty) until the PSP has woken up from it */
int scePowerIsRequest(void);

#define AWAKE_WAIT_US   (10 * 1000 * 1000)
#define AWAKE_AGAIN_US  (1000 * 1000)
#define AWAKE_POLL_US   20000

/* The lock stops only a sleep that has not begun, so the firmware is asked
   behind it, and one that it knows of comes first. If the switch is locked for
   the Media Engine, none can begin, and one asked for waits for that lock. The
   limit is for a sleep that something else has locked; once it was waited for
   in vain, it is not waited for as long. */
static void psp_keepAwake(void *data, bool on) {
	static int limit = AWAKE_WAIT_US;
	int waited;
	(void)data;

	keeping_awake = on;
	if (!on) {
		scePowerUnlock(0);
		return;
	}
	for (waited = 0; ; waited += AWAKE_POLL_US) {
		scePowerLock(0);
		if (psp_me_locked())
			return;
		if (scePowerIsRequest() <= 0) {
			limit = AWAKE_WAIT_US;
			return;
		}
		if (waited >= limit) {
			limit = AWAKE_AGAIN_US;
			return;
		}
		scePowerUnlock(0);
		sceKernelDelayThread(AWAKE_POLL_US);
	}
}

static const char *psp_workerState(void *data) {
	(void)data;
	return psp_me_resolve_state();
}

platform_driver_t platform_psp = {
	"psp",
	psp_init,
	psp_free,
	psp_main,
	NULL,
	NULL,
	psp_describeDevice,
	psp_startWorker,
	psp_workerFrame,
	psp_stopWorker,
	psp_workerState,
	psp_keepAwake,
};
