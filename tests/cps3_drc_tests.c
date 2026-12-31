/* The recompiler without ROMs: warm-up list selection and cleanup with
   synthetic addresses, a register moved to itself, constants and SR loaded in
   delay slots, and code in RAM: overwritten, with changing constants, at the
   end of the memory. cps3_ram_code_tests.c does the same at random. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cps3/cps3_int.h"
#include "cpu/sh2/compiler.h"

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "line %d: %s\n", __LINE__, #expr); exit(1); \
} } while (0)

#define ROUTINE 0x02001000 /* work RAM */

/* Where the program flash is, in host order. */
static uint16_t *flash(uint32_t a)
{
	uint32_t mask;
	uint8_t *p = sh2_host_get_mem_ptr(a, &mask, &msh2);

	CHECK(p != (void *)-1);
	return (uint16_t *)(p + (a & mask));
}

/* Copy a routine into work RAM word by word, as a game does, and run it. */
static int runs_as(const uint16_t code[10], uint32_t r4, uint32_t r5,
	uint32_t r6, uint32_t r7)
{
	uint32_t i;

	for (i = 0; i < 10; i++)
		sh2_host_write16(ROUTINE + 2 * i, code[i], &msh2);
	memset(msh2.r, 0, sizeof(msh2.r));
	msh2.pc = ROUTINE;
	msh2.sr = 0xf0;
	sh2_execute(&msh2, 100);
	return msh2.r[4] == r4 && msh2.r[5] == r5 && msh2.r[6] == r6 &&
		msh2.r[7] == r7;
}

/* The recompiler keeps blocks whose code was overwritten, and uses them
   again when that code comes back. The same words in another order are
   other code. */
static void test_overwritten_code(void)
{
	/* MOV.L A,R4; MOV.L B,R5; MOV #1,R6; MOV #2,R7; BRA to itself; NOP;
	   A; B */
	static const uint16_t first[10] = { 0xd402, 0xd503, 0xe601, 0xe702,
		0xaffe, 0x0009, 0x0201, 0x1234, 0x0202, 0x5678 };
	static const uint16_t literals_swapped[10] = { 0xd402, 0xd503, 0xe601,
		0xe702, 0xaffe, 0x0009, 0x0202, 0x5678, 0x0201, 0x1234 };
	static const uint16_t constants_swapped[10] = { 0xd402, 0xd503, 0xe602,
		0xe701, 0xaffe, 0x0009, 0x0201, 0x1234, 0x0202, 0x5678 };
	static const uint16_t registers_swapped[10] = { 0xd402, 0xd503, 0xe701,
		0xe602, 0xaffe, 0x0009, 0x0201, 0x1234, 0x0202, 0x5678 };
	int blocks, blocks_after, unused;

	CHECK(runs_as(first, 0x02011234, 0x02025678, 1, 2));
	CHECK(runs_as(literals_swapped, 0x02025678, 0x02011234, 1, 2));
	CHECK(runs_as(constants_swapped, 0x02011234, 0x02025678, 2, 1));
	CHECK(runs_as(registers_swapped, 0x02011234, 0x02025678, 2, 1));
	/* The first routine is back: its block is used again. */
	sh2_drc_get_stats(0, &unused, &unused, &blocks, &unused, &unused, &unused);
	CHECK(runs_as(first, 0x02011234, 0x02025678, 1, 2));
	sh2_drc_get_stats(0, &unused, &unused, &blocks_after, &unused, &unused,
		&unused);
	CHECK(blocks_after == blocks);
}

/* A routine for the tests below: R0 to R7 each get a constant of their own,
   four from the instructions and four from behind them. */
#define WORDS 17

typedef struct {
	uint16_t code[WORDS];
} routine_t;

static const routine_t eight_constants = { {
	0xe011,		/* 0  MOV #11,R0 */
	0xd104,		/* 1  MOV.L 11,R1 */
	0xd205,		/* 2  MOV.L 13,R2 */
	0xe322,		/* 3  MOV #22,R3 */
	0x9404,		/* 4  MOV.W 10,R4 */
	0x9508,		/* 5  MOV.W 15,R5 */
	0xe633,		/* 6  MOV #33,R6 */
	0xaffe,		/* 7  BRA to itself */
	0xe744,		/* 8  MOV #44,R7 */
	0x0000,		/* 9  not used */
	0xfa05,		/* 10 */
	0x0201, 0x1234,	/* 11 */
	0x0202, 0x5678,	/* 13 */
	0x0303,		/* 15 */
	0x0000		/* 16 not used */
} };

/* Where the constants are: the low byte of an instruction or a whole word. */
#define CONSTANTS 10
static const uint8_t constant_word[CONSTANTS] = { 0, 3, 6, 8, 10, 11, 12, 13, 14, 15 };
static const uint16_t constant_mask[CONSTANTS] = { 0xff, 0xff, 0xff, 0xff,
	0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0xffff };

/* The longwords are where they belong if the address is 2 more than a
   multiple of 4. */
static void put_routine(uint32_t at, const routine_t *r)
{
	uint32_t i;

	for (i = 0; i < WORDS; i++)
		sh2_host_write16(at + 2 * i, r->code[i], &msh2);
}

static uint32_t extended(uint32_t v, int bits)
{
	return (uint32_t)((int32_t)(v << (32 - bits)) >> (32 - bits));
}

/* Run what is there and compare with what the routine says. */
static int runs(uint32_t at, const routine_t *r)
{
	const uint16_t *c = r->code;

	memset(msh2.r, 0, sizeof(msh2.r));
	msh2.pc = at;
	msh2.sr = 0xf0;
	sh2_execute(&msh2, 100);
	return msh2.pc == at + 2 * 7 &&
		msh2.r[0] == extended(c[0], 8) &&
		msh2.r[1] == ((uint32_t)c[11] << 16 | c[12]) &&
		msh2.r[2] == ((uint32_t)c[13] << 16 | c[14]) &&
		msh2.r[3] == extended(c[3], 8) &&
		msh2.r[4] == extended(c[10], 16) &&
		msh2.r[5] == extended(c[15], 16) &&
		msh2.r[6] == extended(c[6], 8) &&
		msh2.r[7] == extended(c[8], 8);
}

static void add_to(routine_t *r, int k, int d)
{
	uint16_t *w = &r->code[constant_word[k]];

	*w = (*w & ~constant_mask[k]) | ((*w + d) & constant_mask[k]);
}

static void swap(routine_t *r, int j, int k)
{
	uint16_t *a = &r->code[constant_word[j]], *b = &r->code[constant_word[k]];
	uint16_t d = (*a ^ *b) & constant_mask[j] & constant_mask[k];

	*a ^= d;
	*b ^= d;
}

/* An overwritten block is only used again for the very same code: every word
   of it counts, and where it is. Changes that cancel each other out in a sum
   or that move a value to another word must not go unnoticed. */
static void test_every_word_counts(void)
{
	const uint32_t at = ROUTINE + 0x102, elsewhere = ROUTINE + 0x202;
	routine_t r;
	int i, j, k;

	put_routine(at, &eight_constants);
	CHECK(runs(at, &eight_constants));

	for (i = 0; i < CONSTANTS; i++) {
		for (k = 0; k < 16 && constant_mask[i] >> k; k++) {
			r = eight_constants;
			r.code[constant_word[i]] ^= 1 << k;
			put_routine(at, &r);
			CHECK(runs(at, &r));
		}
		for (j = 0; j < i; j++) {
			for (k = 0; k < 14; k++) {
				r = eight_constants;
				add_to(&r, i, 1 << k / 2);
				add_to(&r, j, k & 1 ? 1 << k / 2 : -(1 << k / 2));
				put_routine(at, &r);
				CHECK(runs(at, &r));
			}
			r = eight_constants;
			swap(&r, i, j);
			put_routine(at, &r);
			CHECK(runs(at, &r));
		}
	}

	put_routine(elsewhere, &eight_constants);
	CHECK(runs(elsewhere, &eight_constants));
	put_routine(at, &eight_constants);
	CHECK(runs(at, &eight_constants));
}

/* The same words one halfword further on, with the very same constant: not
   the same routine, as PC and PR tell. */
static void test_moved_routine(void)
{
	/* MOV.L constant,R1; BSR to the BRA; NOP; BRA to itself; NOP */
	static const uint16_t words[5] = { 0xd103, 0xb000, 0x0009, 0xaffe, 0x0009 };
	const uint32_t at = ROUTINE + 0x300;
	uint32_t i, k;

	sh2_host_write32(at + 16, 0x12345678, &msh2);
	for (i = 0; i < 4; i++) {
		const uint32_t from = at + 2 * (i & 1);

		for (k = 0; k < 5; k++)
			sh2_host_write16(from + 2 * k, words[k], &msh2);
		msh2.r[1] = msh2.pr = 0;
		msh2.pc = from;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 100);
		CHECK(msh2.r[1] == 0x12345678);
		CHECK(msh2.pr == from + 6 && msh2.pc == from + 6);
	}
}

/* A routine is changed so often that all the blocks kept of it are others.
   The hash that tells them apart must be long enough: with 24 bits this
   finds blocks of other versions. */
static void test_many_versions(void)
{
	const uint32_t at = ROUTINE + 0x240;
	uint32_t seed = 1, i;
	int n;

	sh2_host_write16(at + 8, 0xaffe, &msh2);	/* BRA to itself; NOP */
	sh2_host_write16(at + 10, 0x0009, &msh2);
	for (n = 0; n < 12000; n++) {
		uint32_t v = seed = seed * 1664525 + 1013904223;

		v ^= v >> 15;
		for (i = 0; i < 4; i++)			/* MOV #...,R1 to R4 */
			sh2_host_write16(at + 2 * i, 0xe100 + 0x100 * i +
				(v >> 8 * i & 0xff), &msh2);
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 20);
		for (i = 0; i < 4; i++)
			CHECK(msh2.r[1 + i] == extended(v >> 8 * i, 8));
	}

	/* neighbours: a small change of one word that another one of the next
	   word makes up for in half of the hash. MOV #0 or #1,R0; MOV #...,Rn */
	sh2_host_write16(at + 4, 0xaffe, &msh2);	/* BRA to itself; NOP */
	sh2_host_write16(at + 6, 0x0009, &msh2);
	for (n = 0; n < 2 * 0xf00; n++) {
		const uint32_t next = 0xe100 + n / 2;

		sh2_host_write16(at, 0xe000 | (n & 1), &msh2);
		sh2_host_write16(at + 2, next, &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 20);
		CHECK(msh2.r[0] == (uint32_t)(n & 1));
		CHECK(msh2.r[next >> 8 & 15] == extended(next, 8));
	}
}

/* A program changes the constants of its code in work RAM, wholly or in
   part, again and again. The code and the writes may use different addresses
   of the same memory. */
static void test_changed_constants(void)
{
	/* 0x20000000: past the cache; 0x08000000 is not decoded */
	static const uint32_t mirror[3] = { 0, 0x20000000, 0x08000000 };
	uint32_t at = ROUTINE + 0x302;
	int first, size, i, m, n;

	for (m = 0; m < 9; m++) {
		for (size = 1; size <= 4; size *= 2) {
			for (first = 2 * 9; first + size <= 2 * WORDS; first += size) {
				uint32_t code = at | mirror[m % 3];
				uint32_t data = (at | mirror[m / 3]) + first;
				routine_t r = eight_constants;

				put_routine(at, &r);
				CHECK(runs(code, &r));
				for (n = 1; n <= 4; n++) {
					uint32_t d = 0x9d3c5a71u * n;

					for (i = 0; i < size; i++) {
						uint16_t *w = &r.code[(first + i) / 2];
						int low = (first + i) & 1;
						uint32_t byte = d >> 8 * (size - 1 - i) & 0xff;

						*w = (*w & (low ? 0xff00 : 0xff)) |
							byte << (low ? 0 : 8);
					}
					if (size == 1)
						sh2_host_write8(data, d, &msh2);
					else if (size == 2)
						sh2_host_write16(data, d, &msh2);
					else
						sh2_host_write32(data, d, &msh2);
					CHECK(runs(code, &r));
				}
				/* that a constant was written to is remembered */
				at += 0x40;
			}
		}
	}
}

/* Write from outside, or with translated code. */
static void store(uint32_t a, uint32_t d, int size, int translated)
{
	if (translated) {
		uint32_t at = ROUTINE + 0x7000 + 8 * (size / 2);

		/* MOV.x R1,@R0; BRA to itself; NOP */
		sh2_host_write16(at, 0x2010 + size / 2, &msh2);
		sh2_host_write16(at + 2, 0xaffe, &msh2);
		sh2_host_write16(at + 4, 0x0009, &msh2);
		msh2.r[0] = a;
		msh2.r[1] = d;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 50);
	} else if (size == 1)
		sh2_host_write8(a, d, &msh2);
	else if (size == 2)
		sh2_host_write16(a, d, &msh2);
	else
		sh2_host_write32(a, d, &msh2);
}

