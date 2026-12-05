/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The SH-2 recompiler for AArch64 (and x86-64 through x64a64.h). A block is compiled for one CPU's state at a step boundary (PC,
 * Pipe_ID, Pipe_IF) and does, instruction by instruction, what the interpreter (sh2_ops.inc) does,
 * and between instructions what the run loop does (sh2RunSlice: the DMA timing kludge, the slave
 * catching up, the bus time, the next event), so the results are the interpreter's. It leaves the
 * moment the interpreter's next step would differ from the compiled one: the other CPU's turn, an
 * event due, the timers due, a pending exception or interrupt (Pipe_ID's exception bits), or code
 * that changed (each fetched word is compared with the compiled one). The CPU's state stays in
 * registers between the points where something else could change it (memory accesses, the other
 * CPU's turn), PC and the pipeline only being written at exits; reads and writes go through the
 * interpreter's own MemRead/MemWrite.
 *
 * Supported so far: moves, loads and stores through registers, PC-relative loads, the common ALU,
 * compare and shift instructions, BF/BT, and BRA with an ALU or load/store instruction in its delay
 * slot. Anything else ends the block and runs in the interpreter. */
#include "sh2jit.h"

#include <stdio.h>
#include <stdlib.h>

bool sh2JitOn;

// ---- Code written over (sh2.h)

uint8_t sh2CodeMap[0x80000];
uint8_t sh2CodeSmc[0x1000];
void (*sh2CodeDrop)(void);
void (*sh2CodeKill)(uint32_t A, unsigned size, bool cpu);

void sh2CodeChanged(void)
{
	memset(sh2CodeMap, 0, sizeof(sh2CodeMap));
	if (sh2CodeDrop) {
		sh2CodeDrop();
	}
}

void sh2CodeWritten(uint32_t A, unsigned size)
{
	if (sh2CodeKill) {
		sh2CodeKill(A, size, false);
	} else {
		sh2CodeChanged();
	}
}

void sh2CodeHit(uint32_t A, unsigned size)
{
	if (sh2CodeKill) {
		sh2CodeKill(A, size, true);
	} else {
		sh2CodeChanged();
	}
}

#if defined(__aarch64__) || (defined(__x86_64__) && __has_include("../arqulators/emit/x64/emit.h"))

#if defined(__x86_64__)
// x0-x30 (-1: a slot). The ones x86 code keeps here: the CPUs, the timestamp, the bus time, the limit
// and EPending with its snapshot; x0-x2 for C calls; the most used scratch.
#define A64X64_MAP { RDI, RSI, RDX, -1, -1, -1, -1, -1, -1, RAX, RCX, R8, R9, -1, -1, -1, -1, -1, -1, RBX, -1, -1, R12, -1, RBP, R13, -1, -1, R14, R15, -1 }
#include "x64a64.h"
#else
#include "a64emit.h"
#endif

enum {
	OP_MOV_IMM_REG = 0x01, OP_MOV_W_PCREL_REG = 0x02, OP_MOV_L_PCREL_REG = 0x03, OP_MOV_REG_REG = 0x04,
	OP_MOV_B_REG_REGINDIR = 0x05, OP_MOV_W_REG_REGINDIR = 0x06, OP_MOV_L_REG_REGINDIR = 0x07,
	OP_MOV_B_REGINDIR_REG = 0x08, OP_MOV_W_REGINDIR_REG = 0x09, OP_MOV_L_REGINDIR_REG = 0x0a,
	OP_MOV_B_REG_REGINDIRPD = 0x0b, OP_MOV_W_REG_REGINDIRPD = 0x0c, OP_MOV_L_REG_REGINDIRPD = 0x0d,
	OP_MOV_B_REGINDIRPI_REG = 0x0e, OP_MOV_W_REGINDIRPI_REG = 0x0f, OP_MOV_L_REGINDIRPI_REG = 0x10,
	OP_MOV_L_REG_REGINDIRDISP = 0x13, OP_MOV_L_REGINDIRDISP_REG = 0x16,
	OP_MOVT_REG = 0x24, OP_SWAP_B_REG_REG = 0x25, OP_SWAP_W_REG_REG = 0x26,
	OP_ADD_REG_REG = 0x28, OP_ADD_IMM_REG = 0x29, OP_CMP_EQ_IMM_REG0 = 0x2c, OP_CMP_EQ_REG_REG = 0x2d,
	OP_CMP_HS_REG_REG = 0x2e, OP_CMP_GE_REG_REG = 0x2f, OP_CMP_HI_REG_REG = 0x30, OP_CMP_GT_REG_REG = 0x31,
	OP_CMP_PZ_REG = 0x32, OP_CMP_PL_REG = 0x33, OP_DT = 0x3a,
	OP_EXTS_B_REG_REG = 0x3b, OP_EXTS_W_REG_REG = 0x3c, OP_EXTU_B_REG_REG = 0x3d, OP_EXTU_W_REG_REG = 0x3e,
	OP_NEG_REG_REG = 0x44, OP_SUB_REG_REG = 0x46, OP_AND_REG_REG = 0x49, OP_AND_IMM_REG0 = 0x4a,
	OP_NOT_REG_REG = 0x4c, OP_OR_REG_REG = 0x4d, OP_OR_IMM_REG0 = 0x4e, OP_TST_REG_REG = 0x51,
	OP_TST_IMM_REG0 = 0x52, OP_XOR_REG_REG = 0x54, OP_XOR_IMM_REG0 = 0x55,
	OP_DIV1_REG_REG = 0x35, OP_DIV0S_REG_REG = 0x36, OP_DIV0U = 0x37, OP_MAC_W = 0x40,
	OP_ROTL_REG = 0x57, OP_ROTR_REG = 0x58, OP_ROTCL_REG = 0x59, OP_ROTCR_REG = 0x5a,
	OP_SHAR_REG = 0x5b, OP_SHLL_REG = 0x5c, OP_SHLR_REG = 0x5d, OP_SHLL2_REG = 0x5e, OP_SHLR2_REG = 0x5f,
	OP_SHLL8_REG = 0x60, OP_SHLR8_REG = 0x61, OP_SHLL16_REG = 0x62, OP_SHLR16_REG = 0x63,
	OP_BF = 0x64, OP_BT = 0x66, OP_BRA = 0x68, OP_CLRT = 0x6f, OP_NOP = 0x75, OP_SETT = 0x77,
	OP_MOV_B_REG0_REGINDIRDISP = 0x11, OP_MOV_W_REG0_REGINDIRDISP = 0x12, OP_MOV_B_REGINDIRDISP_REG0 = 0x14,
	OP_MOV_W_REGINDIRDISP_REG0 = 0x15, OP_MOV_B_REG_IDXREGINDIR = 0x17, OP_MOV_W_REG_IDXREGINDIR = 0x18,
	OP_MOV_L_REG_IDXREGINDIR = 0x19, OP_MOV_B_IDXREGINDIR_REG = 0x1a, OP_MOV_W_IDXREGINDIR_REG = 0x1b,
	OP_MOV_L_IDXREGINDIR_REG = 0x1c, OP_MOV_B_REG0_GBRINDIRDISP = 0x1d, OP_MOV_W_REG0_GBRINDIRDISP = 0x1e,
	OP_MOV_L_REG0_GBRINDIRDISP = 0x1f, OP_MOV_B_GBRINDIRDISP_REG0 = 0x20, OP_MOV_W_GBRINDIRDISP_REG0 = 0x21,
	OP_MOV_L_GBRINDIRDISP_REG0 = 0x22, OP_MOVA_PCREL_REG0 = 0x23, OP_XTRCT_REG_REG = 0x27, OP_ADDC_REG_REG = 0x2a,
	OP_DMULS_L_REG_REG = 0x38, OP_DMULU_L_REG_REG = 0x39, OP_MAC_L = 0x3f, OP_MUL_L_REG_REG = 0x41,
	OP_MULS_W_REG_REG = 0x42, OP_MULU_W_REG_REG = 0x43, OP_SUBC_REG_REG = 0x47,
	OP_BF_S = 0x65, OP_BT_S = 0x67, OP_BRAF_REG = 0x69, OP_BSR = 0x6a, OP_BSRF_REG = 0x6b, OP_JMP_REGINDIR = 0x6c,
	OP_JSR_REGINDIR = 0x6d, OP_RTS = 0x6e, OP_CLRMAC = 0x70, OP_LDC = 0x71, OP_LDS = 0x73, OP_LDS_L = 0x74,
	OP_STC = 0x79, OP_STS = 0x7b, OP_STS_L = 0x7c,
};

// Registers. x19 the CPU running, x20 the other CPU, x21 the host address of the block's first
// instruction, x22 the timestamp, x23 &SH7095_mem_timestamp, x24 the bus time (the master's, written
// back before memory accesses, switches and exits), x25 the next event's time, x26 the timers' next
// time, x27 MA_until, x28 EPending, x29 EPending as the last DoID saw it (bit 0: the last fetch found
// a word other than the compiled one, Pipe_IF holding it). Scratch: x0-x17, x30.
//
// Both CPUs run in native code together: when the master's turn ends (the run loop's slave
// catch-up) it saves where it goes on (jit_resume) and jumps to where the slave left off, and back;
// a CPU with no native code at its state sends both back to C (the Exit stub), the run loop carrying
// on from the same point.
// x25, x26: the limits a boundary compares the timestamp with (master: the slave's timestamp + 1;
// the next event and the timers, or 0x80000000 once the bus time has reached the event; slave: the
// lower of the master's timestamp and the timers), x18 MA_until - 0x20000000 (a fetch at PC & 2).
enum { RC = 19, ROTHER = 20, RPAGE = 21, RTS = 22, RMEMP = 23, RMEM = 24, RLIM = 25, RMA = 27, REP = 28, RSNAP = 29, RMAK = 18 };

#define OFF(f) ((uint32_t) offsetof(struct Sh2, f))
#define OFF_R(n) (OFF(R) + 4 * (n))
#define OFF_WB(n) (OFF(WB_until) + 4 * (n))

// (x86 code is about 2.5 times as large.)
#define CODE_SIZE ((uint32_t) sizeof(a64ins) == 1 ? 256u << 20 : 64u << 20)
#define BLOCK_MAX 48

struct Entry {
	uint32_t pc, pipe_id, pipe_if;
	uint16_t seen;
	bool tried;
	uint8_t pad;
	void* code;  // full entry: loads the registers
	void* fast;  // with the registers already loaded
};
_Static_assert(sizeof(struct Entry) == 32, "Entry size");

#define TABLE_BITS 18
static struct Entry Table[2][1u << TABLE_BITS];
#define TABLE_INDEX(pc) ((((pc) >> 1) ^ ((pc) >> 17) ^ ((pc) >> 25)) & ((1u << TABLE_BITS) - 1))

static void (*EnterStub)(struct Sh2* c, void* code);
static a64ins* StubExit;
static a64ins* StubDispatch;
static a64ins* StubExitLazy[2];  // x9: the boundary's state writer
static a64ins* StubExitMem[2];
static a64ins* StubSwitch[2];    // x9: the state writer or 0, x30: where to go on
static a64ins* StubBoundary[2];  // a boundary's slow path: x9 the state writer or 0, x30 its compare
static a64ins* StubResume[2];
// Ic: w1 a line's address; w0 = 0 when a way of its set holds it as memory does (sh2.h ic_way), the
// lookup then done (the LRU bits, ic_ok, ic_k, ic_ptr); 1 otherwise.
static a64ins* StubIcWay;
// Ic, a fetch's lookup out of line (w1 the address, w2 for Cmp the 32 bits compiled): a way's, else
// sh2JitFetch's (Cmp: other bits leave as a fetch miss does, Pipe_IF and x29 bit 0). IcTry: a way's,
// else sh2JitFetchIf's, w0 its result.
static a64ins* StubIcMiss[2];
static a64ins* StubIcMissCmp[2];
static a64ins* StubIcTry[2];
// A helper called from a block (arguments in w1, w2; result in w0): the cached registers written
// back before and loaded again after.
static const void* const Helpers[] = {
	sh2JitRead8, sh2JitRead16, sh2JitRead32, sh2JitRead16I, sh2JitRead32I,
	sh2JitWrite8, sh2JitWrite16, sh2JitWrite32, sh2JitMacL, sh2JitLdcSr, sh2JitMacW, sh2JitFetch, sh2JitFetchIf, sh2JitStale,
	sh2JitMacLSum,
};
#define NHELPERS (sizeof(Helpers) / sizeof(Helpers[0]))
static a64ins* StubHelper[2][NHELPERS];
static a64ins* CodeBlocks;
// Balanced and Fast: the master's turn in cycles before the slave catches up (sh2.c runTurns); 0 in Exact
// Fastest's: the high work RAM (x26) and its code map (x27, the others' MA_until).
#define RRAM 26
#define RMAP 27

static int32_t Turn;
// Fastest: compiled code without the write-back, fetch and multiplier timing, and with the turn's
// limit looked at only where a block ends.
static bool Lean;
// Balanced: instruction fetches go through the cache (sh2.c FetchLine). The code looks up a line
// where it starts on it (sh2.h ic_ok: a lookup that would change nothing), or calls sh2JitFetch.
static bool Ic;

static a64ins* Code;
static a64ins* CodeNext;   // the current chunk's hot (main path) part
static a64ins* HotEnd;
static a64ins* ColdNext;   // its cold (out-of-line) part
static a64ins* ColdEnd;
// Code goes in 1 MiB chunks, main paths packed in the first half and the out-of-line pieces in the
// second (all within a conditional branch's reach).
#define CHUNK_UNITS ((1u << 20) / sizeof(a64ins))

static void chunkAt(a64ins* base)
{
	CodeNext = base;
	HotEnd = base + CHUNK_UNITS / 2;
	ColdNext = HotEnd;
	ColdEnd = base + CHUNK_UNITS;
}

// Room for another block here, or in the next chunk (false: the buffer is full).
static bool blocksRoom(void);
static bool chunkRoom(bool move)
{
	if (!blocksRoom()) {
		return false;
	}
	if (CodeNext + (64u << 10) / sizeof(a64ins) <= HotEnd && ColdNext + (128u << 10) / sizeof(a64ins) <= ColdEnd) {
		return true;
	}
	if (ColdEnd + CHUNK_UNITS > Code + CODE_SIZE / sizeof(a64ins)) {
		return false;
	}
	if (move) {
		chunkAt(ColdEnd);
	}
	return true;
}
static const int32_t* NextEvent;
static const uint8_t* Decode;
static uint64_t StatBlocks, StatRuns, StatInstrs, StatFlushes, StatBytes, StatHotBytes, StatDrops;
enum { ST_INSTR, ST_X_OTHER, ST_X_EVENT, ST_X_FRT, ST_X_PIPE, ST_X_CHAIN, ST_X_END, ST__COUNT };
static uint64_t Stats[2][ST__COUNT];
// With ARQ_SAT_JITSTATS: the steps left to the interpreter, by op (Pipe_ID's top byte).
static uint64_t InterpOps[256];
static bool WantStats;
// Compiled once a state has come up this often (ARQ_SAT_JITHOT).
static uint16_t Threshold = 2;

static struct Entry* lookupOrCompile(struct Sh2* c, unsigned which, bool mayFlush);

// The slave's catch-up when it has no native code to go on with (from the master's Switch stub):
// interpreter steps as the run loop does, until it catches up (0) or there's a block for its state
// (1, then into it through Dispatch).
static int SlaveCatchUp(void)
{
	struct Sh2* const s = &CPU[1];
	while (LIKELY(CPU[0].timestamp > s->timestamp)) {
		if (UNLIKELY(s->jit_icstep)) {
			s->jit_icstep = 0;
			sh2StepCpu(s);
			continue;
		}
		if (UNLIKELY(Lean) && ((s->Pipe_ID >> 24) | 0x80) == 0xFF && sh2SlaveStorm(CPU[0].timestamp)) {
			break;
		}
		if (s->timestamp < s->FRT_WDT_NextTS && lookupOrCompile(s, 1, false)) {
			return 1;
		}
		sh2StepCpu(s);
	}
	return 0;
}

// The cached registers from memory, and the limits from them (after a memory access or the other
// CPU's turn).
// The limit a boundary compares the timestamp with (x25). Master: the lowest of the slave's
// timestamp + 1, the next event and the timers, or 0x80000000 when the bus time has reached the
// event or a DMA timing penalty waits (all into the Boundary stub). Slave: the lower of the master's
// timestamp and the timers.
static void emitLimit(struct A64* e, unsigned which)
{
	a64_ldr_w(e, 11, RC, OFF(FRT_WDT_NextTS));
	if (which == 0) {
		if (Turn) {
			a64_ldr_w(e, RLIM, RC, OFF(jit_turn_until));
		} else {
			// (An inactive slave's timestamp is 0x7FFFFFFF: no +1 past it.)
			a64_ldr_w(e, 10, ROTHER, OFF(timestamp));
			a64_adds_w_imm(e, RLIM, 10, 1);
			a64_csel_w(e, RLIM, 10, RLIM, A64_VS);
		}
		a64_cmp_w(e, RLIM, 11);
		a64_csel_w(e, RLIM, RLIM, 11, A64_LT);
		a64_ldr_x(e, 16, RC, OFF(jit_next_event));
		a64_ldr_w(e, 12, 16, 0);
		if (!Turn) {
			// (In turns, the master stops only at its turn's end or when the bus time reaches the event.)
			a64_cmp_w(e, RLIM, 12);
			a64_csel_w(e, RLIM, RLIM, 12, A64_LT);
		}
		a64_movz_w(e, 13, 0x8000, 1);
		a64_cmp_w(e, RMEM, 12);
		a64_csel_w(e, RLIM, 13, RLIM, A64_GE);
		a64_ldr_w(e, 12, RC, OFF(DMA_PenaltyKludgeAccum));
		a64_cmp_w(e, 12, WZR);
		a64_csel_w(e, RLIM, 13, RLIM, A64_NE);
	} else {
		a64_ldr_w(e, 10, ROTHER, OFF(timestamp));
		a64_cmp_w(e, 10, 11);
		a64_csel_w(e, RLIM, 10, 11, A64_LT);
		a64_movz_w(e, 13, 0x8000, 1);
	}
	// (Compiled code written over: into the Boundary stub, which leaves.)
	a64_ldr_w(e, 10, RC, OFF(jit_drop));
	a64_cmp_w(e, 10, WZR);
	a64_csel_w(e, RLIM, 13, RLIM, A64_NE);
}

// The cached registers from memory, and the limit (after a memory access or the other CPU's turn).
static void emitReload(struct A64* e, unsigned which)
{
	a64_ldr_w(e, RTS, RC, OFF(timestamp));
	a64_ldr_w(e, RMEM, RMEMP, 0);
	if (!Lean) {
		a64_ldr_w(e, RMA, RC, OFF(MA_until));
		a64_movz_w(e, 9, 0x2000, 1);
		a64_sub_w(e, RMAK, RMA, 9);
	}
	a64_ldr_w(e, REP, RC, OFF(EPending));
	if (!Lean) {
		a64_ldr_x(e, RRAM, RC, OFF(jit_ram));
	}
	emitLimit(e, which);
}

static void updateMAK(struct A64* e)
{
	a64_movz_w(e, 9, 0x2000, 1);
	a64_sub_w(e, RMAK, RMA, 9);
}

static void stubWriteBack(struct A64* e, unsigned which)
{
	a64_str_w(e, RTS, RC, OFF(timestamp));
	if (which == 0) {
		a64_str_w(e, RMEM, RMEMP, 0);
	}
}

static void makeStubs(void)
{
	struct A64 a = { .p = Code, .end = Code + (64u << 10) / sizeof(a64ins) };
	struct A64* e = &a;
	a64ins* toExit[32];
	unsigned nExit = 0;
	a64ins* toDispatch[2];
	unsigned nDispatch = 0;

	// EnterStub(c, code)
	EnterStub = (void (*)(struct Sh2*, void*)) (void*) e->p;
	a64_stp_x_pre(e, 29, 30, SP, -96);
	a64_stp_x(e, 19, 20, SP, 16);
	a64_stp_x(e, 21, 22, SP, 32);
	a64_stp_x(e, 23, 24, SP, 48);
	a64_stp_x(e, 25, 26, SP, 64);
	a64_stp_x(e, 27, 28, SP, 80);
	a64_mov_x(e, 19, 0);
	a64_mov_x_imm(e, 20, (uintptr_t) &CPU[0]);
	a64_mov_x_imm(e, 10, (uintptr_t) &CPU[1]);
	a64_cmp_x(e, 19, 20);
	a64_csel_x(e, 20, 10, 20, A64_EQ);
	a64_mov_x_imm(e, RMEMP, (uintptr_t) &SH7095_mem_timestamp);
	if (Lean) {
		a64_mov_x_imm(e, RRAM, (uintptr_t) SH2_JIT_RAM);
	} else {
		a64_ldr_x(e, RRAM, 19, OFF(jit_ram));
	}
	a64_mov_x_imm(e, RMAP, (uintptr_t) sh2CodeMap);
	a64_br(e, 1);

	// Exit: back to C (this CPU's state already written; the other's written by its jit_mat if it
	// is switched out), neither CPU resumable.
	StubExit = e->p;
	a64_ldr_x(e, 10, 20, OFF(jit_resume));
	a64ins* noOther = a64_cbz_x(e, 10);
	a64_ldr_x(e, 11, 20, OFF(jit_mat));
	a64ins* noMat = a64_cbz_x(e, 11);
	a64_mov_x(e, 0, 20);
	a64_ldr_w(e, 1, 20, OFF(jit_snap));
	a64_blr(e, 11);
	a64_patch(noOther, e->p);
	a64_patch(noMat, e->p);
	a64_str_x(e, XZR, 19, OFF(jit_resume));
	a64_str_x(e, XZR, 20, OFF(jit_resume));
	a64_ldp_x(e, 19, 20, SP, 16);
	a64_ldp_x(e, 21, 22, SP, 32);
	a64_ldp_x(e, 23, 24, SP, 48);
	a64_ldp_x(e, 25, 26, SP, 64);
	a64_ldp_x(e, 27, 28, SP, 80);
	a64_ldp_x_post(e, 29, 30, SP, 96);
	a64_ret(e);

	// Dispatch: into the block for x19's state (written in memory), else Exit.
	StubDispatch = e->p;
	a64_ldr_w(e, 10, 19, OFF(PC));
	a64_lsr_w_imm(e, 11, 10, 1);
	a64_lsr_w_imm(e, 12, 10, 17);
	a64_eor_w(e, 11, 11, 12);
	a64_lsr_w_imm(e, 12, 10, 25);
	a64_eor_w(e, 11, 11, 12);
	a64_ubfm_w(e, 11, 11, 0, TABLE_BITS - 1);
	a64_ldr_x(e, 12, 19, OFF(jit_table));
	a64_add_x_lsl(e, 12, 12, 11, 5);
	a64_ldr_w(e, 13, 12, offsetof(struct Entry, pc));
	a64_cmp_w(e, 13, 10);
	toExit[nExit++] = a64_bcond(e, A64_NE);
	a64_ldr_w(e, 13, 12, offsetof(struct Entry, pipe_id));
	a64_ldr_w(e, 14, 19, OFF(Pipe_ID));
	a64_cmp_w(e, 13, 14);
	toExit[nExit++] = a64_bcond(e, A64_NE);
	a64_ldr_w(e, 13, 12, offsetof(struct Entry, pipe_if));
	a64_ldr_w(e, 14, 19, OFF(Pipe_IF));
	a64_cmp_w(e, 13, 14);
	toExit[nExit++] = a64_bcond(e, A64_NE);
	a64_ldr_w(e, 13, 19, OFF(timestamp));
	a64_ldr_w(e, 14, 19, OFF(FRT_WDT_NextTS));
	a64_cmp_w(e, 13, 14);
	toExit[nExit++] = a64_bcond(e, A64_GE);
	if (Ic) {
		// (Compiled code fetches through the cache, with instruction fills on.)
		a64_mov_x_imm(e, 14, OFF(CCR));
		a64_ldrb_w_reg(e, 13, 19, 14);
		a64_mov_w_imm(e, 14, CCR_CE | CCR_ID);
		a64_and_w(e, 13, 13, 14);
		a64_cmp_w_imm(e, 13, CCR_CE);
		toExit[nExit++] = a64_bcond(e, A64_NE);
	}
	a64_ldr_x(e, 13, 12, offsetof(struct Entry, code));
	toExit[nExit++] = a64_cbz_x(e, 13);
	a64_str_w(e, WZR, 19, OFF(jit_drop));
	a64_br(e, 13);

	// IcWay (x9-x17 and x30 are free here).
	{
		a64ins* const entry = e->p;
		a64_ubfm_w(e, 9, 1, 4, 9);
		a64_add_x_lsl(e, 10, RC, 9, 4);
		a64_mov_x_imm(e, 11, OFF(ic_way));
		a64_add_x(e, 10, 10, 11);
		a64_ldp_w(e, 11, 12, 10, 0);
		a64_ldp_w(e, 13, 14, 10, 8);
		a64ins* found[4];
		a64_cmp_w(e, 11, 1);
		found[0] = a64_bcond(e, A64_EQ);
		a64_cmp_w(e, 12, 1);
		found[1] = a64_bcond(e, A64_EQ);
		a64_cmp_w(e, 13, 1);
		found[2] = a64_bcond(e, A64_EQ);
		a64_cmp_w(e, 14, 1);
		found[3] = a64_bcond(e, A64_EQ);
		a64_mov_w_imm(e, 0, 1);
		a64_ret(e);
		a64ins* common[4];
		for (unsigned k = 0; k < 4; k++) {
			a64_patch(found[k], e->p);
			a64_mov_w_imm(e, 15, k);
			a64_mov_w_imm(e, 16, sh2LruUpdate(k) & 0xFF);
			a64_mov_w_imm(e, 17, sh2LruUpdate(k) >> 8);
			common[k] = a64_b(e);
		}
		for (unsigned k = 0; k < 4; k++) {
			a64_patch(common[k], e->p);
		}
		// The LRU bits.
		a64_add_x(e, 10, RC, 9);
		a64_mov_x_imm(e, 11, OFF(Cache_LRU));
		a64_add_x(e, 10, 10, 11);
		a64_ldrb_w(e, 12, 10, 0);
		a64_and_w(e, 12, 12, 16);
		a64_orr_w(e, 12, 12, 17);
		a64_strb_w(e, 12, 10, 0);
		// ic_ok[s] = the line; ic_ptr[s] = &Cache[s].Data[way]
		a64_add_x_lsl(e, 10, RC, 9, 2);
		a64_mov_x_imm(e, 11, OFF(ic_ok));
		a64_add_x(e, 10, 10, 11);
		a64_str_w(e, 1, 10, 0);
		// ic_k[s] = ic_area[A >> 19] | (A >> 10 & 0x3FF)
		a64_ubfm_w(e, 10, 1, 19, 28);
		a64_ldr_x(e, 11, RC, OFF(ic_area));
		a64_add_x_lsl(e, 11, 11, 10, 1);
		a64_ldrh_w(e, 10, 11, 0);
		a64_ubfm_w(e, 12, 1, 10, 19);
		a64_orr_w(e, 10, 10, 12);
		a64_add_x_lsl(e, 11, RC, 9, 1);
		a64_strh_w(e, 10, 11, OFF(ic_k));
		a64_add_x_lsl(e, 10, RC, 9, 6);
		a64_add_x_lsl(e, 10, 10, 9, 4);
		a64_add_x_lsl(e, 10, 10, 15, 4);
		a64_mov_x_imm(e, 11, OFF(Cache) + offsetof(struct Sh2CacheEntry, Data));
		a64_add_x(e, 10, 10, 11);
		a64_add_x_lsl(e, 12, RC, 9, 3);
		a64_mov_x_imm(e, 11, OFF(ic_ptr));
		a64_add_x(e, 12, 12, 11);
		a64_str_x(e, 10, 12, 0);
		a64_mov_w_imm(e, 0, 0);
		a64_ret(e);
		StubIcWay = entry;
	}

	// Resume: a CPU's registers again after the other's turn, then on where it left (jit_back).
	for (unsigned w = 0; w < 2; w++) {
		StubResume[w] = e->p;
		if (Turn && w == 0) {
			a64_ldr_w(e, 10, RMEMP, 0);
			a64_ldr_w(e, 11, RC, OFF(jit_bus));
			a64_cmp_w(e, 11, 10);
			a64_csel_w(e, 10, 11, 10, A64_GT);
			a64_str_w(e, 10, RMEMP, 0);
			a64_str_w(e, WZR, RC, OFF(jit_held));
		}
		emitReload(e, w);
		a64_ldr_w(e, RSNAP, RC, OFF(jit_snap));
		a64_ldr_x(e, RPAGE, RC, OFF(jit_page));
		a64_ldr_x(e, 30, RC, OFF(jit_back));
		a64_br(e, 30);
	}

	for (unsigned w = 0; w < 2; w++) {
		// ExitLazy: the registers written back, the pipeline state by x9(x0 = CPU, w1 = snapshot).
		StubExitLazy[w] = e->p;
		stubWriteBack(e, w);
		a64_mov_x(e, 0, RC);
		a64_mov_w(e, 1, RSNAP);
		a64_blr(e, 9);
		toExit[nExit++] = a64_b(e);
		// ExitMem: the registers written back (the state is in memory).
		StubExitMem[w] = e->p;
		stubWriteBack(e, w);
		toExit[nExit++] = a64_b(e);
		// Switch: this CPU noted (registers written back, snapshot, page, state writer, where to go
		// on) and resumable through StubResume, then on where the other left off. The master's
		// other: or into its block (Dispatch); the slave's: or, the master not in native code, C.
		StubSwitch[w] = e->p;
		stubWriteBack(e, w);
		if (Turn && w == 0) {
			// Back from the catch-up through the turn's end again, as the run loop starts a turn.
			a64_str_w(e, RTS, RC, OFF(jit_turn_until));
			a64_ldr_w(e, 10, RMEMP, 0);
			a64_str_w(e, 10, RC, OFF(jit_bus));
			a64_ldr_w(e, 10, ROTHER, OFF(timestamp));
			a64_str_w(e, 10, RMEMP, 0);
			a64_movz_w(e, 10, 1, 0);
			a64_str_w(e, 10, RC, OFF(jit_held));
		}
		a64_str_w(e, RSNAP, RC, OFF(jit_snap));
		a64_str_x(e, RPAGE, RC, OFF(jit_page));
		a64_str_x(e, 9, RC, OFF(jit_mat));
		a64_str_x(e, 30, RC, OFF(jit_back));
		if (w == 1) {
			a64_ldr_x(e, 10, ROTHER, OFF(jit_resume));
			a64ins* masterThere = a64_cbnz_x(e, 10);
			// Back to C: this slave's pipeline state written (x9 if lazy), not resumable.
			a64ins* noMat = a64_cbz_x(e, 9);
			a64_mov_x(e, 0, RC);
			a64_mov_w(e, 1, RSNAP);
			a64_blr(e, 9);
			a64_patch(noMat, e->p);
			toExit[nExit++] = a64_b(e);
			a64_patch(masterThere, e->p);
		}
		a64_mov_x_imm(e, 10, (uintptr_t) StubResume[w]);
		a64_str_x(e, 10, RC, OFF(jit_resume));
		a64_mov_x(e, 10, RC);
		a64_mov_x(e, RC, ROTHER);
		a64_mov_x(e, ROTHER, 10);
		a64_ldr_x(e, 10, RC, OFF(jit_resume));
		a64ins* none = w == 0 ? a64_cbz_x(e, 10) : NULL;
		a64_str_x(e, XZR, RC, OFF(jit_resume));
		a64_br(e, 10);
		if (w == 0) {
			// The slave has nothing to go on with: its catch-up in C; then into its block, or back
			// to the master.
			a64_patch(none, e->p);
			a64_mov_x_imm(e, 16, (uintptr_t) SlaveCatchUp);
			a64_call_c(e, 16);
			toDispatch[nDispatch++] = a64_cbnz_w(e, 0);
			a64_mov_x(e, 10, RC);
			a64_mov_x(e, RC, ROTHER);
			a64_mov_x(e, ROTHER, 10);
			a64_ldr_x(e, 10, RC, OFF(jit_resume));
			a64_str_x(e, XZR, RC, OFF(jit_resume));
			a64_br(e, 10);
		}
	}

	// Boundary: a boundary's timestamp reached its limit. The run loop's work in its order: the DMA
	// timing penalty, the other CPU's turn, the bus time, the next event and the timers; back to the
	// compare (x30) with the limit again, or out.
	for (unsigned w = 0; w < 2; w++) {
		StubBoundary[w] = e->p;
		a64ins* out[6];
		unsigned nout = 0;
		a64_ldr_w(e, 10, RC, OFF(jit_drop));
		out[nout++] = a64_cbnz_w(e, 10);
		if (w == 0 && Turn) {
			a64_ldr_w(e, 10, RC, OFF(DMA_PenaltyKludgeAccum));
			a64ins* none = a64_cbz_w(e, 10);
			a64_add_w(e, RTS, RTS, 10);
			a64_str_w(e, WZR, RC, OFF(DMA_PenaltyKludgeAccum));
			a64_patch(none, e->p);
			a64_ldr_x(e, 16, RC, OFF(jit_next_event));
			a64_ldr_w(e, 11, 16, 0);
			a64_ldr_w(e, 10, RC, OFF(jit_turn_until));
			a64_cmp_w(e, RTS, 10);
			a64ins* ended = a64_bcond(e, A64_GE);
			a64_cmp_w(e, RMEM, 11);
			a64ins* ended2 = a64_bcond(e, A64_GE);
			a64ins* timers = a64_b(e);
			a64_patch(ended, e->p);
			a64_patch(ended2, e->p);
			// The turn is over: the slave catches up (in C if it's in a wait loop), then the bus time
			// is the master's if behind
			a64_ldr_w(e, 10, RC, OFF(jit_solo));
			out[nout++] = a64_cbnz_w(e, 10);
			a64_ldr_w(e, 10, ROTHER, OFF(timestamp));
			a64_cmp_w(e, RTS, 10);
			a64_patch(a64_bcond(e, A64_GT), StubSwitch[0]);
			a64_cmp_w(e, RMEM, RTS);
			a64_csel_w(e, RMEM, RMEM, RTS, A64_GT);
			a64_cmp_w(e, RMEM, 11);
			out[nout++] = a64_bcond(e, A64_GE);
			a64_add_w_imm(e, 14, RTS, (uint32_t) Turn);
			a64_cmp_w(e, 14, 11);
			a64_csel_w(e, 14, 14, 11, A64_LT);
			a64_str_w(e, 14, RC, OFF(jit_turn_until));
			a64_patch(timers, e->p);
			a64_ldr_w(e, 12, RC, OFF(FRT_WDT_NextTS));
			a64_cmp_w(e, RTS, 12);
			out[nout++] = a64_bcond(e, A64_GE);
		} else if (w == 0) {
			a64_ldr_w(e, 10, RC, OFF(DMA_PenaltyKludgeAccum));
			a64ins* none = a64_cbz_w(e, 10);
			a64_add_w(e, RTS, RTS, 10);
			a64_str_w(e, WZR, RC, OFF(DMA_PenaltyKludgeAccum));
			a64_patch(none, e->p);
			a64_ldr_w(e, 10, ROTHER, OFF(timestamp));
			a64_cmp_w(e, RTS, 10);
			a64_patch(a64_bcond(e, A64_GT), StubSwitch[0]);
			a64_cmp_w(e, RMEM, RTS);
			a64_csel_w(e, RMEM, RMEM, RTS, A64_GT);
			a64_ldr_x(e, 16, RC, OFF(jit_next_event));
			a64_ldr_w(e, 11, 16, 0);
			a64_cmp_w(e, RMEM, 11);
			out[nout++] = a64_bcond(e, A64_GE);
			a64_ldr_w(e, 12, RC, OFF(FRT_WDT_NextTS));
			a64_cmp_w(e, RTS, 12);
			out[nout++] = a64_bcond(e, A64_GE);
		} else {
			a64_ldr_w(e, 12, RC, OFF(FRT_WDT_NextTS));
			a64_cmp_w(e, RTS, 12);
			out[nout++] = a64_bcond(e, A64_GE);
			a64_patch(a64_b(e), StubSwitch[1]);
		}
		if (w == 0) {
			emitLimit(e, 0);
			a64_br(e, 30);
		}
		for (unsigned i = 0; i < nout; i++) {
			a64_patch(out[i], e->p);
		}
		a64ins* lazy = a64_cbnz_x(e, 9);
		a64_patch(a64_b(e), StubExitMem[w]);
		a64_patch(lazy, e->p);
		a64_patch(a64_b(e), StubExitLazy[w]);
	}

	for (unsigned w = 0; w < 2; w++) {
		for (unsigned h = 0; h < NHELPERS; h++) {
			StubHelper[w][h] = e->p;
			stubWriteBack(e, w);
			a64_stp_x_pre(e, 29, 30, SP, -16);
			a64_mov_x(e, 0, RC);
			a64_mov_x_imm(e, 16, (uintptr_t) Helpers[h]);
			a64_call_c(e, 16);
			a64_mov_w(e, 17, 0);
			emitReload(e, w);
			if (Lean) {
				// (Fastest's code doesn't wait for a register's load or the pipeline, but what went
				// through the bus or a chip takes its time: the timestamp on to where the access ends.)
				a64_ldr_w(e, 9, RC, OFF(MA_until));
				a64_cmp_w(e, RTS, 9);
				a64_csel_w(e, RTS, 9, RTS, A64_LT);
			}
			a64_mov_w(e, 0, 17);
			a64_ldp_x_post(e, 29, 30, SP, 16);
			a64_ret(e);
		}
	}

	for (unsigned w = 0; w < 2; w++) {
		unsigned hFetch = 0, hFetchIf = 0;
		for (unsigned h = 0; h < NHELPERS; h++) {
			hFetch = Helpers[h] == (const void*) sh2JitFetch ? h : hFetch;
			hFetchIf = Helpers[h] == (const void*) sh2JitFetchIf ? h : hFetchIf;
		}
		for (unsigned kind = 0; kind < 3; kind++) {
			a64ins* const entry = e->p;
			a64_stp_x_pre(e, 1, 2, SP, -32);
			a64_str_x(e, 30, SP, 16);
			a64_movn_w(e, 9, 0xF, 0);
			a64_and_w(e, 1, 1, 9);
			a64_patch(a64_bl(e), StubIcWay);
			a64ins* found = a64_cbz_w(e, 0);
			a64_ldp_x(e, 1, 2, SP, 0);
			a64_patch(a64_bl(e), StubHelper[w][kind == 2 ? hFetchIf : hFetch]);
			a64ins* same = NULL;
			if (kind == 1) {
				a64_ldr_x(e, 2, SP, 8);
				a64_cmp_w(e, 0, 2);
				same = a64_bcond(e, A64_EQ);
				a64_lsr_w_imm(e, 15, 0, 16);
				a64_str_w(e, 15, RC, OFF(Pipe_IF));
				a64_mov_w_imm(e, 9, 1);
				a64_orr_w(e, RSNAP, RSNAP, 9);
			}
			a64_patch(found, e->p);
			if (same) {
				a64_patch(same, e->p);
			}
			a64_ldr_x(e, 30, SP, 16);
			a64_ldp_x_post(e, 1, 2, SP, 32);
			a64_ret(e);
			(kind == 0 ? StubIcMiss : kind == 1 ? StubIcMissCmp : StubIcTry)[w] = entry;
		}
	}

	for (unsigned i = 0; i < nExit; i++) {
		a64_patch(toExit[i], StubExit);
	}
	for (unsigned i = 0; i < nDispatch; i++) {
		a64_patch(toDispatch[i], StubDispatch);
	}
	CodeBlocks = e->p;
	__builtin___clear_cache((char*) Code, (char*) e->p);
	if (getenv("ARQ_SAT_JITSTATS")) {
		fprintf(stderr, "stubs: exit +%lx dispatch +%lx resume +%lx +%lx exitlazy +%lx +%lx exitmem +%lx +%lx switch +%lx +%lx end +%lx\n",
			(long) ((char*) StubExit - (char*) Code), (long) ((char*) StubDispatch - (char*) Code), (long) ((char*) StubResume[0] - (char*) Code), (long) ((char*) StubResume[1] - (char*) Code),
			(long) ((char*) StubExitLazy[0] - (char*) Code), (long) ((char*) StubExitLazy[1] - (char*) Code), (long) ((char*) StubExitMem[0] - (char*) Code), (long) ((char*) StubExitMem[1] - (char*) Code),
			(long) ((char*) StubSwitch[0] - (char*) Code), (long) ((char*) StubSwitch[1] - (char*) Code), (long) ((char*) CodeBlocks - (char*) Code));
	}
}

// Links: where a block of the work RAM's code goes on to a place known when it's compiled, it
// branches straight to that place's block (its state is what the block was compiled for, as long
// as the code map hasn't dropped the code), once there is one: until then the place is looked up as
// ever, and the branch is written in when the block is compiled.
struct Link {
	a64ins* site;
	uint32_t pc, pid, pif;
	int32_t next;
	uint8_t which;
	bool patched;
};
enum { LINKS = 1 << 17, LINK_HEADS = 1 << 14 };
static struct Link Links[LINKS];
static int32_t LinkHeads[LINK_HEADS];
static int32_t LinkCount = -1;
static uint64_t StatLinks;

static void linksReset(void)
{
	for (unsigned i = 0; i < LINK_HEADS; i++) {
		LinkHeads[i] = -1;
	}
	LinkCount = 0;
}

// The links a block added since `from` taken back (it wasn't kept: its room is used again).
static void linksRollback(int32_t from)
{
	while (LinkCount > from) {
		const struct Link* l = &Links[--LinkCount];
		LinkHeads[TABLE_INDEX(l->pc) & (LINK_HEADS - 1)] = l->next;
	}
}

static void linkBranch(a64ins* site, const void* to)
{
	a64_link(site, to);
	StatLinks++;
}

// A link site back to what a64_link_site wrote (on into the chain's lookup).
static void linkUndo(a64ins* site)
{
#if defined(__x86_64__)
	static const uint8_t nop5[5] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
	memcpy(site, nop5, sizeof(nop5));
#else
	*site = 0xD503201F;
	__builtin___clear_cache((char*) site, (char*) (site + 1));
#endif
}

// A link noted (patched: already branching to its block); false if there's no room for it.
static bool linkAdd(a64ins* site, unsigned which, uint32_t pc, uint32_t pid, uint32_t pif, bool patched)
{
	if (LinkCount < 0 || LinkCount >= LINKS) {
		return false;
	}
	struct Link* l = &Links[LinkCount];
	l->site = site;
	l->pc = pc;
	l->pid = pid;
	l->pif = pif;
	l->which = which;
	l->patched = patched;
	l->next = LinkHeads[TABLE_INDEX(pc) & (LINK_HEADS - 1)];
	LinkHeads[TABLE_INDEX(pc) & (LINK_HEADS - 1)] = LinkCount++;
	return true;
}

// A block was compiled: the places waiting for it branch to it.
// Where a link goes in a block: past the check of IBuffer of one entered at PC & 2 (Ic).
static size_t IcEntryLen;
static void* linkTarget(const struct Entry* en)
{
	return Ic && (en->pc & 2) ? (void*) ((a64ins*) en->fast + IcEntryLen) : en->fast;
}

static void linksResolve(unsigned which, const struct Entry* en)
{
	if (LinkCount < 0 || !en->fast) {
		return;
	}
	for (int32_t i = LinkHeads[TABLE_INDEX(en->pc) & (LINK_HEADS - 1)]; i >= 0; i = Links[i].next) {
		struct Link* l = &Links[i];
		if (!l->patched && l->which == which && l->pc == en->pc && l->pid == en->pipe_id && l->pif == en->pipe_if) {
			linkBranch(l->site, linkTarget(en));
			l->patched = true;
		}
	}
}

// ---- Blocks kept (as the dynarecs of Yabause's forks and armGBA do): a write over a block's
// instructions takes out only that block (its entry and the links into it), and a block wanted again
// whose instructions are unchanged is taken back instead of compiled anew. Its room is reused at
// the next flush.
struct Blk {
	void* code;
	void* fast;
	uint32_t pc, pid, pif;
	uint32_t lo, hi;  // its first and last word (the code map's marks, with the marks after)
	uint32_t src;     // in SrcPool: the words lo..hi, then each mark's address and word
	uint32_t slo, shi;  // the lowest and highest of those words' offsets in the high work RAM
	uint8_t nmarks, which;
	bool live, noFetch;
	bool byCpu;       // taken out by an SH-2's write
	int32_t next;     // the next block in its key's list
};
enum { BLKS = 1 << 17, BLK_HEADS = 1 << 14, SRC_POOL = 1 << 21, MEMBERS = 1 << 19, REGION_BITS = 6, REGIONS = 0x100000 >> REGION_BITS };
static struct Blk Blks[BLKS];
static int32_t BlkCount, BlkHeads[BLK_HEADS];
static uint32_t SrcPool[SRC_POOL], SrcUsed;
// By 64 bytes of the high work RAM: the code-map blocks with a word there.
static struct {
	int32_t blk, next;
} Members[MEMBERS];
static int32_t MemberCount, RegionHeads[REGIONS];

static uint16_t wordAt(uint32_t A);

#define BLK_HASH(which, pc) ((TABLE_INDEX(pc) ^ ((which) << 13)) & (BLK_HEADS - 1))

static void blocksReset(void)
{
	BlkCount = 0;
	SrcUsed = 0;
	MemberCount = 0;
	for (unsigned i = 0; i < BLK_HEADS; i++) {
		BlkHeads[i] = -1;
	}
	for (unsigned i = 0; i < REGIONS; i++) {
		RegionHeads[i] = -1;
	}
}

static bool blocksRoom(void)
{
	return BlkCount < BLKS && SrcUsed + 8 * BLOCK_MAX + 32 <= SRC_POOL && MemberCount + 2 * BLOCK_MAX + 16 <= MEMBERS && LinkCount + 4 * BLOCK_MAX <= LINKS;
}

static uint32_t blkMark(const struct Blk* b, unsigned i)
{
	return SrcPool[b->src + ((b->hi - b->lo) >> 1) + 1 + 2 * i];
}

// The code map counts the live blocks that use a word (from 255 on, for good).
static void blkCountWord(uint32_t a, int d)
{
	uint8_t* const n = &sh2CodeMap[(a & 0xFFFFF) >> 1];
	if (*n != 255 && (d > 0 || *n)) {
		*n += d;
	}
}

static void blkCount(const struct Blk* b, int d)
{
	for (uint32_t a = b->lo; a <= b->hi; a += 2) {
		blkCountWord(a, d);
	}
	for (unsigned i = 0; i < b->nmarks; i++) {
		blkCountWord(blkMark(b, i), d);
	}
}

// Whether a word of the high work RAM (its offset) is one the block was compiled from.
static bool blkUses(const struct Blk* b, uint32_t off)
{
	if (off < b->slo || off > b->shi) {
		return false;
	}
	if (((off - b->lo) & 0xFFFFF) <= ((b->hi - b->lo) & 0xFFFFF)) {
		return true;
	}
	for (unsigned i = 0; i < b->nmarks; i++) {
		if (((blkMark(b, i) ^ off) & 0xFFFFE) == 0) {
			return true;
		}
	}
	return false;
}

static void blkJoin(int32_t id, uint32_t a)
{
	const uint32_t r = (a & 0xFFFFF) >> REGION_BITS;
	if (RegionHeads[r] < 0 || Members[RegionHeads[r]].blk != id) {
		Members[MemberCount].blk = id;
		Members[MemberCount].next = RegionHeads[r];
		RegionHeads[r] = MemberCount++;
	}
}

static void blockKeep(unsigned which, const struct Sh2* c, uint32_t lo, uint32_t hi, const uint32_t* marks, unsigned nmarks, bool noFetch, void* code, void* fast)
{
	const int32_t id = BlkCount++;
	struct Blk* b = &Blks[id];
	b->code = code;
	b->fast = fast;
	b->pc = c->PC;
	b->pid = c->Pipe_ID;
	b->pif = c->Pipe_IF;
	b->lo = lo;
	b->hi = hi;
	b->src = SrcUsed;
	b->slo = lo & 0xFFFFE;
	b->shi = hi & 0xFFFFE;
	if (b->shi < b->slo) {
		b->slo = 0;
		b->shi = 0xFFFFE;
	}
	for (unsigned i = 0; i < nmarks; i++) {
		b->slo = MIN(b->slo, marks[i] & 0xFFFFE);
		b->shi = MAX(b->shi, marks[i] & 0xFFFFE);
	}
	b->nmarks = nmarks;
	b->which = which;
	b->live = true;
	b->noFetch = noFetch;
	b->byCpu = false;
	for (uint32_t a = lo; a <= hi; a += 2) {
		SrcPool[SrcUsed++] = wordAt(a);
	}
	for (unsigned i = 0; i < nmarks; i++) {
		SrcPool[SrcUsed++] = marks[i];
		SrcPool[SrcUsed++] = wordAt(marks[i]);
	}
	b->next = BlkHeads[BLK_HASH(which, b->pc)];
	BlkHeads[BLK_HASH(which, b->pc)] = id;
	if (noFetch) {
		// (With the word past the last instruction, a delay slot or what the end's state carries.)
		for (uint32_t a = lo; a <= hi; a += 2) {
			blkJoin(id, a);
		}
		for (unsigned i = 0; i < nmarks; i++) {
			blkJoin(id, marks[i]);
		}
		blkCount(b, 1);
	}
}

static void blkKill(struct Blk* b, bool cpu)
{
	b->live = false;
	b->byCpu = cpu;
	struct Entry* en = &Table[b->which][TABLE_INDEX(b->pc)];
	if (en->code == b->code) {
		en->code = NULL;
		en->fast = NULL;
		en->seen = 0;
		en->tried = false;
	}
	for (int32_t i = LinkHeads[TABLE_INDEX(b->pc) & (LINK_HEADS - 1)]; i >= 0; i = Links[i].next) {
		struct Link* l = &Links[i];
		if (l->patched && l->which == b->which && l->pc == b->pc && l->pid == b->pid && l->pif == b->pif) {
			linkUndo(l->site);
			l->patched = false;
		}
	}
}

// The code map's: a write over words blocks were compiled from (before it's made).
static void codeKill(uint32_t A, unsigned size, bool cpu)
{
	const uint32_t w0 = A & 0xFFFFE, w1 = (A + size - 1) & 0xFFFFE;
	bool any = false;
	for (uint32_t r = w0 >> REGION_BITS; r <= w1 >> REGION_BITS; r++) {
		for (int32_t m = RegionHeads[r]; m >= 0; m = Members[m].next) {
			struct Blk* b = &Blks[Members[m].blk];
			if (b->live && (blkUses(b, w0) || blkUses(b, w1))) {
				blkKill(b, cpu);
				blkCount(b, -1);
				any = true;
			}
		}
	}
	if (any) {
		CPU[0].jit_drop = CPU[1].jit_drop = 1;
		StatDrops++;
	}
}

// Whether a block from A0 is compiled without comparing its instructions with memory as it runs.
static bool smcNear(uint32_t A, uint32_t n);
static bool noFetchAt(uint32_t A0)
{
	// (Code an SH-2 keeps writing over gets the compare back.)
	return (A0 & 0x07F00000) == 0x06000000 && !smcNear(A0, BLOCK_MAX * 2 + 8);
}

// A kept block for this CPU's state whose instructions are unchanged (NULL: none).
static void* blockAgain(const struct Sh2* c, unsigned which, void** fast)
{
	for (int32_t i = BlkHeads[BLK_HASH(which, c->PC)]; i >= 0; i = Blks[i].next) {
		struct Blk* b = &Blks[i];
		if (b->which != which || b->pc != c->PC || b->pid != c->Pipe_ID || b->pif != c->Pipe_IF || b->noFetch != noFetchAt(b->lo)) {
			continue;
		}
		const uint32_t* src = &SrcPool[b->src];
		bool same = true;
		for (uint32_t a = b->lo; same && a <= b->hi; a += 2) {
			same = *src++ == wordAt(a);
		}
		for (unsigned k = 0; same && k < b->nmarks; k++, src += 2) {
			same = src[1] == wordAt(src[0]);
		}
		if (!same) {
			// (An SH-2 wrote other instructions over it and they run: code that changes itself, by
			// 256 bytes as sh2CodeSmc counts it.)
			if (b->byCpu) {
				b->byCpu = false;
				uint8_t* const n = &sh2CodeSmc[(b->lo & 0xFFFFF) >> 8];
				*n += *n < 255;
			}
			continue;
		}
		if (!b->live && b->noFetch) {
			blkCount(b, 1);
		}
		b->live = true;
		*fast = b->fast;
		return b->code;
	}
	return NULL;
}

// The code map's: a write over compiled code. No block is found again, and a running one leaves at
// its next boundary (Fastest: where it next looks at its limit); the code's room is reused at the
// next flush.
static void dropCode(void)
{
	memset(Table, 0, sizeof(Table));
	linksReset();
	blocksReset();
	CPU[0].jit_drop = CPU[1].jit_drop = 1;
	StatDrops++;
}

void sh2JitInit(const int32_t* next_event_ts)
{
	NextEvent = next_event_ts;
	Decode = sh2DecodeTab();
	if (!Code) {
		Code = a64_code_alloc(CODE_SIZE);
		if (!Code) {
			sh2JitOn = false;
			return;
		}
	}
	Turn = SH2_TURN();
	Lean = SH2_MODE == SH2_MODE_FASTEST;
	Ic = SH2_MODE == SH2_MODE_BALANCED;
	sh2CodeDrop = dropCode;
	sh2CodeKill = codeKill;
	memset(sh2CodeMap, 0, sizeof(sh2CodeMap));
	memset(sh2CodeSmc, 0, sizeof(sh2CodeSmc));
	makeStubs();
	chunkAt(CodeBlocks);
	memset(Table, 0, sizeof(Table));
	linksReset();
	blocksReset();
	for (unsigned w = 0; w < 2; w++) {
		CPU[w].jit_table = Table[w];
		CPU[w].jit_resume = NULL;
		CPU[w].jit_mem_ts = &SH7095_mem_timestamp;
		CPU[w].jit_next_event = NextEvent;
		CPU[w].jit_held = 0;
	}
	// On by default; ARQ_SAT_JIT=0 leaves the SH-2s to the interpreter.
	sh2JitOn = !getenv("ARQ_SAT_JIT") || atoi(getenv("ARQ_SAT_JIT"));
	WantStats = getenv("ARQ_SAT_JITSTATS") != NULL;
	if (getenv("ARQ_SAT_JITHOT")) {
		Threshold = atoi(getenv("ARQ_SAT_JITHOT"));
	}
}

void sh2JitPrintStats(void)
{
	static const char* const names[ST__COUNT] = { "instructions", "other CPU's turn", "exit event", "exit timers", "exit pipeline", "chained", "exit block end" };
	for (unsigned w = 0; w < 2; w++) {
		printf("%s:", w ? "slave" : "master");
		for (unsigned i = 0; i < ST__COUNT; i++) {
			printf(" %s %llu", names[i], (unsigned long long) Stats[w][i]);
		}
		printf("\n");
	}
	{
		unsigned order[256];
		for (unsigned i = 0; i < 256; i++) {
			order[i] = i;
		}
		for (unsigned i = 0; i < 256; i++) {
			for (unsigned j = i + 1; j < 256; j++) {
				if (InterpOps[order[j]] > InterpOps[order[i]]) {
					unsigned t = order[i];
					order[i] = order[j];
					order[j] = t;
				}
			}
		}
		printf("interpreted by op:");
		for (unsigned i = 0; i < 24 && InterpOps[order[i]]; i++) {
			printf(" %02x:%llu", order[i], (unsigned long long) InterpOps[order[i]]);
		}
		printf("\n");
	}
	printf("links: %llu\n", (unsigned long long) StatLinks);
	printf("code: %llu drops, %llu flushes, %llu bytes compiled, %.0f bytes per instruction (%.0f in line)\n", (unsigned long long) StatDrops, (unsigned long long) StatFlushes, (unsigned long long) StatBytes, StatInstrs ? (double) StatBytes / StatInstrs : 0.0,
		StatInstrs ? (double) StatHotBytes / StatInstrs : 0.0);
}

void sh2JitEnable(bool on)
{
	sh2JitOn = on && Code;
}

void sh2JitCodeRange(uintptr_t* start, uintptr_t* blocks, uintptr_t* end)
{
	*start = (uintptr_t) Code;
	*blocks = (uintptr_t) CodeBlocks;
	*end = (uintptr_t) (Code + CODE_SIZE / sizeof(a64ins));
}

void sh2JitStats(uint64_t* blocks, uint64_t* runs, uint64_t* instrs)
{
	*blocks = StatBlocks;
	*runs = StatRuns;
	*instrs = StatInstrs;
}

// ---- Emission

// Where the state is at a step boundary: lazy (PC and the pipeline known at compile time, the
// EPending snapshot in x29), or written in memory.
struct State {
	bool lazy;
	uint32_t pc, pid, pif;
	// A delay slot's: written as it is, whatever is pending (which waits for the slot).
	bool inSlot;
};

// Out-of-line pieces emitted after the block's main path.
enum { TH_FMISS, TH_MAT, TH_EXITLAZY, TH_SLOW, TH_ICMISS, TH_ICABORT, TH_ICENTRY };

struct Thunk {
	unsigned kind;
	a64ins* site;    // FMISS: the branch to it; MAT: the ADR of it; EXITLAZY: the first branch
	a64ins* back;    // FMISS: where it goes on
	struct State st;
	unsigned mat;      // EXITLAZY, SWITCH: its state writer's thunk (~0: none)
	unsigned exitThunk;  // SWITCH: the lazy exit (~0: a memory-state exit)
	a64ins* sites[6];
	unsigned nsites;
	a64ins* adrs[4];
	unsigned nadrs;
	// ICMISS: the fetch's address, and (cmp) the 32 bits compiled for it. ICABORT: cmp, the step's
	// timestamp and snapshot put back.
	uint32_t addr;
	uint32_t expect;
	bool cmp;
};

struct Ctx {
	struct A64 e;
	struct A64 cold;  // where emitThunks() puts the out-of-line pieces
	uint64_t* stats;
	unsigned which;
	uint32_t pageAddr;  // the SH-2 address x21 points at
	a64ins* fastEntry;
	a64ins* thunkStart;
	struct Thunk thunks[BLOCK_MAX * 5 + 16];
	unsigned nthunks;
	a64ins* memExits[BLOCK_MAX * 8 + 16];  // to the block's one ExitMem trampoline
	a64ins* memTramp;
	unsigned nmemExits;
	// Registers whose WB_until the timestamp is known to have reached on this path through the block
	// (the timestamp never goes back; only a load into the register moves its WB_until on).
	uint16_t wbDone;
	// A block from the high work RAM: its instructions aren't compared with memory as it runs (the
	// code map drops it when they're written, and running code leaves at its next boundary, where
	// its pipeline holds what was fetched before the write).
	bool noFetch;
	// Fastest: a helper has been called since the limit was last looked at (what it did may have
	// moved the limit, or need the run loop at once), so the next instruction's boundary looks.
	bool helped;
	// Fastest: EPending (x28) is known to be 0 here, and with it the snapshot (x29): no helper since a
	// snapshot taken whole was looked at.
	bool repZero;
	bool snapWhole;
	// More of the work RAM's words its code depends on (the places it goes on to without fetching).
	uint32_t marks[2 * BLOCK_MAX + 8];
	unsigned nmarks;
	// Ic: the cache lines this path through the block has looked up since a helper, each still the one
	// its set last looked up (a lookup of it again changes nothing).
	struct IcSeen {
		uint32_t line[8];
		unsigned n;
	} icSeen;
};

// Whether the work RAM's code from A to A + n changes itself (sat.h sh2CodeSmc).
static bool smcNear(uint32_t A, uint32_t n)
{
	for (uint32_t r = (A & 0xFFFFF) >> 8; r <= ((A + n) & 0xFFFFF) >> 8; r++) {
		if (sh2CodeSmc[r] >= SH2_CODE_SMC) {
			return true;
		}
	}
	return false;
}

static void tsStep(struct Ctx* x)
{
	a64_add_w_imm(&x->e, RTS, RTS, 1);
}

static void stat(struct Ctx* x, unsigned what)
{
	if (!WantStats || what >= ST__COUNT) {
		return;
	}
	a64_mov_x_imm(&x->e, 16, (uintptr_t) &x->stats[what]);
	a64_ldr_x(&x->e, 17, 16, 0);
	a64_add_x_imm(&x->e, 17, 17, 1);
	a64_str_x(&x->e, 17, 16, 0);
}

static void ld(struct Ctx* x, int rt, uint32_t off) { a64_ldr_w(&x->e, rt, RC, off); }
static void st(struct Ctx* x, int rt, uint32_t off) { a64_str_w(&x->e, rt, RC, off); }
static void imm(struct Ctx* x, int rd, uint32_t v) { a64_mov_w_imm(&x->e, rd, v); }

static struct Thunk* newThunk(struct Ctx* x, unsigned kind)
{
	if (x->nthunks >= sizeof(x->thunks) / sizeof(x->thunks[0])) {
		x->e.full = true;
		return &x->thunks[0];
	}
	struct Thunk* t = &x->thunks[x->nthunks++];
	memset(t, 0, sizeof(*t));
	t->kind = kind;
	return t;
}

static void memExit(struct Ctx* x, a64ins* br)
{
	if (x->nmemExits >= sizeof(x->memExits) / sizeof(x->memExits[0])) {
		x->e.full = true;
		return;
	}
	x->memExits[x->nmemExits++] = br;
}

// The cached registers from memory (after a memory access or the other CPU's turn).
static void reloadRegs(struct Ctx* x)
{
	emitReload(&x->e, x->which);
}

static void setPage(struct Ctx* x)
{
	a64_mov_x_imm(&x->e, RPAGE, (uintptr_t) (SH7095_FastMap[x->pageAddr >> SH7095_EXT_MAP_GRAN_BITS] + x->pageAddr));
}

// Writes the cached registers that can be ahead of memory (the timestamp; the master's bus time).
static void writeBack(struct Ctx* x)
{
	st(x, RTS, OFF(timestamp));
	if (x->which == 0) {
		a64_str_w(&x->e, RMEM, RMEMP, 0);
	}
}

static uint16_t wordAt(uint32_t A);

// PC and the pipeline of a lazy state into memory: of the CPU at base, the snapshot in snap.
static void writeStateAt(struct Ctx* x, const struct State* s, int base, int snap)
{
	struct A64* e = &x->e;
	imm(x, 9, s->pc);
	a64_str_w(e, 9, base, OFF(PC));
	if (s->inSlot) {
		imm(x, 9, s->pid);
		a64_str_w(e, 9, base, OFF(Pipe_ID));
		imm(x, 9, s->pif);
		a64_str_w(e, 9, base, OFF(Pipe_IF));
		if (Ic && (s->pc & 2)) {
			imm(x, 9, (uint32_t) wordAt(s->pc - 2) << 16 | wordAt(s->pc));
			a64_str_w(e, 9, base, OFF(IBuffer));
		}
		return;
	}
	a64_lsr_w_imm(e, 10, snap, 1);
	a64_lsl_w_imm(e, 10, 10, 1);
	imm(x, 9, s->pid);
	a64_orr_w(e, 9, 9, 10);
	a64_str_w(e, 9, base, OFF(Pipe_ID));
	a64ins* skip = a64_tbnz(e, snap, 0);
	imm(x, 9, s->pif);
	a64_str_w(e, 9, base, OFF(Pipe_IF));
	if (Ic && (x->noFetch || s->pc == x->pageAddr + 4) && (s->pc & 2)) {
		// (The fetch at PC takes its word from the 32 bits fetched before.)
		imm(x, 9, (uint32_t) wordAt(s->pc - 2) << 16 | wordAt(s->pc));
		a64_str_w(e, 9, base, OFF(IBuffer));
	}
	a64_patch(skip, e->p);
}

static void writeState(struct Ctx* x, const struct State* s)
{
	writeStateAt(x, s, RC, RSNAP);
}

// A memory access through a helper (arguments in w1, w2): the registers written back, then reloaded.
// The check that a lookup of line L would change nothing (sh2.h ic_k), the flags NE when it would.
static void icCmp(struct Ctx* x, uint32_t L)
{
	const uint32_t h = (L >> 19) & 0x3FF;
	const uint32_t key = ((h | 1) == 0xC1 ? 0xC00 : (h | 1) == 0x5 ? 0x800 : 0x400) | ((L >> 10) & 0x3FF);
	a64_ldrh_w(&x->e, 9, RC, OFF(ic_k) + 2 * ((L >> 4) & 0x3F));
	a64_cmp_w_imm(&x->e, 9, key);
}

static bool icKnown(const struct Ctx* x, uint32_t L)
{
	for (unsigned i = 0; i < x->icSeen.n; i++) {
		if (x->icSeen.line[i] == L) {
			return true;
		}
	}
	return false;
}

// Line L looked up: the others of its set no longer the set's last.
static void icSaw(struct Ctx* x, uint32_t L)
{
	struct IcSeen* const v = &x->icSeen;
	unsigned n = 0;
	for (unsigned i = 0; i < v->n; i++) {
		if (((v->line[i] ^ L) & 0x3F0) || v->line[i] == L) {
			v->line[n++] = v->line[i];
		}
	}
	v->n = n;
	if (!icKnown(x, L)) {
		if (v->n == 8) {
			memmove(v->line, v->line + 1, 7 * sizeof(v->line[0]));
			v->n = 7;
		}
		v->line[v->n++] = L;
	}
}

static void callHelper(struct Ctx* x, const void* fn)
{
	x->helped = true;
	x->repZero = false;
	x->icSeen.n = 0;
	for (unsigned h = 0; h < NHELPERS; h++) {
		if (Helpers[h] == fn) {
			a64_patch(a64_bl(&x->e), StubHelper[x->which][h]);
			return;
		}
	}
	x->e.full = true;
}

// timestamp = max(timestamp, WB_until[r])
static void wbCheck(struct Ctx* x, unsigned r)
{
	if (Lean) {
		return;
	}
	if (x->wbDone & (1u << r)) {
		return;
	}
	x->wbDone |= 1u << r;
	ld(x, 9, OFF_WB(r));
	a64_cmp_w(&x->e, RTS, 9);
	a64_csel_w(&x->e, RTS, 9, RTS, A64_LT);
}

// SR's T = w12
static void setT(struct Ctx* x)
{
	ld(x, 11, OFF(SR));
	a64_bfi0_w(&x->e, 11, 12);
	st(x, 11, OFF(SR));
}

static void setTCond(struct Ctx* x, int cond)
{
	a64_cset_w(&x->e, 12, cond);
	setT(x);
}

// The timing of FetchIF() at addr (forceFill: FetchIF_ForceIBufferFill()), without the load.
static void fetchTiming(struct Ctx* x, uint32_t addr, bool forceFill)
{
	struct A64* e = &x->e;
	if (!Lean) {
		a64_cmp_w(e, RTS, (!forceFill && (addr & 2)) ? RMAK : RMA);
		a64_csel_w(e, RTS, RMA, RTS, A64_LT);
	}
	tsStep(x);
}

// Ic: before the fetch through the cache of the 32 bits at addr, the line looked up (cmp: the bits
// compared with expect after a lookup by sh2JitFetch, a different word leaving as a fetch miss does).
static void icCheck(struct Ctx* x, uint32_t addr, bool cmp, uint32_t expect)
{
	struct A64* e = &x->e;
	const uint32_t L = addr & ~0xFu;
	if (icKnown(x, L)) {
		return;
	}
	icCmp(x, L);
	struct Thunk* t = newThunk(x, TH_ICMISS);
	t->site = a64_bcond(e, A64_NE);
	t->back = e->p;
	t->addr = addr & ~3u;
	t->cmp = cmp;
	t->expect = expect;
	icSaw(x, L);
}

// Ic: icCheck() for a fetch whose words the code took when it was compiled (a branch's target, its
// state not in memory): a line not looked up is by sh2JitFetchIf, and one the cache holds with other
// words leaves at the step's start (ex) for the interpreter (restore: with the timestamp and snapshot
// the step began with).
static void icAbort(struct Ctx* x, uint32_t addr, struct Thunk* ex, bool restore, uint32_t staleAt)
{
	struct A64* e = &x->e;
	const uint32_t L = addr & ~0xFu;
	if (icKnown(x, L)) {
		return;
	}
	icCmp(x, L);
	struct Thunk* t = newThunk(x, TH_ICABORT);
	t->site = a64_bcond(e, A64_NE);
	t->back = e->p;
	t->addr = addr & ~3u;
	t->exitThunk = ex - x->thunks;
	t->cmp = restore;
	t->expect = staleAt;
	icSaw(x, L);
}

// Ic: the 32 bits at addr from its cache line into w9 and IBuffer (after icCheck).
static void icWord(struct Ctx* x, uint32_t addr)
{
	struct A64* e = &x->e;
	a64_ldr_x(e, 16, RC, OFF(ic_ptr) + 8 * ((addr >> 4) & 0x3F));
	a64_ldr_w(e, 9, 16, addr & 0xC);
	st(x, 9, OFF(IBuffer));
}

// Ic: the fetch at addr (forceFill: FetchIF_ForceIBufferFill()) with its timing, the word into w15.
static void fetchConstIc(struct Ctx* x, uint32_t addr, bool forceFill)
{
	struct A64* e = &x->e;
	if (forceFill || !(addr & 2)) {
		icCheck(x, addr, false, 0);
		fetchTiming(x, addr, forceFill);
		icWord(x, addr);
		if (addr & 2) {
			a64_uxth_w(e, 15, 9);
		} else {
			a64_lsr_w_imm(e, 15, 9, 16);
		}
	} else {
		fetchTiming(x, addr, false);
		a64_ldrh_w(e, 15, RC, OFF(IBuffer));
	}
}

// DoIDIF() inside the block: the snapshot of EPending, the fetch at addr checked against the
// compiled word (a different word: Pipe_IF written, x29 bit 0 set, the boundary leaves).
static void emitDoIDIF(struct Ctx* x, uint32_t addr, uint16_t want, bool intPrevent)
{
	struct A64* e = &x->e;
	x->snapWhole = !intPrevent;
	if (Lean && x->repZero) {
		// (Nothing pending: x29 stays 0.)
	} else if (intPrevent) {
		// DoID(true): the interrupt bit cleared, and nothing pending unless another exception is.
		imm(x, 9, ~(1u << (PEX_INT + EPENDING_PEXBITS_SHIFT)));
		a64_and_w(e, RSNAP, REP, 9);
		imm(x, 9, 0xFFu << EPENDING_PEXBITS_SHIFT);
		a64_tst_w(e, RSNAP, 9);
		a64_csel_w(e, RSNAP, RSNAP, WZR, A64_NE);
	} else {
		a64_mov_w(e, RSNAP, REP);
	}
	if (Ic && !(addr & 2)) {
		icCheck(x, addr, x->noFetch, (uint32_t) want << 16 | wordAt(addr + 2));
	}
	fetchTiming(x, addr, false);
	if (x->noFetch) {
		return;
	}
	if (!Ic) {
		a64_ldrh_w(e, 15, RPAGE, addr - x->pageAddr);
	} else if ((addr & 2) && addr == x->pageAddr + 4) {
		// (The block's first fetch: its word was checked where the block was entered.)
		return;
	} else if (!(addr & 2)) {
		icWord(x, addr);
		a64_lsr_w_imm(e, 15, 9, 16);
	} else {
		a64_ldrh_w(e, 15, RC, OFF(IBuffer));
	}
	imm(x, 9, want);
	a64_cmp_w(e, 15, 9);
	struct Thunk* t = newThunk(x, TH_FMISS);
	t->site = a64_bcond(e, A64_NE);
	t->back = e->p;
	x->repZero = false;
}

// The run loop's work after this CPU's step (s: where the state is), then the checks of the next
// step: the timers, and for a lazy state the pipeline (x29).
// A lazy state's writer and exit (more branches can be added to the exit's sites).
static struct Thunk* lazyExit(struct Ctx* x, const struct State* s, struct Thunk** matOut)
{
	struct Thunk* mat = newThunk(x, TH_MAT);
	mat->st = *s;
	struct Thunk* ex = newThunk(x, TH_EXITLAZY);
	ex->st = *s;
	ex->mat = mat - x->thunks;
	if (matOut) {
		*matOut = mat;
	}
	return ex;
}

static void exitSite(struct Thunk* ex, a64ins* br)
{
	if (ex->nsites < 6) {
		ex->sites[ex->nsites++] = br;
	}
}

static struct Thunk* emitLoopWork(struct Ctx* x, const struct State* s, bool inner)
{
	struct A64* e = &x->e;
	struct Thunk* mat = NULL;
	struct Thunk* ex = NULL;
	const bool helped = x->helped;
	x->helped = false;
	if (Lean && inner && !helped) {
		// Inside a block only the pipeline's snapshot is looked at.
		if (s->lazy && !s->inSlot && !x->repZero) {
			ex = lazyExit(x, s, &mat);
			exitSite(ex, a64_cbnz_w(e, RSNAP));
			x->repZero = x->snapWhole;
		}
		return ex;
	}
	x->repZero = false;
	if (s->lazy) {
		ex = lazyExit(x, s, &mat);
	}
	// Fast path: below the limit, the master's bus time on, nothing pending in the snapshot.
	struct Thunk* slow = newThunk(x, TH_SLOW);
	slow->mat = mat ? (unsigned) (mat - x->thunks) : ~0u;
	slow->back = e->p;
	a64_cmp_w(e, RTS, RLIM);
	slow->site = a64_bcond(e, A64_GE);
	// (In turns the bus time catches up with the master only at a turn's end.)
	if (x->which == 0 && !Turn) {
		a64_cmp_w(e, RMEM, RTS);
		a64_csel_w(e, RMEM, RMEM, RTS, A64_GT);
	}
	if (ex && !s->inSlot) {
		exitSite(ex, a64_cbnz_w(e, RSNAP));
	}
	return ex;
}

// After the loop work at a memory state: on into the block for PC = pc when there is one, else exit.
// (lazy: the state isn't in memory yet; it's written where the place has to be looked up.)
static void emitChainOrExit(struct Ctx* x, uint32_t pc, unsigned what, const struct State* lazy)
{
	struct A64* e = &x->e;
	stat(x, what);
	// (A state in memory may carry pending exceptions, which only Fastest's link looks past.)
	if (x->noFetch && (lazy || Lean) && (pc & 0x07F00000) == 0x06000000 && !(pc & 1) && !smcNear(pc - 4, 2)) {
		const uint16_t w = *(const uint16_t*) (SH7095_FastMap[(pc - 4) >> SH7095_EXT_MAP_GRAN_BITS] + (pc - 4));
		const uint32_t pid = w | (uint32_t) Decode[w] << 24;
		const uint32_t pif = *(const uint16_t*) (SH7095_FastMap[(pc - 2) >> SH7095_EXT_MAP_GRAN_BITS] + (pc - 2));
		const struct Entry* en = &Table[x->which][TABLE_INDEX(pc)];
		a64ins* const site = a64_link_site(e);
		if (!e->full) {
			const bool now = en->fast && en->pc == pc && en->pipe_id == pid && en->pipe_if == pif;
			if (linkAdd(site, x->which, pc, pid, pif, now) && now) {
				linkBranch(site, linkTarget(en));
			}
		}
	}
	if (lazy) {
		writeState(x, lazy);
	}
	a64_mov_x_imm(e, 16, (uintptr_t) &Table[x->which][TABLE_INDEX(pc)]);
	a64_ldr_w(e, 10, 16, offsetof(struct Entry, pc));
	imm(x, 11, pc);
	a64_cmp_w(e, 10, 11);
	memExit(x, a64_bcond(e, A64_NE));
	a64_ldr_w(e, 10, 16, offsetof(struct Entry, pipe_id));
	ld(x, 11, OFF(Pipe_ID));
	a64_cmp_w(e, 10, 11);
	memExit(x, a64_bcond(e, A64_NE));
	a64_ldr_w(e, 10, 16, offsetof(struct Entry, pipe_if));
	ld(x, 11, OFF(Pipe_IF));
	a64_cmp_w(e, 10, 11);
	memExit(x, a64_bcond(e, A64_NE));
	a64_ldr_x(e, 17, 16, offsetof(struct Entry, fast));
	memExit(x, a64_cbz_x(e, 17));
	a64_br(e, 17);
}

static void emitThunksCold(struct Ctx* x);

static void emitThunks(struct Ctx* x)
{
	// Emitted through x->e like the rest, with x->e pointing at the cold part meanwhile.
	const struct A64 hot = x->e;
	x->e = x->cold;
	emitThunksCold(x);
	x->cold = x->e;
	x->e = hot;
	x->e.full |= x->cold.full;
}

static void emitThunksCold(struct Ctx* x)
{
	struct A64* e = &x->e;
	// The block's memory-state exits.
	a64ins* memTramp = e->p;
	x->memTramp = memTramp;
	a64_patch(a64_b(e), StubExitMem[x->which]);
	for (unsigned i = 0; i < x->nmemExits; i++) {
		a64_patch(x->memExits[i], memTramp);
	}
	for (unsigned i = 0; i < x->nthunks; i++) {
		struct Thunk* t = &x->thunks[i];
		switch (t->kind) {
		case TH_ICENTRY:
			// (The state is in memory: the interpreter's step.)
			a64_patch(t->site, e->p);
			a64_mov_w_imm(e, 9, 1);
			st(x, 9, OFF(jit_icstep));
			a64_patch(a64_b(e), x->memTramp);
			break;
		case TH_ICMISS:
			a64_patch(t->site, e->p);
			imm(x, 1, t->addr);
			if (t->cmp) {
				imm(x, 2, t->expect);
			}
			a64_patch(a64_bl(e), (t->cmp ? StubIcMissCmp : StubIcMiss)[x->which]);
			a64_patch(a64_b(e), t->back);
			break;
		case TH_ICABORT: {
			a64_patch(t->site, e->p);
			a64ins* stale = NULL;
			if (t->expect) {
				// (A lookup after this one in the step that would leave: before this one's done.)
				imm(x, 1, t->expect);
				callHelper(x, (const void*) sh2JitStale);
				stale = a64_cbnz_w(e, 0);
			}
			imm(x, 1, t->addr);
			a64_patch(a64_bl(e), StubIcTry[x->which]);
			a64_patch(a64_cbz_w(e, 0), t->back);
			if (stale) {
				a64_patch(stale, e->p);
			}
			if (t->cmp) {
				ld(x, RTS, OFF(jit_ts0));
				ld(x, RSNAP, OFF(jit_snap0));
			}
			a64_mov_w_imm(e, 9, 1);
			st(x, 9, OFF(jit_icstep));
			a64_patch(a64_b(e), x->thunks[t->exitThunk].back);
			break;
		}
		case TH_FMISS:
			a64_patch(t->site, e->p);
			st(x, 15, OFF(Pipe_IF));
			a64_mov_w_imm(e, 9, 1);
			a64_orr_w(e, RSNAP, RSNAP, 9);
			a64_patch(a64_b(e), t->back);
			break;
		case TH_MAT:
			// The state writer: x0 the CPU, w1 its snapshot.
			for (unsigned k = 0; k < t->nadrs; k++) {
				a64_patch(t->adrs[k], e->p);
			}
			t->site = e->p;
			writeStateAt(x, &t->st, 0, 1);
			a64_ret(e);
			break;
		case TH_SLOW:
			// To the Boundary stub with the state writer (x9) and the compare to come back to (x30).
			a64_patch(t->site, e->p);
			stat(x, ST_X_OTHER);
			if (t->mat != ~0u) {
				// (Its state writer is already emitted: made first, emitted first.)
				a64_patch(a64_adr(e, 9), x->thunks[t->mat].site);
			} else {
				a64_mov_x(e, 9, XZR);
			}
			a64_patch(a64_adr(e, 30), t->back);
			a64_patch(a64_b(e), StubBoundary[x->which]);
			break;
		case TH_EXITLAZY:
			t->back = e->p;
			for (unsigned k = 0; k < t->nsites; k++) {
				a64_patch(t->sites[k], e->p);
			}
			stat(x, ST_X_EVENT);
			if (x->thunks[t->mat].site) {
				t->site = a64_adr(e, 9);
				a64_patch(t->site, x->thunks[t->mat].site);
			} else {
				// (Its writer comes later: an ADR patched below.)
				x->thunks[t->mat].adrs[x->thunks[t->mat].nadrs < 4 ? x->thunks[t->mat].nadrs++ : 3] = a64_adr(e, 9);
			}
			a64_patch(a64_b(e), StubExitLazy[x->which]);
			break;
		}
	}
}

static bool isSimpleOp(unsigned op)
{
	switch (op) {
	case OP_MOV_IMM_REG: case OP_MOV_REG_REG:
	case OP_MOV_B_REG_REGINDIR: case OP_MOV_W_REG_REGINDIR: case OP_MOV_L_REG_REGINDIR:
	case OP_MOV_B_REGINDIR_REG: case OP_MOV_W_REGINDIR_REG: case OP_MOV_L_REGINDIR_REG:
	case OP_MOV_B_REG_REGINDIRPD: case OP_MOV_W_REG_REGINDIRPD: case OP_MOV_L_REG_REGINDIRPD:
	case OP_MOV_B_REGINDIRPI_REG: case OP_MOV_W_REGINDIRPI_REG: case OP_MOV_L_REGINDIRPI_REG:
	case OP_MOV_L_REG_REGINDIRDISP: case OP_MOV_L_REGINDIRDISP_REG:
	case OP_MOVT_REG: case OP_SWAP_B_REG_REG: case OP_SWAP_W_REG_REG:
	case OP_ADD_REG_REG: case OP_ADD_IMM_REG: case OP_CMP_EQ_IMM_REG0: case OP_CMP_EQ_REG_REG:
	case OP_CMP_HS_REG_REG: case OP_CMP_GE_REG_REG: case OP_CMP_HI_REG_REG: case OP_CMP_GT_REG_REG:
	case OP_CMP_PZ_REG: case OP_CMP_PL_REG: case OP_DT:
	case OP_EXTS_B_REG_REG: case OP_EXTS_W_REG_REG: case OP_EXTU_B_REG_REG: case OP_EXTU_W_REG_REG:
	case OP_NEG_REG_REG: case OP_SUB_REG_REG: case OP_AND_REG_REG: case OP_AND_IMM_REG0:
	case OP_NOT_REG_REG: case OP_OR_REG_REG: case OP_OR_IMM_REG0: case OP_TST_REG_REG:
	case OP_TST_IMM_REG0: case OP_XOR_REG_REG: case OP_XOR_IMM_REG0:
	case OP_SHAR_REG: case OP_SHLL_REG: case OP_SHLR_REG: case OP_SHLL2_REG: case OP_SHLR2_REG:
	case OP_SHLL8_REG: case OP_SHLR8_REG: case OP_SHLL16_REG: case OP_SHLR16_REG:
	case OP_CLRT: case OP_NOP: case OP_SETT:
	case OP_MOV_B_REG0_REGINDIRDISP: case OP_MOV_W_REG0_REGINDIRDISP: case OP_MOV_B_REGINDIRDISP_REG0:
	case OP_MOV_W_REGINDIRDISP_REG0: case OP_MOV_B_REG_IDXREGINDIR: case OP_MOV_W_REG_IDXREGINDIR:
	case OP_MOV_L_REG_IDXREGINDIR: case OP_MOV_B_IDXREGINDIR_REG: case OP_MOV_W_IDXREGINDIR_REG:
	case OP_MOV_L_IDXREGINDIR_REG: case OP_MOV_B_REG0_GBRINDIRDISP: case OP_MOV_W_REG0_GBRINDIRDISP:
	case OP_MOV_L_REG0_GBRINDIRDISP: case OP_MOV_B_GBRINDIRDISP_REG0: case OP_MOV_W_GBRINDIRDISP_REG0:
	case OP_MOV_L_GBRINDIRDISP_REG0: case OP_XTRCT_REG_REG: case OP_ADDC_REG_REG: case OP_SUBC_REG_REG:
	case OP_CLRMAC: case OP_MULS_W_REG_REG: case OP_MULU_W_REG_REG: case OP_MAC_L: case OP_MAC_W:
	case OP_DIV1_REG_REG: case OP_DIV0S_REG_REG: case OP_DIV0U:
	case OP_ROTL_REG: case OP_ROTR_REG: case OP_ROTCL_REG: case OP_ROTCR_REG:
		return true;
	}
	return false;
}

// Instructions that only work on registers (and the PC-relative loads, of constants): what one CPU
// does with them the other can't see.
static bool isRegisterOp(unsigned op)
{
	switch (op) {
	case OP_MOV_IMM_REG: case OP_MOV_REG_REG: case OP_MOV_W_PCREL_REG: case OP_MOV_L_PCREL_REG: case OP_MOVA_PCREL_REG0:
	case OP_MOVT_REG: case OP_SWAP_B_REG_REG: case OP_SWAP_W_REG_REG:
	case OP_ADD_REG_REG: case OP_ADD_IMM_REG: case OP_CMP_EQ_IMM_REG0: case OP_CMP_EQ_REG_REG:
	case OP_CMP_HS_REG_REG: case OP_CMP_GE_REG_REG: case OP_CMP_HI_REG_REG: case OP_CMP_GT_REG_REG:
	case OP_CMP_PZ_REG: case OP_CMP_PL_REG: case OP_DT:
	case OP_EXTS_B_REG_REG: case OP_EXTS_W_REG_REG: case OP_EXTU_B_REG_REG: case OP_EXTU_W_REG_REG:
	case OP_NEG_REG_REG: case OP_SUB_REG_REG: case OP_AND_REG_REG: case OP_AND_IMM_REG0:
	case OP_NOT_REG_REG: case OP_OR_REG_REG: case OP_OR_IMM_REG0: case OP_TST_REG_REG:
	case OP_TST_IMM_REG0: case OP_XOR_REG_REG: case OP_XOR_IMM_REG0:
	case OP_SHAR_REG: case OP_SHLL_REG: case OP_SHLR_REG: case OP_SHLL2_REG: case OP_SHLR2_REG:
	case OP_SHLL8_REG: case OP_SHLR8_REG: case OP_SHLL16_REG: case OP_SHLR16_REG:
	case OP_ROTL_REG: case OP_ROTR_REG: case OP_ROTCL_REG: case OP_ROTCR_REG:
	case OP_DIV1_REG_REG: case OP_DIV0S_REG_REG: case OP_DIV0U:
	case OP_CLRT: case OP_NOP: case OP_SETT: case OP_XTRCT_REG_REG: case OP_ADDC_REG_REG: case OP_SUBC_REG_REG:
	case OP_CLRMAC: case OP_MULS_W_REG_REG: case OP_MULU_W_REG_REG:
	case OP_BF: case OP_BT: case OP_BF_S: case OP_BT_S: case OP_BRA:
		return true;
	}
	return false;
}

// Fastest: whether an instruction's boundary only looks at the pipeline's snapshot, not at the
// limit. Not the slave's before an instruction that reads or writes memory: it may not do that
// ahead of the master's time, where the master could yet write what it read or write over what it
// wrote (a flag set and then cleared, and both wait for the other).
static bool leanBoundary(const struct Ctx* x, unsigned op)
{
	return x->which == 0 || isRegisterOp(op);
}

// Instructions whose body comes before their DoIDIF, with interrupts held off for the next one
// (PART_OP_INTDIS), and the 32-bit multiplies (their timing before DoIDIF).
static bool isIntDisOp(unsigned op)
{
	return op == OP_STS || op == OP_LDS || op == OP_STS_L || op == OP_LDS_L || op == OP_STC || op == OP_LDC;
}

static bool isMulLOp(unsigned op)
{
	return op == OP_MUL_L_REG_REG || op == OP_DMULS_L_REG_REG || op == OP_DMULU_L_REG_REG;
}

// MA_until = max(MA_until, MM_until, timestamp + 1); MM_until = MA_until + extra (memory kept current).
static void emitMulTiming(struct Ctx* x, unsigned extra)
{
	struct A64* e = &x->e;
	if (Lean) {
		return;
	}
	ld(x, 9, OFF(MM_until));
	a64_cmp_w(e, RMA, 9);
	a64_csel_w(e, 9, RMA, 9, A64_GT);
	a64_add_w_imm(e, 10, RTS, 1);
	a64_cmp_w(e, 9, 10);
	a64_csel_w(e, RMA, 9, 10, A64_GT);
	st(x, RMA, OFF(MA_until));
	a64_add_w_imm(e, 9, RMA, extra);
	st(x, 9, OFF(MM_until));
	updateMAK(e);
}

// MA_until = max(MA_until, MM_until[, timestamp + 1]): an access to MACH or MACL waits for the
// multiplier (memory kept current).
static void emitMacWait(struct Ctx* x, bool own)
{
	struct A64* e = &x->e;
	if (Lean) {
		return;
	}
	ld(x, 9, OFF(MM_until));
	a64_cmp_w(e, RMA, 9);
	a64_csel_w(e, RMA, RMA, 9, A64_GT);
	if (own) {
		a64_add_w_imm(e, 10, RTS, 1);
		a64_cmp_w(e, RMA, 10);
		a64_csel_w(e, RMA, RMA, 10, A64_GT);
	}
	st(x, RMA, OFF(MA_until));
	updateMAK(e);
}

// A helper called out of line, from the main path's branches in `from` (0 where there's none): in the
// cold part, then back to where the main path goes on.
static void callHelperCold(struct Ctx* x, const void* fn, a64ins* const* from, unsigned n)
{
	const struct A64 hot = x->e;
	x->e = x->cold;
	for (unsigned i = 0; i < n; i++) {
		if (from[i]) {
			a64_patch(from[i], x->e.p);
		}
	}
	callHelper(x, fn);
	a64ins* const back = a64_b(&x->e);
	x->cold = x->e;
	x->e = hot;
	x->e.full |= x->cold.full;
	a64_patch(back, x->e.p);
}

// Fastest: a read or write of the high work RAM in line (ea in w1; a read's value into w0 unextended
// past its size's load, a write's from w2), anything else through the helper. A write still counts
// against a wait loop.
static void emitRamAccess(struct Ctx* x, unsigned size, bool write, const void* fn)
{
	struct A64* e = &x->e;
	// ea's bits 31-25 == 3 (0x06000000-0x07FFFFFF) and aligned.
	if (size == 1) {
		a64_lsr_w_imm(e, 9, 1, 25);
	} else {
		a64_ror_w_imm(e, 9, 1, 25);
		a64_ubfm_w(e, 9, 9, 0, size == 4 ? 8 : 7);
	}
	a64_cmp_w_imm(e, 9, 3);
	a64ins* slow = a64_bcond(e, A64_NE);
	a64ins* code = NULL;
	a64_ubfm_w(e, 9, 1, 0, 19);
	if (write) {
		// A write over compiled code goes the long way, which drops the code.
		a64_lsr_w_imm(e, 10, 9, 1);
		if (size == 4) {
			a64_ldrh_w_reg(e, 10, RMAP, 10);
		} else {
			a64_ldrb_w_reg(e, 10, RMAP, 10);
		}
		code = a64_cbnz_w(e, 10);
	}
	if (size == 1) {
		a64_eor_w_imm(e, 9, 9, 1);
	}
	if (write) {
		ld(x, 10, OFF(park_ops));
		a64_add_w_imm(e, 10, 10, 1);
		st(x, 10, OFF(park_ops));
		if (size == 4) {
			a64_ror_w_imm(e, 10, 2, 16);
			a64_str_w_reg(e, 10, RRAM, 9);
		} else {
			if (size == 2) {
				a64_strh_w_reg(e, 2, RRAM, 9);
			} else {
				a64_strb_w_reg(e, 2, RRAM, 9);
			}
		}
	} else if (size == 4) {
		a64_ldr_w_reg(e, 0, RRAM, 9);
		a64_ror_w_imm(e, 0, 0, 16);
	} else if (size == 2) {
		a64_ldrh_w_reg(e, 0, RRAM, 9);
	} else {
		a64_ldrb_w_reg(e, 0, RRAM, 9);
	}
	a64ins* const from[2] = { slow, code };
	callHelperCold(x, fn, from, 2);
	// (A cycle for the access, which the others' bus timing would add.)
	tsStep(x);
}

// Fast: a read of the high work RAM in line while the cache is on (x26 nonzero), as MemRead() has it
// without a data cache (ea in w1, the value into w0 unextended past its size's load); else the helper.
static void emitRamReadFast(struct Ctx* x, unsigned size, const void* fn)
{
	struct A64* e = &x->e;
	if (size == 1) {
		a64_lsr_w_imm(e, 9, 1, 25);
	} else {
		a64_ror_w_imm(e, 9, 1, 25);
		a64_ubfm_w(e, 9, 9, 0, size == 4 ? 8 : 7);
	}
	a64_cmp_w_imm(e, 9, 3);
	a64ins* slow = a64_bcond(e, A64_NE);
	a64ins* off = a64_cbz_x(e, RRAM);
	a64_ubfm_w(e, 9, 1, 0, 19);
	if (size == 1) {
		a64_eor_w_imm(e, 9, 9, 1);
		a64_ldrb_w_reg(e, 0, RRAM, 9);
	} else if (size == 2) {
		a64_ldrh_w_reg(e, 0, RRAM, 9);
	} else {
		a64_ldr_w_reg(e, 0, RRAM, 9);
		a64_ror_w_imm(e, 0, 0, 16);
	}
	a64_add_w_imm(e, 9, RTS, 1);
	a64_cmp_w(e, RMA, 9);
	a64_csel_w(e, RMA, 9, RMA, A64_LT);
	st(x, RMA, OFF(MA_until));
	updateMAK(e);
	a64ins* const from[2] = { slow, off };
	callHelperCold(x, fn, from, 2);
}

// WB_READx(n, ea in w1)
static void emitWbRead(struct Ctx* x, unsigned n, unsigned size)
{
	const void* const fn = size == 1 ? (const void*) sh2JitRead8 : size == 2 ? (const void*) sh2JitRead16 : (const void*) sh2JitRead32;
	if (Lean) {
		emitRamAccess(x, size, false, fn);
	} else if (SH2_MODE == SH2_MODE_FAST) {
		emitRamReadFast(x, size, fn);
	} else {
		callHelper(x, fn);
	}
	if (size == 1) {
		a64_sxtb_w(&x->e, 0, 0);
	} else if (size == 2) {
		a64_sxth_w(&x->e, 0, 0);
	}
	st(x, 0, OFF_R(n));
	if (!Lean) {
		a64_add_w_imm(&x->e, 9, RMA, 1);
		st(x, 9, OFF_WB(n));
	}
	x->wbDone &= ~(1u << n);
}

// MemWriteN(ea in w1, value in w2)
static void emitWrite(struct Ctx* x, unsigned size)
{
	const void* const fn = size == 1 ? (const void*) sh2JitWrite8 : size == 2 ? (const void*) sh2JitWrite16 : (const void*) sh2JitWrite32;
	if (Lean) {
		emitRamAccess(x, size, true, fn);
	} else {
		callHelper(x, fn);
	}
}

static void emitSimpleBody(struct Ctx* x, unsigned op, uint16_t w)
{
	struct A64* e = &x->e;
	const unsigned n = (w >> 8) & 0xF;
	const unsigned m = (w >> 4) & 0xF;
	switch (op) {
	case OP_MOV_IMM_REG:
		wbCheck(x, n);
		imm(x, 10, (uint32_t) (int8_t) w);
		st(x, 10, OFF_R(n));
		break;
	case OP_MOV_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(m));
		st(x, 10, OFF_R(n));
		break;
	case OP_MOV_B_REGINDIR_REG:
	case OP_MOV_W_REGINDIR_REG:
	case OP_MOV_L_REGINDIR_REG:
		ld(x, 1, OFF_R(m));
		emitWbRead(x, n, op == OP_MOV_B_REGINDIR_REG ? 1 : op == OP_MOV_W_REGINDIR_REG ? 2 : 4);
		break;
	case OP_MOV_B_REGINDIRPI_REG:
	case OP_MOV_W_REGINDIRPI_REG:
	case OP_MOV_L_REGINDIRPI_REG: {
		const unsigned size = op == OP_MOV_B_REGINDIRPI_REG ? 1 : op == OP_MOV_W_REGINDIRPI_REG ? 2 : 4;
		ld(x, 1, OFF_R(m));
		a64_add_w_imm(e, 10, 1, size);
		st(x, 10, OFF_R(m));
		emitWbRead(x, n, size);
		break;
	}
	case OP_MOV_L_REGINDIRDISP_REG:
		ld(x, 1, OFF_R(m));
		a64_add_w_imm(e, 1, 1, (w & 0xF) << 2);
		emitWbRead(x, n, 4);
		break;
	case OP_MOV_B_REG_REGINDIR:
	case OP_MOV_W_REG_REGINDIR:
	case OP_MOV_L_REG_REGINDIR:
		ld(x, 2, OFF_R(m));
		ld(x, 1, OFF_R(n));
		emitWrite(x, op == OP_MOV_B_REG_REGINDIR ? 1 : op == OP_MOV_W_REG_REGINDIR ? 2 : 4);
		break;
	case OP_MOV_B_REG_REGINDIRPD:
	case OP_MOV_W_REG_REGINDIRPD:
	case OP_MOV_L_REG_REGINDIRPD: {
		const unsigned size = op == OP_MOV_B_REG_REGINDIRPD ? 1 : op == OP_MOV_W_REG_REGINDIRPD ? 2 : 4;
		ld(x, 2, OFF_R(m));
		ld(x, 1, OFF_R(n));
		a64_sub_w_imm(e, 1, 1, size);
		st(x, 1, OFF_R(n));
		emitWrite(x, size);
		break;
	}
	case OP_MOV_L_REG_REGINDIRDISP:
		ld(x, 1, OFF_R(n));
		a64_add_w_imm(e, 1, 1, (w & 0xF) << 2);
		ld(x, 2, OFF_R(m));
		emitWrite(x, 4);
		break;
	case OP_MOVT_REG:
		wbCheck(x, n);
		ld(x, 10, OFF(SR));
		a64_ubfm_w(e, 10, 10, 0, 0);
		st(x, 10, OFF_R(n));
		break;
	case OP_SWAP_W_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(m));
		a64_lsl_w_imm(e, 11, 10, 16);
		a64_lsr_w_imm(e, 12, 10, 16);
		a64_orr_w(e, 10, 11, 12);
		st(x, 10, OFF_R(n));
		break;
	case OP_SWAP_B_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(m));
		a64_lsr_w_imm(e, 11, 10, 16);
		a64_lsl_w_imm(e, 11, 11, 16);   // R[m] & 0xFFFF0000
		a64_ubfm_w(e, 12, 10, 24, 7);   // (R[m] << 8) & 0xFF00
		a64_ubfm_w(e, 13, 10, 8, 15);   // (R[m] >> 8) & 0xFF
		a64_orr_w(e, 11, 11, 12);
		a64_orr_w(e, 10, 11, 13);
		st(x, 10, OFF_R(n));
		break;
	case OP_ADD_REG_REG:
	case OP_SUB_REG_REG:
	case OP_AND_REG_REG:
	case OP_OR_REG_REG:
	case OP_XOR_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(n));
		ld(x, 11, OFF_R(m));
		if (op == OP_ADD_REG_REG) {
			a64_add_w(e, 10, 10, 11);
		} else if (op == OP_SUB_REG_REG) {
			a64_sub_w(e, 10, 10, 11);
		} else if (op == OP_AND_REG_REG) {
			a64_and_w(e, 10, 10, 11);
		} else if (op == OP_OR_REG_REG) {
			a64_orr_w(e, 10, 10, 11);
		} else {
			a64_eor_w(e, 10, 10, 11);
		}
		st(x, 10, OFF_R(n));
		break;
	case OP_ADD_IMM_REG:
		wbCheck(x, n);
		ld(x, 10, OFF_R(n));
		imm(x, 11, (uint32_t) (int8_t) w);
		a64_add_w(e, 10, 10, 11);
		st(x, 10, OFF_R(n));
		break;
	case OP_AND_IMM_REG0:
	case OP_OR_IMM_REG0:
	case OP_XOR_IMM_REG0:
		wbCheck(x, 0);
		ld(x, 10, OFF_R(0));
		imm(x, 11, (uint8_t) w);
		if (op == OP_AND_IMM_REG0) {
			a64_and_w(e, 10, 10, 11);
		} else if (op == OP_OR_IMM_REG0) {
			a64_orr_w(e, 10, 10, 11);
		} else {
			a64_eor_w(e, 10, 10, 11);
		}
		st(x, 10, OFF_R(0));
		break;
	case OP_TST_IMM_REG0:
		wbCheck(x, 0);
		ld(x, 10, OFF_R(0));
		imm(x, 11, (uint8_t) w);
		a64_tst_w(e, 10, 11);
		setTCond(x, A64_EQ);
		break;
	case OP_TST_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(n));
		ld(x, 11, OFF_R(m));
		a64_tst_w(e, 10, 11);
		setTCond(x, A64_EQ);
		break;
	case OP_CMP_EQ_IMM_REG0:
		wbCheck(x, 0);
		ld(x, 10, OFF_R(0));
		imm(x, 11, (uint32_t) (int8_t) w);
		a64_cmp_w(e, 10, 11);
		setTCond(x, A64_EQ);
		break;
	case OP_CMP_EQ_REG_REG:
	case OP_CMP_HS_REG_REG:
	case OP_CMP_GE_REG_REG:
	case OP_CMP_HI_REG_REG:
	case OP_CMP_GT_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(n));
		ld(x, 11, OFF_R(m));
		a64_cmp_w(e, 10, 11);
		setTCond(x, op == OP_CMP_EQ_REG_REG ? A64_EQ : op == OP_CMP_HS_REG_REG ? A64_HS : op == OP_CMP_GE_REG_REG ? A64_GE : op == OP_CMP_HI_REG_REG ? A64_HI : A64_GT);
		break;
	case OP_CMP_PZ_REG:
	case OP_CMP_PL_REG:
		wbCheck(x, n);
		ld(x, 10, OFF_R(n));
		a64_cmp_w(e, 10, WZR);
		setTCond(x, op == OP_CMP_PZ_REG ? A64_GE : A64_GT);
		break;
	case OP_DT:
		wbCheck(x, n);
		ld(x, 10, OFF_R(n));
		a64_sub_w_imm(e, 10, 10, 1);
		st(x, 10, OFF_R(n));
		a64_cmp_w(e, 10, WZR);
		setTCond(x, A64_EQ);
		break;
	case OP_EXTS_B_REG_REG:
	case OP_EXTS_W_REG_REG:
	case OP_EXTU_B_REG_REG:
	case OP_EXTU_W_REG_REG:
	case OP_NEG_REG_REG:
	case OP_NOT_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(m));
		if (op == OP_EXTS_B_REG_REG) {
			a64_sxtb_w(e, 10, 10);
		} else if (op == OP_EXTS_W_REG_REG) {
			a64_sxth_w(e, 10, 10);
		} else if (op == OP_EXTU_B_REG_REG) {
			a64_uxtb_w(e, 10, 10);
		} else if (op == OP_EXTU_W_REG_REG) {
			a64_uxth_w(e, 10, 10);
		} else if (op == OP_NEG_REG_REG) {
			a64_neg_w(e, 10, 10);
		} else {
			a64_mvn_w(e, 10, 10);
		}
		st(x, 10, OFF_R(n));
		break;
	case OP_SHLL_REG:
	case OP_SHLR_REG:
	case OP_SHAR_REG:
		wbCheck(x, n);
		ld(x, 10, OFF_R(n));
		if (op == OP_SHLL_REG) {
			a64_lsr_w_imm(e, 12, 10, 31);
			a64_lsl_w_imm(e, 10, 10, 1);
		} else {
			a64_ubfm_w(e, 12, 10, 0, 0);
			if (op == OP_SHLR_REG) {
				a64_lsr_w_imm(e, 10, 10, 1);
			} else {
				a64_asr_w_imm(e, 10, 10, 1);
			}
		}
		st(x, 10, OFF_R(n));
		setT(x);
		break;
	case OP_SHLL2_REG: case OP_SHLR2_REG: case OP_SHLL8_REG: case OP_SHLR8_REG: case OP_SHLL16_REG: case OP_SHLR16_REG: {
		const int s = (op == OP_SHLL2_REG || op == OP_SHLR2_REG) ? 2 : (op == OP_SHLL8_REG || op == OP_SHLR8_REG) ? 8 : 16;
		wbCheck(x, n);
		ld(x, 10, OFF_R(n));
		if (op == OP_SHLL2_REG || op == OP_SHLL8_REG || op == OP_SHLL16_REG) {
			a64_lsl_w_imm(e, 10, 10, s);
		} else {
			a64_lsr_w_imm(e, 10, 10, s);
		}
		st(x, 10, OFF_R(n));
		break;
	}
	case OP_CLRT:
	case OP_SETT:
		imm(x, 12, op == OP_SETT);
		setT(x);
		break;
	case OP_NOP:
		break;
	case OP_MOV_B_REG0_REGINDIRDISP:
	case OP_MOV_W_REG0_REGINDIRDISP: {
		const unsigned size = op == OP_MOV_B_REG0_REGINDIRDISP ? 1 : 2;
		ld(x, 1, OFF_R(m));
		a64_add_w_imm(e, 1, 1, (w & 0xF) * size);
		ld(x, 2, OFF_R(0));
		emitWrite(x, size);
		break;
	}
	case OP_MOV_B_REGINDIRDISP_REG0:
	case OP_MOV_W_REGINDIRDISP_REG0: {
		const unsigned size = op == OP_MOV_B_REGINDIRDISP_REG0 ? 1 : 2;
		ld(x, 1, OFF_R(m));
		a64_add_w_imm(e, 1, 1, (w & 0xF) * size);
		emitWbRead(x, 0, size);
		break;
	}
	case OP_MOV_B_REG_IDXREGINDIR:
	case OP_MOV_W_REG_IDXREGINDIR:
	case OP_MOV_L_REG_IDXREGINDIR:
		ld(x, 1, OFF_R(0));
		ld(x, 9, OFF_R(n));
		a64_add_w(e, 1, 1, 9);
		ld(x, 2, OFF_R(m));
		emitWrite(x, op == OP_MOV_B_REG_IDXREGINDIR ? 1 : op == OP_MOV_W_REG_IDXREGINDIR ? 2 : 4);
		break;
	case OP_MOV_B_IDXREGINDIR_REG:
	case OP_MOV_W_IDXREGINDIR_REG:
	case OP_MOV_L_IDXREGINDIR_REG:
		ld(x, 1, OFF_R(0));
		ld(x, 9, OFF_R(m));
		a64_add_w(e, 1, 1, 9);
		emitWbRead(x, n, op == OP_MOV_B_IDXREGINDIR_REG ? 1 : op == OP_MOV_W_IDXREGINDIR_REG ? 2 : 4);
		break;
	case OP_MOV_B_REG0_GBRINDIRDISP:
	case OP_MOV_W_REG0_GBRINDIRDISP:
	case OP_MOV_L_REG0_GBRINDIRDISP: {
		const unsigned size = op == OP_MOV_B_REG0_GBRINDIRDISP ? 1 : op == OP_MOV_W_REG0_GBRINDIRDISP ? 2 : 4;
		ld(x, 1, OFF(GBR));
		imm(x, 9, (w & 0xFF) * size);
		a64_add_w(e, 1, 1, 9);
		ld(x, 2, OFF_R(0));
		emitWrite(x, size);
		break;
	}
	case OP_MOV_B_GBRINDIRDISP_REG0:
	case OP_MOV_W_GBRINDIRDISP_REG0:
	case OP_MOV_L_GBRINDIRDISP_REG0: {
		const unsigned size = op == OP_MOV_B_GBRINDIRDISP_REG0 ? 1 : op == OP_MOV_W_GBRINDIRDISP_REG0 ? 2 : 4;
		ld(x, 1, OFF(GBR));
		imm(x, 9, (w & 0xFF) * size);
		a64_add_w(e, 1, 1, 9);
		emitWbRead(x, 0, size);
		break;
	}
	case OP_XTRCT_REG_REG:
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(n));
		ld(x, 11, OFF_R(m));
		a64_lsr_w_imm(e, 10, 10, 16);
		a64_lsl_w_imm(e, 11, 11, 16);
		a64_orr_w(e, 10, 10, 11);
		st(x, 10, OFF_R(n));
		break;
	case OP_ADDC_REG_REG:
	case OP_SUBC_REG_REG:
		// result = R[n] +/- R[m] +/- T, 33 bits; T = bit 32.
		ld(x, 10, OFF_R(n));
		ld(x, 11, OFF_R(m));
		ld(x, 13, OFF(SR));
		a64_ubfm_w(e, 13, 13, 0, 0);
		wbCheck(x, n);
		wbCheck(x, m);
		if (op == OP_ADDC_REG_REG) {
			a64_add_x(e, 10, 10, 11);   // (zero-extended W)
			a64_add_x(e, 10, 10, 13);
		} else {
			a64_sub_x(e, 10, 10, 11);
			a64_sub_x(e, 10, 10, 13);
		}
		st(x, 10, OFF_R(n));
		a64_lsr_x_imm(e, 12, 10, 32);
		a64_ubfm_w(e, 12, 12, 0, 0);
		setT(x);
		break;
	case OP_CLRMAC:
		st(x, WZR, OFF(MACH));
		st(x, WZR, OFF(MACL));
		break;
	case OP_MULS_W_REG_REG:
	case OP_MULU_W_REG_REG:
		emitMulTiming(x, 2);
		ld(x, 10, OFF_R(n));
		ld(x, 11, OFF_R(m));
		if (op == OP_MULS_W_REG_REG) {
			a64_sxth_w(e, 10, 10);
			a64_sxth_w(e, 11, 11);
		} else {
			a64_uxth_w(e, 10, 10);
			a64_uxth_w(e, 11, 11);
		}
		a64_mul_w(e, 10, 10, 11);
		st(x, 10, OFF(MACL));
		break;
	case OP_MAC_L:
		if (Lean) {
			// Fastest: in line, without the multiplier's timing; with S set the sum saturates in C.
			ld(x, 1, OFF_R(n));
			a64_add_w_imm(e, 10, 1, 4);
			st(x, 10, OFF_R(n));
			emitRamAccess(x, 4, false, (const void*) sh2JitRead32);
			st(x, 0, OFF(jit_mac));
			ld(x, 1, OFF_R(m));
			a64_add_w_imm(e, 10, 1, 4);
			st(x, 10, OFF_R(m));
			emitRamAccess(x, 4, false, (const void*) sh2JitRead32);
			ld(x, 1, OFF(jit_mac));
			a64_mov_w(e, 2, 0);
			ld(x, 9, OFF(SR));
			imm(x, 10, 2);
			a64_tst_w(e, 9, 10);
			a64ins* const sat = a64_bcond(e, A64_NE);
			a64_smull(e, 10, 1, 2);
			ld(x, 11, OFF(MACL));
			ld(x, 12, OFF(MACH));
			a64_orr_x_lsl(e, 11, 11, 12, 32);
			a64_add_x(e, 10, 10, 11);
			st(x, 10, OFF(MACL));
			a64_lsr_x_imm(e, 10, 10, 32);
			st(x, 10, OFF(MACH));
			a64ins* const done = a64_b(e);
			a64_patch(sat, e->p);
			callHelper(x, (const void*) sh2JitMacLSum);
			a64_patch(done, e->p);
			tsStep(x);
			break;
		}
		imm(x, 1, (n << 4) | m);
		callHelper(x, (const void*) sh2JitMacL);
		break;
	case OP_MAC_W:
		imm(x, 1, (n << 4) | m);
		callHelper(x, (const void*) sh2JitMacW);
		break;
	case OP_ROTL_REG:
	case OP_ROTR_REG:
	case OP_ROTCL_REG:
	case OP_ROTCR_REG: {
		// The bit rotated out into T (w12); the bit in from it, or from T as it was.
		const bool left = op == OP_ROTL_REG || op == OP_ROTCL_REG, carry = op == OP_ROTCL_REG || op == OP_ROTCR_REG;
		wbCheck(x, n);
		ld(x, 10, OFF_R(n));
		if (left) {
			a64_lsr_w_imm(e, 12, 10, 31);
		} else {
			a64_ubfm_w(e, 12, 10, 0, 0);
		}
		if (carry) {
			ld(x, 13, OFF(SR));
			a64_ubfm_w(e, 13, 13, 0, 0);
		} else {
			a64_mov_w(e, 13, 12);
		}
		if (left) {
			a64_lsl_w_imm(e, 10, 10, 1);
		} else {
			a64_lsr_w_imm(e, 10, 10, 1);
			a64_lsl_w_imm(e, 13, 13, 31);
		}
		a64_orr_w(e, 10, 10, 13);
		st(x, 10, OFF_R(n));
		setT(x);
		break;
	}
	case OP_DIV0U:
		ld(x, 11, OFF(SR));
		imm(x, 9, ~0x301u);
		a64_and_w(e, 11, 11, 9);
		st(x, 11, OFF(SR));
		break;
	case OP_DIV0S_REG_REG:
		// Q and M the signs of Rn and Rm, T whether they differ.
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 10, OFF_R(n));
		ld(x, 14, OFF_R(m));
		a64_lsr_w_imm(e, 10, 10, 31);
		a64_lsr_w_imm(e, 14, 14, 31);
		ld(x, 11, OFF(SR));
		imm(x, 9, ~0x301u);
		a64_and_w(e, 11, 11, 9);
		a64_eor_w(e, 12, 10, 14);
		a64_orr_w(e, 11, 11, 12);
		a64_lsl_w_imm(e, 10, 10, 8);
		a64_orr_w(e, 11, 11, 10);
		a64_lsl_w_imm(e, 14, 14, 9);
		a64_orr_w(e, 11, 11, 14);
		st(x, 11, OFF(SR));
		break;
	case OP_DIV1_REG_REG:
		// A step of the division (sh2_ops.inc), without branches.
		wbCheck(x, n);
		wbCheck(x, m);
		ld(x, 11, OFF(SR));
		ld(x, 10, OFF_R(n));
		ld(x, 14, OFF_R(m));
		a64_lsr_w_imm(e, 12, 10, 31);          // new Q: Rn's top bit
		a64_ubfm_w(e, 13, 11, 0, 0);           // T
		a64_lsl_w_imm(e, 10, 10, 1);
		a64_orr_w(e, 10, 10, 13);              // Rn = Rn << 1 | T (tmp)
		if (m == n) {
			a64_orr_w(e, 14, 10, 10);          // (Rm is Rn after the shift, as the manual's DIV1 has it)
		}
		a64_ubfm_w(e, 3, 11, 9, 9);            // M
		a64_ubfm_w(e, 4, 11, 8, 8);            // Q
		a64_eor_w(e, 12, 12, 3);               // new Q ^= M
		a64_sub_w(e, 6, 10, 14);
		a64_add_w(e, 7, 10, 14);
		a64_cmp_w(e, 6, 10);
		a64_cset_w(e, 8, A64_HI);              // Rn - Rm > tmp
		a64_cmp_w(e, 7, 10);
		a64_cset_w(e, 9, A64_LO);              // Rn + Rm < tmp
		a64_cmp_w(e, 4, 3);
		a64_csel_w(e, 6, 6, 7, A64_EQ);        // Q == M: the difference, else the sum
		a64_csel_w(e, 8, 8, 9, A64_EQ);
		a64_eor_w(e, 12, 12, 8);
		st(x, 6, OFF_R(n));
		// SR's Q = new Q, T = (new Q == M).
		imm(x, 9, ~0x101u);
		a64_and_w(e, 11, 11, 9);
		a64_lsl_w_imm(e, 13, 12, 8);
		a64_orr_w(e, 11, 11, 13);
		a64_cmp_w(e, 12, 3);
		a64_cset_w(e, 13, A64_EQ);
		a64_orr_w(e, 11, 11, 13);
		st(x, 11, OFF(SR));
		break;
	}
}

