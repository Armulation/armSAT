/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The SCU DSP recompiler's x86-64 backend (scudsp_jit.c is the shared front end): what the AArch64
 * backend compiles, as x86 code. */
#include "../../scudsp_jit-internal.h"

#if DSPJIT_X64

#include "x64/emit.h"

#include <string.h>
#include <sys/mman.h>

enum { CODE_SIZE = 2 << 20, MAX_LEN = 64 };

#define OFF(f) DSP_OFF(f)

// Kept in registers while compiled code runs (no C is called from it): rbx the DSP, r12 its cycle
// count, r13 AC, r14 P, r15 RX, ebp RY, r11 CT, r10 the blocks' table, r9 the ALU's result, r8 PC
// where a block leaves. The flags stay in the DSP's state. rax, rcx, rdx, rsi and rdi are scratch.
enum { R_DSP = RBX, R_CC = R12, R_AC = R13, R_P = R14, R_RX = R15, R_RY = RBP, R_CT = R11, R_TAB = R10, R_ALU = R9, R_PC = R8 };

#define AT(f) M(R_DSP, (int32_t) OFF(f))

static uint8_t* Code;
static uint8_t* Blocks;
static struct Emitter E;
static bool Full;
static void (*Enter)(struct ScuDsp*, void*);
static uint8_t* ExitNormal;
static uint8_t* ExitRaw;
static uint8_t* DispatchDyn;
// The registers C keeps, saved by Enter.
static const int Saved[6] = { RBX, RBP, R12, R13, R14, R15 };

// Bank b's word at its counter: [rbx + DataRAM + b * 256 + rax * 4] (rax the counter).
static struct Opnd ramAt(unsigned b)
{
	xMovRR(&E, 4, RAX, R_CT);
	if (b) {
		xShiftI(&E, X_SHR, 4, R(RAX), (int) (b * 8));
	}
	xAluI(&E, X_AND, 4, R(RAX), 0x3F);
	return MI(R_DSP, RAX, 4, (int32_t) (OFF(DataRAM) + b * 256));
}

// Z and S from a 32-bit result in eax (zs32).
static void zs32(void)
{
	xTest(&E, 4, R(RAX), RAX);
	xSetcc(&E, CC_E, AT(FlagZ));
	xSetcc(&E, CC_S, AT(FlagS));
}

