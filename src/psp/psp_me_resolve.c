/******************************************************************************

	psp_me_resolve.c

	The renderer's strips resolved on the Media Engine (psp_me.c) while the
	main CPU draws the next ones: cps3_worker_t for variant M of
	cps3_set_resolve_variant().

	One ME job a frame walks the strips in order. The main CPU hands strip k
	over by writing its index lines back to memory and setting `ready` to
	k + 1; the ME drops its own copies of that buffer's lines, resolves the
	strip with cps3_resolve_strip() (which leaves the strip's frame lines in
	memory) and sets `consumed` to k + 1, after which the main CPU may draw
	into that buffer again. Both counters sit in a cache line of their own
	and are read and written uncached on both sides. The ME reaches main RAM
	through the kernel segment (cached at 0x80000000, uncached at
	0xA0000000), so its copy of the frame description has its pointers
	there.

	Should the ME stop answering (a wait of over 200 ms), it is held in reset
	and the main CPU resolves what is left: the strips handed over and not
	consumed are still in their buffers, since a buffer is drawn over only
	after its strip was consumed. The ME is then left alone for the session.

	Variant S posts cps3_split_work() instead: the ME draws bands of
	lines from the bottom while the main CPU does from the top, the two
	meeting through three counters (cps3_video.c, split_claim()), each in a
	cache line of its own and reached uncached. The job reads the
	emulator's memory through plain pointers, as MvC2's list build on the
	ME does: everything the main CPU wrote is in memory once the job is
	posted, and the ME empties its data cache before each job. Should the
	ME stop answering, the main CPU draws the bands it had.

	Jobs (cps3_worker_t's job hooks: shares of character DMA lists) are
	posted the same way, with CPS3_JOB_WORDS words the two sides talk
	through (each written by one side), in a cache line of their own and
	reached uncached; the main CPU waits on the job for up to a second at
	a time.

	Mode 2 runs the same jobs on a thread of the main CPU's below the
	emulation's (to test without an ME, as in versions of PPSSPP that do
	not emulate it): it runs while the main thread waits, and in S the
	main thread waits 2 ms after posting so that the thread takes some
	bands.

******************************************************************************/

#include <stdint.h>
#include <string.h>

#include <pspkernel.h>

#include "cps3/cps3.h"
#include "psp/psp_me.h"
#include "psp/psp_me_resolve.h"

#define KSEG0(p)        ((uintptr_t)(p) | 0x80000000u)
#define ME_UNCACHED(p)  (((uintptr_t)(p) & 0x1FFFFFFFu) | 0xA0000000u)
#define CPU_UNCACHED(p) ((uintptr_t)(p) | 0x40000000u)
#define WAIT_US         200000u
#define JOB_WAIT_US     1000000u

typedef struct __attribute__((aligned(64))) {
	uint32_t ready;          /* strips handed over */
	uint32_t consumed;       /* strips resolved, their lines in memory */
} counters_t;

/* the job as the worker sees it */
typedef struct __attribute__((aligned(64))) {
	const cps3_resolve_frame_t *frame;
	volatile uint32_t *ready;
	volatile uint32_t *consumed;
	void (*idle)(void);      /* thread mode: let the main thread run */
} job_t;

static counters_t counters;
static job_t job;

/* S: one counter a cache line, the job's view of them */
typedef struct __attribute__((aligned(64))) {
	uint32_t value;
} split_counter_t;
static split_counter_t split_top, split_bottom, split_committed;
/* jobs: the words, and the call as the worker sees it */
typedef struct __attribute__((aligned(64))) {
	uint32_t word[CPS3_JOB_WORDS];
} job_words_t;
static job_words_t job_words;
typedef struct __attribute__((aligned(64))) {
	void (*fn)(void *arg, volatile uint32_t *words);
	void *arg;
	volatile uint32_t *words;
} job_call_t;
static job_call_t job_call;
static cps3_split_view_t split_view __attribute__((aligned(64)));
static uint32_t pause_t0;
static cps3_resolve_frame_t worker_frame __attribute__((aligned(64)));
static int mode;             /* 0 off, 1 the ME, 2 a worker thread */
static int failed;
static const cps3_resolve_frame_t *frame;   /* the main CPU's */
static uint32_t handed;      /* strips handed over this frame */
static int me_done;          /* strips the worker resolved, after a failure */
static int resolved_here;    /* strips the main CPU resolved after a failure */
static const char *state = "off";

static volatile uint32_t *ready_cpu(void)
{
	return (volatile uint32_t *)CPU_UNCACHED(&counters.ready);
}

static volatile uint32_t *consumed_cpu(void)
{
	return (volatile uint32_t *)CPU_UNCACHED(&counters.consumed);
}

