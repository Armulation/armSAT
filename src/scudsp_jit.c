/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A recompiler for the SCU DSP on AArch64, with the interpreter's results. A block starts where the
 * instruction at PC - 1 is the one about to run, not looped, and runs to a jump, BTM or MVI to the PC
 * (with its delay slot), or up to an instruction it leaves to the interpreter (DMA, END/ENDI, LPS).
 * Every instruction takes two cycles, and the block leaves where the interpreter's loop would stop.
 * Program RAM changes throw all blocks away. */
#include <stddef.h>
#include <stdlib.h>

#include "scudsp.h"

int dspJitOn;

#if defined(__aarch64__) || defined(DSPJIT_EMIT_TEST)

#include <sys/mman.h>

#include "a64emit.h"

enum { CODE_SIZE = 1 << 20, MAX_LEN = 64 };

#define OFF(f) ((uint32_t) offsetof(struct ScuDsp, f))

// Kept in registers while compiled code runs; x13, x14 and x17 are scratch, w15 a target address.
enum { R_DSP = 0, R_CC = 1, R_AC = 2, R_P = 3, R_RX = 4, R_RY = 5, R_CT = 6, R_Z = 7, R_S = 8, R_C = 9, R_V = 10, R_DR = 11, R_ALU = 12, T0 = 13, T1 = 14, R_PC = 15, R_TAB = 16, T2 = 17 };

static uint32_t* Code;
static uint32_t* Blocks;
static struct A64 E;
static void* Block[256];
static uint8_t NoComp[256];
static const struct ScuDsp* Prog;
static void (*Enter)(struct ScuDsp*, void*);
static uint32_t* ExitNormal;
static uint32_t* ExitRaw;
static uint32_t* DispatchDyn;

static void ldr_w_idx(int rt, int rn, int rm) { a64(&E, 0xB8605800 | (rm << 16) | (rn << 5) | rt); }
static void str_w_idx(int rt, int rn, int rm) { a64(&E, 0xB8205800 | (rm << 16) | (rn << 5) | rt); }
static void adds_w(int rd, int rn, int rm) { a64(&E, 0x2B000000 | (rm << 16) | (rn << 5) | rd); }
static void subs_w(int rd, int rn, int rm) { a64(&E, 0x6B000000 | (rm << 16) | (rn << 5) | rd); }
static void adds_x(int rd, int rn, int rm) { a64(&E, 0xAB000000 | (rm << 16) | (rn << 5) | rd); }
static void subs_w_imm(int rd, int rn, uint32_t imm) { a64(&E, 0x71000000 | (imm << 10) | (rn << 5) | rd); }
static void lsl_x(int rd, int rn, int s) { a64(&E, 0xD3400000 | (((64 - s) & 63) << 16) | ((63 - s) << 10) | (rn << 5) | rd); }
static void sxtw(int rd, int rn) { a64(&E, 0x93407C00 | (rn << 5) | rd); }
static void bfxil32(int rd, int rn) { a64(&E, 0xB3407C00 | (rn << 5) | rd); }
static void orr_x_lsl(int rd, int rn, int rm, int s) { a64(&E, 0xAA000000 | (rm << 16) | (s << 10) | (rn << 5) | rd); }
static void ror_w(int rd, int rn, int s) { a64(&E, 0x13800000 | (rn << 16) | (s << 10) | (rn << 5) | rd); }
static void and_ct_mask(void) { a64(&E, 0x1200D400 | (R_CT << 5) | R_CT); }  // and w6, w6, #0x3F3F3F3F
static void ubfx_w(int rd, int rn, int lsb, int w) { a64_ubfm_w(&E, rd, rn, lsb, lsb + w - 1); }
static void bfi_w(int rd, int rn, int lsb, int w) { a64_bfm_w(&E, rd, rn, (32 - lsb) & 31, w - 1); }

// T0 = the data RAM index of bank b's counter, then rt = the word there.
static void ramAddr(unsigned b)
{
	ubfx_w(T0, R_CT, b * 8, 6);
	if (b) {
		a64_add_w_imm(&E, T0, T0, b * 64);
	}
}

static void ramRead(int rt, unsigned b)
{
	ramAddr(b);
	ldr_w_idx(rt, R_DR, T0);
}

static void zs32(int r)
{
	a64_cmp_w_imm(&E, r, 0);
	a64_cset_w(&E, R_Z, A64_EQ);
	a64_cset_w(&E, R_S, A64_MI);
}

static void ctAdd(uint32_t inc)
{
	if (inc) {
		a64_mov_w_imm(&E, T0, inc);
		a64_add_w(&E, R_CT, R_CT, T0);
	}
	and_ct_mask();
}

