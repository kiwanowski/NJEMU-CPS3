/* The SH-2 recompiler against the interpreter: random programs must leave
   the same registers and memory in both. They are made of what compilers and
   the CPS-3 games use (calls, stack frames, loops, delay slots), and of what
   no game does: the stack in odd places, comparisons close to products and to
   accesses to known addresses, and code in work RAM of which the program
   changes instructions and constants. The recompiler runs every other program
   once more with interrupts all the time.

   sh2_random_tests [PROGRAMS [FIRST]] [-v] [-t] [-x]
   -v  a line for each program: its number, a hash of its end state, and one
       of the PC and the cycles left at each interruption. Two versions of
       the recompiler that print the same take interrupts at the same places.
   -t  trace: the code, then the registers at each stop, which is after every
       instruction in the interpreter (I) and at labels in the recompiler
       (D). The first D line without an equal I line comes after the fault.
       Interrupts come at other times than without -t.
   -x  also what is known to differ: MAC with the S flag set, DIV1 Rn,Rn

   On the host this runs the ARM64 or the x86-64 back end. For the PSP's,
   see src/psp/psp_sh2_tests.c. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu/sh2/compiler.h"
#include "cpu/sh2/mame/sh2dasm.h"

DRC_DECLARE_SR;

SH2 sh2s[2];
static struct sh2_drc_mem drc_mem;
struct sh2_drc_mem *sh2_drc_mem = &drc_mem;
u32 sh2_host_hook_pc;
int sh2_host_hook_reg, sh2_host_split_code_data;

static int trace, known_too;    /* -t, -x */

/* ---- the machine: program ROM, work RAM, Sprite RAM and ports ---- */

#define ROM       0x06000000u
#define RAM       0x02000000u
#define SPR       0x04000000u
#define PORT      0x05000000u   /* reads and writes are recorded */
#define PORT_END  0x05000100u   /* written at the end of the program */
#define ROM_SIZE  0x20000u
#define RAM_SIZE  0x80000u      /* of both, as the recompiler expects */
#define ENTRIES   (1u << (32 - SH2_READ_SHIFT))

static u16 rom[ROM_SIZE / 2], ram[RAM_SIZE / 2], spr[RAM_SIZE / 2];
static u16 ram0[RAM_SIZE / 2], spr0[RAM_SIZE / 2];      /* at the start */
static sh2_memmap rmap8[ENTRIES], rmap16[ENTRIES], rmap32[ENTRIES];
static void *wmap8[ENTRIES], *wmap16[ENTRIES], *wmap32[ENTRIES];
static u32 port_hash, port_reads;
static u32 time_hash;           /* cycles left at ports and interruptions */
static int ended;

static u32 mix(u32 h, u32 v)
{
	h = (h ^ v) * 0x01000193u;
	return h ^ (h >> 15);
}

void sh2_host_log(int mask, const char *fmt, ...)
{
	va_list ap;

	(void)mask;
	if (!trace)
		return;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
}

static u32 rd32(const u16 *m, u32 a)
{
	return (u32)m[a / 2] << 16 | m[a / 2 + 1];
}

static void wr32(u16 *m, u32 a, u32 d)
{
	m[a / 2] = d >> 16;
	m[a / 2 + 1] = d;
}

/* as cps3.c's: tell the recompiler about writes to code */
static void ram_check(u32 a, unsigned len, SH2 *sh2)
{
	const u8 *p = sh2->p_drcblk_ram;
	u32 a1 = a & (RAM_SIZE - 1), t;

	if (p == NULL)
		return;
	t = p[a1 >> SH2_DRCBLK_RAM_SHIFT];
	if (len == 4)
		t |= p[(a1 + 2) >> SH2_DRCBLK_RAM_SHIFT];
	if (t & 0x7f)
		sh2_drc_wcheck_ram(a & ~1, len, sh2);
}

static void REGPARM(3) ram_w8(u32 a, u32 d, SH2 *sh2)
{
	((u8 *)ram)[MEM_BE2(a & (RAM_SIZE - 1))] = d;
	ram_check(a, 2, sh2);
}

static void REGPARM(3) ram_w16(u32 a, u32 d, SH2 *sh2)
{
	ram[(a & (RAM_SIZE - 1)) / 2] = d;
	ram_check(a, 2, sh2);
}

static void REGPARM(3) ram_w32(u32 a, u32 d, SH2 *sh2)
{
	wr32(ram, a & (RAM_SIZE - 4), d);
	ram_check(a, 4, sh2);
}

static int is_spr(u32 a)
{
	return (a & 0x07f80000) == SPR;
}

static void port_access(const char *what, u32 a, u32 d, int size, SH2 *sh2)
{
	DRC_SAVE_SR(sh2);
	time_hash = mix(time_hash, sh2_cycles_left(sh2));
	port_hash = mix(mix(mix(port_hash, a), d), size);
	if (trace)
		printf("  %s%d %08x %x, %d cycles left\n", what, size * 8, (unsigned)a,
			(unsigned)d, sh2_cycles_left(sh2));
}

static u32 port_read(u32 a, int size, SH2 *sh2)
{
	port_access("read", a, port_reads, size, sh2);
	return mix(a, port_reads++);
}

static void port_write(u32 a, u32 d, int size, SH2 *sh2)
{
	port_access("write", a, d, size, sh2);
	if ((a & 0x07ffffff) == PORT_END) {
		ended = 1;
		sh2_end_run(sh2, 0);
		DRC_RESTORE_SR(sh2);
	}
}

static u32 REGPARM(2) io_r8(u32 a, SH2 *sh2)
{
	return is_spr(a) ? (s8)((u8 *)spr)[MEM_BE2(a & (RAM_SIZE - 1))] : (s8)port_read(a, 1, sh2);
}

static u32 REGPARM(2) io_r16(u32 a, SH2 *sh2)
{
	return is_spr(a) ? (s16)spr[(a & (RAM_SIZE - 1)) / 2] : (s16)port_read(a, 2, sh2);
}

static u32 REGPARM(2) io_r32(u32 a, SH2 *sh2)
{
	return is_spr(a) ? rd32(spr, a & (RAM_SIZE - 4)) : port_read(a, 4, sh2);
}

static void REGPARM(3) io_w8(u32 a, u32 d, SH2 *sh2)
{
	if (is_spr(a))
		((u8 *)spr)[MEM_BE2(a & (RAM_SIZE - 1))] = d;
	else
		port_write(a, d & 0xff, 1, sh2);
}

