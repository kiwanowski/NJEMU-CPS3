/******************************************************************************

	psp_sampler.c

	A sampling profiler for debug runs, after CvS2's PSP port: a kernel
	alarm reads the interrupted program counter (COP0 EPC) every interval,
	whatever thread was running, and the main thread sorts the samples once
	a frame by place: our code (64-byte lines, named at report time from
	the symbol file that njemu-tool elf-symbols writes), the SH-2
	recompiler's code buffer, kernel modules (4 KB pages) and anything
	else. Samples count for all frames, and also for slow frames.

	The alarm is set in kernel mode through kubridge's kuKernelCall() (ARK
	and PRO CFW), with its handler at our code's kernel-segment address,
	so the handler runs in kernel mode where EPC can be read. It runs in
	the kernel's interrupt context: it reaches its data only through its
	argument (no $gp; this file is built with -G0 and without LTO) and
	calls nothing. The alarm must be cancelled before the program exits:
	psp_sampler_stop() runs at session end, from atexit() and from the
	HOME exit callback.

******************************************************************************/

#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <kubridge.h>
#include <psploadcore.h>
#include <pspthreadman.h>
#include <systemctrl.h>

#include "psp/psp_sampler.h"

#define NID_SET_ALARM     0x6652B8CAu   /* ThreadManForUser */
#define NID_CANCEL_ALARM  0x7E65B999u
#define RING_SIZE         2048u         /* about a second at 500 us */
#define CODE_SHIFT        6             /* 64-byte lines of our code */
#define KERNEL_BASE       0x88000000u
#define KERNEL_SHIFT      12            /* 4 KB pages of kernel memory */
#define KERNEL_PAGES      ((8u << 20) >> KERNEL_SHIFT)
#define TOP_FUNCTIONS     50
#define TOP_SLOW          25
#define TOP_LINES         30
#define MAX_MODULES       48

#define SHARE_SIZE        24            /* "100.0%" with room to spare */

#define KSEG0(p)          ((uint32_t)(uintptr_t)(p) | 0x80000000u)

extern char _ftext[], _etext[];

enum { SET_ALL, SET_SLOW, SETS };
enum { PLACE_CODE, PLACE_JIT_BLOCKS, PLACE_JIT_HELPERS, PLACE_KERNEL, PLACE_OTHER, PLACES };

/* what the alarm handler writes: the next sample goes to ring[head] */
typedef struct alarm_shared {
	volatile uint32_t run;
	volatile uint32_t interval;
	volatile uint32_t head;
	volatile uint32_t user_stack;    /* ticks on a user stack: EPC not read */
	volatile uint32_t ring[RING_SIZE];
} alarm_shared_t;

typedef struct sampler {
	alarm_shared_t *shared;
	volatile SceUID alarm;
	uint32_t cancel_fn;
	uint32_t tail;
	uintptr_t text_start, text_end;
	uintptr_t jit_start, jit_helpers_end, jit_end;
	uint32_t code_lines;
	uint32_t *code[SETS];
	uint32_t *kernel[SETS];
	uint32_t places[SETS][PLACES];
	uint32_t samples[SETS];
	uint32_t frames, slow_frames, lost, paused;
	uint32_t slow_frame_us, interval_us;
	char symbols_path[256], report_path[256], build_id[192], title[192];
	/* the symbol file, read once when sampling starts (load_symbols()) */
	int symbols;                     /* SYMBOLS_* */
	char *sym_text;                  /* the file, its names ended in place */
	uint32_t *sym_off;               /* offsets from _ftext, in the file's order */
	const char **sym_name;
	uint32_t nsyms;
} sampler_t;

enum { SYMBOLS_OK, SYMBOLS_NO_FILE, SYMBOLS_OTHER_BUILD, SYMBOLS_NO_MEMORY };

typedef struct named_count {
	char name[72];
	uint32_t count[SETS];
	uint32_t index;                  /* hottest lines: the line's number */
} named_count_t;

static sampler_t *sampler;