/* Change one constant with one write of the given size. */
static void change_one(uint32_t at, uint32_t mirror, routine_t *r, int k,
	int size, int translated)
{
	uint32_t a = at + 2 * constant_word[k], d;

	add_to(r, k, 0x15);
	d = r->code[constant_word[k]];
	if (size == 1)
		a++;
	else if (size == 4 && a & 2)
		d |= (uint32_t)sh2_host_read16(a -= 2, &msh2) << 16;
	else if (size == 4)
		d = d << 16 | (sh2_host_read16(a + 2, &msh2) & 0xffff);
	store(a | mirror, d, size, translated);
}

/* Every word of code that ran is watched, instructions and constants, the
   last one as well as the first and with a longword that is only half code:
   through any address of the memory, for writes of translated code, in a
   block that was put away and is used again, and after another block went. */
static void test_single_writes(void)
{
	static const uint32_t mirror[3] = { 0, 0x20000000, 0x08000000 };
	uint32_t at = ROUTINE + 0x10002;
	int m, size, i, j, k;

	for (m = 0; m < 9; m++)
		for (size = 1; size <= 4; size *= 2)
			for (i = 0; i < 4; i++)
				for (k = 0; k < CONSTANTS; k++, at += 0x40) {
					uint32_t code = at | mirror[m % 3];
					routine_t r = eight_constants;

					put_routine(at, &r);
					CHECK(runs(code, &r));
					for (j = 0; j < (i & 2); j++) {
						r.code[0] ^= 1;
						sh2_host_write16(at, r.code[0], &msh2);
						CHECK(runs(code, &r));
					}
					sh2_host_write16(at - 0x40, 0, &msh2);
					change_one(at, mirror[m / 3], &r, k, size, i & 1);
					CHECK(runs(code, &r));
				}
}

/* Of two constants, one right behind the code and one 4 to 500 bytes further
   on, the second one changes. */
static void test_far_constants(void)
{
	uint32_t at = ROUTINE + 0x30000, d, n;

	sh2_drc_flush_all();		/* what was written to is remembered */
	for (d = 1; d <= 125; d++, at += 0x240) {
		/* MOV.L @(4,PC),R1; MOV.L @(4 + 4 * d,PC),R2; BRA to itself; NOP */
		sh2_host_write32(at, 0xd101d201 + d, &msh2);
		sh2_host_write32(at + 4, 0xaffe0009, &msh2);
		sh2_host_write32(at + 8, ~d, &msh2);
		for (n = 0; n < 2; n++) {
			sh2_host_write32(at + 8 + 4 * d, d << 16 | n, &msh2);
			msh2.pc = at;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 50);
			CHECK(msh2.r[1] == ~d && msh2.r[2] == (d << 16 | n));
		}
	}
}

static uint64_t no_clock(void)
{
	return 0;
}

/* That a constant was written to is remembered. The code made then loads it,
   and need not be made again each time the constant changes. */
static void test_remembered_constants(void)
{
	uint32_t at = ROUTINE + 0x40002, made;
	int size, k, n;

	sh2_drc_clock = no_clock;	/* or the blocks aren't counted */
	for (size = 1; size <= 4; size *= 2)
		for (k = 4; k < CONSTANTS; k++, at += 0x40) {
			routine_t r = eight_constants;

			put_routine(at, &r);
			CHECK(runs(at, &r));
			change_one(at, 0, &r, k, size, 0);
			CHECK(runs(at, &r));
			made = sh2_drc_translate_blocks;
			for (n = 0; n < 5; n++) {
				change_one(at, 0, &r, k, size, 0);
				CHECK(runs(at, &r));
			}
			CHECK(sh2_drc_translate_blocks == made);
		}
	sh2_drc_clock = NULL;
}

/* Until there is code in work RAM, writes to the stack don't look for it.
   Here they overwrite the code: each kind of them, in translated code that
   is older than the code in work RAM. */
static void test_stack_over_code(uint32_t flash)
{
	static const struct { uint16_t insn; uint8_t before, size; } writes[] = {
		{ 0x2f16, 4, 4 },	/* MOV.L R1,@-R15 */
		{ 0x4f22, 4, 4 },	/* STS.L PR,@-R15 */
		{ 0x4f13, 4, 4 },	/* STC.L GBR,@-R15 */
		{ 0x1f11, 0, 4 },	/* MOV.L R1,@(4,R15) */
		{ 0x2f12, 0, 4 },	/* MOV.L R1,@R15 */
		{ 0x2f11, 0, 2 },	/* MOV.W R1,@R15 */
		{ 0x2f10, 0, 1 },	/* MOV.B R1,@R15 */
		{ 0x81f1, 0, 2 },	/* MOV.W R0,@(2,R15) */
		{ 0x80f3, 0, 1 }	/* MOV.B R0,@(3,R15) */
	};
	static const uint8_t offset[] = { 0, 0, 0, 4, 0, 0, 0, 2, 3 };
	const uint32_t at = ROUTINE + 0x100, elsewhere = ROUTINE + 0x800;
	uint16_t code[6] = { 0xe211, 0xe322, 0xe433, 0xe544, 0xaffe, 0x0009 };
	uint32_t want[16], i, j, n;

	for (i = 0; i < 9; i++) {
		uint16_t *w = (uint16_t *)(cps3.prg + (flash & 0xffffff) + 8 * i);

		w[0] = writes[i].insn;
		w[1] = 0xaffe;
		w[2] = 0x0009;
	}
	for (n = 0; n < 4; n++) {
		for (i = 0; i < 9; i++) {
			uint32_t low = 0x55 + 0x11 * n + i, d;
			int o = offset[i];

			/* MOV #...,Rn: all of it, or its high or its low byte */
			d = writes[i].size == 4 ? 0xe200e300 | low << 16 | (low + 1) :
				writes[i].size == 2 ? 0xe200 | low : o & 1 ? low : 0xe6;
			msh2.r[0] = msh2.r[1] = msh2.pr = msh2.gbr = d;
			msh2.r[15] = (n ? at : elsewhere) + writes[i].before;
			msh2.pc = flash + 8 * i;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 50);
			CHECK(msh2.r[15] == (n ? at : elsewhere));
			if (n == 0)	/* all are translated before the code is there */
				continue;
			for (j = 0; j < writes[i].size; j++) {
				uint32_t b = d >> 8 * (writes[i].size - 1 - j) & 0xff;
				uint16_t *w = &code[(o + j) / 2];

				*w = (o + j) & 1 ? (*w & 0xff00) | b : (*w & 0xff) | b << 8;
			}
			memset(want, 0, sizeof(want));
			for (j = 0; j < 4; j++)
				want[code[j] >> 8 & 15] = extended(code[j], 8);
			memset(msh2.r, 0, sizeof(msh2.r));
			msh2.pc = at;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 50);
			CHECK(!memcmp(msh2.r, want, sizeof(want)));
		}
		if (n == 0)
			for (j = 0; j < 6; j++)
				sh2_host_write16(at + 2 * j, code[j], &msh2);
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 50);
	}
	for (j = 0; j < 6; j++)		/* and there is no code any more */
		sh2_host_write16(at + 2 * j, 0, &msh2);
}

/* The place of a constant is counted from the program counter, and in a delay
   slot that is at the branch's target already, unless a conditional branch
   isn't taken. The target may be in front of the code. */
static void test_constants_in_slots(void)
{
	/* what makes the branch be taken or not; the branch */
	static const uint16_t branches[][3] = {
		{ 0x0009, 0xa000, 1 },	/* BRA */
		{ 0x0009, 0xb000, 1 },	/* BSR */
		{ 0x0018, 0x8d00, 1 }, { 0x0008, 0x8d00, 0 },	/* SETT, CLRT; BT/S */
		{ 0x0008, 0x8f00, 1 }, { 0x0018, 0x8f00, 0 },	/* BF/S */
		{ 0x4611, 0x8d00, 1 }, { 0x4715, 0x8d00, 0 },	/* CMP/PZ R6; CMP/PL R7 */
		{ 0x4715, 0x8f00, 1 }, { 0x4611, 0x8f00, 0 },
		{ 0x0009, 0x442b, 1 }, { 0x0009, 0x440b, 1 },	/* JMP, JSR @R4 */
		{ 0x442a, 0x000b, 1 },				/* LDS R4,PR; RTS */
		{ 0x0009, 0x0523, 1 }, { 0x0009, 0x0503, 1 }	/* BRAF, BSRF R5 */
	};
	/* MOVA @(12,PC),R0; MOV.L @(12,PC),R0; MOV.W @(12,PC),R0 */
	static const uint16_t loads[3] = { 0xc703, 0xd003, 0x9006 };
	uint32_t i, j, k, n, at = ROUTINE + 0x50000;

	for (i = 0; i < 8 * 3 * sizeof(branches) / sizeof(branches[0]); i++, at += 0x80) {
		const uint16_t *b = branches[i / 24];
		uint32_t kind = b[1] & 0xf000, slot = at + 0x44, pc, a;
		uint32_t target = at + (i & 1 ? 0x10 : 0x58) + (i & 4) / 2, flash = i & 2;
		uint32_t to = flash ? 0x04000000 : 0;	/* work RAM, program flash */

		k = i / 8 % 3;
		for (j = 0; j < 64; j++) {
			uint32_t w = 0x9100 + 0x101 * j;	/* data */

			a = at + 2 * j;
			if (a == target || a == slot + 2)
				w = 0xaffe;		/* BRA to itself */
			else if (a == target + 2 || a == slot + 4)
				w = 0x0009;
			else if (a == slot - 4)
				w = b[0];
			else if (a == slot - 2)
				w = b[1] | (kind == 0xa000 || kind == 0xb000 ?
					(target - slot - 2) / 2 & 0xfff : kind == 0x8000 ?
					(target - slot - 2) / 2 & 0xff : 0);
			else if (a == slot)
				w = loads[k];
			if (flash)
				*(uint16_t *)(cps3.prg + (a & 0x7ffff)) = w;
			else
				sh2_host_write16(a, w, &msh2);
		}
		pc = b[2] ? target + 2 : slot + 4;
		a = (k == 2 ? pc : pc & ~3u) + 12 + to;
		for (n = 0; n < 3; n++) {
			uint32_t want = k == 0 ? a : k == 1 ? sh2_host_read32(a, &msh2) :
				extended(sh2_host_read16(a, &msh2), 16);

			memset(msh2.r, 0, sizeof(msh2.r));
			msh2.r[4] = target + to;
			msh2.r[5] = target - slot - 2;
			msh2.pc = slot - 4 + to;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 50);
			CHECK(msh2.r[0] == want);
			CHECK(msh2.pc == (b[2] ? target : slot + 2) + to);
			if (!flash)
				sh2_host_write16(a + 2 * (n & (k == 1)), 0x1234 + n, &msh2);
		}
	}
}

/* LDC to SR in the delay slot of a branch with a fixed target. A loop may start
   right behind it: the test for interrupts must not end up in there. */
static void test_sr_in_slots(void)
{
	/* T at the start; the first instruction; the branch */
	static const uint16_t branches[4][3] = {
		{ 0, 0x0009, 0x8d03 }, { 1, 0x0009, 0x8f03 },	/* BT/S, BF/S, not taken */
		{ 1, 0x8901, 0xa003 }, { 1, 0x8901, 0xb003 }	/* BT over BRA, BSR */
	};
	static const uint16_t slots[2] = { 0x440e, 0x4507 };	/* LDC R4,SR; LDC.L @R5+,SR */
	/* ADD #1,R1; DT R2; BF back; and without the first */
	static const uint16_t loops[2][3] = { { 0x7101, 0x4210, 0x8bfc }, { 0x4210, 0x8bfd, 0x0009 } };
	uint32_t i, j, at = ROUTINE + 0x70000;

	for (i = 0; i < 16; i++, at += 0x20) {
		const uint16_t *b = branches[i / 4], *l = loops[i / 2 % 2];
		const uint16_t code[8] = { b[1], b[2], slots[i % 2], l[0], l[1], l[2], 0xaffe, 0x0009 };

		for (j = 0; j < 8; j++)
			sh2_host_write16(at + 2 * j, code[j], &msh2);
		sh2_host_write32(at + 16, 0xf0, &msh2);
		msh2.r[1] = 0;
		msh2.r[2] = 5;
		msh2.r[4] = 0xf0;
		msh2.r[5] = at + 16;
		msh2.pc = at;
		msh2.sr = 0xf0 | b[0];
		sh2_execute(&msh2, 100);
		CHECK(msh2.r[1] == (i / 2 % 2 ? 0 : 5) && msh2.r[2] == 0);
		CHECK(msh2.pc == at + 12);
	}

	/* the same in the slot of the loop's own branch, BF/S back. In the
	   interpreter, too, each turn takes 5 cycles */
	for (i = 0; i < 4; i++, at += 0x20) {
		uint32_t adds = i & 1;
		const uint16_t code[6] = { adds ? 0x7101 : 0x0009, 0x4210, 0x8ffc, 0x440e, 0xaffe, 0x0009 };

		sh2_execute_prepare(&msh2, i >= 2);
		for (j = 0; j < 6; j++)
			sh2_host_write16(at + 2 * j, code[j], &msh2);
		msh2.r[1] = 0;
		msh2.r[2] = 100;
		msh2.r[4] = 0xf1;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 8 * 5);
		CHECK(msh2.r[1] == 8 * adds && msh2.r[2] == 92 && msh2.pc == at);
		sh2_execute(&msh2, 1000);
		CHECK(msh2.r[1] == 100 * adds && msh2.r[2] == 0 && msh2.pc == at + 8);
	}
}

