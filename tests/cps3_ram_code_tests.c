/* Random SH-2 code in RAM that changes all the time, the recompiler against
   the interpreter, on the CPS-3 machine without ROMs. Routines with constants
   between them fill a piece of work RAM or of the cache RAM. Words of both
   are overwritten, from outside or by translated code, through any address of
   the memory, and after that one of the routines runs in both.

   cps3_ram_code_tests [PROGRAMS [FIRST]] [-t]
   PROGRAMS  as many for work RAM and for the cache RAM, or 1000
   -t        trace: the memory at the start, each write and each run; what
             went wrong is listed
   GROUP programs in a row run in one machine: what they leave in the memory
   stays and, in every other group, their translated code, as in a game. To
   see a program go wrong again, start with the first of its group (a multiple
   of GROUP), or with FIRST if that is later.

   On the host this runs the ARM64 or the x86-64 back end. For the PSP's,
   see src/psp/psp_sh2_tests.c. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cps3/cps3_int.h"
#include "cpu/sh2/compiler.h"
#include "cpu/sh2/mame/sh2dasm.h"

#define RAM        0x02000000u
#define CACHE_RAM  0xc0000000u
#define FLASH      0x06000000u
#define WRITERS    (FLASH + 0x1000)	/* routines that write */
#define CALLERS    (FLASH + 0x2000)	/* and that jump to one in RAM */
#define STACK      (RAM + 0x30000)

#define GROUP      64

/* a word is data or belongs to a routine, which ends with a branch to itself
   or to a later routine */
enum { DATA, CODE, BRANCH, SLOT };

#define MAX_WORDS     640
#define MAX_ROUTINES  128

static uint16_t word[MAX_WORDS + 2];	/* as the CPU sees them */
static uint8_t kind[MAX_WORDS + 2];
static int end_of[MAX_WORDS];		/* the routine's last branch */
static int start[MAX_ROUTINES], routines;
static uint32_t callers;		/* one for each routine; writes to flash are
					   not watched, so every program of a
					   group has a place of its own */
static int words;
static uint32_t base;
static int in_cache, trace;		/* in_cache: the cache RAM */
static const cps3_game_t *game;
static uint32_t rnd_state;

static uint32_t rnd(uint32_t n)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 17;
	rnd_state ^= rnd_state << 5;
	return (uint32_t)(((uint64_t)rnd_state * n) >> 32);
}

/* the same place in work RAM, perhaps past the cache or through address bits
   that are not decoded */
static uint32_t mirrored(uint32_t a)
{
	static const uint32_t bits[] = { 0, 0, 0x20000000, 0x08000000,
		0x10000000, 0x18000000, 0x28000000, 0x38000000 };

	return in_cache ? a : a | bits[rnd(8)];
}

/* ---- making code ---- */

static int is_delayed(uint16_t op)	/* BRA, BT/S, BF/S */
{
	return (op & 0xf000) == 0xa000 || (op & 0xfd00) == 0x8d00;
}

static int is_branch(uint16_t op)
{
	return is_delayed(op) || (op & 0xfd00) == 0x8900;
}

/* the distance of a constant for the instruction i, mostly a word of data */
static int distance(int i, int size)
{
	int t, tries;

	for (tries = 0; tries < 40; tries++) {
		t = i + 2 + rnd(tries < 20 ? 48 : words);
		if (t >= words + 40 || (t < words && kind[t] != DATA && rnd(12)))
			continue;
		if (size == 4) {
			uint32_t pc = (base + 2 * i + 4) & ~3u, a = (base + 2 * t) & ~3u;

			if (a >= pc && (a - pc) / 4 < 256)
				return (a - pc) / 4;
		} else if (t - i - 2 < 256)
			return t - i - 2;
	}
	return 0;
}

static uint16_t constant_insn(int i)
{
	switch (rnd(4)) {
	case 0: return 0x9000 | rnd(8) << 8 | distance(i, 2);	/* MOV.W @(d,PC),Rn */
	case 1: return 0xc700 | distance(i, 4);			/* MOVA @(d,PC),R0 */
	default: return 0xd000 | rnd(8) << 8 | distance(i, 4);	/* MOV.L @(d,PC),Rn */
	}
}