/******************************************************************************
	The alarm (kernel mode, interrupt context)
******************************************************************************/

static SceUInt __attribute__((noinline)) sampler_tick(void *common)
{
	alarm_shared_t *s = (alarm_shared_t *)common;
	uint32_t sp, epc, head;

	if (!s->run)
		return 0;                    /* the alarm ends */
	__asm__ volatile("move %0, $sp" : "=r"(sp));
	if (sp < 0x80000000u) {
		s->user_stack++;
	} else {
		__asm__ volatile("mfc0 %0, $14" : "=r"(epc));
		head = s->head;
		s->ring[head & (RING_SIZE - 1)] = epc;
		s->head = head + 1;
	}
	return s->interval;
}

/******************************************************************************
	Start and stop
******************************************************************************/

static uint32_t thread_function(uint32_t nid)
{
	uint32_t f = sctrlHENFindFunction("sceThreadManager", "ThreadManForUser", nid);

	return f >= 0x88000000u && f < 0x8C000000u ? f : 0;
}

static int kernel_call(uint32_t f, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t *ret)
{
	struct KernelCallArg args;
	int r;

	memset(&args, 0, sizeof(args));
	args.arg1 = a1;
	args.arg2 = a2;
	args.arg3 = a3;
	r = kuKernelCall((void *)(uintptr_t)f, &args);
	if (ret)
		*ret = args.ret1;
	return r;
}

static void copy_text(char *dst, size_t size, const char *src)
{
	snprintf(dst, size, "%s", src ? src : "");
}

static void sampler_release(sampler_t *s)
{
	int i;

	for (i = 0; i < SETS; i++) {
		free(s->code[i]);
		free(s->kernel[i]);
	}
	free(s->sym_text);
	free(s->sym_off);
	free(s->sym_name);
	free(s->shared);
	free(s);
}

/* The symbol file, read and indexed once, while the game loads: a report
   that read it again and parsed it with sscanf() held up play for about
   90 ms every 1800 frames. It must be this program's: the build ID
   matches, and so does the end of the code (_etext), which tells the GUI
   and no-GUI builds apart. */
static void load_symbols(sampler_t *s)
{
	FILE *f = fopen(s->symbols_path, "rb");
	char *p, *next;
	long size;
	uint32_t lines = 1, n = 0;
	int build_ok = 0, text_ok = 0;

	s->symbols = SYMBOLS_NO_FILE;
	if (!f)
		return;
	if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET) != 0) {
		fclose(f);
		return;
	}
	s->symbols = SYMBOLS_NO_MEMORY;
	s->sym_text = (char *)malloc((size_t)size + 1);
	if (!s->sym_text || fread(s->sym_text, 1, (size_t)size, f) != (size_t)size) {
		fclose(f);
		return;
	}
	fclose(f);
	s->sym_text[size] = '\0';
	for (p = s->sym_text; *p; p++)
		lines += *p == '\n';
	s->sym_off = (uint32_t *)malloc(lines * sizeof(*s->sym_off));
	s->sym_name = (const char **)malloc(lines * sizeof(*s->sym_name));
	if (!s->sym_off || !s->sym_name)
		return;

	/* lines "offset size name" in hex, by offset; "# build ..." names the build */
	for (p = s->sym_text; *p; p = next) {
		char *eol = strchr(p, '\n'), *q, *name;
		unsigned long off;

		next = eol ? eol + 1 : p + strlen(p);
		if (eol)
			*eol = '\0';
		if (eol > p && eol[-1] == '\r')
			eol[-1] = '\0';
		if (strncmp(p, "# build ", 8) == 0) {
			build_ok = strcmp(p + 8, s->build_id) == 0;
			continue;
		}
		if (*p == '#')
			continue;
		off = strtoul(p, &q, 16);
		if (q == p || (*q != ' ' && *q != '\t'))
			continue;
		p = q;
		strtoul(p, &q, 16);
		if (q == p)
			continue;
		while (*q == ' ' || *q == '\t')
			q++;
		name = q;
		while (*q && *q != ' ' && *q != '\t')
			q++;
		*q = '\0';
		if (!*name)
			continue;
		if (strcmp(name, "_etext") == 0)
			text_ok = off == (unsigned long)(s->text_end - s->text_start);
		s->sym_off[n] = (uint32_t)off;
		s->sym_name[n] = name;
		n++;
	}
	s->nsyms = n;
	s->symbols = build_ok && text_ok ? SYMBOLS_OK : SYMBOLS_OTHER_BUILD;
}