static bool isPcRelOp(unsigned op)
{
	return op == OP_MOV_W_PCREL_REG || op == OP_MOV_L_PCREL_REG || op == OP_MOVA_PCREL_REG0;
}

// MOV.W/MOV.L @(disp,PC),Rn and MOVA: with PC as it is where the instruction runs (pc; ~0 for the PC
// in memory, in a delay slot whose target is only known at run time).
static void emitPcRel(struct Ctx* x, unsigned op, uint16_t w, uint32_t pc)
{
	struct A64* e = &x->e;
	const unsigned n = (w >> 8) & 0xF;
	const bool word = op == OP_MOV_W_PCREL_REG;
	const uint32_t disp = (w & 0xFF) << (word ? 1 : 2);
	if (op == OP_MOVA_PCREL_REG0) {
		wbCheck(x, 0);
	}
	if (pc != ~0u) {
		imm(x, 1, (word ? pc : (pc & ~3u)) + disp);
	} else {
		ld(x, 1, OFF(PC));
		if (!word) {
			a64_lsr_w_imm(e, 1, 1, 2);
			a64_lsl_w_imm(e, 1, 1, 2);
		}
		if (disp) {
			a64_add_w_imm(e, 1, 1, disp);
		}
	}
	if (op == OP_MOVA_PCREL_REG0) {
		st(x, 1, OFF_R(0));
		return;
	}
	const void* const fn = word ? (const void*) sh2JitRead16I : (const void*) sh2JitRead32I;
	if (Lean) {
		emitRamAccess(x, word ? 2 : 4, false, fn);
	} else {
		callHelper(x, fn);
	}
	if (word) {
		a64_sxth_w(e, 0, 0);
	}
	st(x, 0, OFF_R(n));
	if (!Lean) {
		a64_add_w_imm(e, 9, RMA, 1);
		st(x, 9, OFF_WB(n));
	}
	x->wbDone &= ~(1u << n);
}