/* An interrupt which that LDC lets through is taken where the branch leads to,
   whether that is in the same piece of code or not. */
static void test_interrupts_in_slots(void)
{
	static const uint16_t branches[4] = { 0xa000, 0xb000, 0x8d00, 0x8f00 };	/* BRA, BSR, BT/S, BF/S */
	static const uint16_t slots[2] = { 0x440e, 0x4507 };	/* LDC R4,SR; LDC.L @R5+,SR */
	/* to the start; behind the slot; over two; to another piece of code.
	   And R1 at the end */
	static const int targets[4] = { 0, 6, 10, 0x100 }, sums[4] = { 16, 15, 9, 17 };
	/* ADD #1,R7; MOV.L @R15,R2; MOV.W R0,@R6; RTE; NOP */
	static const uint16_t handler[5] = { 0x7701, 0x62f2, 0x2601, 0x002b, 0x0009 };
	const uint32_t vectors = ROUTINE + 0x5000;
	uint32_t i, j, at = ROUTINE + 0x5800;

	for (j = 0; j < 5; j++)
		sh2_host_write16(vectors + 0x400 + 2 * j, handler[j], &msh2);
	sh2_host_write32(vectors + 4 * (64 + CPS3_IRQ_VBLANK / 2), vectors + 0x400, &msh2);
	for (i = 0; i < 128; i++, at += 0x200) {
		int kind = i / 32, target = targets[i / 8 % 4], t = i & 1, drc = i >> 1 & 1;
		int taken = kind < 2 || t == (kind == 2), next = taken ? target : 6;
		/* ADD #1,R1; the branch; its slot; ADD #2,R1; ADD #4,R1;
		   ADD #8,R1; BRA to itself; NOP; for LDC.L; and at 0x100
		   ADD #16,R1; BRA to itself; NOP */
		const uint16_t code[10] = { 0x7101,
			branches[kind] | ((target - 6) / 2 & (kind < 2 ? 0xfff : 0xff)),
			slots[i >> 2 & 1], 0x7102, 0x7104, 0x7108, 0xaffe, 0x0009, 0, !t };
		static const uint16_t other[3] = { 0x7110, 0xaffe, 0x0009 };

		for (j = 0; j < 10; j++)
			sh2_host_write16(at + 2 * j, code[j], &msh2);
		for (j = 0; j < 3; j++)
			sh2_host_write16(at + 0x100 + 2 * j, other[j], &msh2);
		sh2_execute_prepare(&msh2, drc);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[4] = !t;		/* the branch looks at T as it was before */
		msh2.r[5] = at + 16;
		msh2.r[6] = 0x05100000;	/* acknowledges the VBLANK interrupt */
		msh2.r[15] = ROUTINE + 0x4f00;
		msh2.vbr = vectors;
		msh2.pc = at;
		msh2.sr = 0xf0 | t;
		cps3_set_irq(CPS3_IRQ_VBLANK, 1);
		CHECK(msh2.pc == at);
		sh2_execute(&msh2, 200);
		CHECK(msh2.r[7] == 1 && msh2.r[2] == at + next);
		if (kind >= 2 || target != 0) {
			CHECK(msh2.r[1] == (uint32_t)(taken ? sums[i / 8 % 4] : 15));
			CHECK(msh2.pc == at + (next == 0x100 ? 0x102 : 12));
		}
		CHECK(kind != 1 || msh2.pr == at + 6);
	}
	sh2_execute_prepare(&msh2, 1);
}

/* A call whose delay slot writes PR: the routine called returns to there, not
   behind the call. With "LDS.L @R15+,PR" that is where the caller of the
   caller goes on. */
static void test_pr_in_slots(void)
{
	/* BSR to at + 0x40; BSRF R5; JSR @R6 */
	static const uint16_t calls[3] = { 0xb00d, 0x0503, 0x460b };
	static const uint16_t slots[2] = { 0x4f26, 0x442a };	/* LDS.L @R15+,PR; LDS R4,PR */
	/* in flash: calls in RAM aren't remembered */
	uint32_t i, j, k, at = 0x06020000;

	for (i = 0; i < 2 * 2 * 3; i++, at += 0x80) {
		const uint16_t code[3][5] = {
			/* BSR to at + 0x20; NOP; ADD #1,R1; BRA to itself; NOP */
			{ 0xb00e, 0x0009, 0x7101, 0xaffe, 0x0009 },
			/* STS.L PR,@-R15; the call; ADD #8,R1; BRA to itself */
			{ 0x4f22, calls[i / 4], slots[i / 2 % 2], 0x7108, 0xaffe },
			{ 0x7102, 0x000b, 0x0009 }	/* ADD #2,R1; RTS; NOP */
		};

		sh2_execute_prepare(&msh2, i & 1);
		for (j = 0; j < 3; j++)
			for (k = 0; k < 5; k++)
				flash(at + 0x20 * j)[k] = code[j][k];
		for (j = 0; j < 3; j++) {
			memset(msh2.r, 0, sizeof(msh2.r));
			msh2.r[4] = at + 4;
			msh2.r[5] = 0x40 - 0x26;
			msh2.r[6] = at + 0x40;
			msh2.r[15] = ROUTINE + 0x57f00;
			msh2.pc = at;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 60);
			CHECK(msh2.r[1] == 3 && msh2.pc == at + 6);
		}
	}
}

/* Bits 2 and 3 of SR always read 0, whatever LDC, LDC.L and RTE load. */
static void test_reserved_sr_bits(void)
{
	/* one of the three, NOP; STC SR,R2; BRA to itself; NOP */
	static const uint16_t load[] = { 0x460e, 0x4507, 0x002b };
	uint32_t i, at = ROUTINE + 0x5a000;

	for (i = 0; i < 6; i++, at += 0x100) {
		sh2_execute_prepare(&msh2, i & 1);
		sh2_host_write16(at, load[i / 2], &msh2);
		sh2_host_write16(at + 2, 0x0009, &msh2);
		sh2_host_write16(at + 4, 0x0202, &msh2);
		sh2_host_write16(at + 6, 0xaffe, &msh2);
		sh2_host_write16(at + 8, 0x0009, &msh2);
		sh2_host_write32(at + 0x40, at + 4, &msh2);	/* RTE's PC and SR */
		sh2_host_write32(at + 0x44, 0xffffffff, &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[5] = at + 0x44;
		msh2.r[6] = 0xffffffff;
		msh2.r[15] = at + 0x40;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 60);
		CHECK(msh2.r[2] == 0x3f3 && msh2.sr == 0x3f3 && msh2.pc == at + 6);
	}
	msh2.sr = 0xf0;
}

/* DIV0U clears M, and the recompiler leaves it out of the DIV1s behind it: not
   in the delay slot of an RTE that sets it again. */
static void test_known_m(void)
{
	/* DIV0U; RTE; DIV1 R3,R2; BRA to itself; NOP */
	static const uint16_t code[] = { 0x0019, 0x002b, 0x3234, 0xaffe, 0x0009 };
	uint32_t i, j, at = ROUTINE + 0x5b000;

	for (i = 0; i < 4; i++, at += 0x40) {
		sh2_execute_prepare(&msh2, i & 1);
		for (j = 0; j < 5; j++)
			sh2_host_write16(at + 2 * j, code[j], &msh2);
		sh2_host_write32(at + 0x20, at + 6, &msh2);	/* PC and SR */
		sh2_host_write32(at + 0x24, i & 2 ? 0x2f0 : 0xf0, &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[2] = 0x12345678;
		msh2.r[3] = 0x00100000;
		msh2.r[15] = at + 0x20;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 60);
		/* Q == M: subtract, else add; T = Q == M of the result */
		CHECK(msh2.r[2] == (i & 2 ? 0x2478acf0 : 0x2458acf0));
		CHECK(msh2.sr == (i & 2 ? 0x3f1 : 0xf1) && msh2.pc == at + 6);
	}
	msh2.sr = 0xf0;
}

/* DIV0S or DIV0U, 32 times ROTCL R5 and DIV1 Rm,R2, and ROTCL R5 are one
   division in the recompiler, as are 16 times DIV1 R3,R2 and ROTCL R2. That is
   not so if R5 is the divisor, too, and changes all the time, or if the one
   ROTCL R2 is not the last. */
static void test_division_rows(void)
{
	/* the number of DIV1s in front of ROTCL R2 */
	static const uint32_t place[5] = { 0, 0, 16, 0, 8 };
	uint32_t i, j, r[16], sr = 0, at = 0x0602e000;

	for (i = 0; i < 5 * 2 * 2; i++, at += 0x100) {
		const uint32_t kind = i / 4, wide = kind < 2, rm = kind == 1 ? 5 : 3;
		uint16_t *code = flash(at);

		*code++ = i & 2 ? 0x0019 : 0x2207 | rm << 4;	/* DIV0U; DIV0S Rm,R2 */
		for (j = 0; j <= (wide ? 32 : 16); j++) {
			if (wide || j == place[kind])
				*code++ = wide ? 0x4524 : 0x4224;
			if (j < (wide ? 32 : 16))
				*code++ = 0x3204 | rm << 4;
		}
		*code++ = 0xaffe;	/* BRA to itself; NOP */
		*code++ = 0x0009;
		sh2_execute_prepare(&msh2, i & 1);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[2] = 0x12345;
		msh2.r[3] = 0x23456789;
		msh2.r[5] = 0x3456789a;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 100);
		CHECK(msh2.pc == at + 2 * (wide ? 66 : 18));
		if (i & 1)	/* as in the interpreter */
			CHECK(!memcmp(r, msh2.r, sizeof(r)) && msh2.sr == sr);
		memcpy(r, msh2.r, sizeof(r));
		sr = msh2.sr;
	}
	msh2.sr = 0xf0;
}

/* A product, and T set before or behind it. The MIPS code for a comparison has
   a branch, whose delay slot takes one of the last instructions: not MULTU,
   which must stay in front of MFLO. With constant addresses there is nothing
   between a comparison and the multiplication of MAC, which needs the host's
   flags as well. */