static uint16_t code_insn(int i, int may_branch)
{
	uint32_t n = rnd(8) << 8, m = rnd(8) << 4;
	int left = end_of[i] - i, d;

	switch (rnd(may_branch && left >= 4 ? 16 : 12)) {
	default: return 0xe000 | n | rnd(256);			/* MOV #imm,Rn */
	case 2: case 3: case 4: case 5: case 6: case 7:
		return constant_insn(i);
	case 8: return 0x7000 | n | rnd(256);			/* ADD #imm,Rn */
	case 9: return (rnd(2) ? 0x300c : 0x200a) | n | m;	/* ADD, XOR */
	case 10: return (rnd(2) ? 0x6003 : 0x3006) | n | m;	/* MOV, CMP/HI */
	case 11: return rnd(2) ? 0x4000 | n : 0x8800 | rnd(256); /* SHLL; CMP/EQ #imm,R0 */
	case 12: case 13: case 14: case 15:
		d = rnd(left - 2 < 12 ? left - 2 : 12);		/* forward in the routine */
		switch (rnd(4)) {
		case 0: return 0xa000 | d;			/* BRA */
		case 1: return 0x8d00 | rnd(2) << 9 | d;	/* BT/S, BF/S */
		default: return 0x8900 | rnd(2) << 9 | d;	/* BT, BF */
		}
	}
}

/* what a routine ends with: BRA to itself or to a later one */
static uint16_t end_insn(int i)
{
	int r = rnd(3) ? routines : (int)rnd(routines);

	return 0xa000 | ((r < routines && start[r] > i ? start[r] - i - 2 : -2) & 0xfff);
}

/* any value, a small one, or part of an address in this memory */
static uint16_t data_word(int i)
{
	uint32_t a = base + 2 * rnd(words);

	switch (rnd(6)) {
	case 0: return rnd(4);
	case 1: return 0x8000 | rnd(16);
	case 2: return (base + 2 * i) & 2 ? a : a >> 16;
	default: return rnd(0x10000);
	}
}

static uint16_t new_word(int i)
{
	switch (kind[i]) {
	case DATA: return data_word(i);
	case BRANCH: return end_insn(i);
	case SLOT:	/* it runs again and again until the time is up */
		return rnd(4) ? constant_insn(i) : 0xe000 | rnd(8) << 8 | rnd(256);
	default:
		return code_insn(i, !(i > 0 && kind[i - 1] == CODE && is_delayed(word[i - 1])) &&
			kind[i + 1] == CODE && !is_branch(word[i + 1]));
	}
}

/* ---- running it ---- */

typedef struct {
	uint32_t r[16], pc, sr;
} state_t;

/* until it is at a branch to itself, some cycles at a time */
static void run(int use_drc, uint32_t pc, int cycles, state_t *st)
{
	int total, resting = 0;

	sh2_execute_prepare(&msh2, use_drc);
	msh2.pc = pc;
	msh2.sr = 0xf0;
	msh2.delay = msh2.test_irq = msh2.pending_level = 0;
	for (total = 0; resting < 2 && total < 10000; total += cycles) {
		sh2_execute(&msh2, cycles);
		resting += (uint16_t)sh2_host_fetch16(msh2.pc, &msh2) == 0xaffe;
	}
	memcpy(st->r, msh2.r, sizeof(st->r));
	st->pc = msh2.pc;
	st->sr = msh2.sr & 0x3f3;
}

/* Run what starts with the word i, perhaps from a jump in program flash and in
   small steps. Returns whether something differs. */
static int differs(uint32_t program, int i)
{
	uint32_t regs[16], pc = mirrored(base + 2 * i);
	state_t want, got;
	int k, cycles = rnd(3) ? 100 : 1 + rnd(40), bad = 0;

	for (k = 0; k < routines && start[k] != i; k++)
		;
	if (k < routines && rnd(2))
		pc = callers + 16 * k;
	for (k = 0; k < 16; k++)
		regs[k] = 0x01010101u * k;
	regs[15] = STACK;
	if (trace)
		printf("run %08x, %d cycles at a time\n", (unsigned)pc, cycles);
	memcpy(msh2.r, regs, sizeof(regs));
	run(0, pc, 100, &want);
	memcpy(msh2.r, regs, sizeof(regs));
	run(1, pc, cycles, &got);
	for (k = 0; k < 18; k++) {
		static const char *const names[] = { "PC", "SR" };
		uint32_t is = ((const uint32_t *)&got)[k], not = ((const uint32_t *)&want)[k];
		char name[8];

		if (is == not)
			continue;
		snprintf(name, sizeof(name), "R%d", k);
		printf("program %u: %s is %08x, not %08x, after running %08x\n", (unsigned)program,
			k < 16 ? name : names[k - 16], (unsigned)is, (unsigned)not, (unsigned)pc);
		bad = 1;
	}
	return bad;
}

/* ---- changing it ---- */