// A delay slot's instruction, with PC as it is there (the target + 2).
static void emitSlotBody(struct Ctx* x, unsigned slotOp, uint16_t slotWord, uint32_t target)
{
	if (isPcRelOp(slotOp)) {
		emitPcRel(x, slotOp, slotWord, target != ~0u ? target + 2 : ~0u);
	} else {
		emitSimpleBody(x, slotOp, slotWord);
	}
}

static uint16_t wordAt(uint32_t A)
{
	return *(const uint16_t*) (SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS] + A);
}

// Code where the fast map is plain memory: the BIOS and work RAM, cached or cache-through.
static bool compilableAddr(uint32_t A)
{
	if ((A >> 29) > (Ic ? 0 : 1)) {
		return false;
	}
	A &= 0x07FFFFFF;
	return A < 0x00080000 || (A >= 0x00200000 && A < 0x00300000) || (A >= 0x06000000 && A < 0x06100000);
}

// Within the block's page (x21 + a small offset, the same fast-map granule).
static bool inPage(const struct Ctx* x, uint32_t A)
{
	return (A >> SH7095_EXT_MAP_GRAN_BITS) == (x->pageAddr >> SH7095_EXT_MAP_GRAN_BITS) && A - x->pageAddr < 4000 && compilableAddr(A);
}