void psp_sampler_stop(void)
{
	sampler_t *s = sampler;
	SceUID alarm;

	if (!s)
		return;
	s->shared->run = 0;
	alarm = s->alarm;
	s->alarm = 0;
	if (alarm > 0) {
		kernel_call(s->cancel_fn, (uint32_t)alarm, 0, 0, NULL);
		/* an alarm already running ends at its next tick */
		sceKernelDelayThread(2 * s->interval_us + 1000);
	}
}

static void sampler_atexit(void)
{
	psp_sampler_stop();
}

bool psp_sampler_start(const ticker_sampling_t *setup)
{
	static int atexit_set;
	sampler_t *s;
	uint32_t set_fn, cancel_fn, alarm = 0;
	int i, r;

	if (sampler || !setup || setup->interval_us == 0)
		return false;
	set_fn = thread_function(NID_SET_ALARM);
	cancel_fn = thread_function(NID_CANCEL_ALARM);
	if (!set_fn || !cancel_fn)
		return false;              /* no ARK/PRO SystemControl (or PPSSPP) */

	s = (sampler_t *)calloc(1, sizeof(*s));
	if (!s)
		return false;
	s->shared = (alarm_shared_t *)memalign(64, sizeof(*s->shared));
	s->text_start = (uintptr_t)_ftext;
	s->text_end = (uintptr_t)_etext;
	s->code_lines = (uint32_t)((s->text_end - s->text_start + (1u << CODE_SHIFT) - 1) >> CODE_SHIFT);
	for (i = 0; i < SETS; i++) {
		s->code[i] = (uint32_t *)calloc(s->code_lines, sizeof(uint32_t));
		s->kernel[i] = (uint32_t *)calloc(KERNEL_PAGES, sizeof(uint32_t));
	}
	if (!s->shared || !s->code[SET_ALL] || !s->code[SET_SLOW] ||
			!s->kernel[SET_ALL] || !s->kernel[SET_SLOW]) {
		sampler_release(s);
		return false;
	}
	memset((void *)s->shared, 0, sizeof(*s->shared));
	s->cancel_fn = cancel_fn;
	s->interval_us = setup->interval_us;
	s->slow_frame_us = setup->slow_frame_us;
	s->jit_start = setup->jit_start;
	s->jit_helpers_end = setup->jit_helpers_end;
	s->jit_end = setup->jit_end;
	copy_text(s->symbols_path, sizeof(s->symbols_path), setup->symbols_path);
	copy_text(s->report_path, sizeof(s->report_path), setup->report_path);
	copy_text(s->build_id, sizeof(s->build_id), setup->build_id);
	copy_text(s->title, sizeof(s->title), setup->title);
	load_symbols(s);
	s->shared->interval = setup->interval_us;
	s->shared->run = 1;

	sampler = s;
	if (!atexit_set) {
		atexit(sampler_atexit);
		atexit_set = 1;
	}
	r = kernel_call(set_fn, setup->interval_us, KSEG0(sampler_tick),
		(uint32_t)(uintptr_t)s->shared, &alarm);
	if (r < 0 || (int32_t)alarm <= 0) {
		s->shared->run = 0;
		sampler = NULL;
		sampler_release(s);
		return false;
	}
	s->alarm = (SceUID)alarm;
	return true;
}

void psp_sampler_free(void)
{
	sampler_t *s = sampler;

	if (!s)
		return;
	psp_sampler_stop();
	sampler = NULL;
	sampler_release(s);
}