static bool simple(uint32_t instr)
{
	const unsigned top = instr >> 28;
	return top < 8 || (top < 0xC && ((instr >> 26) & 0xF) != 0xC);
}

static void general(uint32_t instr)
{
	const unsigned alu_op = (instr >> 26) & 0xF;
	const unsigned x_op = (instr >> 23) & 0x7;
	const unsigned y_op = (instr >> 17) & 0x7;
	const unsigned d1_op = (instr >> 12) & 0x3;
	const unsigned d = (instr >> 8) & 0xF;
	const bool d1_alu = (d1_op == 3) && ((instr & 0xF) == 0x9 || (instr & 0xF) == 0xA);
	const bool y_ac = (y_op & 3) != 0 && (y_op & 3) != 2;
	int alu = R_AC;
	unsigned dr_read = 0;
	uint32_t ct_inc = 0;
	bool ct_set = false;

	if (alu_op >= 1 && alu_op <= 0xF && alu_op != 7 && alu_op != 0xC && alu_op != 0xD && alu_op != 0xE) {
		alu = R_ALU;
		switch (alu_op) {
		case 0x1:
			a64_and_w(&E, T0, R_AC, R_P);
			break;
		case 0x2:
			a64_orr_w(&E, T0, R_AC, R_P);
			break;
		case 0x3:
			a64_eor_w(&E, T0, R_AC, R_P);
			break;
		case 0x4:
			adds_w(T0, R_AC, R_P);
			break;
		case 0x5:
			subs_w(T0, R_AC, R_P);
			break;
		case 0x6:
			lsl_x(T0, R_AC, 16);
			lsl_x(T1, R_P, 16);
			adds_x(T0, T0, T1);
			break;
		case 0x8:
			ubfx_w(R_C, R_AC, 0, 1);
			a64_asr_w_imm(&E, T0, R_AC, 1);
			break;
		case 0x9:
			ubfx_w(R_C, R_AC, 0, 1);
			ror_w(T0, R_AC, 1);
			break;
		case 0xA:
			a64_lsr_w_imm(&E, R_C, R_AC, 31);
			a64_lsl_w_imm(&E, T0, R_AC, 1);
			break;
		case 0xB:
			a64_lsr_w_imm(&E, R_C, R_AC, 31);
			ror_w(T0, R_AC, 31);
			break;
		case 0xF:
			ubfx_w(R_C, R_AC, 24, 1);
			ror_w(T0, R_AC, 24);
			break;
		}
		if (alu_op >= 4 && alu_op <= 6) {
			a64_cset_w(&E, R_C, alu_op == 5 ? A64_LO : A64_HS);
			a64_cset_w(&E, T1, A64_VS);
			a64_orr_w(&E, R_V, R_V, T1);
			a64_cset_w(&E, R_Z, A64_EQ);
			a64_cset_w(&E, R_S, A64_MI);
		} else {
			if (alu_op <= 3) {
				a64_movz_w(&E, R_C, 0, 0);
			}
			zs32(T0);
		}
		if (alu_op == 6) {
			a64_lsr_x_imm(&E, R_ALU, T0, 16);
			orr_x_lsl(R_ALU, R_ALU, R_C, 48);
		} else {
			a64_mov_x(&E, R_ALU, R_AC);
			bfxil32(R_ALU, T0);
		}
	} else if (d1_alu && y_ac) {
		a64_mov_x(&E, R_ALU, R_AC);
		alu = R_ALU;
	}

	if ((x_op & 0x3) == 0x2) {
		a64_smull(&E, R_P, R_RX, R_RY);
	}
	if (x_op >= 0x3) {
		const unsigned s = (instr >> 20) & 0x7;
		ramRead(T1, s & 3);
		dr_read |= 1u << (s & 3);
		ct_inc |= (uint32_t) ((s >> 2) & 1) << ((s & 3) * 8);
		if ((x_op & 0x3) == 0x3) {
			sxtw(R_P, T1);
		}
		if (x_op & 0x4) {
			a64_mov_w(&E, R_RX, T1);
		}
	}

	if ((y_op & 0x3) == 0x1) {
		a64_mov_x(&E, R_AC, XZR);
	} else if ((y_op & 0x3) == 0x2 && alu != R_AC) {
		a64_mov_x(&E, R_AC, alu);
	}
	if (y_op >= 0x3) {
		const unsigned s = (instr >> 14) & 0x7;
		ramRead(T1, s & 3);
		dr_read |= 1u << (s & 3);
		ct_inc |= (uint32_t) ((s >> 2) & 1) << ((s & 3) * 8);
		if ((y_op & 0x3) == 0x3) {
			sxtw(R_AC, T1);
		}
		if (y_op & 0x4) {
			a64_mov_w(&E, R_RY, T1);
		}
	}

	if (d1_op & 0x1) {
		if (d1_op & 0x2) {
			const unsigned src = instr & 0xF;
			if (src < 8) {
				const unsigned b = src & 3;
				ramRead(T2, b);
				dr_read |= 1u << b;
				if (src >= 4 && d != b) {
					ct_inc |= 1u << (b * 8);
				}
			} else if (src == 0x9) {
				a64_mov_w(&E, T2, alu);
			} else if (src == 0xA) {
				a64_lsr_x_imm(&E, T2, alu, 16);
			} else {
				a64_mov_w_imm(&E, T2, 0xFFFFFFFF);
			}
		} else {
			a64_mov_w_imm(&E, T2, (uint32_t) (int32_t) (int8_t) instr);
		}
		switch (d) {
		case 0x0:
		case 0x1:
		case 0x2:
		case 0x3:
			if (!(dr_read & (1u << d))) {
				ramAddr(d);
				str_w_idx(T2, R_DR, T0);
				ct_inc |= 1u << (d * 8);
			}
			break;
		case 0x4:
			a64_mov_w(&E, R_RX, T2);
			break;
		case 0x5:
			sxtw(R_P, T2);
			break;
		case 0x6:
			a64_str_w(&E, T2, R_DSP, OFF(RAO));
			break;
		case 0x7:
			a64_str_w(&E, T2, R_DSP, OFF(WAO));
			break;
		case 0xA:
			ubfx_w(T0, T2, 0, 12);
			a64_strh_w(&E, T0, R_DSP, OFF(LOP));
			break;
		case 0xB:
			a64_strb_w(&E, T2, R_DSP, OFF(TOP));
			break;
		case 0xC:
		case 0xD:
		case 0xE:
		case 0xF:
			bfi_w(R_CT, T2, (d - 0xC) * 8, 8);
			ct_inc &= ~(0xFFu << ((d - 0xC) * 8));
			ct_set = true;
			break;
		}
	}
	if (ct_inc || ct_set) {
		ctAdd(ct_inc);
	}
}