// The fetch at a target known at run time (w5 = the address, even, below 0x80000000): its timing
// (FetchIF, or FetchIF_ForceIBufferFill) and the word into w15.
static void fetchDynamicIc(struct Ctx* x, int addrReg, bool forceFill);
static void fetchDynamic(struct Ctx* x, int addrReg, bool forceFill)
{
	struct A64* e = &x->e;
	if (Ic) {
		fetchDynamicIc(x, addrReg, forceFill);
		return;
	}
	if (Lean) {
	} else if (!forceFill) {
		// FetchIF(): timestamp < MA_until - ((PC & 2) << 28)
		a64_ubfm_w(e, 9, addrReg, 1, 1);
		a64_lsl_w_imm(e, 9, 9, 29);
		a64_sub_w(e, 9, RMA, 9);
		a64_cmp_w(e, RTS, 9);
		a64_csel_w(e, RTS, RMA, RTS, A64_LT);
	} else {
		a64_cmp_w(e, RTS, RMA);
		a64_csel_w(e, RTS, RMA, RTS, A64_LT);
	}
	tsStep(x);
	a64_mov_x_imm(e, 16, (uintptr_t) SH7095_FastMap);
	a64_lsr_w_imm(e, 9, addrReg, SH7095_EXT_MAP_GRAN_BITS);
	a64_ldr_x_reg_lsl3(e, 16, 16, 9);
	a64_ldrh_w_reg(e, 15, 16, addrReg);
}