static void REGPARM(3) io_w16(u32 a, u32 d, SH2 *sh2)
{
	if (is_spr(a))
		spr[(a & (RAM_SIZE - 1)) / 2] = d;
	else
		port_write(a, d & 0xffff, 2, sh2);
}

static void REGPARM(3) io_w32(u32 a, u32 d, SH2 *sh2)
{
	if (is_spr(a))
		wr32(spr, a & (RAM_SIZE - 4), d);
	else
		port_write(a, d, 4, sh2);
}

static void REGPARM(3) ignore_w(u32 a, u32 d, SH2 *sh2)
{
	(void)a; (void)d; (void)sh2;
}

static void map_mem(u32 i, void *mem, u32 mask)
{
	rmap8[i].addr = rmap16[i].addr = rmap32[i].addr = MAP_MEMORY(mem);
	rmap8[i].mask = mask;
	rmap16[i].mask = mask & ~1;
	rmap32[i].mask = mask & ~3;
	wmap8[i] = wmap16[i] = wmap32[i] = (void *)ignore_w;
}

static void map_all(SH2 *sh2)
{
	u32 i;

	for (i = 0; i < ENTRIES; i++) {
		switch (((i << SH2_READ_SHIFT) >> 25) & 3) {
		case 1:
			map_mem(i, ram, RAM_SIZE - 1);
			wmap8[i] = (void *)ram_w8;
			wmap16[i] = (void *)ram_w16;
			wmap32[i] = (void *)ram_w32;
			break;
		case 2:
			rmap8[i].addr = MAP_HANDLER(io_r8);
			rmap16[i].addr = MAP_HANDLER(io_r16);
			rmap32[i].addr = MAP_HANDLER(io_r32);
			wmap8[i] = (void *)io_w8;
			wmap16[i] = (void *)io_w16;
			wmap32[i] = (void *)io_w32;
			break;
		default:
			map_mem(i, rom, ROM_SIZE - 1);
			break;
		}
	}
	sh2->read8_map = rmap8;
	sh2->read16_map = rmap16;
	sh2->read32_map = rmap32;
	sh2->write8_tab = (const void **)wmap8;
	sh2->write16_tab = (const void **)wmap16;
	sh2->write32_tab = (const void **)wmap32;
	sh2->p_sdram = ram;
	sh2->p_rom = rom;
	sh2->p_dram = spr;
	sh2_drc_mem_setup(sh2);
}

u32 REGPARM(2) sh2_host_read8(u32 a, SH2 *sh2)
{
	const sh2_memmap *m = &rmap8[a >> SH2_READ_SHIFT];

	if (map_flag_set(m->addr))
		return io_r8(a, sh2);
	return *(s8 *)((m->addr << 1) + MEM_BE2(a & m->mask));
}

u32 REGPARM(2) sh2_host_read16(u32 a, SH2 *sh2)
{
	const sh2_memmap *m = &rmap16[a >> SH2_READ_SHIFT];

	if (map_flag_set(m->addr))
		return io_r16(a, sh2);
	return *(s16 *)((m->addr << 1) + (a & m->mask));
}

u32 REGPARM(2) sh2_host_read32(u32 a, SH2 *sh2)
{
	const sh2_memmap *m = &rmap32[a >> SH2_READ_SHIFT];

	if (map_flag_set(m->addr))
		return io_r32(a, sh2);
	return rd32((u16 *)(m->addr << 1), a & m->mask);
}

#define WRITE(map) ((void REGPARM(3) (*)(u32, u32, SH2 *))map[a >> SH2_WRITE_SHIFT])(a, d, sh2)
void REGPARM(3) sh2_host_write8(u32 a, u32 d, SH2 *sh2) { WRITE(wmap8); }
void REGPARM(3) sh2_host_write16(u32 a, u32 d, SH2 *sh2) { WRITE(wmap16); }
void REGPARM(3) sh2_host_write32(u32 a, u32 d, SH2 *sh2) { WRITE(wmap32); }
u32 REGPARM(2) sh2_host_fetch16(u32 a, SH2 *sh2) { return sh2_host_read16(a, sh2); }
void REGPARM(2) sh2_host_pc_hook(SH2 *sh2, u32 reg) { (void)sh2; (void)reg; }
u32 REGPARM(3) sh2_host_poll_memory8(u32 a, u32 d, SH2 *sh2) { (void)a; (void)sh2; return d; }
u32 REGPARM(3) sh2_host_poll_memory16(u32 a, u32 d, SH2 *sh2) { (void)a; (void)sh2; return d; }
u32 REGPARM(3) sh2_host_poll_memory32(u32 a, u32 d, SH2 *sh2) { (void)a; (void)sh2; return d; }

void *sh2_host_get_mem_ptr(u32 a, u32 *mask, SH2 *sh2)
{
	(void)sh2;
	switch ((a >> 25) & 0x63) {
	case 1: *mask = RAM_SIZE - 1; return ram;
	case 3: *mask = ROM_SIZE - 1; return rom;
	default: return (void *)-1;
	}
}

int sh2_host_mem_is_rom(u32 a, SH2 *sh2)
{
	(void)sh2;
	return ((a >> 25) & 0x63) == 3;
}

/* ---- the programs ----
   R0-R7 data, R8 points to work RAM, R9 to Sprite RAM, R10 to the ports, R11
   to ROM, R12 counts loops, R13 keeps R15, R14 is a frame pointer; GBR points
   to work RAM. A subroutine calls only later ones. */

#define RAM_DATA   0x18000u     /* R8, which moves by less than 0x8000 */
#define RAM_COUNT  0x3f000u     /* the interrupts taken */
#define RAM_CODE   0x02000u     /* subroutines in work RAM */
#define RAM_CODE2  0x50000u
#define ROM_DATA   0x18000u
#define FUNCS      8

static u32 rnd_state;
static u16 *out;                /* where code goes */
static u32 out_base, pc;        /* its address, and the one of the next insn */
static struct { u32 pc, val; int data; } lits[80];
static int lit_count;
static int loc;                 /* longwords on the stack that may be used */
static int irqs, in_ram, func_no;
static u32 func_addr[FUNCS], func_end[FUNCS], main_addr, main_end;
static u32 patch_addr[2], const_addr[2], stack_top;

static u32 rnd(u32 n)
{
	rnd_state ^= rnd_state << 13;
	rnd_state ^= rnd_state >> 17;
	rnd_state ^= rnd_state << 5;
	return (u32)(((u64)rnd_state * n) >> 32);
}