static void ctAdd(uint32_t inc)
{
	if (inc) {
		xAluI(&E, X_ADD, 4, R(R_CT), (int32_t) inc);
	}
	xAluI(&E, X_AND, 4, R(R_CT), 0x3F3F3F3F);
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
		if (alu_op == 6) {
			// AD2: the 48-bit sum, its flags those of a 64-bit add of the values shifted up 16.
			xMovRR(&E, 8, RAX, R_AC);
			xShiftI(&E, X_SHL, 8, R(RAX), 16);
			xMovRR(&E, 8, RCX, R_P);
			xShiftI(&E, X_SHL, 8, R(RCX), 16);
			xAluRR(&E, X_ADD, 8, R(RAX), RCX);
		} else if (alu_op >= 1 && alu_op <= 5) {
			static const int op[6] = { 0, X_AND, X_OR, X_XOR, X_ADD, X_SUB };
			xMovRR(&E, 4, RAX, R_AC);
			xAluRR(&E, op[alu_op], 4, R(RAX), R_P);
		} else {
			xMovRR(&E, 4, RAX, R_AC);
			xMovRR(&E, 4, RCX, R_AC);
			switch (alu_op) {
			case 0x8:
				xAluI(&E, X_AND, 4, R(RCX), 1);
				xShiftI(&E, X_SAR, 4, R(RAX), 1);
				break;
			case 0x9:
				xAluI(&E, X_AND, 4, R(RCX), 1);
				xShiftI(&E, X_ROR, 4, R(RAX), 1);
				break;
			case 0xA:
				xShiftI(&E, X_SHR, 4, R(RCX), 31);
				xShiftI(&E, X_SHL, 4, R(RAX), 1);
				break;
			case 0xB:
				xShiftI(&E, X_SHR, 4, R(RCX), 31);
				xShiftI(&E, X_ROL, 4, R(RAX), 1);
				break;
			case 0xF:
				xShiftI(&E, X_SHR, 4, R(RCX), 24);
				xAluI(&E, X_AND, 4, R(RCX), 1);
				xShiftI(&E, X_ROL, 4, R(RAX), 8);
				break;
			}
			xStore(&E, 1, AT(FlagC), RCX);
		}
		if (alu_op >= 4 && alu_op <= 6) {
			xSetcc(&E, CC_B, AT(FlagC));
			xSetcc(&E, CC_O, R(RCX));
			xSetcc(&E, CC_E, AT(FlagZ));
			xSetcc(&E, CC_S, AT(FlagS));
			xAluRR(&E, X_OR, 1, AT(FlagV), RCX);
		} else {
			if (alu_op <= 3) {
				xStoreI(&E, 1, AT(FlagC), 0);
			}
			zs32();
		}
		if (alu_op == 6) {
			xMovRR(&E, 8, R_ALU, RAX);
			xShiftI(&E, X_SHR, 8, R(R_ALU), 16);
			xMovzx(&E, RCX, 1, AT(FlagC));
			xShiftI(&E, X_SHL, 8, R(RCX), 48);
			xAluRR(&E, X_OR, 8, R(R_ALU), RCX);
		} else {
			xMovRR(&E, 8, R_ALU, R_AC);
			xShiftI(&E, X_SHR, 8, R(R_ALU), 32);
			xShiftI(&E, X_SHL, 8, R(R_ALU), 32);
			xMovRR(&E, 4, RAX, RAX);
			xAluRR(&E, X_OR, 8, R(R_ALU), RAX);
		}
	} else if (d1_alu && y_ac) {
		xMovRR(&E, 8, R_ALU, R_AC);
		alu = R_ALU;
	}

	if ((x_op & 0x3) == 0x2) {
		xMovsxd(&E, RAX, R(R_RX));
		xMovsxd(&E, RCX, R(R_RY));
		xImul(&E, 8, RAX, R(RCX));
		xMovRR(&E, 8, R_P, RAX);
	}
	if (x_op >= 0x3) {
		const unsigned s = (instr >> 20) & 0x7;
		xLoad(&E, 4, RCX, ramAt(s & 3));
		dr_read |= 1u << (s & 3);
		ct_inc |= (uint32_t) ((s >> 2) & 1) << ((s & 3) * 8);
		if ((x_op & 0x3) == 0x3) {
			xMovsxd(&E, R_P, R(RCX));
		}
		if (x_op & 0x4) {
			xMovRR(&E, 4, R_RX, RCX);
		}
	}

	if ((y_op & 0x3) == 0x1) {
		xAluRR(&E, X_XOR, 4, R(R_AC), R_AC);
	} else if ((y_op & 0x3) == 0x2 && alu != R_AC) {
		xMovRR(&E, 8, R_AC, alu);
	}
	if (y_op >= 0x3) {
		const unsigned s = (instr >> 14) & 0x7;
		xLoad(&E, 4, RCX, ramAt(s & 3));
		dr_read |= 1u << (s & 3);
		ct_inc |= (uint32_t) ((s >> 2) & 1) << ((s & 3) * 8);
		if ((y_op & 0x3) == 0x3) {
			xMovsxd(&E, R_AC, R(RCX));
		}
		if (y_op & 0x4) {
			xMovRR(&E, 4, R_RY, RCX);
		}
	}

	if (d1_op & 0x1) {
		// The value moved, into edx.
		if (d1_op & 0x2) {
			const unsigned src = instr & 0xF;
			if (src < 8) {
				const unsigned b = src & 3;
				xLoad(&E, 4, RDX, ramAt(b));
				dr_read |= 1u << b;
				if (src >= 4 && d != b) {
					ct_inc |= 1u << (b * 8);
				}
			} else if (src == 0x9) {
				xMovRR(&E, 4, RDX, alu);
			} else if (src == 0xA) {
				xMovRR(&E, 8, RDX, alu);
				xShiftI(&E, X_SHR, 8, R(RDX), 16);
			} else {
				xMovI(&E, RDX, 0xFFFFFFFF);
			}
		} else {
			xMovI(&E, RDX, (uint32_t) (int32_t) (int8_t) instr);
		}
		switch (d) {
		case 0x0:
		case 0x1:
		case 0x2:
		case 0x3:
			if (!(dr_read & (1u << d))) {
				xStore(&E, 4, ramAt(d), RDX);
				ct_inc |= 1u << (d * 8);
			}
			break;
		case 0x4:
			xMovRR(&E, 4, R_RX, RDX);
			break;
		case 0x5:
			xMovsxd(&E, R_P, R(RDX));
			break;
		case 0x6:
			xStore(&E, 4, AT(RAO), RDX);
			break;
		case 0x7:
			xStore(&E, 4, AT(WAO), RDX);
			break;
		case 0xA:
			xAluI(&E, X_AND, 4, R(RDX), 0xFFF);
			xStore(&E, 2, AT(LOP), RDX);
			break;
		case 0xB:
			xStore(&E, 1, AT(TOP), RDX);
			break;
		case 0xC:
		case 0xD:
		case 0xE:
		case 0xF: {
			const int sh = (int) (d - 0xC) * 8;
			xMovzx(&E, RDX, 1, R(RDX));
			if (sh) {
				xShiftI(&E, X_SHL, 4, R(RDX), sh);
			}
			xAluI(&E, X_AND, 4, R(R_CT), (int32_t) ~(0xFFu << sh));
			xAluRR(&E, X_OR, 4, R(R_CT), RDX);
			ct_inc &= ~(0xFFu << sh);
			ct_set = true;
			break;
		}
		}
	}
	if (ct_inc || ct_set) {
		ctAdd(ct_inc);
	}
}