/* The cache RAM holds code encrypted. */
static uint16_t stored(int i)
{
	uint32_t a = base + 2 * i;

	return in_cache && kind[i] != DATA ?
		word[i] ^ cps3_crypt_mask(a & ~3u, game->key1, game->key2) : word[i];
}

static void write_mem(uint32_t a, uint32_t d, int size)
{
	int how = rnd(4), code = size / 2;
	state_t st;

	if (trace)
		printf("write%d %08x = %x, %s\n", size * 8, (unsigned)a, (unsigned)d,
			how < 2 ? "from outside" : how == 3 && size == 4 ? "as a push" : "translated");
	if (how < 2) {
		if (size == 1)
			sh2_host_write8(a, d, &msh2);
		else if (size == 2)
			sh2_host_write16(a, d, &msh2);
		else
			sh2_host_write32(a, d, &msh2);
		return;
	}
	msh2.r[0] = a;
	msh2.r[1] = d;
	msh2.r[15] = STACK;
	if (how == 3 && size == 4) {
		msh2.r[15] = a + 4;
		code = 3;
	}
	run(1, WRITERS + 8 * code, 20, &st);
}

/* change something in the memory and write it back in one go */
static void change(void)
{
	int i = rnd(words), size = in_cache ? 4 : 1 << rnd(3), k, n;

	if (in_cache && rnd(8) == 0) {			/* not taken there */
		write_mem(base + 2 * i, rnd(0x10000), 1 + rnd(2));
		return;
	}
	if (base + 2 * words == RAM + CPS3_RAM_SIZE && rnd(6) == 0) {
		/* what is behind the end */
		write_mem(mirrored(RAM + 4 * rnd(rnd(2) ? 3 : 32)), rnd(0x10000) * 0x10001u, 4);
		return;
	}
	if (rnd(4) == 0)				/* rather the end of a routine */
		for (k = 0; k < 20 && i < words - 1 && kind[i + 1] == kind[i]; k++)
			i++;
	if (size == 4) {
		if ((base + 2 * i) & 2)
			i += i ? -1 : 1;
		if (i + 1 >= words)
			return;
		n = 2;
	} else
		n = 1;
	if (size == 1) {
		/* a byte that leaves another instruction of the same kind */
		int low = rnd(2), op = word[i] >> 12;
		uint32_t b = rnd(256);

		if (kind[i] != DATA) {
			if ((op != 0xe && op != 7) || kind[i] == BRANCH)
				return;
			if (!low)
				b = op << 4 | (b & 7);
		}
		word[i] = low ? (word[i] & 0xff00) | b : (word[i] & 0xff) | b << 8;
		write_mem(mirrored(base + 2 * i + low), b, 1);
		return;
	}
	for (k = i; k < i + n; k++)
		if (k == i || rnd(2))
			word[k] = new_word(k);
	/* two new ones may be a branch in a delay slot */
	for (k = i; k < i + n; k++)
		if (kind[k] == CODE && is_delayed(word[k]) &&
		    (kind[k + 1] != CODE || is_branch(word[k + 1])))
			word[k] = 0x0009;
	write_mem(mirrored(base + 2 * i), size == 4 ?
		(uint32_t)stored(i) << 16 | stored(i + 1) : stored(i), size);
}

/* ---- the programs ---- */

static void put_flash(uint32_t at, const uint16_t *code, int n)
{
	memcpy(cps3.prg + (at & 0xffffff), code, 2 * n);
}

static void list_all(void)
{
	char text[80];
	int i;

	for (i = 0; i < words; i++) {
		if (kind[i] == DATA)
			strcpy(text, "  .word");
		else
			DasmSH2(text, base + 2 * i, word[i]);
		printf("%08x %04x %s\n", (unsigned)(base + 2 * i), word[i], text);
	}
}