static u16 *at_pc(u32 a)
{
	return &out[(a - out_base) / 2];
}

static void op(u32 insn)
{
	*at_pc(pc) = insn;
	pc += 2;
}

#define NM(insn, n, m)  op((insn) | (n) << 8 | (m) << 4)
#define DATA            rnd(8)

static void lit(int n, u32 val)                 /* MOV.L val,Rn */
{
	lits[lit_count].pc = pc;
	lits[lit_count].data = 0;
	lits[lit_count++].val = val;
	op(0xd000 | n << 8);
}

static void lit_data(int n, u32 val)            /* one that may have any value */
{
	lit(n, val);
	lits[lit_count - 1].data = 1;
}

static void lits_out(void)
{
	int i;

	if (pc & 2)
		op(0x0009);
	for (i = 0; i < lit_count; i++) {
		u32 disp = (pc - ((lits[i].pc + 4) & ~3u)) / 4;

		if (disp > 255) {
			fprintf(stderr, "literal out of reach\n");
			exit(2);
		}
		*at_pc(lits[i].pc) |= disp;
		if (in_ram && lits[i].data && (!const_addr[in_ram - 1] || rnd(2)))
			const_addr[in_ram - 1] = pc;    /* this one will be changed */
		op(lits[i].val >> 16);
		op(lits[i].val & 0xffff);
	}
	lit_count = 0;
}

/* one instruction without memory access or branch */
static void gen_alu(void)
{
	static const u16 nm[] = {
		0x300c, 0x300e, 0x300f, 0x3008, 0x300a, 0x300b, 0x2009, 0x200b, 0x200a, 0x2008,
		0x3000, 0x3002, 0x3003, 0x3006, 0x3007, 0x200c, 0x2007, 0x3004, 0x200d, 0x6003,
		0x6003, 0x6003, 0x6007, 0x6008, 0x6009, 0x600a, 0x600b, 0x600c, 0x600d, 0x600e,
		0x600f, 0x0007, 0x200f, 0x200e, 0x300d, 0x3005 };
	static const u16 n1[] = {
		0x4004, 0x4005, 0x4024, 0x4025, 0x4020, 0x4021, 0x4000, 0x4001, 0x4008, 0x4009,
		0x4018, 0x4019, 0x4028, 0x4029, 0x4011, 0x4015, 0x4010, 0x0029, 0x0029, 0x000a,
		0x001a, 0x002a, 0x400a, 0x401a, 0x0012, 0x0022, 0x0002 };
	static const u16 n0[] = { 0x0008, 0x0018, 0x0028, 0x0019, 0x0009 };
	static const u16 i8[] = { 0x8800, 0xc800, 0xc900, 0xca00, 0xcb00 };

	switch (rnd(8)) {
	default: {
		int o = nm[rnd(ARRAY_SIZE(nm))], a = DATA, b = DATA;

		if (o == 0x3004 && a == b && !known_too)                /* DIV1 Rn,Rn */
			op(0x0009);
		else
			NM(o, a, b);
		break;
	}
	case 0: case 1: op(n1[rnd(ARRAY_SIZE(n1))] | DATA << 8); break;
	case 2: op(n0[rnd(ARRAY_SIZE(n0))]); break;
	case 3: op((rnd(2) ? 0x7000 : 0xe000) | DATA << 8 | rnd(256)); break;
	case 4: op(i8[rnd(ARRAY_SIZE(i8))] | rnd(256)); break;
	}
}

/* a 16-bit multiplication as compilers write it */
static void gen_mul(void)
{
	int n = DATA, m = DATA;

	NM(0x600c | rnd(4), n, DATA);                                /* EXTU.B ... EXTS.W */
	if (rnd(2))
		NM(0x600c | rnd(4), m, DATA);
	NM(0x200e | rnd(2), n, m);                                   /* MULU.W, MULS.W */
	op(0x001a | DATA << 8);                                      /* STS MACL,Rn */
}

/* 32 / 16 or 64 / 32 bits, which the recompiler does with a division */
static void gen_div(void)
{
	int n = DATA, m = (n + 1 + rnd(3)) & 7, low = (n + 4 + rnd(4)) & 7, wide = rnd(2), i;

	if (wide && rnd(4))
		op(0xe000 | n << 8);                                 /* MOV #0,Rn */
	else if (!wide && rnd(4))
		op(0x4028 | m << 8);                                 /* SHLL16 Rm */
	if (rnd(4) == 0) {                                           /* the limits */
		lit(m, rnd(2) << 31);
		if (rnd(2)) {
			lit(n, 1u << 31);
			op(0xe000 | low << 8);
		}
	}
	if (rnd(2))
		op(0x0019);                                          /* DIV0U */
	else
		NM(0x2007, n, m);                                    /* DIV0S Rm,Rn */
	for (i = 0; i < (wide ? 32 : 16); i++) {
		if (wide)
			op(0x4024 | low << 8);                       /* ROTCL Rl */
		NM(0x3004, n, m);                                    /* DIV1 Rm,Rn */
	}
	op(0x4024 | (wide ? low : n) << 8);
}

/* one access to the top of the stack */
static void gen_stack(void)
{
	int d = rnd(loc < 16 ? loc : 16);

	if (loc == 0) {
		gen_alu();
		return;
	}
	switch (rnd(8)) {
	case 0: case 1: op(0x1f00 | DATA << 4 | d); break;           /* MOV.L Rm,@(d,R15) */
	case 2: case 3: op(0x50f0 | DATA << 8 | d); break;           /* MOV.L @(d,R15),Rn */
	case 4: op(0x2f00 | DATA << 4 | rnd(3)); break;              /* MOV.x Rm,@R15 */
	case 5: op(0x60f0 | DATA << 8 | rnd(3)); break;              /* MOV.x @R15,Rn */
	case 6: d = rnd(loc < 4 ? loc * 4 : 16);                     /* MOV.x R0,@(d,R15) */
		op(rnd(2) ? 0x80f0 | d : 0x81f0 | d / 2); break;
	case 7: d = rnd(loc < 4 ? loc * 4 : 16);                     /* MOV.x @(d,R15),R0 */
		op(rnd(2) ? 0x84f0 | d : 0x85f0 | d / 2); break;
	}
}