// The jump taken when the condition fails, or NULL with *never set when it always fails.
static uint8_t* condFail(unsigned cond, bool* never)
{
	*never = false;
	if (!(cond & 0x40)) {
		return NULL;
	}
	if (!(cond & 0xF)) {
		*never = (cond & 0x20) != 0;
		return NULL;
	}
	xAluRR(&E, X_XOR, 4, R(RAX), RAX);
	if (cond & 0x1) {
		xAluRM(&E, X_OR, 1, RAX, AT(FlagZ));
	}
	if (cond & 0x2) {
		xAluRM(&E, X_OR, 1, RAX, AT(FlagS));
	}
	if (cond & 0x4) {
		xAluRM(&E, X_OR, 1, RAX, AT(FlagC));
	}
	if (cond & 0x8) {
		xLoad(&E, 4, RCX, AT(T0_Until));
		xAluRR(&E, X_CMP, 4, R(RCX), R_CC);
		xSetcc(&E, CC_L, R(RCX));
		xAluRR(&E, X_OR, 1, R(RAX), RCX);
	}
	xTest(&E, 1, R(RAX), RAX);
	return xJcc(&E, (cond & 0x20) ? CC_E : CC_NE, NULL);
}

static void mvi(uint32_t instr)
{
	const unsigned dest = (instr >> 26) & 0xF;
	const unsigned cond = (instr >> 19) & 0x7F;
	const uint32_t imm = (cond & 0x40) ? (uint32_t) ((int32_t) (instr << 13) >> 13) : (uint32_t) ((int32_t) (instr << 7) >> 7);
	bool never;
	uint8_t* skip = condFail(cond, &never);
	if (never) {
		return;
	}
	switch (dest) {
	case 0x0:
	case 0x1:
	case 0x2:
	case 0x3:
		xStoreI(&E, 4, ramAt(dest), imm);
		ctAdd(1u << (dest * 8));
		break;
	case 0x4:
		xMovI(&E, R_RX, imm);
		break;
	case 0x5:
		xMovI64(&E, R_P, (uint64_t) (int64_t) (int32_t) imm);
		break;
	case 0x6:
	case 0x7:
		xStoreI(&E, 4, dest == 6 ? AT(RAO) : AT(WAO), imm);
		break;
	case 0xA:
		xStoreI(&E, 2, AT(LOP), imm & 0xFFF);
		break;
	}
	if (skip) {
		patchHere(&E, skip);
	}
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
	xAluI(&E, X_SUB, 4, R(R_CC), 2);
	uint8_t* ok = xJcc(&E, CC_G, NULL);
	xMovI(&E, R_PC, next & 0xFF);
	xJmp(&E, ExitNormal);
	patchHere(&E, ok);
}

static void dispatch(unsigned a)
{
	xLoad(&E, 8, RAX, M(R_TAB, (int32_t) ((a & 0xFF) * 8)));
	xTest(&E, 8, R(RAX), RAX);
	uint8_t* miss = xJcc(&E, CC_E, NULL);
	xJmpR(&E, RAX);
	patchHere(&E, miss);
	xMovI(&E, R_PC, a & 0xFF);
	xJmp(&E, ExitNormal);
}

// After a jump at a whose new PC is `target` (or r8 when dyn): its delay slot, then the next block.
static void slotThen(unsigned a, unsigned target, bool dyn)
{
	const uint32_t slot = Prog->ProgRAM[(a + 1) & 0xFF] >> 32;
	xAluI(&E, X_SUB, 4, R(R_CC), 2);
	uint8_t* ok = simple(slot) ? xJcc(&E, CC_G, NULL) : NULL;
	if (!dyn) {
		xMovI(&E, R_PC, target & 0xFF);
	}
	xLoad(&E, 8, RAX, AT(ProgRAM[(a + 1) & 0xFF]));
	xJmp(&E, ExitRaw);
	if (!ok) {
		return;
	}
	patchHere(&E, ok);
	step(slot);
	if (dyn) {
		xAluI(&E, X_SUB, 4, R(R_CC), 2);
		xJcc(&E, CC_LE, ExitNormal);
		xJmp(&E, DispatchDyn);
	} else {
		tick(target);
		dispatch(target);
	}
}