static void make_program(uint32_t seed)
{
	uint32_t memory = in_cache ? CPS3_C000_SIZE : CPS3_RAM_SIZE, first = in_cache ? 0 : 0x2000;
	int i, k, n;

	rnd_state = (seed + 1) * 2654435761u | 1;
	for (i = 0; i < 5; i++)
		rnd(2);
	words = 40 + rnd(rnd(4) == 0 ? 60 : in_cache ? 440 : MAX_WORDS - 40);
	if (rnd(2))					/* at the end of the memory */
		base = memory - 2 * words;
	else if (in_cache || rnd(3))			/* writes in line, for work RAM */
		base = first + 2 * rnd((in_cache ? memory : 0x4000) / 2 - words);
	else
		base = 0x42000 + 2 * rnd(0x1000);
	base += in_cache ? CACHE_RAM : RAM;

	memset(word, 0, sizeof(word));
	memset(kind, DATA, sizeof(kind));
	routines = 0;
	for (i = 0; i < words; i += rnd(10)) {
		n = 2 + rnd(i == 0 || rnd(4) ? 12 : 60);
		if (i + n + 2 > words)			/* up to the last word */
			n = words - i - 2;
		if (n < 2 || routines == MAX_ROUTINES)
			break;				/* the rest is data */
		start[routines++] = i;
		for (k = 0; k < n + 2; k++) {
			kind[i + k] = k < n ? CODE : k == n ? BRANCH : SLOT;
			end_of[i + k] = i + n;
		}
		i += n + 2;
	}
	/* from the end: what follows a branch must be known */
	for (i = words - 1; i >= 0; i--)
		word[i] = new_word(i);
	for (i = 0; i + 1 < words; i++)
		if (kind[i] == CODE && is_delayed(word[i]) && is_branch(word[i + 1]))
			word[i] = 0x0009;

	/* the cache RAM takes longwords only */
	for (i = (base & 2) ? -1 : 0; i < words; i += 2) {
		uint32_t hi = i < 0 ? 0 : stored(i), lo = i + 1 < words ? stored(i + 1) : 0;

		sh2_host_write32(base + 2 * i, hi << 16 | lo, &msh2);
	}
	for (i = 0; i < routines; i++) {		/* MOV.L address,R0; JMP @R0; NOP */
		uint32_t to = mirrored(base + 2 * start[i]);
		const uint16_t code[6] = { 0xd001, 0x402b, 0x0009, 0x0009, to >> 16, to };

		put_flash(callers + 16 * i, code, 6);
	}
	if (trace)
		list_all();
}

/* Returns whether it went wrong. */
static int run_program(uint32_t seed)
{
	int i, steps;

	make_program(seed);
	for (steps = 60 + rnd(200); steps > 0; steps--) {
		if (rnd(5) < 2) {
			change();
			continue;
		}
		do
			i = rnd(words);
		while (kind[i] != CODE);
		if (rnd(2))				/* mostly a whole routine */
			while (i > 0 && kind[i - 1] == CODE)
				i--;
		if (differs(seed, i)) {
			if (trace)
				list_all();
			return 1;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	static const cps3_game_t plain = { .name = "plain" };
	/* the keys of 3rd Strike */
	static const cps3_game_t encrypted = { .name = "encrypted",
		.key1 = 0xa55432b4, .key2 = 0x0c129981 };
	/* MOV.x R1,@R0; BRA to itself; NOP; then MOV.L R1,@-R15 likewise */
	static const uint16_t writers[] = {
		0x2010, 0xaffe, 0x0009, 0x0009, 0x2011, 0xaffe, 0x0009, 0x0009,
		0x2012, 0xaffe, 0x0009, 0x0009, 0x2f16, 0xaffe, 0x0009, 0x0009 };
	const cps3_config_t cfg = { .use_drc = 1 };
	uint32_t count = 1000, first = 0, seed;
	int i, numbers = 0, wrong[2] = { 0, 0 };

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-t"))
			trace = 1;
		else if (numbers++ == 0)
			count = strtoul(argv[i], NULL, 0);
		else
			first = strtoul(argv[i], NULL, 0);
	}
	setvbuf(stdout, NULL, _IOLBF, BUFSIZ);	/* all of it, should a program crash */
	for (in_cache = 0; in_cache < 2; in_cache++) {
		game = in_cache ? &encrypted : &plain;
		for (seed = first; seed != first + count && wrong[in_cache] < 5; seed++) {
			if (seed == first || seed % GROUP == 0) {
				cps3_exit();
				if (!cps3_init(game, &cfg) || !cps3_finish_load()) {
					printf("no memory\n");
					return 2;
				}
				put_flash(WRITERS, writers, 16);
				sh2_drc_flush_all();
			}
			/* in every other group each program starts without the
			   translated code of the ones before it and without
			   what is remembered of the constants they changed */
			if (seed / GROUP % 2 == 0)
				sh2_drc_flush_all();
			callers = CALLERS + 16 * MAX_ROUTINES * (seed % GROUP);
			wrong[in_cache] += run_program(seed);
		}
		printf("%u programs in %s, %d wrong\n", (unsigned)(seed - first),
			in_cache ? "the cache RAM" : "work RAM", wrong[in_cache]);
	}
	cps3_exit();
	return wrong[0] + wrong[1] != 0;
}