/******************************************************************************
	Counting, once a frame (main thread)
******************************************************************************/

void psp_sampler_frame(uint32_t frame_us, bool discard)
{
	sampler_t *s = sampler;
	uint32_t head, n, i;
	int slow;

	if (!s)
		return;
	head = s->shared->head;
	n = head - s->tail;
	if (n > RING_SIZE) {
		s->lost += n - RING_SIZE;
		s->tail = head - RING_SIZE;
		n = RING_SIZE;
	}
	if (discard) {
		s->paused += n;
		s->tail = head;
		return;
	}
	slow = frame_us > s->slow_frame_us;
	s->frames++;
	s->slow_frames += slow;
	for (i = 0; i < n; i++) {
		uint32_t pc = s->shared->ring[(s->tail + i) & (RING_SIZE - 1)];
		int place;

		if (pc - s->text_start < s->text_end - s->text_start) {
			uint32_t line = (pc - s->text_start) >> CODE_SHIFT;
			place = PLACE_CODE;
			s->code[SET_ALL][line]++;
			if (slow)
				s->code[SET_SLOW][line]++;
		} else if (pc - s->jit_helpers_end < s->jit_end - s->jit_helpers_end) {
			place = PLACE_JIT_BLOCKS;
		} else if (pc - s->jit_start < s->jit_helpers_end - s->jit_start) {
			place = PLACE_JIT_HELPERS;
		} else if (pc - KERNEL_BASE < (KERNEL_PAGES << KERNEL_SHIFT)) {
			uint32_t page = (pc - KERNEL_BASE) >> KERNEL_SHIFT;
			place = PLACE_KERNEL;
			s->kernel[SET_ALL][page]++;
			if (slow)
				s->kernel[SET_SLOW][page]++;
		} else {
			place = PLACE_OTHER;
		}
		s->places[SET_ALL][place]++;
		s->samples[SET_ALL]++;
		if (slow) {
			s->places[SET_SLOW][place]++;
			s->samples[SET_SLOW]++;
		}
	}
	s->tail = head;
}

/******************************************************************************
	The report
******************************************************************************/

/* a share in tenths of a percent, as "12.3%" */
static const char *share(char *buf, uint32_t count, uint32_t total)
{
	uint32_t tenths = total ? (uint32_t)(((uint64_t)count * 1000 + total / 2) / total) : 0;

	snprintf(buf, SHARE_SIZE, "%u.%u%%", (unsigned)(tenths / 10), (unsigned)(tenths % 10));
	return buf;
}

static named_count_t *grow(named_count_t **items, uint32_t *count, uint32_t *capacity)
{
	if (*count == *capacity) {
		uint32_t n = *capacity ? *capacity * 2 : 128;
		named_count_t *grown = (named_count_t *)realloc(*items, n * sizeof(**items));
		if (!grown)
			return NULL;
		*items = grown;
		*capacity = n;
	}
	memset(&(*items)[*count], 0, sizeof(**items));
	return &(*items)[(*count)++];
}

static int sort_set;

static int by_count(const void *a, const void *b)
{
	const named_count_t *x = (const named_count_t *)a, *y = (const named_count_t *)b;

	if (x->count[sort_set] != y->count[sort_set])
		return x->count[sort_set] > y->count[sort_set] ? -1 : 1;
	return strcmp(x->name, y->name);
}

static void sort_counts(named_count_t *items, uint32_t n, int set)
{
	sort_set = set;
	if (n)
		qsort(items, n, sizeof(*items), by_count);
}

static void print_counts(FILE *f, const sampler_t *s, named_count_t *items, uint32_t n,
	int set, uint32_t limit)
{
	char a[SHARE_SIZE], b[SHARE_SIZE];
	uint32_t i;

	sort_counts(items, n, set);
	for (i = 0; i < n && i < limit && items[i].count[set]; i++)
		fprintf(f, "  %7s %7s  %s\n", share(a, items[i].count[SET_ALL], s->samples[SET_ALL]),
			share(b, items[i].count[SET_SLOW], s->samples[SET_SLOW]), items[i].name);
}