void* backendDspCompile(unsigned a0)
{
	uint8_t* start = E.p;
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
			uint8_t* fail = NULL;
			if (top == 0xD) {
				fail = condFail((instr >> 19) & 0x7F, &never);
				if (!never) {
					slotThen(a, instr & 0xFF, false);
				}
			} else if (top >= 0xE) {
				// BTM
				xMovzx(&E, RAX, 2, AT(LOP));
				xLea(&E, 4, RCX, M(RAX, -1));
				xAluI(&E, X_AND, 4, R(RCX), 0xFFF);
				xStore(&E, 2, AT(LOP), RCX);
				xTest(&E, 4, R(RAX), RAX);
				fail = xJcc(&E, CC_E, NULL);
				xMovzx(&E, R_PC, 1, AT(TOP));
				slotThen(a, 0, true);
			} else {
				const unsigned cond = (instr >> 19) & 0x7F;
				fail = condFail(cond, &never);
				if (!never) {
					xStoreI(&E, 1, AT(TOP), (a + 1) & 0xFF);
					const uint32_t imm = (cond & 0x40) ? (uint32_t) ((int32_t) (instr << 13) >> 13) : (uint32_t) ((int32_t) (instr << 7) >> 7);
					slotThen(a, imm & 0xFF, false);
				}
			}
			if (fail) {
				patchHere(&E, fail);
			}
			if (fail || never) {
				slotThen(a, a + 2, false);
			}
			break;
		}
		step(instr);
		tick(a + 1);
	}
	if (E.p > E.end) {
		Full = true;
		return NULL;
	}
	return start;
}

static void emitCommon(void)
{
	E = (struct Emitter) { Code, Code, Code + CODE_SIZE };
	Full = false;

	Enter = (void (*)(struct ScuDsp*, void*)) (void*) E.p;
	for (unsigned i = 0; i < 6; i++) {
		xPush(&E, Saved[i]);
	}
	xMovRR(&E, 8, R_DSP, RDI);
	xLoad(&E, 4, R_CC, AT(CycleCounter));
	xLoad(&E, 8, R_AC, AT(AC));
	xLoad(&E, 8, R_P, AT(P));
	xLoad(&E, 4, R_RX, AT(RX));
	xLoad(&E, 4, R_RY, AT(RY));
	xLoad(&E, 4, R_CT, AT(CT32));
	xMovI64(&E, R_TAB, (uint64_t) (uintptr_t) Block);
	xJmpR(&E, RSI);

	DispatchDyn = E.p;
	xLoad(&E, 8, RAX, MI(R_TAB, R_PC, 8, 0));
	xTest(&E, 8, R(RAX), RAX);
	uint8_t* miss = xJcc(&E, CC_E, NULL);
	xJmpR(&E, RAX);
	patchHere(&E, miss);

	// r8 = the address of the instruction about to run.
	ExitNormal = E.p;
	xLoad(&E, 8, RAX, MI(R_DSP, R_PC, 8, (int32_t) OFF(ProgRAM)));
	xLea(&E, 4, R_PC, M(R_PC, 1));

	// r8 = PC, rax = the next instruction.
	ExitRaw = E.p;
	xStore(&E, 1, AT(PC), R_PC);
	xStore(&E, 8, AT(NextInstr), RAX);
	xStore(&E, 4, AT(CycleCounter), R_CC);
	xStore(&E, 8, AT(AC), R_AC);
	xStore(&E, 8, AT(P), R_P);
	xStore(&E, 4, AT(RX), R_RX);
	xStore(&E, 4, AT(RY), R_RY);
	xStore(&E, 4, AT(CT32), R_CT);
	for (unsigned i = 6; i-- > 0;) {
		xPop(&E, Saved[i]);
	}
	xRet(&E);

	Blocks = (uint8_t*) (((uintptr_t) E.p + 15) & ~(uintptr_t) 15);
}

bool backendDspInit(void)
{
	void* p = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		return false;
	}
	Code = p;
	emitCommon();
	return true;
}

void backendDspReset(void)
{
	E.p = Blocks;
	Full = false;
}

bool backendDspFull(void)
{
	return Full;
}

void backendDspEnter(struct ScuDsp* d, void* code)
{
	Enter(d, code);
}

#endif