/* a register is copied and loaded from the stack; then the copy is used */
static void gen_copy(void)
{
	int n = DATA, m = DATA;

	NM(0x6003, m, n);                                            /* MOV Rn,Rm */
	if (loc)
		op(0x50f0 | n << 8 | rnd(loc < 16 ? loc : 16));      /* MOV.L @(d,R15),Rn */
	gen_stack();
	NM(0x300c, DATA, m);                                         /* ADD Rm,Rn */
}

/* one access to other memory that leaves the address register alone */
static void gen_mem(void)
{
	int p = 8 + rnd(4);

	switch (rnd(p == 11 ? 3 : 8)) {
	case 0: NM(0x6000 | rnd(3), DATA, p); break;
	case 1: NM(0x5000 | rnd(16), DATA, p); break;
	case 2: op((0x8400 | rnd(2) << 8 | p << 4) | rnd(16)); break;
	case 3: case 4: NM(0x2000 | rnd(3), p, DATA); break;
	case 5: case 6: NM(0x1000 | rnd(16), p, DATA); break;
	case 7: op((0x8000 | rnd(2) << 8 | p << 4) | rnd(16)); break;
	}
}

/* a constant, or where one would be. In a delay slot that depends on where
   the branch goes */
static void gen_const(void)
{
	switch (rnd(3)) {
	case 0: op(0x9000 | DATA << 8 | rnd(16)); break;             /* MOV.W @(d,PC),Rn */
	case 1: op(0xd000 | DATA << 8 | rnd(16)); break;             /* MOV.L @(d,PC),Rn */
	case 2: op(0xc700 | rnd(16)); break;                         /* MOVA @(d,PC),R0 */
	}
}

static void gen_slot(void)
{
	switch (rnd(5)) {
	case 0: gen_stack(); break;
	case 1: gen_mem(); break;
	case 2: gen_const(); break;
	default: gen_alu(); break;
	}
}

/* one or more accesses; the address registers stay multiples of 4 */
static void gen_mem_seq(void)
{
	int p = rnd(2) ? 8 : 9, i, n = rnd(2);

	switch (rnd(11)) {
	case 0: NM(0x6006, DATA, rnd(3) ? p : 11); break;            /* MOV.L @Rm+,Rn */
	case 1: NM(0x2006, p, DATA); break;                          /* MOV.L Rm,@-Rn */
	case 2:                                                      /* MOV.x @Rm+,Rn */
		for (i = 0; i < 4 >> n; i++)
			NM(0x6004 | n, DATA, p);
		break;
	case 3:                                                      /* MOV.x Rm,@-Rn */
		for (i = 0; i < 4 >> n; i++)
			NM(0x2004 | n, p, DATA);
		break;
	case 4:                                                      /* @(R0,Rn) */
		op(0xe000 | rnd(32) * 4);
		if (n)
			NM(0x0004 | rnd(3), p, DATA);
		else
			NM(0x000c | rnd(3), 1 + rnd(7), 8 + rnd(4));
		break;
	case 5: op(0xc000 | rnd(3) << 8 | n << 10 | rnd(64)); break; /* @(d,GBR) */
	case 6:                                                      /* #imm,@(R0,GBR) */
		op(0xe000 | rnd(128));
		op(0xcc00 | rnd(4) << 8 | rnd(256));
		break;
	case 7: op(0x401b | p << 8); break;                          /* TAS.B */
	case 8:                                                      /* MAC.L, MAC.W */
		p = rnd(2) ? 8 : 11;
		NM(n ? 0x400f : 0x000f, 8, p);
		if (n)
			NM(0x400f, 8, p);
		break;
	case 9: op(0x9000 | DATA << 8 | rnd(8)); break;              /* MOV.W @(d,PC),Rn */
	case 10: op(0xc700 | rnd(16)); break;                        /* MOVA */
	}
}

/* what the recompiler can do with few instructions of the host: a comparison,
   an access to addresses that it knows, and T; two accesses to an address in
   two parts, which may both be odd; or a product that is needed at once, and
   then nothing for a while */
static void gen_known(void)
{
	static const u16 set_t[] = { 0x3000, 0x3002, 0x3003, 0x3006, 0x3007, 0x2008, 0x200c, 0x300f };
	static const u16 access[] = {
		0x000f, 0x000f, 0x400f, 0x400f,                      /* MAC.L, MAC.W */
		0x6000, 0x6001, 0x6002, 0x6004, 0x6005, 0x6006, 0x2000, 0x2001, 0x2002, 0x2004,
		0x2005, 0x2006 };
	/* MUL.L, MULU.W, MULS.W, DMULU.L, DMULS.L */
	static const u16 mul[] = { 0x0007, 0x200e, 0x200f, 0x3005, 0x300d };
	int n = DATA, m = DATA, i;
	u16 set;

	if (rnd(3) == 0) {
		int size = rnd(3), odd = rnd(8);

		n = 1 + rnd(7);
		lit(n, RAM + RAM_DATA + 4 * rnd(64) + (rnd(4) >> size << size) - odd);
		op(0xe000 | odd);                                    /* MOV #odd,R0 */
		NM(0x000c | size, 1 + (n + rnd(6)) % 7, n);          /* MOV.x @(R0,Rn),Rm */
		if (rnd(2))
			NM(0x000c | size, DATA, n);
		else
			NM(0x0004 | size, n, DATA);                  /* MOV.x Rm,@(R0,Rn) */
		return;
	}
	if (rnd(2)) {
		lit(n, RAM + RAM_DATA + 4 * rnd(64));
		lit(m, (rnd(2) ? RAM + RAM_DATA : ROM + ROM_DATA) + 4 * rnd(64));
		set = set_t[rnd(ARRAY_SIZE(set_t))];
		do
			i = DATA;
		while (set == 0x300f && (i == n || i == m));         /* ADDV changes it */
		NM(set, i, DATA);
		NM(access[rnd(ARRAY_SIZE(access))], n, m);
		op(0x0029 | DATA << 8);                              /* MOVT Rn */
		return;
	}
	NM(mul[rnd(ARRAY_SIZE(mul))], n, m);
	op(0x000a | rnd(2) << 4 | m << 8);                           /* STS MACH/MACL,Rm */
	if (rnd(2))
		op(0x0009);
	NM(0x200c, n, m);                                            /* CMP/STR Rm,Rn */
	for (i = rnd(24); i > 0; i--)
		op(0x0009);
}

static void gen_items(int count, int depth, int in_loop);