/* on the worker: the frame's strips in order, each once it is handed over */
static void resolve_job(void *arg)
{
	const job_t *j = (const job_t *)arg;
	const cps3_resolve_frame_t *f = j->frame;
	int k, n;

	for (k = 0; k < f->strips; k++) {
		while (*j->ready <= (uint32_t)k) {
			if (j->idle)
				j->idle();
			else
				for (n = 0; n < 64; n++)
					__asm__ volatile("nop");
		}
		cps3_resolve_strip(f, k);
		*j->consumed = (uint32_t)(k + 1);
	}
}

static void thread_idle(void)
{
	sceKernelDelayThread(50);
}

/* the main CPU resolves strips [from, to): the worker stopped */
static void resolve_here(int from, int to)
{
	int k;

	for (k = from; k < to; k++)
		cps3_resolve_strip(frame, k);
	resolved_here += to - from;
}

/* the worker did not answer: held, and what it left done here */
static void fail(void)
{
	uint32_t c = *consumed_cpu();

	failed = 1;
	state = "stopped answering: held in reset, the main CPU resolves";
	if (mode == 1)
		psp_me_hold();
	me_done = (int)c;
	resolve_here((int)c, (int)handed);
}

/* until strip k is consumed; 0 on a failure */
static int wait_consumed(uint32_t k)
{
	uint32_t t0 = sceKernelGetSystemTimeLow();

	while (*consumed_cpu() <= k) {
		int n;
		if (sceKernelGetSystemTimeLow() - t0 > WAIT_US) {
			fail();
			return 0;
		}
		if (mode == 2)
			sceKernelDelayThread(50);
		else
			for (n = 0; n < 64; n++)
				__asm__ volatile("nop");
	}
	return 1;
}

static int me_begin(void *ctx, const cps3_resolve_frame_t *f)
{
	int i;

	(void)ctx;
	if (!mode || failed || !psp_me_ours())
		return 0;
	frame = f;
	handed = 0;
	me_done = 0;
	resolved_here = 0;
	worker_frame = *f;
	if (mode == 1) {
		worker_frame.out = (uint16_t *)KSEG0(f->out);
		worker_frame.conv = (const uint16_t *)KSEG0(f->conv);
		for (i = 0; i < CPS3_RESOLVE_BUFFERS; i++)
			worker_frame.buffers[i] = (uint32_t *)KSEG0(f->buffers[i]);
		job.frame = (const cps3_resolve_frame_t *)KSEG0(&worker_frame);
		job.ready = (volatile uint32_t *)ME_UNCACHED(&counters.ready);
		job.consumed = (volatile uint32_t *)ME_UNCACHED(&counters.consumed);
		job.idle = NULL;
	} else {
		job.frame = &worker_frame;
		job.ready = ready_cpu();
		job.consumed = consumed_cpu();
		job.idle = thread_idle;
	}
	*ready_cpu() = 0;
	*consumed_cpu() = 0;
	/* posting writes the main CPU's data cache back: the job, the frame
	   description and the colour table reach memory */
	if (!psp_me_post(resolve_job, mode == 1 ? (void *)KSEG0(&job) : (void *)&job))
		return 0;
	return 1;
}

static void me_ready(void *ctx, int k)
{
	(void)ctx;
	handed = (uint32_t)(k + 1);
	if (failed) {
		resolve_here(k, k + 1);
		return;
	}
	*ready_cpu() = handed;
}

static void me_wait(void *ctx, int k)
{
	(void)ctx;
	if (!failed)
		wait_consumed((uint32_t)k);
}

static int me_end(void *ctx)
{
	(void)ctx;
	if (!failed && wait_consumed(handed - 1u)) {
		psp_me_wait(WAIT_US);
		return (int)handed;
	}
	return me_done;
}

/* S: the job on the worker */
static void split_job(void *arg)
{
	cps3_split_work((const cps3_split_view_t *)arg);
}

static void worker_fail(void)
{
	failed = 1;
	state = "stopped answering: held in reset, the main CPU does its work";
	if (mode == 1)
		psp_me_hold();
}

static int me_split_begin(void *ctx, int bands, cps3_split_view_t *main)
{
	(void)ctx;
	if (!mode || failed || !psp_me_ours())
		return 0;
	main->top = (volatile uint32_t *)CPU_UNCACHED(&split_top.value);
	main->bottom = (volatile uint32_t *)CPU_UNCACHED(&split_bottom.value);
	main->committed = (volatile uint32_t *)CPU_UNCACHED(&split_committed.value);
	if (mode == 1) {
		split_view.top = (volatile uint32_t *)ME_UNCACHED(&split_top.value);
		split_view.bottom = (volatile uint32_t *)ME_UNCACHED(&split_bottom.value);
		split_view.committed = (volatile uint32_t *)ME_UNCACHED(&split_committed.value);
	} else {
		split_view = *main;
	}
	*main->top = 0;
	*main->bottom = (uint32_t)bands;
	*main->committed = (uint32_t)bands;
	/* posting writes the main CPU's data cache back: the frame, the
	   sprite list and the view reach memory */
	if (!psp_me_post(split_job, mode == 1 ? (void *)KSEG0(&split_view) : (void *)&split_view))
		return 0;
	if (mode == 2)
		sceKernelDelayThread(2000);
	return 1;
}