/* our code's lines matched to the symbol file's functions; the hottest
   lines (tops[], by all-frame count) named with their offsets */
static int name_code(const sampler_t *s, named_count_t **fns, uint32_t *nfns,
	named_count_t *tops, uint32_t ntops, char *status, size_t status_size)
{
	char cur_name[56] = "(before the first symbol)";
	uint32_t cur_off = 0, capacity = 0, b = 0, i, next = 0;
	named_count_t *cur = NULL;
	int ok = 1;

	*fns = NULL;
	*nfns = 0;
	switch (s->symbols) {
	case SYMBOLS_OK:
		break;
	case SYMBOLS_OTHER_BUILD:
		snprintf(status, status_size, "%s is for another build: functions not named", s->symbols_path);
		return 0;
	case SYMBOLS_NO_MEMORY:
		snprintf(status, status_size, "out of memory reading %s: functions not named", s->symbols_path);
		return 0;
	default:
		snprintf(status, status_size, "no symbol file %s: functions not named", s->symbols_path);
		return 0;
	}
	for (;;) {
		/* the next symbol, or the end */
		uint32_t next_off = next < s->nsyms ? s->sym_off[next] : UINT32_MAX;

		/* lines whose middle is before the next symbol are the current one's */
		for (; b < s->code_lines &&
				(next_off == UINT32_MAX || (b << CODE_SHIFT) + (1u << (CODE_SHIFT - 1)) < next_off); b++) {
			if (!s->code[SET_ALL][b] && !s->code[SET_SLOW][b])
				continue;
			if (!cur || strcmp(cur->name, cur_name) != 0) {
				cur = grow(fns, nfns, &capacity);
				if (!cur) {
					ok = 0;
					break;
				}
				copy_text(cur->name, sizeof(cur->name), cur_name);
			}
			cur->count[SET_ALL] += s->code[SET_ALL][b];
			cur->count[SET_SLOW] += s->code[SET_SLOW][b];
			for (i = 0; i < ntops; i++) {
				if (tops[i].index == b) {
					/* a line may start up to 32 bytes before its function */
					snprintf(tops[i].name, sizeof(tops[i].name), "%s %+d", cur_name,
						(int)((b << CODE_SHIFT) - cur_off));
				}
			}
		}
		if (!ok || next_off == UINT32_MAX)
			break;
		copy_text(cur_name, sizeof(cur_name), s->sym_name[next]);
		cur_off = next_off;
		next++;
	}
	if (!ok)
		snprintf(status, status_size, "out of memory naming functions");
	else
		snprintf(status, status_size, "functions named from %s", s->symbols_path);
	return ok;
}

/* kernel pages by module name */
static uint32_t name_kernel(const sampler_t *s, named_count_t *mods)
{
	uint32_t n = 0, p, i;

	for (p = 0; p < KERNEL_PAGES; p++) {
		/* the CFW copies its own SceModule: room for a larger one */
		union {
			SceModule mod;
			uint8_t room[sizeof(SceModule) + 256];
		} found;
		const char *name = "(no module)";

		if (!s->kernel[SET_ALL][p] && !s->kernel[SET_SLOW][p])
			continue;
		memset(&found, 0, sizeof(found));
		if (kuKernelFindModuleByAddress((void *)(uintptr_t)(KERNEL_BASE + (p << KERNEL_SHIFT) + 0x800),
				&found.mod) >= 0 && found.mod.modname[0]) {
			found.mod.modname[sizeof(found.mod.modname) - 1] = '\0';
			name = found.mod.modname;
		}
		for (i = 0; i < n && strcmp(mods[i].name, name) != 0; i++)
			;
		if (i == n) {
			if (n == MAX_MODULES)
				i = n - 1;   /* the last row takes the rest */
			else {
				memset(&mods[n], 0, sizeof(mods[n]));
				copy_text(mods[n].name, sizeof(mods[n].name), n == MAX_MODULES - 1 ? "(others)" : name);
				n++;
			}
		}
		mods[i].count[SET_ALL] += s->kernel[SET_ALL][p];
		mods[i].count[SET_SLOW] += s->kernel[SET_SLOW][p];
	}
	return n;
}