static void test_products(void)
{
	/* 0x70000 * 0x50003 = 0x23.00150000, or with 16 bits 0x8001 * 3 */
	static const struct { uint16_t code; uint32_t r2, r3, mach, macl; } kinds[] = {
		{ 0x0237, 0x70000, 0x50003, 0x55, 0x150000 },	/* MUL.L R3,R2 */
		{ 0x223e, 0x78001, 0x50003, 0x55, 0x18003 },	/* MULU.W */
		{ 0x223f, 0x78001, 0x50003, 0x55, 0xfffe8003 },	/* MULS.W */
		{ 0x3235, 0x70000, 0x50003, 0x23, 0x150000 },	/* DMULU.L */
		{ 0x323d, 0x70000, 0xfffafffd, 0xffffffdc, 0xffeb0000 }	/* DMULS.L */
	};
	uint32_t i, j, k, n, at = ROUTINE + 0x70000;

	for (i = 0; i < 2 * 2 * 2 * 5; i++, at += 0x40) {
		uint16_t code[32] = { 0 };

		k = i / 8;
		n = 0;
		code[n++] = kinds[k].code;
		code[n++] = i & 2 ? 0x040a : 0x041a;	/* STS MACH,R4; STS MACL,R4 */
		if (i & 4)
			code[n++] = 0x0009;
		code[n++] = 0x224c;			/* CMP/STR R4,R2 */
		while (n < 24)
			code[n++] = 0x0009;
		code[n++] = 0xaffe;			/* BRA to itself; NOP */
		code[n++] = 0x0009;
		sh2_execute_prepare(&msh2, i & 1);
		for (j = 0; j < n; j++)
			sh2_host_write16(at + 2 * j, code[j], &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[2] = kinds[k].r2;
		msh2.r[3] = kinds[k].r3;
		msh2.mach = 0x55;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 60);
		CHECK(msh2.mach == kinds[k].mach && msh2.macl == kinds[k].macl);
		CHECK(msh2.r[4] == (i & 2 ? kinds[k].mach : kinds[k].macl));
		for (j = 0; j < 32 && ((msh2.r[4] ^ msh2.r[2]) >> j & 0xff); j += 8)
			;	/* a byte that is the same in both */
		CHECK((msh2.sr & 1) == (j < 32) && msh2.pc == at + 2 * n - 4);
	}
	for (i = 0; i < 2 * 2 * 2 * 2; i++, at += 0x40) {
		/* MOV.L data,R1; MOV.L data,R2; CMP/EQ R5,R4; MAC.x @R1+,@R2+;
		   MOVT R0; BRA to itself; NOP; NOP */
		const uint16_t code[8] = { 0xd103, 0xd203, 0x3450, i & 2 ? 0x421f : 0x021f,
			0x0029, 0xaffe, 0x0009, 0x0009 };

		sh2_execute_prepare(&msh2, i & 1);
		for (j = 0; j < 8; j++)
			sh2_host_write16(at + 2 * j, code[j], &msh2);
		sh2_host_write32(at + 0x10, at + 0x20, &msh2);
		for (j = 0; j < 4; j++)
			sh2_host_write32(at + 0x20 + 4 * j, 0x20003 + j, &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[4] = i & 4;
		msh2.mach = msh2.macl = 0;
		msh2.pc = at;
		msh2.sr = 0xf0 | (i & 8 ? 2 : 0);
		sh2_execute(&msh2, 60);
		CHECK(msh2.r[0] == !(i & 4) && msh2.r[1] == at + (i & 2 ? 0x22 : 0x24));
		CHECK(msh2.pc == at + 10);
	}
	msh2.sr = 0xf0;
}

/* MOV.B, MOV.W and MOV.L @(R0,R1),Rn with both registers known, also with odd
   values. The PSP's recompiler makes the host's address of what is in R1 and
   an offset, which it corrects for bytes because of their order in memory. */
static void test_split_addresses(void)
{
	static const uint32_t data[2] = { 0x81828384, 0x85868788 };
	const uint32_t mem = ROUTINE + 0x5c000;
	uint32_t i, n, size, at = 0x06028000;

	for (i = 0; i < 2; i++)
		sh2_host_write32(mem + 4 * i, data[i], &msh2);
	for (size = 0; size < 3; size++)
		for (i = 0; i < 8; i += 1 << size)
			for (n = 0; n < 4; n++, at += 0x10) {
				/* MOV.L data,R1; MOV #n,R0; MOV.x @(R0,R1),R2 and R3;
				   BRA to itself; NOP; the address without n */
				const uint16_t code[8] = { 0xd102, 0xe000 | n, 0x021c + size,
					0x031c + size, 0xaffe, 0x0009, (mem + i - n) >> 16,
					(mem + i - n) & 0xffff };
				/* what is at i on, in the upper bits */
				uint32_t v = data[i / 4] << (8 * (i & 3));

				memcpy(flash(at), code, sizeof(code));
				memset(msh2.r, 0, sizeof(msh2.r));
				msh2.pc = at;
				msh2.sr = 0xf0;
				sh2_execute(&msh2, 30);
				v = extended(v >> (32 - (8 << size)), 8 << size);
				CHECK(msh2.r[2] == v && msh2.r[3] == v && msh2.pc == at + 8);
			}
}

/* A register is read into the register of the host where a byte was just before
   (TST.B or TAS.B), used for a store, and multiplied a little later: what was
   there was a 16 bit value, but this is none. ARM64 uses the same register for
   both; MIPS only while nearly all others are in use. */
static void test_product_after_byte(void)
{
	/* TST.B #$55,@(R0,GBR) or TAS.B @R14; MOV.L R1,@R2; four to seven
	   others; MULS.W, or MULU.W R2,R3; STS MACL,R7; BRA to itself; NOP */
	static const uint16_t first[2] = { 0xcc55, 0x4e1b }, mul[2] = { 0x232f, 0x232e };
	/* MOV.L data,R11; LDC R11,GBR; MOV #0,R0; many that use all registers;
	   TST.B #$73,@(R0,GBR); MOV.B R5,@R7; NOPs; MULS.W R5,R5 */
	static const uint16_t full[] = {
		0xdb0e, 0x4b1e, 0xe000, 0x2cc8, 0x2888, 0x312d, 0x2bc8, 0x2788,
		0x2e18, 0x2d2b, 0x34cc, 0x2988, 0x2a19, 0x3626, 0xcc73, 0x2c88,
		0x2128, 0x2750, 0x0009, 0x0009, 0x0009, 0x0009, 0x0009, 0x0009,
		0x0009, 0x0009, 0x255f, 0x071a, 0xaffe, 0x0009, 0x0603, 0xffff
	};
	const uint32_t mem = ROUTINE + 0x5c000;
	uint32_t i, j, n, at = 0x0602c000;

	for (i = 0; i < 4; i++)
		for (n = 4; n < 8; n++, at += 0x40) {
			uint16_t *code = flash(at);

			*code++ = first[i & 1];
			*code++ = 0x2212;
			for (j = 0; j < n; j++)
				*code++ = 0x7401 | (j & 3) << 8;	/* ADD #1,R4 to R7 */
			*code++ = mul[i >> 1];
			*code++ = 0x071a;
			*code++ = 0xaffe;
			*code++ = 0x0009;
			for (j = 0; j < 2; j++) {
				sh2_execute_prepare(&msh2, j);
				sh2_host_write32(mem, 0x81828384, &msh2);
				memset(msh2.r, 0, sizeof(msh2.r));
				msh2.gbr = msh2.r[14] = mem;
				msh2.r[1] = 0x11223344;
				msh2.r[2] = mem + 0x1234;
				msh2.r[3] = 0x0202e988;
				msh2.pc = at;
				msh2.sr = 0xf0;
				sh2_execute(&msh2, 60);
				CHECK(msh2.r[7] == (i < 2 ? (uint32_t)((int16_t)(mem + 0x1234) * (int16_t)0xe988) :
					(uint32_t)(uint16_t)(mem + 0x1234) * 0xe988u));
				CHECK(sh2_host_read32(mem + 0x1234, &msh2) == 0x11223344);
			}
		}

	memcpy(flash(at), full, sizeof(full));
	for (j = 0; j < 2; j++) {
		sh2_execute_prepare(&msh2, j);
		for (i = 0; i < 16; i++)
			msh2.r[i] = 0x01234567 * i;
		msh2.r[5] = 0x1479cba4;
		msh2.r[7] = mem;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 80);
		CHECK(msh2.r[7] == (uint32_t)((int16_t)0xcba4 * (int16_t)0xcba4));
		CHECK(msh2.pc == at + 0x38);
	}
}

/* AND.B, XOR.B and OR.B #imm,@(R0,GBR) at a known address while more and more
   registers are in use. The byte is read into any free register of the host,
   which can be the one where the result has to be for the write. (ARM64 has
   too many registers for that.) */
static void test_busy_registers(void)
{
	/* the first ones are needed all the time */
	static const uint16_t regs[13] = { 1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14 };
	const uint32_t mem = ROUTINE + 0x5c000;
	uint32_t i, n, busy, op, at = 0x06029000;

	for (busy = 3; busy <= 5; busy++)
		for (n = 0; n <= 13 - busy; n++)
			for (op = 0; op < 3; op++, at += 0x40) {
				uint16_t *code = flash(at);
				uint32_t r[16], was = 0;

				flash(at + 0x3c)[0] = mem >> 16;
				flash(at + 0x3c)[1] = mem & 0xffff;
				*code++ = 0xd00e;	/* MOV.L data,R0; LDC R0,GBR; MOV #3,R0 */
				*code++ = 0x401e;
				*code++ = 0xe003;
				for (i = 0; i < busy; i += 2)	/* ADD Rm,Rn */
					*code++ = 0x300c | regs[i] << 8 | regs[(i + 1) % busy] << 4;
				for (i = 0; i < n; i++)
					*code++ = 0x300c | regs[busy + i] << 8 | regs[i % busy] << 4;
				*code++ = 0xcd5a + (op << 8);	/* AND.B, XOR.B, OR.B */
				for (i = 0; i < busy; i += 2)
					*code++ = 0x300c | regs[i] << 8 | regs[(i + 1) % busy] << 4;
				*code++ = 0xaffe;	/* BRA to itself; NOP */
				*code++ = 0x0009;
				for (i = 0; i < 2; i++) {
					uint32_t j;

					sh2_execute_prepare(&msh2, i);
					sh2_host_write32(mem, 0x123456cc, &msh2);
					for (j = 0; j < 16; j++)
						msh2.r[j] = 0x01234567 * (j + 1);
					msh2.pc = at;
					msh2.sr = 0xf0;
					sh2_execute(&msh2, 60);
					if (i == 0) {
						memcpy(r, msh2.r, sizeof(r));
						was = sh2_host_read32(mem, &msh2);
						CHECK(was == 0x12345600 + (op == 0 ? 0x48 : op == 1 ? 0x96 : 0xde));
					}
					CHECK(!memcmp(r, msh2.r, sizeof(r)) && r[0] == 3);
					CHECK(sh2_host_read32(mem, &msh2) == was);
				}
			}
}

/* MOV.x R6,@-R6 after MOV R6,R0 while more and more registers are in use:
   what is stored is R6 as it was. That waits in a register of the host while
   the new R6 gets one, as R0 keeps the old. (Again ARM64 has too many.) */
static void test_pushed_address(void)
{
	/* ADD R2,R1; ADD R5,R4: these four are needed all the time */
	static const uint16_t busy[2] = { 0x312c, 0x345c };
	const uint32_t mem = ROUTINE + 0x5c084;
	uint32_t i, n, size, at = 0x0602d000;

	for (n = 0; n <= 8; n++)
		for (size = 0; size < 3; size++, at += 0x40) {
			uint16_t *code = flash(at);

			memcpy(code, busy, sizeof(busy));
			code += 2;
			for (i = 0; i <= n + 1; i++) {	/* ADD R1,R6; DMULU.L */
				*code++ = i == 1 ? 0x3125 :	/* R2,R1; ADD R1,R7 */
					0x361c + ((i - (i > 1)) << 8);	/* to R14 */
				*code++ = busy[i & 1];
			}
			*code++ = 0x6063;	/* MOV R6,R0; MOV.x R6,@-R6 */
			*code++ = 0x2664 | size;
			memcpy(code, busy, sizeof(busy));
			code += 2;
			*code++ = 0xaffe;	/* BRA to itself; NOP */
			*code++ = 0x0009;
			for (i = 0; i < 2; i++) {
				sh2_execute_prepare(&msh2, i);
				sh2_host_write32(mem - 4, 0, &msh2);
				memset(msh2.r, 0, sizeof(msh2.r));
				msh2.r[6] = mem;
				msh2.pc = at;
				msh2.sr = 0xf0;
				sh2_execute(&msh2, 60);
				CHECK(msh2.r[0] == mem && msh2.r[6] == mem - (1 << size));
				CHECK(sh2_host_read32(mem - 4, &msh2) ==
					(size == 2 ? mem : mem & ((1 << (8 << size)) - 1)));
			}
		}
}

/* Constants in all registers, most of them copies of two, and a call whose
   delay slot changes these two: much is left to do between the call and where
   RTS comes back to, up to 128 bytes on MIPS and 136 on ARM64 (104 on x86-64,
   where other code can need 128). */