/* something on the stack, for a while */
static void gen_push(int depth, int in_loop)
{
	static const u16 regs[][2] = { /* STS.L/STC.L x,@-R15; LDS.L/LDC.L @R15+,x */
		{ 0x4f02, 0x4f06 }, { 0x4f12, 0x4f16 }, { 0x4f22, 0x4f26 }, { 0x4f13, 0x4f17 },
		{ 0x4f23, 0x4f27 }, { 0x4f03, 0x4f07 } };
	int i, n = 1 + rnd(rnd(4) ? 4 : 8), k = rnd(ARRAY_SIZE(regs)), was = loc;

	switch (rnd(4)) {
	case 0: case 1:
		for (i = 0; i < n; i++)
			op(0x2f06 | (rnd(12) ? DATA : 15) << 4);
		break;
	case 2:
		op(0x7f00 | (-4 * n & 0xff));
		for (i = 0; i < n; i++)
			op(0x1f00 | DATA << 4 | i);
		break;
	case 3:
		op(regs[k][0]);
		loc = 0;
		gen_items(rnd(3), depth, in_loop);
		loc = was;
		op(regs[k][1]);
		return;
	}
	loc += n;
	gen_items(1 + rnd(5), depth, in_loop);
	loc = was;
	if (rnd(2))
		op(0x7f00 | 4 * n);
	else
		for (i = 0; i < n; i++)
			op(0x60f6 | DATA << 8);
}

/* the stack somewhere else: other memory, the ends of the part of work RAM
   that is accessed in line, a mirror, not a multiple of 4 */
static void gen_other_stack(void)
{
	static const u32 at[] = { RAM + 0x7f000, SPR + 0x1000, RAM + 0x20001000, RAM + 0x40000,
		RAM + 0x40010, RAM + 0x3fff8, RAM, RAM + 8, RAM + 0x80000, ROM + ROM_DATA,
		RAM + 0x3a002, RAM + 4 };
	int i, n, k = rnd(irqs ? 3 : ARRAY_SIZE(at)), was = loc;

	op(0x6df3);                                                  /* MOV R15,R13 */
	if (rnd(2))
		gen_alu();
	lit(15, at[k]);
	loc = 0;
	for (i = rnd(4) + 1; i > 0; i--) {
		switch (k) {
		case 6: case 9:                                      /* no pushes there */
			if (rnd(2)) {
				op(0x60f6 | DATA << 8);
				break;
			}
			n = rnd(4);                                  /* above a new frame */
			op(0x7f00 | (-4 * n & 0xff));
			op(0x50f0 | DATA << 8 | (n + rnd(12)));
			op(0x7f00 | 4 * n);
			break;
		case 10:                                             /* no longwords */
			op(rnd(2) ? 0x81f0 | rnd(16) : 0x85f0 | rnd(16));
			op(rnd(2) ? 0x2f01 | DATA << 4 : 0x60f1 | DATA << 8);
			break;
		case 7: case 8:
			op(0x2f06 | DATA << 4);
			gen_alu();
			op(0x60f6 | DATA << 8);
			break;
		default:
			gen_push(9, 1);
			break;
		}
		if (rnd(3) == 0) {                                   /* a label */
			op(0x8900 | rnd(2) << 9);
			gen_alu();
		}
	}
	op(0x6fd3);                                                  /* MOV R13,R15 */
	loc = was;
}

static void gen_call(int to)
{
	int r = 1 + rnd(7), disp = func_addr[to] - pc - 4;

	switch (rnd(3)) {
	case 0:
		if (disp >= -4096 && disp < 4096) {
			op(0xb000 | ((disp / 2) & 0xfff));           /* BSR */
			break;
		} /* fall through */
	case 1:
		lit(r, func_addr[to]);
		op(0x400b | r << 8);                                 /* JSR @Rn */
		break;
	case 2:
		lit(r, disp - 2);
		op(0x0003 | r << 8);                                 /* BSRF Rn */
		break;
	}
	gen_slot();
}

/* what is never run. The recompiler translates it if a branch seems to lead
   there, as one to itself does */
static void gen_data(int count)
{
	/* BRA, BT/S, BF/S */
	static const u16 to_itself[] = { 0xaffe, 0x8dfe, 0x8ffe };
	/* BRA, BSR, BT, BRAF, JMP, RTS, RTE, TRAPA, undefined */
	static const u16 not_in_slot[] = {
		0xa000, 0xb000, 0x8900, 0x0023, 0x402b, 0x000b, 0x002b, 0xc321, 0xffff };

	if (count >= 2 && rnd(4) == 0) {
		op(to_itself[rnd(ARRAY_SIZE(to_itself))]);
		op(not_in_slot[rnd(ARRAY_SIZE(not_in_slot))]);
		count -= 2;
	}
	while (count-- > 0)
		op(rnd(0x10000));
}

/* a jump over something */
static void gen_skip(int depth, int in_loop)
{
	u32 at;
	int i, n = rnd(8), r = DATA;
	int sr = (n == 2 || n == 3 || n == 5) && rnd(6) == 0;        /* LDC Rn,SR in the slot */

	if (rnd(2))
		gen_alu();
	if (sr)
		op(0xe000 | r << 8 | (rnd(4) & (known_too ? 3 : 1))); /* T and S */
	at = pc;
	if (n >= 5) {
		i = rnd(4);
		if (n == 5) {
			op(0xa000 | i);                              /* BRA */
			if (sr)
				op(0x400e | r << 8);
			else
				gen_slot();
		} else if (n == 6) {
			op(0xe000 | r << 8 | 2 * i);
			op(0x0023 | r << 8);                         /* BRAF Rn */
			gen_slot();
		} else {
			op(0xc700);                                  /* MOVA; JMP @R0 */
			op(0x402b);
			gen_slot();
			i = ((pc + 2 * i + 3) & ~3u) - pc;
			*at_pc(at) |= (pc + i - ((at + 4) & ~3u)) / 4;
			i /= 2;
		}
		gen_data(i);
		return;
	}
	op(0x8900 | (n & 3) << 9);                                   /* BT, BF, BT/S, BF/S */
	if (sr)
		op(0x400e | r << 8);
	else if (n & 2)
		gen_slot();
	gen_items(1 + rnd(4), depth + 1, in_loop);
	if (pc == at + 2)
		op(0x0009);
	if (pc - at - 4 > 2 * 127)
		*at_pc(at) = 0x0009;
	else
		*at_pc(at) |= (pc - at - 4) / 2;
}

/* loops that do nothing but count, which the recompiler skips through, and
   some that only look like that: another T ends them, or an earlier one */