// The branch taken when the condition fails, or NULL with *never set when it always fails.
static uint32_t* condFail(unsigned cond, bool* never)
{
	*never = false;
	if (!(cond & 0x40)) {
		return NULL;
	}
	if (!(cond & 0xF)) {
		*never = (cond & 0x20) != 0;
		return NULL;
	}
	a64_movz_w(&E, T0, 0, 0);
	if (cond & 0x1) {
		a64_orr_w(&E, T0, T0, R_Z);
	}
	if (cond & 0x2) {
		a64_orr_w(&E, T0, T0, R_S);
	}
	if (cond & 0x4) {
		a64_orr_w(&E, T0, T0, R_C);
	}
	if (cond & 0x8) {
		a64_ldr_w(&E, T1, R_DSP, OFF(T0_Until));
		a64_cmp_w(&E, T1, R_CC);
		a64_cset_w(&E, T1, A64_LT);
		a64_orr_w(&E, T0, T0, T1);
	}
	return (cond & 0x20) ? a64_cbz_w(&E, T0) : a64_cbnz_w(&E, T0);
}

static void mvi(uint32_t instr)
{
	const unsigned dest = (instr >> 26) & 0xF;
	const unsigned cond = (instr >> 19) & 0x7F;
	const uint32_t imm = (cond & 0x40) ? (uint32_t) ((int32_t) (instr << 13) >> 13) : (uint32_t) ((int32_t) (instr << 7) >> 7);
	bool never;
	uint32_t* skip = condFail(cond, &never);
	if (never) {
		return;
	}
	switch (dest) {
	case 0x0:
	case 0x1:
	case 0x2:
	case 0x3:
		a64_mov_w_imm(&E, T2, imm);
		ramAddr(dest);
		str_w_idx(T2, R_DR, T0);
		ctAdd(1u << (dest * 8));
		break;
	case 0x4:
		a64_mov_w_imm(&E, R_RX, imm);
		break;
	case 0x5:
		a64_mov_w_imm(&E, R_P, imm);
		sxtw(R_P, R_P);
		break;
	case 0x6:
	case 0x7:
		a64_mov_w_imm(&E, T2, imm);
		a64_str_w(&E, T2, R_DSP, dest == 6 ? OFF(RAO) : OFF(WAO));
		break;
	case 0xA:
		a64_mov_w_imm(&E, T2, imm & 0xFFF);
		a64_strh_w(&E, T2, R_DSP, OFF(LOP));
		break;
	}
	a64_patch(skip, E.p);
}