static void test_long_calls(void)
{
	/* MOV.L data,Rn for R1, R2, R15, R0 and R3, then for BSR copies of R1 and
	   R2 to all others but R5, for the other two MOV.L data,R6 and copies;
	   TST R5,R5 */
	static const uint16_t constants[2][20] = {
		{ 0xd117, 0xd218, 0xdf18, 0xd019, 0xd319, 0x420a, 0x6613, 0x6423, 0x6923, 0x6813,
			0x6e23, 0x6c23, 0x6b23, 0x6723, 0x412e, 0x6d23, 0x421e, 0x421a, 0x6a13, 0x2558 },
		{ 0xd117, 0xd218, 0xdf18, 0xd019, 0xd319, 0xd61a, 0x6823, 0x6423, 0x6923, 0x420a,
			0x6e23, 0x6c23, 0x6b23, 0x6723, 0x412e, 0x6d23, 0x421e, 0x421a, 0x6a13, 0x2558 }
	};
	/* BSR to at + 0x40; JSR @R6; BSRF R6 */
	static const uint16_t calls[3] = { 0xb00a, 0x460b, 0x0603 };
	uint32_t i, j, at = 0x06021000, r[16], gbr = 0, vbr = 0, mach = 0, macl = 0;

	for (i = 0; i < 2 * 3; i++, at += 0x80) {
		/* the call; MOV.L @R1+,R2; ADD #1,R7; BRA to itself; NOP; there
		   ADD #2,R7; RTS; NOP */
		const uint16_t code[5] = { calls[i / 2], 0x6216, 0x7701, 0xaffe, 0x0009 };
		static const uint16_t called[3] = { 0x7702, 0x000b, 0x0009 };
		const uint32_t data[6] = { ROUTINE + 0x5c000, 0x12345678, ROUTINE + 0x5bf00,
			0x23456789, 0x3456789a, i / 2 == 1 ? at + 0x40 : 0x40 - 44 };

		sh2_execute_prepare(&msh2, i & 1);
		memcpy(flash(at), constants[i > 1], 40);
		memcpy(flash(at + 40), code, sizeof(code));
		memcpy(flash(at + 0x40), called, sizeof(called));
		for (j = 0; j < 12; j++)
			flash(at + 0x60)[j] = data[j / 2] >> (j & 1 ? 0 : 16);
		sh2_host_write32(data[0], 0x9abcdef0, &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 90);
		CHECK(msh2.pc == at + 46 && msh2.r[7] == data[1] + 3);
		CHECK(msh2.r[1] == data[0] + 4 && msh2.r[2] == 0x9abcdef0);
		if (i & 1) {	/* the rest is as in the interpreter */
			r[6] = i / 2 == 1 ? at + 0x40 : r[6];
			CHECK(!memcmp(r, msh2.r, sizeof(r)) && msh2.sr == 0xf1);
			CHECK(msh2.gbr == gbr && msh2.vbr == vbr);
			CHECK(msh2.mach == mach && msh2.macl == macl);
		}
		memcpy(r, msh2.r, sizeof(r));
		gbr = msh2.gbr;
		vbr = msh2.vbr;
		mach = msh2.mach;
		macl = msh2.macl;
	}
	msh2.vbr = 0;
}

/* A loop that only waits for a change in memory ends the time slice. One that
   counts as well does not, also if there is an LDC to SR in it, behind which
   the recompiler starts a new piece of code, or a wait loop that it only
   passes. */
static void test_waiting_loops(void)
{
	/* does it only wait; cycles a turn; the number of instructions, and
	   these: MOV.L @R8,R2 reads a 0, TST R2,R2 and a branch lead back */
	static const uint16_t loops[][16] = {
		{ 1, 5, 3, 0x6282, 0x2228, 0x89fc },
		{ 1, 6, 5, 0x6282, 0x2228, 0x8b01, 0xaffb, 0x0009 },	/* BF out, BRA back */
		{ 0, 6, 4, 0x6282, 0x7101, 0x2228, 0x89fb },		/* ADD #1,R1 */
		{ 0, 7, 5, 0x6282, 0x460e, 0x7101, 0x2228, 0x89fa },	/* LDC R6,SR in front of it */
		{ 0, 7, 5, 0x6282, 0x7101, 0x460e, 0x2228, 0x89fa },	/* and behind it */
		{ 0, 9, 5, 0x6282, 0x4507, 0x7101, 0x2228, 0x89fa },	/* LDC.L @R5+,SR */
		{ 0, 8, 7, 0x6282, 0x2228, 0x8f03, 0x460e, 0x7101, 0xaff9, 0x0009 },	/* in the slot of BF/S out */
		{ 0, 6, 5, 0x6282, 0x7101, 0x2228, 0x8dfb, 0x460e },	/* and of BT/S back */
		/* wait loops inside: BT back does wait; BF back, BT out and BRA back,
		   and the read in the slot of that after MOV #1,R2 don't */
		{ 1, 5, 6, 0x6282, 0x2228, 0x89fc, 0x7101, 0xaffa, 0x0009 },
		{ 0, 7, 6, 0x6282, 0x2228, 0x8bfc, 0x7101, 0xaffa, 0x0009 },
		{ 0, 9, 8, 0x6282, 0x2228, 0x8901, 0xaffb, 0x0009, 0x7101, 0xaff8, 0x0009 },
		{ 0, 14, 8, 0xe201, 0x7101, 0x2228, 0x8901, 0xaffc, 0x6282, 0xaff8, 0x0009 },
		/* one in a routine that BSR calls */
		{ 0, 12, 9, 0xb002, 0x7101, 0xaffc, 0x0009, 0x6282, 0x2228, 0x8bfc, 0x000b, 0x0009 },
		/* ten turns take R14 through other registers to R1 */
		{ 0, 15, 13, 0x6282, 0x6103, 0x6033, 0x6343, 0x6473, 0x6793, 0x69a3,
			0x6ab3, 0x6bc3, 0x6cd3, 0x6de3, 0x2228, 0x89f2 }
	};
	/* T, Q and M count eight turns: SR + 15 is in R4, from where bits 9 and 8
	   go to M and Q and bit 0 to T, until bit 10 is set */
	static const uint16_t count[] = {
		0x6282, 0x0009, 0x0202, 0x720f,	/* MOV.L @R8,R2; NOP; STC SR,R2; ADD #15,R2 */
		0x6423, 0x4228, 0x4208, 0x4208,	/* MOV R2,R4; SHLL16 R2; SHLL2 R2, */
		0x4208, 0x6523, 0x4200, 0x2257,	/* three times; MOV R2,R5; SHLL R2; DIV0S R5,R2 */
		0x2478, 0x8b03, 0x246c, 0x6283,	/* TST R7,R4; BF out; CMP/STR R6,R4 (is the */
		0xafee, 0x0009,			/* low byte FF?); MOV R8,R2; BRA back; NOP */
		0x7101, 0xaffe, 0x0009		/* out: ADD #1,R1; BRA to itself; NOP */
	};
	/* the same with a second read, in place of the NOPs: MOV.L @R2+,R2 or
	   MOV.L @R8,R2, each of them at both places */
	static const uint16_t second[][2] = { { 0, 0 }, { 1, 0x6226 }, { 17, 0x6226 }, { 1, 0x6282 }, { 17, 0x6282 } };
	/* to the end of a list: MOV.L @R2,R2; TST R2,R2; BF back; the same three */
	static const uint16_t walk[] = { 0x6222, 0x2228, 0x8bfc, 0x7101, 0xaffe, 0x0009 };
	uint32_t i, j, at = ROUTINE + 0x68000;

	for (i = 0; i < 2 * sizeof(loops) / sizeof(loops[0]); i++, at += 0x100) {
		const uint16_t *l = loops[i / 2];

		sh2_execute_prepare(&msh2, i & 1);
		for (j = 0; j < l[2]; j++)
			sh2_host_write16(at + 2 * j, l[3 + j], &msh2);
		sh2_host_write16(at + 2 * j, 0xaffe, &msh2);	/* BRA to itself */
		sh2_host_write16(at + 2 * j + 2, 0x0009, &msh2);
		sh2_host_write32(at + 0x20, 0, &msh2);
		for (j = 0; j < 20; j++)
			sh2_host_write32(at + 0x40 + 4 * j, 0xf0, &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[5] = at + 0x40;
		msh2.r[6] = 0xf0;
		msh2.r[8] = at + 0x20;
		msh2.r[14] = 20;
		msh2.pc = at;
		msh2.sr = 0xf0;
		cps3.sh2_idle = cps3.poll_addr = cps3.poll_cnt = 0;
		sh2_execute(&msh2, 20 * l[1]);
		CHECK(cps3.sh2_idle == (l[0] && (i & 1)));
		CHECK(l[0] || (msh2.r[1] == 20 && msh2.pc == at));
	}
	/* these aren't skipped before that, and the last one not at all: it reads
	   another address in each turn */
	for (i = 0; i < 12; i++, at += 0x100) {
		sh2_execute_prepare(&msh2, i & 1);
		for (j = 0; j < sizeof(count) / sizeof(count[0]); j++)
			sh2_host_write16(at + 2 * j, count[j], &msh2);
		if (i / 2 > 0 && i / 2 < 5)
			sh2_host_write16(at + 2 * second[i / 2][0], second[i / 2][1], &msh2);
		for (j = 0; i / 2 == 5 && j < sizeof(walk) / sizeof(walk[0]); j++)
			sh2_host_write16(at + 2 * j, walk[j], &msh2);
		/* a list of 20, or a cell that holds its own address */
		for (j = 0; j < 20; j++)
			sh2_host_write32(at + 0x40 + 4 * j,
				i / 2 < 5 ? at + 0x40 + 4 * j : j < 19 ? at + 0x44 + 4 * j : 0, &msh2);
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[2] = msh2.r[8] = at + 0x40;
		msh2.r[6] = 0x555555ff;
		msh2.r[7] = 0x400;
		msh2.pc = at;
		msh2.sr = 0xf0;
		cps3.sh2_idle = cps3.poll_addr = cps3.poll_cnt = 0;
		sh2_execute(&msh2, 170);
		CHECK(!cps3.sh2_idle && msh2.r[1] == 1);
	}
	cps3.sh2_idle = 0;
	/* an endless loop sets R4 behind the test of it: T is from the second
	   turn on what it stays, also if the recompiler skips the others */
	for (i = 0; i < 2; i++, at += 0x100) {
		sh2_execute_prepare(&msh2, i);
		sh2_host_write16(at, 0x3b40, &msh2);		/* CMP/EQ R4,R11 */
		sh2_host_write16(at + 2, 0xaffd, &msh2);	/* BRA back */
		sh2_host_write16(at + 4, 0xe403, &msh2);	/* MOV #3,R4 */
		msh2.r[4] = msh2.r[11] = 0;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 80);
		CHECK(msh2.pc == at && !(msh2.sr & 1));
	}
}

/* The recompiler skips through loops that only count. Others with DT look
   like that but go on with another T, or DT is in the delay slot, or the
   counter is set again. Wherever the recompiler stops, the interpreter has
   been there, and about as soon. */
static void test_loops_with_dt(void)
{
	static const uint16_t loops[][5] = {
		{ 2, 0x4110, 0x8bfd }, { 3, 0x4110, 0x8ffd, 0x0009 },	/* DT R1; BF, BF/S back */
		{ 2, 0x4110, 0x89fd }, { 3, 0x4110, 0x8dfd, 0x0009 },	/* BT, BT/S */
		{ 2, 0x8ffe, 0x4110 }, { 2, 0x8dfe, 0x4110 },		/* DT in the delay slot */
		{ 4, 0x4110, 0x8901, 0xaffc, 0x0009 },			/* BT, BF out; BRA back */
		{ 4, 0x4110, 0x8b01, 0xaffc, 0x0009 },
		{ 4, 0x8902, 0x4110, 0xaffc, 0x0009 },
		{ 4, 0x8b02, 0x4110, 0xaffc, 0x0009 },
		{ 3, 0x4110, 0x4115, 0x89fc },				/* CMP/PL R1 and BT */
		{ 3, 0x4110, 0x4111, 0x8bfc },				/* CMP/PZ R1 and BF */
		{ 3, 0x4110, 0x8ffd, 0xe105 }, { 3, 0xe105, 0x4110, 0x8bfc },	/* MOV #5,R1 */
		{ 3, 0x4110, 0x8ffd, 0xd100 }, { 3, 0xd100, 0x4110, 0x8bfc },	/* MOV.L @(0,PC),R1 */
		{ 3, 0x4110, 0x8ffd, 0x6123 }, { 3, 0x6123, 0x4110, 0x8bfc },	/* MOV R2,R1 */
		{ 3, 0x4110, 0x8ffd, 0x7103 }, { 3, 0x7103, 0x4110, 0x8bfc },	/* ADD #3,R1 */
		{ 3, 0x4110, 0xe305, 0x8bfc }, { 3, 0x4110, 0x7301, 0x8bfc }	/* another register */
	};
	static const uint16_t counts[] = { 0, 1, 2, 3, 20, 90 }, cycles[] = { 1, 2, 5, 17, 40, 100, 150 };
	const uint32_t runs = 2 * sizeof(cycles) / sizeof(cycles[0]);
	struct { uint32_t pc, r1, r3, t; } seen[500], got;
	uint32_t i, j, k, n, was = 0, at = ROUTINE + 0x60000;

	for (i = 0; i < sizeof(loops) / sizeof(loops[0]); i++, at += 0x20) {
		for (j = 0; j < loops[i][0]; j++)
			sh2_host_write16(at + 2 * j, loops[i][1 + j], &msh2);
		sh2_host_write16(at + 2 * j, 0xaffe, &msh2);	/* BRA to itself */
		sh2_host_write16(at + 2 * j + 2, 0x0009, &msh2);
		for (j = 0; j < 2 * sizeof(counts) / sizeof(counts[0]); j++) {
			/* one instruction after the other, then some cycles in
			   the interpreter and as many in the recompiler */
			for (k = 0; k < 1 + runs; k++) {
				memset(msh2.r, 0, sizeof(msh2.r));
				msh2.r[1] = counts[j / 2];
				msh2.r[2] = 7;
				msh2.pc = at;
				msh2.sr = 0xf0 | (j & 1);
				sh2_execute_prepare(&msh2, k > 0 && !(k & 1));
				for (n = 0; n < 500; n++) {
					got.pc = msh2.pc;
					got.r1 = msh2.r[1];
					got.r3 = msh2.r[3];
					got.t = msh2.sr & 1;
					if (k == 0)
						seen[n] = got;
					else if (n > 0)
						break;
					sh2_execute(&msh2, k ? cycles[(k - 1) / 2] : 1);
				}
				if (k == 0)
					continue;
				for (n = 0; n < 500 && memcmp(&seen[n], &got, sizeof(got)); n++)
					;
				CHECK(n < 500);
				if (k & 1)
					was = n;
				CHECK(n + 8 > was && n < was + 8);
			}
		}
	}
}