static void gen_count(void)
{
	static const u16 set_t[] = { 0x4c15, 0x4c11, 0x2cc8 };       /* CMP/PL, CMP/PZ, TST R12 */
	static const u16 back[] = { 0x8b00, 0x8f00, 0x8900, 0x8d00 }; /* BF, BF/S, BT, BT/S */
	int k = rnd(12), n = k & 3;
	u32 at, out = 0;

	op(0xec00 | (1 + rnd(rnd(2) ? 3 : 100)));
	if (rnd(2))
		op(rnd(2) ? 0x0008 : 0x0018);                        /* CLRT, SETT */
	at = pc;
	if (rnd(3) == 0)
		op(rnd(2) ? 0x0009 : 0xe000 | DATA << 8 | rnd(256));
	if (k < 8) {
		if (n & 1 && rnd(2)) {                               /* DT in the delay slot */
			op(back[n] | (((int)(at - pc) - 4) / 2 & 0xff));
			op(0x4c10);
			return;
		}
		op(0x4c10);
		if (k >= 6)
			op(set_t[rnd(3)]);
		else if (k == 4)
			op(set_t[1 + rnd(2)]);
		op(back[n] | (((int)(at - pc) - 4) / 2 & 0xff));
	} else {                                                     /* BRA back, BT or BF out */
		if (n & 1)
			op(0x4c10);
		out = pc;
		op(0x8900 | (n & 2) << 8);
		if (!(n & 1))
			op(0x4c10);
		op(0xa000 | (((int)(at - pc) - 4) / 2 & 0xfff));
	}
	if (k >= 8 || n & 1)
		op(rnd(2) ? 0x0009 : 0xe000 | DATA << 8 | rnd(256));
	if (out)
		*at_pc(out) |= (pc - out - 4) / 2;
}

static void gen_loop(int depth)
{
	u32 at;
	int i, n = rnd(2);

	op(0xec00 | (1 + rnd(4)));
	at = pc;
	gen_items(rnd(5), depth + 1, 1);
	op(0x4c10);                                                  /* DT R12 */
	i = ((int)(at - pc) - 4) / 2;
	op(i < -128 ? 0x0009 : (n ? 0x8f00 : 0x8b00) | (i & 0xff));  /* BF/S, BF */
	if (n)
		gen_slot();
}

static void gen_items(int count, int depth, int in_loop)
{
	int i, n;

	while (count-- > 0) {
		if (lit_count && (pc - lits[0].pc > 500 || lit_count > 60)) {
			u32 at = pc;

			op(0xa000);
			op(0x0009);
			lits_out();
			*at_pc(at) |= (pc - at - 4) / 2;
		}
		switch (rnd(depth > 2 ? 13 : 18)) {
		case 0: case 1: case 2: gen_alu(); break;
		case 3: rnd(3) ? gen_alu() : gen_known(); break;
		case 4: gen_stack(); break;
		case 5: gen_copy(); break;
		case 6: gen_mem(); break;
		case 7: gen_mem_seq(); break;
		case 8:
			if (depth < 9)
				gen_push(depth + 1, in_loop);
			break;
		case 9: lit_data(DATA, mix(rnd_state, 1)); break;
		case 10:
			n = DATA;
			if (rnd(4) == 0) {                           /* LDS Rn,PR */
				op(0x402a | n << 8);
			} else if (rnd(4) == 0) {                    /* STC VBR,Rn; LDC Rn,VBR */
				op(0x0022 | n << 8);
				op(0x402e | n << 8);
			} else {                                     /* LDC Rn,SR: T and S */
				op(0xe000 | n << 8 | (rnd(4) & (known_too ? 3 : 1)));
				op(0x400e | n << 8);
			}
			break;
		case 11:                                             /* the same place, two ways */
			if (!loc)
				break;
			n = rnd(loc < 16 ? loc : 16);
			op(0x6ef3);
			for (i = 0; i < 4; i++) {
				static const u16 ways[] = { 0x1f00, 0x1e00, 0x50f0, 0x50e0 };
				int w = rnd(4);

				op(ways[w] | DATA << (w < 2 ? 4 : 8) | n);
			}
			break;
		case 12: gen_mul(); break;
		case 13: case 14: gen_skip(depth, in_loop); break;
		case 15:
			if (!in_loop && rnd(3) == 0)
				gen_count();
			else if (!in_loop)
				gen_loop(depth);
			break;
		case 16:
			n = func_no + 1;
			if (!in_loop && n < FUNCS && rnd(2))
				gen_call(n + rnd(FUNCS - n));
			else
				op(0xc300 | 33);                     /* TRAPA */
			break;
		case 17:
			n = rnd(8);
			if (n < 2) {
				gen_div();
				gen_stack();
			} else if (n < 5)
				gen_other_stack();
			break;
		}
	}
}

static void gen_func(int no, u16 *mem, u32 base, u32 at)
{
	int i, n = rnd(5), first = 12 + rnd(3);

	out = mem;
	out_base = base;
	pc = at;
	func_no = no;
	func_addr[no] = at;
	for (i = 0; i < 3; i++)
		op(0x2f06 | (12 + (first + i) % 3) << 4);
	op(0x4f22);
	if (in_ram) {                   /* two instructions that will be changed */
		if (pc & 2)
			op(0x0009);
		patch_addr[in_ram - 1] = pc;
		op(0x7105);
		op(0x7206);
		const_addr[in_ram - 1] = 0;
		lit_data(DATA, mix(rnd_state, 2));
	}
	if (n) {
		op(0x7f00 | (-4 * n & 0xff));
		for (i = 0; i < n; i++)
			op(0x1f00 | DATA << 4 | i);
	}
	loc = n;
	gen_items(4 + rnd(14), 0, 0);
	loc = 0;
	if (n)
		op(0x7f00 | 4 * n);
	op(0x4f26);
	for (i = 2; i > 0; i--)
		op(0x60f6 | (12 + (first + i) % 3) << 8);
	if (rnd(2)) {                   /* the last one in RTS's delay slot */
		op(0x000b);
		op(0x60f6 | (12 + first % 3) << 8);
	} else {
		op(0x60f6 | (12 + first % 3) << 8);
		op(0x000b);
		if (rnd(3))
			gen_alu();
		else
			gen_const();
	}
	lits_out();
	func_end[no] = pc;
}

/* the same memory, perhaps past the cache or through address bits that are
   not decoded */
static u32 mirrored(u32 a)
{
	static const u32 bits[] = { 0, 0, 0x20000000, 0x18000000 };

	return a | bits[rnd(ARRAY_SIZE(bits))];
}