// fetchDynamic() through the cache: the line looked up (or sh2JitFetch, the address register kept in
// memory over it), the 32 bits from it into IBuffer, then the timing; a fetch at PC & 2 (not forced)
// takes its word from IBuffer.
static void fetchDynamicIc(struct Ctx* x, int r, bool forceFill)
{
	struct A64* e = &x->e;
	a64ins* odd = forceFill ? NULL : a64_tbnz(e, r, 1);
	a64_ubfm_w(e, 9, r, 4, 9);
	a64_add_x_lsl(e, 16, RC, 9, 2);
	a64_ldr_w(e, 10, 16, OFF(ic_ok));
	a64_movn_w(e, 11, 0xF, 0);
	a64_and_w(e, 11, r, 11);
	a64_cmp_w(e, 10, 11);
	a64ins* miss = a64_bcond(e, A64_NE);
	a64ins* const back = e->p;
	a64_ubfm_w(e, 9, r, 4, 9);
	a64_add_x_lsl(e, 16, RC, 9, 3);
	a64_ldr_x(e, 16, 16, OFF(ic_ptr));
	a64_mov_w_imm(e, 11, 0xC);
	a64_and_w(e, 10, r, 11);
	a64_ldr_w_reg(e, 9, 16, 10);
	st(x, 9, OFF(IBuffer));
	a64_cmp_w(e, RTS, RMA);
	a64_csel_w(e, RTS, RMA, RTS, A64_LT);
	tsStep(x);
	a64_lsr_w_imm(e, 15, 9, 16);
	if (forceFill) {
		a64_uxth_w(e, 10, 9);
	}
	a64ins* done = a64_b(e);
	// The lookup: a way holding the line as memory does, else the helper.
	a64_patch(miss, e->p);
	st(x, r, OFF(jit_ictmp));
	a64_movn_w(e, 1, 0x3, 0);
	a64_and_w(e, 1, r, 1);
	a64_patch(a64_bl(e), StubIcMiss[x->which]);
	x->icSeen.n = 0;
	ld(x, r, OFF(jit_ictmp));
	a64_patch(a64_b(e), back);
	if (odd) {
		a64_patch(odd, e->p);
		// FetchIF(): timestamp < MA_until - 0x20000000 (PC & 2)
		a64_cmp_w(e, RTS, RMAK);
		a64_csel_w(e, RTS, RMA, RTS, A64_LT);
		tsStep(x);
		a64_ldrh_w(e, 15, RC, OFF(IBuffer));
	}
	a64_patch(done, e->p);
	if (forceFill) {
		// (A target at PC & 2: its word is the low half.)
		a64_mov_w_imm(e, 11, 2);
		a64_tst_w(e, r, 11);
		a64_csel_w(e, 15, 10, 15, A64_NE);
	}
	x->icSeen.n = 0;
}