/* Work RAM ends at 0x02080000 and starts again there. */
static void test_end_of_work_ram(void)
{
	static const uint16_t distances[] = { 0, 2, 4, 6, 8, 16, 100, 300, 500, 960 };
	uint32_t i, j, k, n, data[4];

	for (i = 0; i < sizeof(distances) / sizeof(distances[0]); i++) {
		/* MOV.L @(d,PC),R1 to R4: the last longword, two behind it, and the
		   last but one; MOV.W @(d,PC),R5: the word behind the end */
		const uint32_t code = 0x0207ffe0 - distances[i];

		for (j = 0; j < 4; j++) {
			static const uint32_t from[4] = { 0x0207fffc, 0x02080000, 0x02080004, 0x0207fff8 };
			uint32_t pc = (code + 2 * j + 4) & ~3u;

			sh2_host_write16(code + 2 * j, 0xd100 + 0x100 * j +
				((from[j] - pc) / 4 & 0xff), &msh2);
		}
		k = (0x02080000 - (code + 8 + 4)) / 2;
		sh2_host_write16(code + 8, k < 256 ? 0x9500 | k : 0xe500, &msh2);
		sh2_host_write16(code + 10, 0xaffe, &msh2);
		sh2_host_write16(code + 12, 0x0009, &msh2);
		/* all change, then one after the other */
		for (n = 0; n < 7; n++) {
			static const uint32_t at[4] = { 0x0207fffc, 0x02000000, 0x02000004, 0x0207fff8 };

			/* what was written to is remembered and no longer a
			   part of the code: all are put into it again */
			if (n == 0 || n > 2)
				sh2_drc_flush_all();
			if (n > 2) {
				msh2.pc = code;
				msh2.sr = 0xf0;
				sh2_execute(&msh2, 50);
			}
			for (j = 0; j < 4; j++) {
				if (n < 3 || n == 3 + j)
					data[j] = 0x11111111 * (n + 1) + 0x01010101 * j;
				if (n < 3 || n == 3 + j)
					sh2_host_write32(at[j], data[j], &msh2);
			}
			memset(msh2.r, 0, sizeof(msh2.r));
			msh2.pc = code;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 50);
			CHECK(!memcmp(msh2.r + 1, data, sizeof(data)));
			CHECK(msh2.r[5] == (k < 256 ? data[1] >> 16 : 0));
		}
	}

	/* a delay slot behind the end: BRA to the next but one; MOV #n,R1 */
	for (n = 1; n < 3; n++) {
		sh2_host_write16(0x0207fffa, 0xaffe, &msh2);
		sh2_host_write16(0x0207fffc, 0x0009, &msh2);
		sh2_host_write16(0x0207fffe, 0xaffc, &msh2);
		sh2_host_write16(0x02000000, 0xe100 | n, &msh2);
		sh2_drc_flush_all();	/* it is not watched there: see CPS3.md */
		msh2.r[1] = 0;
		msh2.pc = 0x0207fffe;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 50);
		CHECK(msh2.r[1] == n && msh2.pc == 0x0207fffa);
		/* but the branch is: now to an earlier one */
		sh2_host_write16(0x0207fff4, 0xaffe, &msh2);
		sh2_host_write16(0x0207fff6, 0x0009, &msh2);
		sh2_host_write16(0x0207fffe, 0xaff9, &msh2);
		msh2.pc = 0x0207fffe;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 50);
		CHECK(msh2.pc == 0x0207fff4);
	}
	CHECK(!sh2_drc_mem->drclit_ram[0]);	/* it is right behind the memory's marks */
}

/* The program flash of a set with one SIMM ends at 0x06800000, where another
   memory begins, and that of one with two at 0x07000000, where it starts
   again. Constants can be on the other side: behind the end, or in front of
   the start if they belong to the delay slot of a branch to there. */
static void test_edge_of_flash(uint32_t edge)
{
	uint16_t *lo = flash(edge - 0x100), *hi = flash(edge), data[0x100];
	uint32_t i, k;

	for (i = 0; i < 0x100; i++)
		data[i] = 0x9100 + 0x101 * i;
	for (i = 0; i < 60; i++) {
		memcpy(lo, data, 0x100);
		memcpy(hi, data + 0x80, 0x100);
		/* in front of the edge: MOV.L @(4*i,PC),R1; MOV.W @(2*i,PC),R2;
		   BRA to itself; NOP */
		lo[0x70] = 0xd100 | i;
		lo[0x71] = 0x9200 | i;
		/* and BRA to itself; NOP for a branch from behind it, which has
		   the same two in its delay slot, one after the other */
		lo[0x72] = lo[0] = 0xaffe;
		lo[0x73] = lo[1] = 0x0009;
		for (k = 0; k < 3; k++) {
			uint32_t at = 0x100 + 0x40 * k;

			hi[0x20 * k] = 0xa000 | (-(at + 4) / 2 & 0xfff);
			hi[0x20 * k + 1] = lo[0x70 + (k & 1)];
		}
		memcpy(data, lo, 4);
		memcpy(data + 0x70, lo + 0x70, 8);
		for (k = 0; k < 3; k++)
			memcpy(data + 0x80 + 0x20 * k, hi + 0x20 * k, 4);
		sh2_drc_flush_all();
		for (k = 0; k < 3; k++) {
			/* the words the two take, counted from edge - 0x100 */
			uint32_t w1 = k ? 2 * i : 0x72 + 2 * i, w2 = k ? 1 + i : 0x73 + i;

			msh2.r[1] = msh2.r[2] = 0;
			msh2.pc = k ? edge + 0x40 * (k - 1) : edge - 0x20;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 50);
			if (k != 2)
				CHECK(msh2.r[1] == ((uint32_t)data[w1] << 16 | data[w1 + 1]));
			if (k != 1)
				CHECK(msh2.r[2] == extended(data[w2], 16));
			CHECK(msh2.pc == (k ? edge - 0x100 : edge - 0x1c));
		}
	}
}

/* Long routines, each with a constant some way behind, that are entered at
   many places: more blocks than fit into the lists of what each page of work
   RAM has. The oldest must make room, but no others, and be forgotten: a
   short routine is called again and again meanwhile, and changed after its
   first block is gone. */
static void call_short(uint32_t at, uint32_t n)
{
	/* in program flash: JMP @R0; NOP. The place is one that shares no entry
	   of the branch cache with the others */
	static const uint16_t jump[2] = { 0x402b, 0x0009 };

	memcpy(cps3.prg + 0x1900, jump, sizeof(jump));
	msh2.r[0] = at;
	msh2.r[2] = ~n;
	msh2.pc = 0x06001900;
	msh2.sr = 0xf0;
	sh2_execute(&msh2, 50);
	CHECK(msh2.r[2] == n);
}

static void test_long_lists(void)
{
	const uint32_t at = ROUTINE + 0x20000, small = ROUTINE + 0x48000;
	const int routines = 52, entries = 64, words = 480;
	int i, k, n, blocks, unused;

	sh2_host_write16(small + 2, 0xaffe, &msh2);	/* BRA to itself; NOP */
	sh2_host_write16(small + 4, 0x0009, &msh2);
	for (i = 0; i < routines; i++) {
		/* NOPs; MOV.L constant,R1; BRA to itself; NOP */
		for (k = 0; k < 1024; k++)
			sh2_host_write16(at + 2048 * i + 2 * k, k == words ? 0xd17c :
				k == words + 1 ? 0xaffe : 0x0009, &msh2);
	}
	for (n = 0; n < 2; n++) {
		sh2_host_write16(small, 0xe200 | n, &msh2);	/* MOV #n,R2 */
		call_short(small, n);
		for (i = 0; i < routines; i++)
			sh2_host_write32(at + 2048 * i + 2 * words + 4 + 4 * 0x7c,
				0x01000193u * (i + 100 * n), &msh2);
		for (k = 0; k < entries * routines; k++) {
			call_short(small, n);
			i = k % routines;
			msh2.r[1] = 0;
			msh2.pc = at + 2048 * i + 2 * (k / routines);
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 1000);
			CHECK(msh2.r[1] == 0x01000193u * (i + 100 * n));
		}
		sh2_drc_get_stats(0, &unused, &unused, &blocks, &unused, &unused, &unused);
		CHECK(blocks > 2000);
		/* Blocks that are used again need room in the lists, too: the last
		   routine is changed (its last NOP), the others are entered at two
		   more places each, and the last one is as it was again. */
		for (k = 0; k < 142; k++) {
			i = k < 102 ? k % (routines - 1) : routines - 1;
			if (k == 0 || k == 102)
				sh2_host_write16(at + 2048 * (routines - 1) + 2 * words - 2,
					k ? 0x0009 : 0xe300, &msh2);
			msh2.r[1] = 0;
			msh2.pc = at + 2048 * i + 2 * (k < 102 ? 100 + k / 51 : 165 - k);
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 1000);
			CHECK(msh2.r[1] == 0x01000193u * (i + 100 * n));
		}
	}
}

/* MOV #n,R1; a row of MAC.L, in turn @R8+,@R5+; @R2+,@R4+; @R9+,@R13+ and
   @R10+,@R6+; BRA to itself; NOP. On MIPS and x86-64 no other code needs as
   much of the host's for each instruction. */
static void make_row(uint16_t *code, uint32_t n, uint32_t length)
{
	static const uint16_t macs[4] = { 0x058f, 0x042f, 0x0d9f, 0x06af };
	uint32_t i;

	*code++ = 0xe100 | n;
	for (i = 0; i < length; i++)
		*code++ = macs[i % 4];
	*code++ = 0xaffe;
	*code = 0x0009;
}

/* Run it, from its start or from behind so many MAC.L, a multiple of 4. */
static void run_row(uint32_t at, uint32_t n, uint32_t length, uint32_t skip)
{
	static const uint8_t used[8] = { 5, 8, 4, 2, 13, 9, 6, 10 };
	uint32_t i;

	memset(msh2.r, 0, sizeof(msh2.r));
	for (i = 0; i < 8; i++)
		msh2.r[used[i]] = ROUTINE + 0x5c000 + 0x400 * i;
	msh2.mach = msh2.macl = 0;
	msh2.pc = skip ? at + 2 + 2 * skip : at;
	msh2.sr = 0xf0;
	sh2_execute(&msh2, 8 * length);
	CHECK(msh2.r[1] == (skip ? 0 : n) && msh2.pc == at + 2 * length + 2);
	for (i = 0; i < 8; i++)
		CHECK(msh2.r[used[i]] == ROUTINE + 0x5c000 + 0x400 * i + length - skip);
}

/* When the translation cache is full, the code made for a long row must not run
   into the oldest blocks left. (With 128 bytes for each instruction it did on
   MIPS and x86-64; on ARM64 this row stays just below.) */