/* a subroutine in work RAM that was changed */
static void gen_call_changed(int i)
{
	lit(3, mirrored(func_addr[FUNCS - 1 - i]));
	op(0x430b);                                                  /* JSR @R3 */
	gen_alu();
}

/* two of every four programs have code in work RAM and change it; every
   fifth has its stack in the upper half, where it is not accessed in line */
static void gen_program(u32 seed)
{
	static const u32 changes[] = { 0x71077208, 0x31ec7233, 0x212a622b };
	static const u8 left[] = { 0, 1, 2, 6, 7 };     /* by the subroutines */
	u32 loop, at = ROM + 0x400;
	int i, n, ram_code = seed % 4 >= 2;

	rnd_state = mix(seed + 1, 0x9e3779b9) | 1;
	for (i = 0; i < 8; i++)
		rnd(2);
	irqs = seed & 1;
	stack_top = RAM + (seed % 5 == 4 ? 0x70000 : 0x30000);
	lit_count = 0;

	/* the last ones first: the addresses are known then */
	for (i = FUNCS - 1; i >= 0; i--) {
		in_ram = ram_code && i >= FUNCS - 2 ? FUNCS - i : 0;
		if (in_ram) {
			gen_func(i, ram0, RAM, RAM + (in_ram == 1 ? RAM_CODE : RAM_CODE2));
		} else {
			gen_func(i, rom, ROM, at);
			at = pc;
		}
	}
	in_ram = 0;

	/* the interrupt counts; TRAPA returns; the others end the program */
	out = rom;
	out_base = ROM;
	pc = ROM + 0x200;
	op(0x2f06);
	op(0x2f16);
	lit(0, RAM + RAM_COUNT);
	op(0x6102);
	op(0x7101);
	op(0x2012);
	op(0x4100);
	op(0x61f6);
	op(0x60f6);
	op(0x002b);
	op(0x0009);
	lits_out();
	pc = ROM + 0x240;
	op(0x002b);
	op(0x4204);
	pc = ROM + 0x250;
	lit(12, PORT_END);
	op(0x2c02);
	op(0xaffe);
	op(0x0009);
	lits_out();
	for (i = 0; i < 0x80; i++)
		wr32(rom, 4 * i, ROM + 0x250);
	wr32(rom, 4 * 33, ROM + 0x240);
	wr32(rom, 4 * 72, ROM + 0x200);

	/* main */
	pc = at;
	for (i = 0; i < 8; i++)
		lit(i, rnd(2) ? mix(seed, i) : rnd(0x200) - 0x100);
	op(0xec03);
	op(0x2fc6);
	loop = pc;
	lit(8, RAM + RAM_DATA);
	lit(9, SPR + 0x8000);
	lit(10, PORT);
	lit(11, ROM + ROM_DATA);
	lit(1, RAM + RAM_DATA + 0x400);
	op(0x411e);                                                  /* LDC R1,GBR */
	for (i = 0; i < FUNCS; i++) {
		lit(3, func_addr[i]);
		op(0x430b);
		gen_alu();
	}
	for (i = 0; i < 2 && ram_code; i++) {                        /* change the code in RAM */
		lit(4, patch_addr[i]);
		lit(5, changes[rnd(ARRAY_SIZE(changes))]);
		switch (rnd(irqs ? 3 : 4)) {
		case 0: op(0x2452); break;
		case 1: op(0x2451); break;
		case 2: op(0x7402); op(0x2451); break;
		case 3:                                              /* with a push */
			op(0x6df3);
			op(0x6f43);
			op(0x7f04);
			op(0x2f56);
			op(0x6fd3);
			break;
		}
		gen_call_changed(i);
		n = rnd(3);                                          /* a constant or part of it */
		lit(4, mirrored(const_addr[i] + (rnd(4) >> n << n)));
		NM(0x2000 | n, 4, left[rnd(ARRAY_SIZE(left))]);
		gen_call_changed(i);
	}
	op(0x6cf6);
	op(0x4c10);
	op(0x2fc6);
	op(0x8902);                                                  /* BT end */
	op(0xa000 | (((int)(loop - pc - 4) / 2) & 0xfff));
	op(0x0009);
	op(0x0009);
	op(0x6cf6);
	lit(12, PORT_END);
	op(0x2c02);
	op(0xaffe);
	op(0x0009);
	lits_out();
	main_addr = at;
	main_end = pc;
}

static void list_code(u32 a, u32 end)
{
	char text[64];

	for (; a < end; a += 2) {
		u16 insn = sh2_host_read16(a, &msh2);

		DasmSH2(text, a, insn);
		printf("%08x %04x %s\n", (unsigned)a, insn, text);
	}
}

static void list_program(void)
{
	int i;

	memcpy(ram, ram0, sizeof(ram));
	for (i = 0; i < FUNCS; i++) {
		printf("subroutine %d\n", i);
		list_code(func_addr[i], func_end[i]);
	}
	printf("main\n");
	list_code(main_addr, main_end);
}

/* ---- running them ---- */

typedef struct {
	u32 r[16], pr, gbr, vbr, mach, macl, sr, port_hash, port_reads;
} state_t;

static const char *const names[] = { "R0", "R1", "R2", "R3", "R4", "R5", "R6", "R7", "R8", "R9",
	"R10", "R11", "R12", "R13", "R14", "R15", "PR", "GBR", "VBR", "MACH", "MACL", "SR",
	"the hash of the port accesses", "the number of port reads" };
static u16 ram1[RAM_SIZE / 2], spr1[RAM_SIZE / 2];      /* as the interpreter leaves them */

static int REGPARM(2) irq_taken(SH2 *sh2, int level)
{
	(void)level;
	sh2->pending_irl = 0;
	sh2->pending_level = 0;
	return 72;
}

/* with a new recompiler, so that nothing depends on the programs before:
   a flush leaves it knowing that there was code in work RAM */
static void start(SH2 *sh2)
{
	sh2_finish(sh2);
	if (sh2_init(sh2, 0, &ssh2) != 0) {
		printf("no memory\n");
		exit(2);
	}
	map_all(sh2);
	memcpy(ram, ram0, sizeof(ram));
	memcpy(spr, spr0, sizeof(spr));
	port_hash = port_reads = time_hash = 0;
	ended = 0;
	memset(sh2->r, 0, sizeof(sh2->r));
	sh2->r[15] = stack_top;
	sh2->pc = main_addr;
	sh2->ppc = sh2->pr = sh2->gbr = sh2->mach = sh2->macl = 0;
	sh2->vbr = ROM;
	sh2->sr = 0;
	sh2->pending_irl = sh2->pending_level = sh2->pending_int_irq = 0;
	sh2->test_irq = sh2->delay = 0;
	sh2->irq_callback = irq_taken;
}