static int me_split_pause(void *ctx, int first)
{
	int n;

	(void)ctx;
	if (failed)
		return 0;
	if (first)
		pause_t0 = sceKernelGetSystemTimeLow();
	else if (sceKernelGetSystemTimeLow() - pause_t0 > WAIT_US) {
		worker_fail();
		return 0;
	}
	if (mode == 2)
		sceKernelDelayThread(50);
	else
		for (n = 0; n < 64; n++)
			__asm__ volatile("nop");
	return 1;
}

static int me_split_end(void *ctx)
{
	(void)ctx;
	if (failed)
		return 0;
	if (!psp_me_wait(WAIT_US)) {
		worker_fail();
		return 0;
	}
	return 1;
}

/* jobs: fn(arg, its view of the counter) on the worker */
static void job_trampoline(void *a)
{
	const job_call_t *c = (const job_call_t *)a;

	c->fn(c->arg, c->words);
}

static int me_job_begin(void *ctx, void (*fn)(void *arg, volatile uint32_t *words),
	void *arg, volatile uint32_t **main)
{
	int i;

	(void)ctx;
	if (!mode || failed || !psp_me_ours())
		return 0;
	*main = (volatile uint32_t *)CPU_UNCACHED(job_words.word);
	for (i = 0; i < CPS3_JOB_WORDS; i++)
		(*main)[i] = 0;
	/* the ME runs code through the kernel segment, as psp_me_post() posts it */
	job_call.fn = mode == 1 ? (void (*)(void *, volatile uint32_t *))KSEG0(fn) : fn;
	job_call.arg = arg;
	job_call.words = mode == 1 ? (volatile uint32_t *)ME_UNCACHED(job_words.word) : *main;
	/* posting writes the main CPU's data cache back: the job's data and
	   this call reach memory */
	return psp_me_post(job_trampoline, mode == 1 ? (void *)KSEG0(&job_call) : (void *)&job_call);
}

static int me_job_pause(void *ctx, int first)
{
	int n;

	(void)ctx;
	if (failed)
		return 0;
	if (first)
		pause_t0 = sceKernelGetSystemTimeLow();
	else if (sceKernelGetSystemTimeLow() - pause_t0 > JOB_WAIT_US) {
		worker_fail();
		return 0;
	}
	if (mode == 2)
		sceKernelDelayThread(50);
	else
		for (n = 0; n < 64; n++)
			__asm__ volatile("nop");
	return 1;
}

static int me_job_end(void *ctx)
{
	(void)ctx;
	if (failed)
		return 0;
	if (!psp_me_wait(JOB_WAIT_US)) {
		worker_fail();
		return 0;
	}
	return 1;
}

static const cps3_worker_t resolver = {
	NULL, me_begin, me_ready, me_wait, me_end,
	me_split_begin, me_split_pause, me_split_end,
	me_job_begin, me_job_pause, me_job_end
};

const cps3_worker_t *psp_me_resolve_start(int want)
{
	failed = 0;
	mode = 0;
	/* the counters are reached uncached from here on: no cached copy of
	   them (the program's start zeroed them) may be written back later */
	sceKernelDcacheWritebackInvalidateRange(&counters, sizeof(counters));
	sceKernelDcacheWritebackInvalidateRange(&split_top, sizeof(split_top));
	sceKernelDcacheWritebackInvalidateRange(&split_bottom, sizeof(split_bottom));
	sceKernelDcacheWritebackInvalidateRange(&split_committed, sizeof(split_committed));
	sceKernelDcacheWritebackInvalidateRange(&job_words, sizeof(job_words));
	if (want == 1 && psp_me_start()) {
		mode = 1;
		state = "on the Media Engine (taken from the firmware)";
	} else if (want == 2 && psp_me_start_thread()) {
		mode = 2;
		state = "on a worker thread (the Media Engine's stand-in)";
	} else {
		state = want == 1 ? "unavailable: the Media Engine did not answer" :
			"unavailable: no worker thread";
		return NULL;
	}
	return &resolver;
}

void psp_me_resolve_frame(void)
{
	if (mode == 1 && !failed)
		psp_me_frame();
}

void psp_me_resolve_stop(void)
{
	if (mode == 1 && psp_me_ours())
		psp_me_stop(1);
	else if (mode == 2)
		psp_me_stop(0);
	mode = 0;
}

const char *psp_me_resolve_state(void)
{
	return state;
}