static void test_big_block(void)
{
	const uint32_t big = 0x06030000, small = 0x06100000, count = 320, length = 120;
	uint32_t i, n;
	int blocks, unused;

	for (i = 0; i < count; i++) {
		make_row(flash(small + 0x200 * i), i & 0x7f, length);
		sh2_drc_pretranslate(&msh2, small + 0x200 * i);
	}
	make_row(flash(big), 0, 1000);
	sh2_drc_pretranslate(&msh2, big);
	sh2_drc_get_stats(0, &unused, &unused, &blocks, &unused, &unused, &unused);
	CHECK(blocks > 100 && blocks <= (int)count);
	for (i = 0; i < 4; i++) {
		n = count + 1 - blocks + i;
		run_row(small + 0x200 * n, n & 0x7f, length, 0);
	}
}

/* How much translated code there is. */
static int code_used(int *size)
{
	int used, unused;

	sh2_drc_get_stats(0, &used, size, &unused, &unused, &unused, &unused);
	return used;
}

/* Have routines of up to 1000 times ADD #1,R7 translated until there is so much
   code. On MIPS and ARM64 each instruction takes 4 bytes, so that it can be
   met. Returns where the next one can go. */
static uint32_t fill_code(uint32_t at, int end)
{
	int i, n = 1000, full = 0, left, size;

	while ((left = end - code_used(&size)) > 0) {
		if (full && left <= full)
			n = 1000 - (full - left) / 4;
		else if (full && left <= 2 * full) {
			/* The last two. If the cycles are a multiple of 16, to
			   count them takes less on MIPS. */
			int both = 2000 - (2 * full - left) / 4;

			for (n = both / 2; n % 16 == 0 || (both - n) % 16 == 0; n--)
				;
		}
		if (n < 1)
			break;
		for (i = 0; i < n; i++)
			flash(at)[i] = 0x7701;
		flash(at)[n] = 0xaffe;	/* BRA to itself; NOP */
		flash(at)[n + 1] = 0x0009;
		CHECK(sh2_drc_pretranslate(&msh2, at));
		if (!full)
			full = left - (end - code_used(&size));
		at += 0x800;
	}
	return at;
}

/* A conditional branch to another block, with so much code between the two that
   the block lies at each distance around the longest one that a branch of the
   host can bridge, before it and behind it: 128 KB on MIPS, 1 MB on ARM64.
   Farther ones go by way of a jump. */
static void test_far_links(void)
{
#ifdef __aarch64__
	const int reach = 0x100000;
#else
	const int reach = 0x20000;
#endif
	const uint32_t others = 0x06300100;
	uint32_t i, next = others;
	int start, end, size;

	sh2_drc_flush_all();
	for (i = 0; i < 2 * 20; i++) {
		/* ADD #1,R4; BRA to itself; NOP and, 0x80 behind, CMP/EQ R3,R2 or
		   CMP/GT R3,R2; BT to the former; BRA to itself; NOP */
		const uint32_t to = 0x06200000 + 0x100 * i, from = to + 0x80;
		const uint16_t target[3] = { 0x7401, 0xaffe, 0x0009 };
		const uint16_t branch[4] = { i & 1 ? 0x3237 : 0x3230, 0x89bd, 0xaffe, 0x0009 };

		memcpy(flash(to), target, sizeof(target));
		memcpy(flash(from), branch, sizeof(branch));
		if (code_used(&size) + reach + 0x40000 > size) {	/* before others go */
			sh2_drc_flush_all();
			next = others;
		}
		start = code_used(&size);
		end = start + reach + 4 * (i / 2) - (i & 1 ? 76 : 0);
		CHECK(sh2_drc_pretranslate(&msh2, i & 1 ? to : from));
		next = fill_code(next, end);
#if defined(__mips__) || defined(__aarch64__)
		CHECK(code_used(&size) == end);
#endif
		CHECK(sh2_drc_pretranslate(&msh2, i & 1 ? from : to));
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[2] = i & 1;
		msh2.pc = from;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 50);
		CHECK(msh2.r[4] == 1 && msh2.r[7] == 0 && msh2.pc == to + 2);
	}
}

/* As in FBNeo, the cache RAM takes longwords only. Code there is decrypted
   when it is fetched; its constants are data and are not. */
static void put_encrypted(const cps3_game_t *g, uint32_t at, uint32_t insns)
{
	sh2_host_write32(at, insns ^ cps3_crypt_mask(at, g->key1, g->key2), &msh2);
}

static void test_cache_ram(const cps3_game_t *g)
{
	uint32_t at = 0xc0000042;
	int i, j, k, n;

	/* all of the routine, then one constant of it: elsewhere each time, for
	   what was written to is remembered, and at the end of the memory */
	for (j = 0; j < 2 * CONSTANTS; j++, at = j < CONSTANTS ? at + 0x40 : 0xc00003de) {
		routine_t r = eight_constants;
		uint16_t image[1 + WORDS] = { 0 };

		k = j % CONSTANTS;
		if (j > CONSTANTS + 4)	/* one behind the code was changed before */
			sh2_drc_flush_all();
		for (n = 0; n < 4; n++) {
			if (n)
				add_to(&r, k, 0x1111);
			for (i = 0; i < WORDS; i++) {
				uint16_t mask = cps3_crypt_mask((at + 2 * i) & ~3u,
					g->key1, g->key2);

				CHECK(mask != 0);
				image[1 + i] = i < 9 ? r.code[i] ^ mask : r.code[i];
			}
			for (i = 0; i < 1 + WORDS; i += 2) {
				if (!n || i == (1 + constant_word[k]) / 2 * 2)
					sh2_host_write32(at - 2 + 2 * i,
						(uint32_t)image[i] << 16 | image[i + 1], &msh2);
			}
			CHECK(runs(at, &r));
			/* these are not taken */
			sh2_host_write8(at + 2 * constant_word[k], 0x5a, &msh2);
			sh2_host_write16(at + 2 * constant_word[k], 0x5a5a, &msh2);
			CHECK(runs(at, &r));
		}
	}

	/* code is fetched from the start again behind the end, a delay slot too,
	   but there are no data: MOV.L @(4,PC),R2; BRA to itself; NOP; then
	   BRA to itself; NOP; NOP; BRA to that, and at the start MOV #55,R1 */
	put_encrypted(g, 0xc0000000, 0xe1370009);
	put_encrypted(g, 0xc00003e8, 0xd205affe);
	put_encrypted(g, 0xc00003ec, 0x00090009);
	put_encrypted(g, 0xc00003f8, 0xaffe0009);
	for (n = 0; n < 2; n++) {
		put_encrypted(g, 0xc00003fc, n ? 0x0009aff4 : 0x0009affb);
		msh2.r[1] = 0;
		msh2.pc = 0xc00003fc;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 50);
		CHECK(msh2.r[1] == 55 && msh2.pc == (n ? 0xc00003ea : 0xc00003f8));
	}
	msh2.r[2] = 1;
	msh2.pc = 0xc00003e8;
	sh2_execute(&msh2, 50);
	CHECK(msh2.r[2] == sh2_host_read32(0xc0000400, &msh2));
}

/* A row that fills the cache RAM, another one each time. The part of the
   translation cache for code there has room for only one such block: the one
   made for the row without its first instructions takes the place of the one
   for all of it, which must be made again. */
static void test_full_cache_ram(const cps3_game_t *g)
{
	uint16_t code[512];
	uint32_t i, n;

	for (n = 1; n < 4; n++) {
		make_row(code, n, 508);
		code[511] = 0x0009;
		for (i = 0; i < 512; i += 2)
			put_encrypted(g, 0xc0000000 + 2 * i, (uint32_t)code[i] << 16 | code[i + 1]);
		/* the second time the recompiler notes where the block is */
		for (i = 0; i < 4; i++)
			run_row(0xc0000000, n, 508, i == 2 ? 4 : 0);
	}
}

/* A routine in RAM that changes the instruction behind a call, in front of the
   call or in its delay slot, comes back to the new one. In the cache RAM (with
   a game) both are encrypted. */
static void test_changed_return(const cps3_game_t *g, uint32_t at)
{
	/* MOV.L R1,@R2 or NOP; NOP; JSR @R3 or BSR to there; NOP or MOV.L
	   R1,@R2; ADD #1,R1; NOP; ADD #1,R1; BRA to itself; NOP; there RTS; NOP */
	static const uint32_t start[4][2] = {
		{ 0x22120009, 0x430b0009 }, { 0x00090009, 0x430b2212 },
		{ 0x22120009, 0xb0050009 }, { 0x00090009, 0xb0052212 }
	};
	static const uint32_t rest[4] = { 0x71010009, 0x7101affe, 0x0009000b, 0x00090009 };
	uint32_t i, j, k, new_code;

	for (i = 0; i < 4; i++, at += 0x40) {
		for (j = 0; j < 6; j++)
			sh2_host_write32(at + 4 * j, (j < 2 ? start[i][j] : rest[j - 2]) ^
				(g ? cps3_crypt_mask(at + 4 * j, g->key1, g->key2) : 0), &msh2);
		new_code = 0x71100009 ^	/* ADD #16,R1; NOP */
			(g ? cps3_crypt_mask(at + 8, g->key1, g->key2) : 0);
		/* first it writes elsewhere */
		for (k = 0; k < 2; k++) {
			memset(msh2.r, 0, sizeof(msh2.r));
			msh2.r[1] = new_code;
			msh2.r[2] = k ? at + 8 : at + 0x38;
			msh2.r[3] = at + 18;
			msh2.pc = at;
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 60);
			CHECK(msh2.r[1] == new_code + (k ? 17 : 2) && msh2.pc == at + 14);
		}
	}
}

/* A routine in RAM that overwrites a constant of its own, then the routine that
   it goes to next, gets to the new one, by way of BRA or BT. In the cache RAM
   (with a game) code is encrypted, constants are not. */
static void test_changed_constant_and_target(const cps3_game_t *g, uint32_t at)
{
	/* MOV.L R0,@R1; MOV.L R5,@R2; MOV.L the constant,R7; BRA or BT to the
	   routine 0x40 in front; NOP; NOP; the constant */
	static const uint32_t from[2][4] = {
		{ 0x21022252, 0xd701afdb, 0x00090009, 0x12345678 },
		{ 0x21022252, 0xd70189db, 0x00090009, 0x12345678 }
	};
	/* ADD #1,R3; BRA to itself; NOP; NOP */
	static const uint32_t to[2] = { 0x7301affe, 0x00090009 };
	uint32_t i, j, k;

	for (i = 0; i < 2; i++, at += 0x80) {
		for (j = 0; j < 2; j++)
			sh2_host_write32(at + 4 * j, to[j] ^
				(g ? cps3_crypt_mask(at + 4 * j, g->key1, g->key2) : 0), &msh2);
		for (j = 0; j < 4; j++)
			sh2_host_write32(at + 0x40 + 4 * j, from[i][j] ^
				(g && j < 3 ? cps3_crypt_mask(at + 0x40 + 4 * j, g->key1, g->key2) : 0), &msh2);
		/* first it writes elsewhere */
		for (k = 0; k < 3; k++) {
			memset(msh2.r, 0, sizeof(msh2.r));
			msh2.r[1] = k < 2 ? at + 0x60 : at + 0x4c;
			msh2.r[2] = k < 2 ? at + 0x64 : at;
			msh2.r[5] = 0x7302affe ^	/* ADD #2,R3; BRA to itself */
				(g ? cps3_crypt_mask(at, g->key1, g->key2) : 0);
			msh2.pc = at + 0x40;
			msh2.sr = 0xf1;
			sh2_execute(&msh2, 60);
			CHECK(msh2.r[3] == (k < 2 ? 1 : 2) && msh2.pc == at + 2);
		}
	}
}

/* As in FBNeo, the program flash keeps a longword written to it that is no
   command. All translated code goes then, while the routine that wrote is
   running: if it calls a routine, that must be the new one, and it must come
   back although other code is where the caller was. */