// After a delayed branch has set Pipe_ID (the slot, marked), Pipe_IF (the target's word) and
// PC = target + 2 in memory: the slot instruction's step, then on to the target (constTarget, or
// ~0 for a target known only at run time, then PC - 2).
static void emitSlotAndOn(struct Ctx* x, uint32_t constTarget, uint16_t slotWord)
{
	struct A64* e = &x->e;
	const unsigned slotOp = Decode[slotWord];
	const struct State mem = { false, 0, 0, 0, false };
	emitLoopWork(x, &mem, leanBoundary(x, slotOp));
	stat(x, ST_INSTR);
	// DoIDIF(false) from the target's word: Pipe_ID, then the fetch at PC.
	ld(x, 10, OFF(Pipe_IF));
	a64_mov_x_imm(e, 16, (uintptr_t) Decode);
	a64_ldrb_w_reg(e, 11, 16, 10);
	a64_lsl_w_imm(e, 11, 11, 24);
	a64_orr_w(e, 10, 10, 11);
	a64_orr_w(e, 10, 10, REP);
	st(x, 10, OFF(Pipe_ID));
	if (constTarget != ~0u && Ic) {
		fetchConstIc(x, constTarget + 2, false);
	} else if (constTarget != ~0u) {
		fetchTiming(x, constTarget + 2, false);
		a64_mov_x_imm(e, 16, SH7095_FastMap[(constTarget + 2) >> SH7095_EXT_MAP_GRAN_BITS] + constTarget + 2);
		a64_ldrh_w(e, 15, 16, 0);
	} else {
		ld(x, 5, OFF(PC));
		fetchDynamic(x, 5, false);
	}
	st(x, 15, OFF(Pipe_IF));
	emitSlotBody(x, slotOp, slotWord, constTarget);
	ld(x, 9, OFF(PC));
	a64_add_w_imm(e, 9, 9, 2);
	st(x, 9, OFF(PC));
	emitLoopWork(x, &mem, false);
	if (constTarget != ~0u) {
		emitChainOrExit(x, constTarget + 4, ST_X_CHAIN, NULL);
	} else {
		// Into the block for this state if there's one (the Dispatch stub), with the registers
		// written back first.
		stat(x, ST_X_CHAIN);
		writeBack(x);
		a64_patch(a64_b(e), StubDispatch);
		a64_mov_x(e, 17, XZR);
		a64_br(e, 17);   // (not reached: marks the block's end for the check in compile())
	}
}