bool psp_sampler_report(void)
{
	sampler_t *s = sampler;
	named_count_t tops[TOP_LINES], *fns = NULL, *mods;
	uint32_t ntops = 0, nfns = 0, nmods, b, i, total, slow;
	char status[320], x[SHARE_SIZE], y[SHARE_SIZE];
	static const char *const place_names[PLACES] = {
		"our code", "recompiled SH-2 code", "recompiler helpers (dispatcher, memory access)",
		"kernel", "elsewhere"
	};
	FILE *f;

	if (!s)
		return false;
	total = s->samples[SET_ALL];
	slow = s->samples[SET_SLOW];

	/* the hottest lines of our code, by all-frame count */
	for (b = 0; b < s->code_lines; b++) {
		uint32_t c = s->code[SET_ALL][b], at;
		if (!c || (ntops == TOP_LINES && c <= tops[ntops - 1].count[SET_ALL]))
			continue;
		at = ntops < TOP_LINES ? ntops++ : TOP_LINES - 1;
		while (at > 0 && tops[at - 1].count[SET_ALL] < c) {
			tops[at] = tops[at - 1];
			at--;
		}
		memset(&tops[at], 0, sizeof(tops[at]));
		tops[at].index = b;
		tops[at].count[SET_ALL] = c;
		tops[at].count[SET_SLOW] = s->code[SET_SLOW][b];
		snprintf(tops[at].name, sizeof(tops[at].name), "text+0x%x", (unsigned)(b << CODE_SHIFT));
	}
	name_code(s, &fns, &nfns, tops, ntops, status, sizeof(status));

	f = fopen(s->report_path, "w");
	if (!f) {
		free(fns);
		return false;
	}
	fprintf(f, "%s\n", s->title);
	fprintf(f, "sampling every %u us on all threads: %u samples (%u in %u slow frames of %u), "
		"%u lost, %u in pauses, %u ticks on a user stack\n",
		(unsigned)s->interval_us, (unsigned)total, (unsigned)slow, (unsigned)s->slow_frames,
		(unsigned)s->frames, (unsigned)s->lost, (unsigned)s->paused,
		(unsigned)s->shared->user_stack);
	fprintf(f, "slow frame: over %u us; %s\n", (unsigned)s->slow_frame_us, status);
	fprintf(f, "\n      all    slow\n");
	for (i = 0; i < PLACES; i++)
		fprintf(f, "  %7s %7s  %s\n", share(x, s->places[SET_ALL][i], total),
			share(y, s->places[SET_SLOW][i], slow), place_names[i]);

	fprintf(f, "\nour code by function, all frames (top %u):\n      all    slow\n", TOP_FUNCTIONS);
	print_counts(f, s, fns, nfns, SET_ALL, TOP_FUNCTIONS);
	if (slow) {
		fprintf(f, "\nour code by function, slow frames (top %u):\n      all    slow\n", TOP_SLOW);
		print_counts(f, s, fns, nfns, SET_SLOW, TOP_SLOW);
	}
	fprintf(f, "\nhottest 64-byte lines of our code:\n      all    slow\n");
	for (i = 0; i < ntops; i++)
		fprintf(f, "  %7s %7s  %s\n", share(x, tops[i].count[SET_ALL], total),
			share(y, tops[i].count[SET_SLOW], slow), tops[i].name);

	mods = (named_count_t *)calloc(MAX_MODULES, sizeof(*mods));
	if (mods) {
		nmods = name_kernel(s, mods);
		fprintf(f, "\nkernel by module:\n      all    slow\n");
		print_counts(f, s, mods, nmods, SET_ALL, MAX_MODULES);
		free(mods);
	}
	fclose(f);
	free(fns);
	return true;
}