static void step(uint32_t instr)
{
	if ((instr >> 28) < 4) {
		general(instr);
	} else if ((instr >> 28) >= 8) {
		mvi(instr);
	}
}

// Two cycles; out of them, leave with the instruction at `next` about to run.
static void tick(unsigned next)
{
	subs_w_imm(R_CC, R_CC, 2);
	uint32_t* ok = a64_bcond(&E, A64_GT);
	a64_movz_w(&E, R_PC, next & 0xFF, 0);
	a64_patch(a64_b(&E), ExitNormal);
	a64_patch(ok, E.p);
}

static void dispatch(unsigned a)
{
	a64_ldr_x(&E, T2, R_TAB, (a & 0xFF) * 8);
	uint32_t* miss = a64_cbz_x(&E, T2);
	a64_br(&E, T2);
	a64_patch(miss, E.p);
	a64_movz_w(&E, R_PC, a & 0xFF, 0);
	a64_patch(a64_b(&E), ExitNormal);
}

// After a jump at a whose new PC is `target` (or w15 when dyn): its delay slot, then the next block.
static void slotThen(unsigned a, unsigned target, bool dyn)
{
	const uint32_t slot = Prog->ProgRAM[(a + 1) & 0xFF] >> 32;
	subs_w_imm(R_CC, R_CC, 2);
	uint32_t* ok = simple(slot) ? a64_bcond(&E, A64_GT) : NULL;
	if (!dyn) {
		a64_movz_w(&E, R_PC, target & 0xFF, 0);
	}
	a64_ldr_x(&E, T0, R_DSP, OFF(ProgRAM) + ((a + 1) & 0xFF) * 8);
	a64_patch(a64_b(&E), ExitRaw);
	if (!ok) {
		return;
	}
	a64_patch(ok, E.p);
	step(slot);
	if (dyn) {
		subs_w_imm(R_CC, R_CC, 2);
		a64_patch(a64_bcond(&E, A64_LE), ExitNormal);
		a64_patch(a64_b(&E), DispatchDyn);
	} else {
		tick(target);
		dispatch(target);
	}
}

static void* compile(unsigned a0)
{
	uint32_t* start = E.p;
	unsigned a = a0;
	for (unsigned n = 0;; n++, a = (a + 1) & 0xFF) {
		const uint32_t instr = Prog->ProgRAM[a] >> 32;
		const unsigned top = instr >> 28;
		if (n == MAX_LEN || top == 0xC || (top >= 0xE && ((instr >> 27) & 0x3) != 0)) {
			if (!n) {
				return NULL;
			}
			dispatch(a);
			break;
		}
		if (top == 0xD || (top >= 0xE) || (top >= 8 && ((instr >> 26) & 0xF) == 0xC)) {
			bool never = false;
			uint32_t* fail = NULL;
			if (top == 0xD) {
				fail = condFail((instr >> 19) & 0x7F, &never);
				if (!never) {
					slotThen(a, instr & 0xFF, false);
				}
			} else if (top >= 0xE) {
				// BTM
				a64_ldrh_w(&E, T0, R_DSP, OFF(LOP));
				a64_sub_w_imm(&E, T1, T0, 1);
				ubfx_w(T1, T1, 0, 12);
				a64_strh_w(&E, T1, R_DSP, OFF(LOP));
				fail = a64_cbz_w(&E, T0);
				a64_ldrb_w(&E, R_PC, R_DSP, OFF(TOP));
				slotThen(a, 0, true);
			} else {
				const unsigned cond = (instr >> 19) & 0x7F;
				fail = condFail(cond, &never);
				if (!never) {
					a64_movz_w(&E, T1, (a + 1) & 0xFF, 0);
					a64_strb_w(&E, T1, R_DSP, OFF(TOP));
					const uint32_t imm = (cond & 0x40) ? (uint32_t) ((int32_t) (instr << 13) >> 13) : (uint32_t) ((int32_t) (instr << 7) >> 7);
					slotThen(a, imm & 0xFF, false);
				}
			}
			a64_patch(fail, E.p);
			if (fail || never) {
				slotThen(a, a + 2, false);
			}
			break;
		}
		step(instr);
		tick(a + 1);
	}
	if (E.full) {
		return NULL;
	}
	__builtin___clear_cache((char*) start, (char*) E.p);
	return start;
}