static uint32_t braTarget(uint32_t A, uint16_t w)
{
	return (A + 4) + ((uint32_t) ((int32_t) ((uint32_t) w << 20) >> 20) << 1);
}

// Whether a branch to T (known when the block is compiled) is taken without its state going
// into memory: the place's block is branched to, and the state written only where it has to be.
static bool lazyTarget(const struct Ctx* x, uint32_t T)
{
	return x->noFetch && T != ~0u && !(T & 1) && (T & 0x07F00000) == 0x06000000 && ((T + 2) & 0x07F00000) == 0x06000000 && !smcNear(T, 2) &&
	       x->nmarks + 2 <= sizeof(x->marks) / sizeof(x->marks[0]);
}

// At T with the state not in memory: the pending exceptions taken stock of, the loop's work, and on.
static void emitOnLazy(struct Ctx* x, uint32_t T, bool snap)
{
	const uint16_t wT = wordAt(T);
	const struct State on = { true, T + 4, wT | (uint32_t) Decode[wT] << 24, wordAt(T + 2), false };
	if (snap) {
		a64_mov_w(&x->e, RSNAP, REP);
	}
	emitLoopWork(x, &on, false);
	emitChainOrExit(x, T + 4, ST_X_CHAIN, &on);
	x->marks[x->nmarks++] = T;
	x->marks[x->nmarks++] = T + 2;
}

// A delayed branch to T, its state not in memory: the slot's step, then on at T.
static void emitSlotLazy(struct Ctx* x, uint32_t T, uint16_t slotWord)
{
	const unsigned slotOp = Decode[slotWord];
	const struct State inSlot = { true, T + 2, slotWord | (uint32_t) (Decode[slotWord] | 0x80) << 24, wordAt(T), true };
	struct Thunk* ex = emitLoopWork(x, &inSlot, leanBoundary(x, slotOp));
	stat(x, ST_INSTR);
	if (Ic && !((T + 2) & 2)) {
		icAbort(x, T + 2, ex, false, 0);
	}
	// (The slot's step takes stock of the pending exceptions and fetches at T + 2 before its body.)
	a64_mov_w(&x->e, RSNAP, REP);
	fetchTiming(x, T + 2, false);
	emitSlotBody(x, slotOp, slotWord, T);
	emitOnLazy(x, T, false);
}

// Fastest: a loop that only reads one word and tests it, then branches back to its start (from T to
// the branch at B). Each pass is the same until something else writes that word, and nothing else
// runs in a CPU's turn, so where the word is in work RAM its time goes on to its limit at once (and the
// word is read again after). base: the address register, or 16 for GBR.
struct Poll {
	bool ok;
	unsigned base;
	uint32_t disp;
};

static struct Poll pollLoop(uint32_t T, uint32_t B)
{
	struct Poll p = { false, 0, 0 };
	unsigned loads = 0, written = 0;
	if (T >= B || B - T > 6) {
		return p;
	}
	for (uint32_t A = T; A < B; A += 2) {
		const uint16_t w = wordAt(A);
		const unsigned n = (w >> 8) & 0xF, m = (w >> 4) & 0xF;
		if ((w & 0xF00C) == 0x6000 && (w & 3) != 3) {
			// mov.b/w/l @Rm,Rn
			p.base = m;
			p.disp = 0;
			written |= 1u << n;
			loads++;
		} else if ((w & 0xFE00) == 0x8400) {
			// mov.b/w @(disp,Rm),R0
			p.base = m;
			p.disp = (w & 0xF) << ((w >> 8) & 1);
			written |= 1;
			loads++;
		} else if ((w & 0xF000) == 0x5000) {
			// mov.l @(disp,Rm),Rn
			p.base = m;
			p.disp = (w & 0xF) << 2;
			written |= 1u << n;
			loads++;
		} else if ((w & 0xFC00) == 0xC400 && ((w >> 8) & 3) != 3) {
			// mov.b/w/l @(disp,GBR),R0
			p.base = 16;
			p.disp = (w & 0xFF) << ((w >> 8) & 3);
			written |= 1;
			loads++;
		} else if ((w & 0xF00F) != 0x2008 && (w & 0xF00F) != 0x3000 && (w & 0xFF00) != 0xC800 && (w & 0xFF00) != 0x8800) {
			// (Only tst and cmp/eq besides.)
			return p;
		}
	}
	p.ok = loads == 1 && (p.base == 16 || !(written & (1u << p.base)));
	return p;
}

// The poll's word in work RAM (cached or cache-through): the timestamp to the limit.
static void emitPollSkip(struct Ctx* x, const struct Poll* p)
{
	struct A64* e = &x->e;
	ld(x, 9, p->base < 16 ? OFF_R(p->base) : OFF(GBR));
	if (p->disp) {
		a64_add_w_imm(e, 9, 9, p->disp);
	}
	a64_lsr_w_imm(e, 10, 9, 29);
	a64_cmp_w_imm(e, 10, 1);
	a64ins* const area = a64_bcond(e, A64_HI);
	a64_ubfm_w(e, 9, 9, 20, 26);
	a64_cmp_w_imm(e, 9, 0x60);
	a64ins* const high = a64_bcond(e, A64_HS);
	a64_cmp_w_imm(e, 9, 0x02);
	a64ins* const low = a64_bcond(e, A64_NE);
	a64_patch(high, e->p);
	a64_cmp_w(e, RTS, RLIM);
	a64_csel_w(e, RTS, RLIM, RTS, A64_LT);
	a64_patch(area, e->p);
	a64_patch(low, e->p);
}