static void test_changed_flash(const cps3_game_t *g)
{
	const uint32_t at = 0x0600a000, routine = at + 0x80;
	const int length = 300;
	int i, k, left;

	for (k = 0; k < 4; k++) {
		/* JSR @R3 or BSR to there, if it is to be translated before;
		   NOP; MOV.L R1,@R2; the same call; NOP; ADD #1,R5; BRA to
		   itself; NOP */
		const uint16_t code[8] = {
			k & 1 ? k & 2 ? 0xb03e : 0x430b : 0x0009, 0x0009, 0x2212,
			k & 2 ? 0xb03b : 0x430b, 0x0009, 0x7501, 0xaffe, 0x0009
		};

		memcpy(flash(at), code, sizeof(code));
		flash(routine)[0] = 0x7401;	/* ADD #1,R4; NOP */
		flash(routine)[1] = 0x0009;
		for (i = 2; i < length; i++)
			flash(routine)[i] = 0x7701;	/* ADD #1,R7 */
		flash(routine)[length] = 0x000b;	/* RTS; NOP */
		flash(routine)[length + 1] = 0x0009;
#ifdef DRC_SH2
		if (cps3.cfg.use_drc)
			sh2_drc_flush_all();
#endif
		memset(msh2.r, 0, sizeof(msh2.r));
		msh2.r[1] = 0x74100009 ^	/* ADD #16,R4; NOP */
			cps3_crypt_mask(routine, g->key1, g->key2);
		msh2.r[2] = msh2.r[3] = routine;
		msh2.pc = at;
		msh2.sr = 0xf0;
		for (left = 1000; left > 0; )	/* the write ends a run */
			left -= sh2_execute(&msh2, left);
		CHECK(msh2.r[4] == 16u + (k & 1) && msh2.r[5] == 1);
		CHECK(msh2.r[7] == (k & 1 ? 2u : 1u) * (length - 2) && msh2.pc == at + 12);
	}
}

/* Each pass of a loop counts, even if its DT looks like the BF behind it when
   it is read as data: with these keys it does at 0xc0000010. */
static void test_counting_loop(const cps3_game_t *g)
{
	const uint32_t at = 0xc000000c;
	/* BF to a DT in front of it, encrypted: DT Rn */
	uint32_t dt = 0x8bfd ^ (cps3_crypt_mask(at + 4, g->key1, g->key2) & 0xffff);
	/* ADD #1,R1; NOP; DT Rn; BF to the first; BRA to itself; NOP */
	const uint32_t code[3] = { 0x71010009, dt << 16 | 0x8bfb, 0xaffe0009 };
	int n = dt >> 8 & 15, i;

	CHECK((dt & 0xf0ff) == 0x4010 && n > 1);
	for (i = 0; i < 3; i++)
		sh2_host_write32(at + 4 * i, code[i] ^
			cps3_crypt_mask(at + 4 * i, g->key1, g->key2), &msh2);
	msh2.r[1] = 0;
	msh2.r[n] = 20;
	msh2.pc = at;
	msh2.sr = 0xf0;
	sh2_execute(&msh2, 1000);
	CHECK(msh2.r[1] == 20);
}

/* Code in the cache RAM may jump to code in work RAM, and the recompiler
   links the two. Both sides change then, in any order. */
static void test_links_to_work_ram(const cps3_game_t *g)
{
	const uint32_t work = ROUTINE + 0x3000, cache = 0xc0000100;
	uint32_t from[3], to[3] = { 0 }, target[3], seed = 1, i, n, insns;

	for (n = 0; n < 1000; n++) {
		uint32_t mask, at;

		seed = seed * 1103515245 + 12345;
		i = seed >> 16 & 1;
		if (n < 4 ? n < 2 : (seed >> 17 & 3) == 0) {
			/* MOV #to,R2; BRA to itself; NOP */
			at = work + 0x40 * (n < 2 ? i = n : i);
			to[i] = seed >> 20 & 0x7f;
			sh2_host_write16(at, 0xe200 | to[i], &msh2);
			sh2_host_write16(at + 2, 0xaffe, &msh2);
			sh2_host_write16(at + 4, 0x0009, &msh2);
			continue;
		}
		if (n < 4)
			i = n - 2;
		at = cache + 0x40 * i;
		if (n < 4 || (seed >> 17 & 3) == 1) {
			/* MOV.L target,R0; JMP @R0; MOV #from,R1; NOP; target */
			from[i] = seed >> 20 & 0x7f;
			target[i] = seed >> 27 & 1;
			insns = 0xd001402b;
			mask = cps3_crypt_mask(at, g->key1, g->key2);
			sh2_host_write32(at, insns ^ mask, &msh2);
			insns = 0xe1000009 | from[i] << 16;
			mask = cps3_crypt_mask(at + 4, g->key1, g->key2);
			sh2_host_write32(at + 4, insns ^ mask, &msh2);
			sh2_host_write32(at + 8, work + 0x40 * target[i], &msh2);
			continue;
		}
		msh2.r[1] = msh2.r[2] = ~0u;
		msh2.pc = at;
		msh2.sr = 0xf0;
		sh2_execute(&msh2, 100);
		CHECK(msh2.r[1] == from[i] && msh2.r[2] == to[target[i]]);
	}
}

/* Each place where a long piece of code is entered makes one more block with
   the rest of it. A change must be noticed however many there are. */
static void test_entered_everywhere(void)
{
	static const uint16_t entries[] = { 1, 64, 127, 128, 129, 255, 256, 257, 300 };
	const uint32_t at = ROUTINE + 0x4000;
	uint32_t i, k, n;

	for (k = 0; k < sizeof(entries) / sizeof(entries[0]); k++) {
		n = entries[k];
		/* n times ADD #1,R1; MOV #k,R2; BRA to itself; NOP */
		for (i = 0; i < n; i++)
			sh2_host_write16(at + 2 * i, 0x7101, &msh2);
		sh2_host_write16(at + 2 * n, 0xe200 | k, &msh2);
		sh2_host_write16(at + 2 * n + 2, 0xaffe, &msh2);
		sh2_host_write16(at + 2 * n + 4, 0x0009, &msh2);
		for (i = 0; i <= n; i++) {
			if (i == n)	/* the last instruction but two changes */
				sh2_host_write16(at + 2 * n, 0xe240 | k, &msh2);
			memset(msh2.r, 0, sizeof(msh2.r));
			msh2.pc = at + 2 * (i % n);
			msh2.sr = 0xf0;
			sh2_execute(&msh2, 1000);
			CHECK(msh2.r[1] == n - i % n);
			CHECK(msh2.r[2] == (i == n ? 0x40 | k : k));
		}
	}
}

int main(int argc, char **argv)
{
	static const cps3_game_t a = { .name = "first" }, b = { .name = "second" };
	static const cps3_rom_t simms[2] = { { "1", 0x800000, 0, CPS3_ROM_PRG },
		{ "2", 0x800000, 0, CPS3_ROM_PRG } };
	static const cps3_game_t both = { .name = "both", .roms = simms, .rom_count = 2 };
	/* the keys of 3rd Strike */
	static const cps3_game_t encrypted = { .name = "encrypted",
		.key1 = 0xa55432b4, .key2 = 0x0c129981 };
	/* 2nd Impact: data in the flash are read as they are stored */
	static const cps3_game_t as_stored = { .name = "as stored", .is_special = 1,
		.key1 = 0xa55432b4, .key2 = 0x0c129981 };
	/* no game's: see test_counting_loop() */
	static const cps3_game_t unlucky = { .name = "unlucky",
		.key1 = 0x00000425, .key2 = 0x0c129981 };
	static const char path[] = "cps3_drc_tests.seed.drc";
	static const uint16_t moves[] = {
		0xe105, 0x6113, 0x6213,	/* MOV #5,R1; MOV R1,R1; MOV R1,R2 */
		0xe007, 0x6003, 0x6403,	/* MOV #7,R0; MOV R0,R0; MOV R0,R4 */
		0xaffe, 0x0009		/* BRA to itself; NOP */
	};
	cps3_config_t cfg = { .use_drc = 1 };
	uint32_t boot[256], pcs[512], count, i;
	int cu, cs, blocks, bm, entries, em;
	FILE *f;

	(void)argc;
	(void)argv;
	CHECK(cps3_init(&a, &cfg) && cps3_finish_load());
	sh2_drc_get_stats(0, &cu, &cs, &blocks, &bm, &entries, &em);
	CHECK(bm == 5120 && em == 31232);
	for (i = 0; i < 256; i++)
		boot[i] = 0x06000000 + 4 * i;
	cps3_drc_ahead_begin(boot, 256);
	CHECK(cps3_drc_list_save(path, a.name));
	CHECK(!cps3_drc_list_save(path, b.name));
	CHECK(!cps3_drc_list_load(path, b.name, pcs, 512));
	CHECK(cps3_drc_list_seed(path, a.name, pcs, 512, 0) == 256);
	CHECK(!memcmp(boot, pcs, sizeof(boot)));

	/* A healthy list can have a different order and extra addresses. */
	for (i = 0; i < 128; i++)
		pcs[i] = boot[127 - i];
	pcs[256] = 0x06002000;
	CHECK(!cps3_drc_list_seed(path, a.name, pcs, 512, 257));
	CHECK(pcs[0] == boot[127] && pcs[256] == 0x06002000);
	/* A list from the previous game can have a valid header and a
	   correct tail appended by a later session. Check the start. */
	for (i = 18; i < 256; i++)
		pcs[i] = 0x06100000 + 4 * i;
	memcpy(pcs + 256, boot, sizeof(boot));
	CHECK(!cps3_drc_list_seed(path, a.name, pcs, 512, 64));
	CHECK(!cps3_drc_list_seed(path, b.name, pcs, 512, 512));
	CHECK(cps3_drc_list_seed(path, a.name, pcs, 512, 512) == 256);
	CHECK(!memcmp(boot, pcs, sizeof(boot)));

	/* A failed load must not write an empty or previous list, even
	   when the caller tries the current game's name. */
	cps3_exit();
	cps3_drc_blocks(&count);
	CHECK(!count && !cps3_drc_ahead_left());
	CHECK(cps3_init(&b, &cfg));
	CHECK(!cps3_drc_list_save(path, b.name));
	cps3_exit();
	CHECK(cps3_drc_list_load(path, a.name, pcs, 512) == 256);
	CHECK(!memcmp(boot, pcs, sizeof(boot)));

	/* A damaged seed cannot displace a personal list. */
	f = fopen(path, "wb");
	CHECK(f && fputs("NJDRC", f) >= 0 && !fclose(f));
	CHECK(!cps3_drc_list_seed(path, a.name, pcs, 512, 256));
	CHECK(!memcmp(boot, pcs, sizeof(boot)));
	CHECK(!remove(path));

	/* MOV Rn,Rn must keep a constant that no host register holds yet. */
	CHECK(cps3_init(&a, &cfg) && cps3_finish_load());
	memcpy(cps3.ram, moves, sizeof(moves));
	memset(msh2.r, 0xff, sizeof(msh2.r));
	msh2.pc = 0x02000000;
	sh2_execute(&msh2, 100);
	CHECK(msh2.r[1] == 5 && msh2.r[2] == 5);
	CHECK(msh2.r[0] == 7 && msh2.r[4] == 7);
	cps3_exit();

	CHECK(cps3_init(&a, &cfg) && cps3_finish_load());
	test_stack_over_code(0x06001000);	/* first: no code was in RAM yet */
	test_stack_over_code(0x06001100);	/* there was, and it is gone */
	test_overwritten_code();
	test_changed_return(NULL, ROUTINE + 0x200);
	test_changed_constant_and_target(NULL, ROUTINE + 0x400);
	test_every_word_counts();
	test_moved_routine();
	test_many_versions();
	test_changed_constants();
	test_far_constants();
	test_single_writes();
	test_remembered_constants();
	test_constants_in_slots();
	test_sr_in_slots();
	test_interrupts_in_slots();
	test_pr_in_slots();
	test_reserved_sr_bits();
	test_known_m();
	test_division_rows();
	test_products();
	test_split_addresses();
	test_product_after_byte();
	test_busy_registers();
	test_pushed_address();
	test_long_calls();
	test_waiting_loops();
	test_loops_with_dt();
	test_end_of_work_ram();
	test_edge_of_flash(0x06800000);
	test_entered_everywhere();
	test_long_lists();
	test_big_block();
	test_far_links();
	cps3_exit();
	CHECK(cps3_init(&both, &cfg) && cps3_finish_load());
	test_edge_of_flash(0x07000000);
	cps3_exit();

	CHECK(cps3_init(&as_stored, &cfg) && cps3_finish_load());
	test_constants_in_slots();
	cps3_exit();

	/* The interpreter has to run code in the cache RAM as well. */
	for (i = 0; i < 2; i++) {
		cfg.use_drc = i;
		CHECK(cps3_init(&encrypted, &cfg) && cps3_finish_load());
		test_cache_ram(&encrypted);
		test_links_to_work_ram(&encrypted);
		test_changed_return(&encrypted, 0xc0000200);
		test_changed_return(NULL, ROUTINE + 0x200);
		test_changed_constant_and_target(&encrypted, 0xc0000300);
		test_changed_constant_and_target(NULL, ROUTINE + 0x400);
		test_changed_flash(&encrypted);
		test_full_cache_ram(&encrypted);
		cps3_exit();
		CHECK(cps3_init(&unlucky, &cfg) && cps3_finish_load());
		test_counting_loop(&unlucky);
		cps3_exit();
	}
	return 0;
}