/* 0 if the program does not end */
static int run(SH2 *sh2, u32 seed, int use_drc, int with_irqs, state_t *st)
{
	int total = 0;

	start(sh2);
	sh2_execute_prepare(sh2, use_drc);
	rnd_state = mix(seed + 1, 0x12345) | 1;
	while (!ended) {
		int n = trace ? 1 : rnd(4) ? 1 + rnd(60) : 1 + rnd(2000);

		if (with_irqs && rnd(3) == 0)
			sh2_irl_irq(sh2, 1 + rnd(15), 0);
		sh2->state |= SH2_STATE_RUN;
		total += sh2_execute(sh2, n);
		sh2->state &= ~SH2_STATE_RUN;
		time_hash = mix(mix(time_hash, sh2->pc), total);
		if (trace) {
			int i;

			printf("%c %08x", use_drc ? 'D' : 'I', (unsigned)sh2->pc);
			for (i = 0; i < 16; i++)
				printf(" %x", (unsigned)sh2->r[i]);
			printf(" MAC %x %x SR %x\n", (unsigned)sh2->mach, (unsigned)sh2->macl,
				(unsigned)sh2->sr & 0x3f3);
		}
		if (total > 20000000)
			return 0;
	}
	memcpy(st->r, sh2->r, sizeof(st->r));
	st->pr = sh2->pr;
	st->gbr = sh2->gbr;
	st->vbr = sh2->vbr;
	st->mach = sh2->mach;
	st->macl = sh2->macl;
	st->sr = sh2->sr & 0x3f3;
	st->port_hash = port_hash;
	st->port_reads = port_reads;
	return 1;
}

/* interrupts leave something below each stack */
static int below_stack(u32 a, int is_ram)
{
	u32 top = stack_top & (RAM_SIZE - 1);

	if (!is_ram)
		return a < 0x1000;
	return a < 0x1000 || (a >= 0x7e000 && a < 0x7f000) || (a & ~3u) == RAM_COUNT ||
		(a < top && a >= top - 0x1000);
}

static int compare_mem(u32 seed, const char *how, const u16 *got, const u16 *want, int is_ram,
	int with_irqs)
{
	u32 i, page;
	int bad = 0;

	for (page = 0; page < RAM_SIZE; page += 0x1000) {
		if (!memcmp(&got[page / 2], &want[page / 2], 0x1000))
			continue;
		for (i = page; i < page + 0x1000 && bad < 10; i += 2) {
			if (got[i / 2] == want[i / 2] || (with_irqs && below_stack(i, is_ram)))
				continue;
			printf("program %u%s: %s RAM %05x is %04x, not %04x\n", (unsigned)seed, how,
				is_ram ? "work" : "Sprite", (unsigned)i, got[i / 2], want[i / 2]);
			bad++;
		}
	}
	return bad;
}

/* run by the recompiler; returns what differs from the interpreter */
static int check(SH2 *sh2, u32 seed, int with_irqs, const state_t *want, state_t *got)
{
	const char *how = with_irqs ? ", interrupted" : "";
	int i, bad = 0;

	if (!run(sh2, seed, 1, with_irqs, got)) {
		printf("program %u%s: does not end\n", (unsigned)seed, how);
		return 1;
	}
	for (i = 0; i < (int)ARRAY_SIZE(names); i++) {
		u32 is = ((const u32 *)got)[i], not = ((const u32 *)want)[i];

		if (is != not) {
			printf("program %u%s: %s is %08x, not %08x\n", (unsigned)seed, how, names[i],
				(unsigned)is, (unsigned)not);
			bad++;
		}
	}
	return bad + compare_mem(seed, how, ram, ram1, 1, with_irqs) +
		compare_mem(seed, how, spr, spr1, 0, with_irqs);
}

int main(int argc, char **argv)
{
	SH2 *sh2 = &msh2;
	u32 seed, first = 0, count = 1000, taken = 0;
	int i, verbose = 0, numbers = 0, bad = 0;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v"))
			verbose = 1;
		else if (!strcmp(argv[i], "-t"))
			trace = 1;
		else if (!strcmp(argv[i], "-x"))
			known_too = 1;
		else if (numbers++ == 0)
			count = strtoul(argv[i], NULL, 0);
		else
			first = strtoul(argv[i], NULL, 0);
	}
	setvbuf(stdout, NULL, _IOLBF, BUFSIZ);  /* all of it, should a program crash */
	rnd_state = 1;
	for (i = 0; i < (int)ARRAY_SIZE(rom); i++)
		rom[i] = rnd(0x10000);
	for (i = 0; i < (int)ARRAY_SIZE(ram0); i++) {
		ram0[i] = rnd(0x10000);
		spr0[i] = rnd(0x10000);
	}
	wr32(ram0, RAM_COUNT, 0);

	/* the first five that are wrong will do, but -v is for comparing */
	for (seed = first; seed != first + count && (bad < 5 || verbose); seed++) {
		state_t want, got;
		u32 hash = 0, time;
		int wrong;

		gen_program(seed);
		if (trace) {
			map_all(sh2);
			list_program();
		}
		if (!run(sh2, seed, 0, 0, &want) || want.r[15] != stack_top) {
			printf("program %u went astray in the interpreter\n", (unsigned)seed);
			return 2;
		}
		memcpy(ram1, ram, sizeof(ram));
		memcpy(spr1, spr, sizeof(spr));
		wrong = check(sh2, seed, 0, &want, &got);
		time = time_hash;
		if (irqs) {
			wrong += check(sh2, seed, 1, &want, &got);
			time = mix(time, time_hash);
			taken += rd32(ram, RAM_COUNT);
		}
		bad += wrong != 0;
		if (verbose) {
			for (i = 0; i < (int)ARRAY_SIZE(names); i++)
				hash = mix(hash, ((const u32 *)&got)[i]);
			printf("%u %08x %08x\n", (unsigned)seed, (unsigned)hash, (unsigned)time);
		}
	}
	printf("%u programs, %u interrupts, %d wrong\n", (unsigned)(seed - first), (unsigned)taken, bad);
	sh2_finish(sh2);
	return bad != 0;
}