static void* compile(struct Sh2* c, unsigned which, void** fast)
{
	if (!chunkRoom(true)) {
		StatFlushes++;
		chunkAt(CodeBlocks);
		memset(Table, 0, sizeof(Table));
		memset(sh2CodeMap, 0, sizeof(sh2CodeMap));
		linksReset();
		blocksReset();
	}
	const uint32_t A0 = c->PC - 4;
	if (!compilableAddr(A0) || (c->Pipe_ID >> 16) != (uint32_t) Decode[(uint16_t) c->Pipe_ID] << 8 || Decode[(uint16_t) c->Pipe_ID] >= 0x80) {
		return NULL;
	}
	if ((uint16_t) c->Pipe_IF != c->Pipe_IF || wordAt(A0 + 2) != c->Pipe_IF || wordAt(A0) != (uint16_t) c->Pipe_ID) {
		return NULL;
	}

	static struct Ctx x;
	memset(&x, 0, sizeof(x));
	x.which = which;
	x.stats = Stats[which];
	x.pageAddr = A0;
	x.e.p = CodeNext;
	x.e.end = HotEnd;
	x.cold.p = ColdNext;
	x.cold.end = ColdEnd;
	x.noFetch = noFetchAt(A0);
	x.icSeen.n = 0;
	const int32_t link0 = LinkCount;
	a64ins* const start = CodeNext;
	struct A64* e = &x.e;

	// Full entry: the registers from memory; fast entry: only x21.
	reloadRegs(&x);
	x.fastEntry = e->p;
	if (Ic && (c->PC & 2)) {
		// The word at PC is taken from IBuffer: with the state from memory, checked (IcEntryLen, the
		// same for every block; a link from a block that took it as compiled goes past).
		ld(&x, 9, OFF(IBuffer));
		const uint32_t want = (uint32_t) wordAt(c->PC - 2) << 16 | wordAt(c->PC);
		a64_mov_w_imm32(e, 10, want);
		a64_cmp_w(e, 9, 10);
		struct Thunk* t = newThunk(&x, TH_ICENTRY);
		t->site = a64_bcond(e, A64_NE);
		IcEntryLen = (size_t) (e->p - x.fastEntry);
	}
	if (Ic) {
		// (Nothing is pending where a block starts; an exit at its first step writes the snapshot.)
		a64_mov_w(e, RSNAP, WZR);
	}
	setPage(&x);

	unsigned count = 0;
	uint32_t A = A0;
	for (;;) {
		const uint16_t w = wordAt(A);
		const uint16_t w1 = wordAt(A + 2);
		const uint16_t w2 = wordAt(A + 4);
		const unsigned op = Decode[w];
		const unsigned n = (w >> 8) & 0xF;
		const unsigned m = (w >> 4) & 0xF;
		const bool slotOk = isSimpleOp(Decode[w1]) || isPcRelOp(Decode[w1]);
		bool ok = isSimpleOp(op) || isIntDisOp(op) || isMulLOp(op) || op == OP_MOV_W_PCREL_REG || op == OP_MOV_L_PCREL_REG || op == OP_MOVA_PCREL_REG0;
		uint32_t constTarget = ~0u;
		if (op == OP_BF || op == OP_BT || op == OP_BF_S || op == OP_BT_S) {
			constTarget = (A + 4) + ((uint32_t) (int8_t) w << 1);
			ok = compilableAddr(constTarget) && compilableAddr(constTarget + 2) && ((op != OP_BF_S && op != OP_BT_S) || slotOk);
		} else if (op == OP_BRA || op == OP_BSR) {
			constTarget = braTarget(A, w);
			ok = compilableAddr(constTarget) && compilableAddr(constTarget + 2) && slotOk;
		} else if (op == OP_BRAF_REG || op == OP_BSRF_REG || op == OP_JMP_REGINDIR || op == OP_JSR_REGINDIR || op == OP_RTS) {
			ok = slotOk;
		}
		if (isIntDisOp(op) && ((w >> 4) & 3) == 3) {
			ok = false;
		}
		// The state before this instruction (lazy).
		const struct State before = { true, A + 4, w | ((uint32_t) op << 24), w1, false };
		// (A block ends early rather than run out of room for its thunks and exits.)
		const bool room = x.nthunks + 24 <= sizeof(x.thunks) / sizeof(x.thunks[0]) && x.nmemExits + 40 <= sizeof(x.memExits) / sizeof(x.memExits[0]);
		if (count && (!ok || !inPage(&x, A + 4) || count >= BLOCK_MAX || !room)) {
			// Block end: the loop's work, the state written, then on into the next block if any.
			stat(&x, ST_X_END);
			emitLoopWork(&x, &before, false);
			emitChainOrExit(&x, A + 4, ST__COUNT, &before);
			break;
		}
		struct Thunk* exBefore = NULL;
		if (count) {
			exBefore = emitLoopWork(&x, &before, leanBoundary(&x, op));
		}
		if (!ok || !inPage(&x, A + 4)) {
			break;
		}
		stat(&x, ST_INSTR);

		if (op == OP_BRA || op == OP_BSR || op == OP_BRAF_REG || op == OP_BSRF_REG || op == OP_JMP_REGINDIR || op == OP_JSR_REGINDIR || op == OP_RTS) {
			// BEGIN_OP_DLYIDIF; UCDelayBranch(target). A target known only at run time that's odd or
			// at 0x80000000 and up (an address error, the cache's arrays) is left to the interpreter.
			if (constTarget == ~0u) {
				if (op == OP_RTS) {
					ld(&x, 5, OFF(PR));
				} else {
					ld(&x, 5, OFF_R(n));
					if (op == OP_BRAF_REG || op == OP_BSRF_REG) {
						imm(&x, 9, A + 4);
						a64_add_w(e, 5, 5, 9);
					}
				}
				imm(&x, 9, Ic ? 0xE0000001 : 0x80000001);
				a64_tst_w(e, 5, 9);
				if (!exBefore) {
					exBefore = lazyExit(&x, &before, NULL);
				}
				a64ins* const fine = a64_bcond(e, A64_EQ);
				a64_mov_w_imm(e, 9, 1);
				st(&x, 9, OFF(jit_icstep));
				exitSite(exBefore, a64_b(e));
				a64_patch(fine, e->p);
			}
			if (op == OP_BSR || op == OP_BSRF_REG || op == OP_JSR_REGINDIR) {
				imm(&x, 9, A + 4);
				st(&x, 9, OFF(PR));
			}
			if (lazyTarget(&x, constTarget)) {
				// (The instruction's cycle and the fetch at the target.)
				if (Ic) {
					if (!exBefore) {
						exBefore = lazyExit(&x, &before, NULL);
					}
					st(&x, RTS, OFF(jit_ts0));
					st(&x, RSNAP, OFF(jit_snap0));
				}
				tsStep(&x);
				if (Ic) {
					icAbort(&x, constTarget, exBefore, true, 0);
				}
				fetchTiming(&x, constTarget, true);
				count++;
				emitSlotLazy(&x, constTarget, w1);
				count++;
				break;
			}
			imm(&x, 9, w1 | ((uint32_t) (Decode[w1] | 0x80) << 24));
			st(&x, 9, OFF(Pipe_ID));
			a64_add_w_imm(e, RTS, RTS, 1);
			if (constTarget != ~0u && Ic) {
				fetchConstIc(&x, constTarget, true);
				imm(&x, 9, constTarget + 2);
			} else if (constTarget != ~0u) {
				fetchTiming(&x, constTarget, true);
				a64_mov_x_imm(e, 16, SH7095_FastMap[constTarget >> SH7095_EXT_MAP_GRAN_BITS] + constTarget);
				a64_ldrh_w(e, 15, 16, 0);
				imm(&x, 9, constTarget + 2);
			} else {
				fetchDynamic(&x, 5, true);
				a64_add_w_imm(e, 9, 5, 2);
			}
			st(&x, 15, OFF(Pipe_IF));
			st(&x, 9, OFF(PC));
			count++;
			emitSlotAndOn(&x, constTarget, w1);
			count++;
			break;
		}

		if (isIntDisOp(op)) {
			// BEGIN_OP_DLYIDIF; the body; DoIDIF(true).
			const unsigned r = (w >> 4) & 3;
			static const uint32_t sysOff[3] = { OFF(MACH), OFF(MACL), OFF(PR) };
			static const uint32_t ctrlOff[3] = { OFF(SR), OFF(GBR), OFF(VBR) };
			switch (op) {
			case OP_STS:
				if (r < 2) {
					emitMacWait(&x, true);
				}
				ld(&x, 10, sysOff[r]);
				st(&x, 10, OFF_R(n));
				break;
			case OP_LDS:
				if (r < 2) {
					emitMacWait(&x, true);
				}
				ld(&x, 10, OFF_R(n));
				st(&x, 10, sysOff[r]);
				break;
			case OP_STC:
				ld(&x, 10, ctrlOff[r]);
				st(&x, 10, OFF_R(n));
				break;
			case OP_LDC:
				ld(&x, 10, OFF_R(n));
				if (r == 0) {
					a64_mov_w(e, 1, 10);
					callHelper(&x, (const void*) sh2JitLdcSr);
				} else {
					st(&x, 10, ctrlOff[r]);
				}
				break;
			case OP_STS_L:
				ld(&x, 1, OFF_R(n));
				a64_sub_w_imm(e, 1, 1, 4);
				st(&x, 1, OFF_R(n));
				if (r < 2) {
					emitMacWait(&x, false);
				}
				ld(&x, 2, sysOff[r]);
				emitWrite(&x, 4);
				break;
			case OP_LDS_L:
				ld(&x, 1, OFF_R(n));
				a64_add_w_imm(e, 10, 1, 4);
				st(&x, 10, OFF_R(n));
				callHelper(&x, (const void*) sh2JitRead32);
				st(&x, 0, sysOff[r]);
				if (r < 2) {
					emitMacWait(&x, false);
				}
				break;
			}
			emitDoIDIF(&x, A + 4, w2, true);
		} else if (isMulLOp(op)) {
			// BEGIN_OP_DLYIDIF: timestamp++, the multiplier's timing, DoIDIF(false), the product.
			a64_add_w_imm(e, RTS, RTS, 1);
			emitMulTiming(&x, 4);
			emitDoIDIF(&x, A + 4, w2, false);
			ld(&x, 10, OFF_R(n));
			ld(&x, 11, OFF_R(m));
			if (op == OP_MUL_L_REG_REG) {
				a64_mul_w(e, 10, 10, 11);
				st(&x, 10, OFF(MACL));
			} else {
				if (op == OP_DMULS_L_REG_REG) {
					a64_smull(e, 10, 10, 11);
				} else {
					a64_umull(e, 10, 10, 11);
				}
				st(&x, 10, OFF(MACL));
				a64_lsr_x_imm(e, 10, 10, 32);
				st(&x, 10, OFF(MACH));
			}
		} else {
			const bool isBf = op == OP_BF || op == OP_BT || op == OP_BF_S || op == OP_BT_S;
			const bool lz = isBf && lazyTarget(&x, constTarget);
			const bool bfLazy = Ic && lz;
			if (bfLazy) {
				if (!exBefore) {
					exBefore = lazyExit(&x, &before, NULL);
				}
				st(&x, RTS, OFF(jit_ts0));
				st(&x, RSNAP, OFF(jit_snap0));
				// (A lookup by the helper here would be done twice if the target's check left.)
				if (!((A + 4) & 2)) {
					icAbort(&x, A + 4, exBefore, false, constTarget);
				}
			}
			emitDoIDIF(&x, A + 4, w2, false);
			if (op == OP_BF || op == OP_BT || op == OP_BF_S || op == OP_BT_S) {
				ld(&x, 10, OFF(SR));
				const bool onFalse = op == OP_BF || op == OP_BF_S;
				a64ins* notTaken = onFalse ? a64_tbnz(e, 10, 0) : a64_tbz(e, 10, 0);
				if (Lean && (op == OP_BF || op == OP_BT)) {
					const struct Poll poll = pollLoop(constTarget, A);
					if (poll.ok) {
						emitPollSkip(&x, &poll);
					}
				}
				const uint16_t wbDone = x.wbDone;
				const bool helped = x.helped;
				const bool repZero = x.repZero;
				const struct IcSeen icSeen = x.icSeen;
				const uintptr_t host = SH7095_FastMap[constTarget >> SH7095_EXT_MAP_GRAN_BITS] + constTarget;
				if (bfLazy) {
					icAbort(&x, constTarget, exBefore, true, (op == OP_BF || op == OP_BT) && !((constTarget + 2) & 2) && ((constTarget + 2) & ~0xFu) != (constTarget & ~0xFu) ? constTarget + 2 : 0);
				}
				if (lz) {
					if (op == OP_BF || op == OP_BT) {
						fetchTiming(&x, constTarget, true);
						if (bfLazy && !((constTarget + 2) & 2)) {
							icAbort(&x, constTarget + 2, exBefore, true, 0);
						}
						fetchTiming(&x, constTarget + 2, false);
						emitOnLazy(&x, constTarget, true);
					} else {
						fetchTiming(&x, constTarget, true);
						emitSlotLazy(&x, constTarget, w1);
					}
				} else if (op == OP_BF || op == OP_BT) {
					// Branch(): the fetch at the target, PC on, DoIDIF at target + 2; the state into memory.
					if (Ic) {
						fetchConstIc(&x, constTarget, true);
						a64_mov_w(e, 10, 15);
					} else {
						fetchTiming(&x, constTarget, true);
						a64_mov_x_imm(e, 16, host);
						a64_ldrh_w(e, 10, 16, 0);
					}
					a64_mov_x_imm(e, 17, (uintptr_t) Decode);
					a64_ldrb_w_reg(e, 11, 17, 10);
					a64_lsl_w_imm(e, 11, 11, 24);
					a64_orr_w(e, 10, 10, 11);
					a64_orr_w(e, 10, 10, REP);
					st(&x, 10, OFF(Pipe_ID));
					if (Ic) {
						fetchConstIc(&x, constTarget + 2, false);
					} else {
						fetchTiming(&x, constTarget + 2, false);
						a64_ldrh_w(e, 15, 16, 2);
					}
					st(&x, 15, OFF(Pipe_IF));
					imm(&x, 9, constTarget + 4);
					st(&x, 9, OFF(PC));
					const struct State mem = { false, 0, 0, 0, false };
					emitLoopWork(&x, &mem, false);
					emitChainOrExit(&x, constTarget + 4, ST_X_CHAIN, NULL);
				} else {
					// DelayBranch(): the slot (Pipe_ID's word, its exception bits dropped), the fetch at
					// the target, then the slot's step.
					imm(&x, 9, w1 | ((uint32_t) (Decode[w1] | 0x80) << 24));
					st(&x, 9, OFF(Pipe_ID));
					if (Ic) {
						fetchConstIc(&x, constTarget, true);
					} else {
						fetchTiming(&x, constTarget, true);
						a64_mov_x_imm(e, 16, host);
						a64_ldrh_w(e, 15, 16, 0);
					}
					st(&x, 15, OFF(Pipe_IF));
					imm(&x, 9, constTarget + 2);
					st(&x, 9, OFF(PC));
					emitSlotAndOn(&x, constTarget, w1);
				}
				a64_patch(notTaken, e->p);
				x.wbDone = wbDone;
				x.helped = helped;
				x.repZero = repZero;
				x.icSeen = icSeen;
			} else if (isPcRelOp(op)) {
				emitPcRel(&x, op, w, A + 4);
			} else {
				emitSimpleBody(&x, op, w);
			}
		}
		count++;
		A += 2;
	}
	if (!count) {
		return NULL;
	}
	if (!a64_ends_br(e, 17)) {
		// Every way through ends in the chain's BR x17; anything else is a mistake here.
		linksRollback(link0);
		return NULL;
	}
	x.thunkStart = e->p;
	emitThunks(&x);
	if (e->full) {
		linksRollback(link0);
		return NULL;
	}
	__builtin___clear_cache((char*) start, (char*) e->p);
	__builtin___clear_cache((char*) ColdNext, (char*) x.cold.p);
	StatBytes += (uintptr_t) e->p - (uintptr_t) start + (uintptr_t) x.cold.p - (uintptr_t) ColdNext;
	StatHotBytes += (uintptr_t) x.thunkStart - (uintptr_t) start;
	// ARQ_SAT_JITDUMP=file: the 200th block compiled, raw, with its SH-2 address in a comment line.
	if (StatBlocks == (getenv("ARQ_SAT_JITDUMPN") ? (uint64_t) atoll(getenv("ARQ_SAT_JITDUMPN")) : 200) && getenv("ARQ_SAT_JITDUMP")) {
		FILE* f = fopen(getenv("ARQ_SAT_JITDUMP"), "wb");
		if (f) {
			fwrite(start, 1, (uintptr_t) e->p - (uintptr_t) start, f);
			fclose(f);
			printf("dumped block at %08x (%u instructions, main path %u bytes)\n", A0, count, (unsigned) ((uintptr_t) x.thunkStart - (uintptr_t) start));
		}
	}
	blockKeep(which, c, A0, A + 2, x.marks, x.noFetch ? x.nmarks : 0, x.noFetch, start, x.fastEntry);
	CodeNext = e->p;
	ColdNext = x.cold.p;
	StatBlocks++;
	StatInstrs += count;
	*fast = x.fastEntry;
	return start;
}

static void noteInterp(const struct Sh2* c)
{
	if (WantStats) {
		InterpOps[c->Pipe_ID >> 24]++;
	}
}

// The entry for this CPU's state with native code, compiling it the second time the state comes
// up (mayFlush: the code buffer may be started over, never while native code is running).
static struct Entry* lookupOrCompile(struct Sh2* c, unsigned which, bool mayFlush)
{
	c->jit_drop = 0;
	if ((c->Pipe_ID & 0x80FF0000) != 0) {
		return NULL;
	}
	if (Ic && ((c->CCR & (CCR_CE | CCR_ID)) != CCR_CE || ((c->PC & 2) && (!compilableAddr(c->PC - 4) || c->IBuffer != ((uint32_t) wordAt(c->PC - 2) << 16 | wordAt(c->PC)))))) {
		// (Compiled code fetches through the cache and takes a word at PC & 2 from what memory holds.)
		return NULL;
	}
	struct Entry* en = &Table[which][TABLE_INDEX(c->PC)];
	if (LIKELY(en->code && en->pc == c->PC && en->pipe_id == c->Pipe_ID && en->pipe_if == c->Pipe_IF)) {
		return en;
	}
	if (en->pc != c->PC || en->pipe_id != c->Pipe_ID || en->pipe_if != c->Pipe_IF) {
		en->pc = c->PC;
		en->pipe_id = c->Pipe_ID;
		en->pipe_if = c->Pipe_IF;
		en->seen = 0;
		en->tried = false;
		en->code = NULL;
		en->fast = NULL;
	}
	if (!en->tried && ++en->seen >= Threshold) {
		if (!mayFlush && !chunkRoom(false)) {
			return NULL;
		}
		en->tried = true;
		void* fast = NULL;
		en->code = blockAgain(c, which, &fast);
		if (!en->code) {
			en->code = compile(c, which, &fast);
		}
		en->fast = en->code ? fast : NULL;
		linksResolve(which, en);
		return en->code ? en : NULL;
	}
	return NULL;
}

bool sh2JitRun(struct Sh2* c, unsigned which)
{
	if (UNLIKELY(c->timestamp >= c->FRT_WDT_NextTS)) {
		noteInterp(c);
		return false;
	}
	if (UNLIKELY(c->jit_icstep)) {
		// (Native code left a step to the interpreter: a fetch from a line not looked up.)
		c->jit_icstep = 0;
		noteInterp(c);
		return false;
	}
	struct Entry* en = lookupOrCompile(c, which, true);
	if (!en) {
		noteInterp(c);
		return false;
	}
	StatRuns++;
	if (WantStats) {
		// A native run that leaves the state as it was: no progress (a bug).
		const uint32_t pc0 = c->PC, id0 = c->Pipe_ID;
		const int32_t ts0 = c->timestamp;
		EnterStub(c, en->code);
		static unsigned same;
		if (c->PC == pc0 && c->Pipe_ID == id0 && c->timestamp == ts0) {
			if (++same > 1000) {
				fprintf(stderr, "no progress: cpu%u PC %08x Pipe_ID %08x Pipe_IF %08x ts %d other ts %d code %p\n", which, c->PC, c->Pipe_ID, c->Pipe_IF, c->timestamp, CPU[which ^ 1].timestamp, en->code);
				abort();
			}
		} else {
			same = 0;
		}
		return true;
	}
	EnterStub(c, en->code);
	return true;
}

#else

void sh2JitInit(const int32_t* next_event_ts)
{
	(void) next_event_ts;
	sh2JitOn = false;
}

void sh2JitEnable(bool on)
{
	(void) on;
}

bool sh2JitRun(struct Sh2* c, unsigned which)
{
	(void) c, (void) which;
	return false;
}

void sh2JitStats(uint64_t* blocks, uint64_t* runs, uint64_t* instrs)
{
	*blocks = *runs = *instrs = 0;
}

void sh2JitPrintStats(void)
{
}

void sh2JitCodeRange(uintptr_t* start, uintptr_t* blocks, uintptr_t* end)
{
	*start = *blocks = *end = 0;
}

#endif