static void emitCommon(void)
{
	E.p = Code;
	E.end = Code + CODE_SIZE / 4;
	E.full = false;

	Enter = (void (*)(struct ScuDsp*, void*)) (void*) E.p;
	a64_mov_x(&E, T2, 1);
	a64_ldr_w(&E, R_CC, R_DSP, OFF(CycleCounter));
	a64_ldr_x(&E, R_AC, R_DSP, OFF(AC));
	a64_ldr_x(&E, R_P, R_DSP, OFF(P));
	a64_ldr_w(&E, R_RX, R_DSP, OFF(RX));
	a64_ldr_w(&E, R_RY, R_DSP, OFF(RY));
	a64_ldr_w(&E, R_CT, R_DSP, OFF(CT32));
	a64_ldrb_w(&E, R_Z, R_DSP, OFF(FlagZ));
	a64_ldrb_w(&E, R_S, R_DSP, OFF(FlagS));
	a64_ldrb_w(&E, R_C, R_DSP, OFF(FlagC));
	a64_ldrb_w(&E, R_V, R_DSP, OFF(FlagV));
	a64_add_x_imm(&E, R_DR, R_DSP, OFF(DataRAM));
	a64_mov_x_imm(&E, R_TAB, (uint64_t) (uintptr_t) Block);
	a64_br(&E, T2);

	DispatchDyn = E.p;
	a64(&E, 0xF8607800 | (R_PC << 16) | (R_TAB << 5) | T2);  // ldr x17, [x16, x15, lsl #3]
	uint32_t* miss = a64_cbz_x(&E, T2);
	a64_br(&E, T2);
	a64_patch(miss, E.p);

	// w15 = the address of the instruction about to run.
	ExitNormal = E.p;
	a64_add_x_imm(&E, T1, R_DSP, OFF(ProgRAM));
	a64(&E, 0xF8607800 | (R_PC << 16) | (T1 << 5) | T0);  // ldr x13, [x14, x15, lsl #3]
	a64_add_w_imm(&E, R_PC, R_PC, 1);

	// w15 = PC, x13 = the next instruction.
	ExitRaw = E.p;
	a64_strb_w(&E, R_PC, R_DSP, OFF(PC));
	a64_str_x(&E, T0, R_DSP, OFF(NextInstr));
	a64_str_w(&E, R_CC, R_DSP, OFF(CycleCounter));
	a64_str_x(&E, R_AC, R_DSP, OFF(AC));
	a64_str_x(&E, R_P, R_DSP, OFF(P));
	a64_str_w(&E, R_RX, R_DSP, OFF(RX));
	a64_str_w(&E, R_RY, R_DSP, OFF(RY));
	a64_str_w(&E, R_CT, R_DSP, OFF(CT32));
	a64_strb_w(&E, R_Z, R_DSP, OFF(FlagZ));
	a64_strb_w(&E, R_S, R_DSP, OFF(FlagS));
	a64_strb_w(&E, R_C, R_DSP, OFF(FlagC));
	a64_strb_w(&E, R_V, R_DSP, OFF(FlagV));
	a64_ret(&E);

	Blocks = E.p;
	__builtin___clear_cache((char*) Code, (char*) E.p);
}

void dspJitFlush(void)
{
	if (!Code) {
		return;
	}
	memset(Block, 0, sizeof(Block));
	memset(NoComp, 0, sizeof(NoComp));
	E.p = Blocks;
	E.full = false;
}

void dspJitInit(void)
{
	const char* env = getenv("ARQ_SAT_DSPJIT");
	dspJitOn = env ? atoi(env) : 1;
	if (!dspJitOn) {
		return;
	}
	if (!Code) {
		void* p = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) {
			dspJitOn = 0;
			return;
		}
		Code = p;
		emitCommon();
	}
	dspJitFlush();
}

bool dspJitRun(struct ScuDsp* d)
{
	const unsigned a = (uint8_t) (d->PC - 1);
	void* c = Block[a];
	if (!c) {
		if (NoComp[a]) {
			return false;
		}
		Prog = d;
		c = compile(a);
		if (!c && E.full) {
			dspJitFlush();
			c = compile(a);
		}
		if (!c) {
			NoComp[a] = 1;
			return false;
		}
		Block[a] = c;
	}
	Enter(d, c);
	return true;
}

#else

void dspJitInit(void)
{
	dspJitOn = 0;
}

void dspJitFlush(void)
{
}

bool dspJitRun(struct ScuDsp* d)
{
	(void) d;
	return false;
}

#endif
