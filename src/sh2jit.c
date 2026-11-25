/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The SH-2 recompiler for AArch64. A block is compiled for one CPU's state at a step boundary (PC,
 * Pipe_ID, Pipe_IF) and does, instruction by instruction, what the interpreter (sh2_ops.inc) does,
 * and between instructions what the run loop does (sh2RunSlice: the DMA timing kludge, the slave
 * catching up, the bus time, the next event), so the results are the interpreter's. It leaves the
 * moment the interpreter's next step would differ from the compiled one: the other CPU's turn, an
 * event due, the timers due, a pending exception or interrupt (Pipe_ID's exception bits), or code
 * that changed (each fetched word is compared with the compiled one). The CPU's state stays in
 * memory; reads and writes go through the interpreter's own MemRead/MemWrite.
 *
 * Supported so far: moves, loads and stores through registers, PC-relative loads, the common ALU,
 * compare and shift instructions, BF/BT, and BRA with an ALU or load/store instruction in its delay
 * slot. Anything else ends the block and runs in the interpreter. */
#include "sh2jit.h"

#include <stdio.h>
#include <stdlib.h>

bool sh2JitOn;

#if defined(__aarch64__)

#include <sys/mman.h>

#include "a64emit.h"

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
	OP_SHAR_REG = 0x5b, OP_SHLL_REG = 0x5c, OP_SHLR_REG = 0x5d, OP_SHLL2_REG = 0x5e, OP_SHLR2_REG = 0x5f,
	OP_SHLL8_REG = 0x60, OP_SHLR8_REG = 0x61, OP_SHLL16_REG = 0x62, OP_SHLR16_REG = 0x63,
	OP_BF = 0x64, OP_BT = 0x66, OP_BRA = 0x68, OP_CLRT = 0x6f, OP_NOP = 0x75, OP_SETT = 0x77,
};

// Registers: x19 the CPU running, x20 the other CPU, x21 the bus time, x22 the next event's time,
// x23 the fast map, x24 the decode table. w9-w15, x0-x3, x16, x17 and x30 are scratch.
//
// Both CPUs run in native code together: when the master's turn ends (the run loop's slave
// catch-up) it saves where it goes on (jit_resume) and jumps to where the slave left off, and back;
// a CPU with no native code at its state sends both back to C (the Exit stub), the run loop carrying
// on from the same point.
enum { RC = 19, ROTHER = 20, RMEM = 21, REVENT = 22, RFMAP = 23, RDEC = 24 };

#define OFF_R(n) (OFF(R) + 4 * (n))
#define OFF_WB(n) (OFF(WB_until) + 4 * (n))

#define CODE_SIZE (32u << 20)
#define BLOCK_MAX 48

struct Entry {
	uint32_t pc, pipe_id, pipe_if;
	uint16_t seen;
	bool tried;
	uint8_t pad;
	void* code;
	uint64_t pad2;
};
_Static_assert(sizeof(struct Entry) == 32, "Entry size");

#define TABLE_BITS 18
static struct Entry Table[2][1u << TABLE_BITS];
// The stubs (made once at the start of the code buffer).
static void (*EnterStub)(struct Sh2* c, void* code);
static uint32_t* StubExit;
static uint32_t* StubDispatch;
static uint32_t* StubSwitchToSlave;
static uint32_t* StubYieldToMaster;
static uint32_t* CodeBlocks;  // where blocks start
#define TABLE_INDEX(pc) ((((pc) >> 1) ^ ((pc) >> 17) ^ ((pc) >> 25)) & ((1u << TABLE_BITS) - 1))


static uint32_t* Code;
static uint32_t* CodeNext;
static const int32_t* NextEvent;
static const uint8_t* Decode;
static uint64_t StatBlocks, StatRuns, StatInstrs;
// With ARMSAT_JITSTATS: instructions run natively, and exits by reason.
enum { ST_INSTR, ST_X_OTHER, ST_X_EVENT, ST_X_FRT, ST_X_PIPEID, ST_X_PIPEIF, ST_X_BRANCH, ST_X_END, ST__COUNT };
static uint64_t Stats[2][ST__COUNT];
static bool WantStats;

#define OFF(f) ((uint32_t) offsetof(struct Sh2, f))

static void makeStubs(void)
{
	struct A64 a = { Code, Code + 4096, false };
	struct A64* e = &a;
	uint32_t* fix[16];
	unsigned nfix = 0;

	// EnterStub(c, code)
	EnterStub = (void (*)(struct Sh2*, void*)) (void*) e->p;
	a64_stp_x_pre(e, 29, 30, SP, -96);
	a64_stp_x(e, 19, 20, SP, 16);
	a64_stp_x(e, 21, 22, SP, 32);
	a64_stp_x(e, 23, 24, SP, 48);
	a64_stp_x(e, 25, 26, SP, 64);
	a64_mov_x(e, 19, 0);
	a64_mov_x_imm(e, 20, (uintptr_t) &CPU[0]);
	a64_mov_x_imm(e, 10, (uintptr_t) &CPU[1]);
	a64_cmp_x(e, 19, 20);
	a64_csel_x(e, 20, 10, 20, A64_EQ);
	a64_mov_x_imm(e, 21, (uintptr_t) &SH7095_mem_timestamp);
	a64_mov_x_imm(e, 22, (uintptr_t) NextEvent);
	a64_mov_x_imm(e, 23, (uintptr_t) SH7095_FastMap);
	a64_mov_x_imm(e, 24, (uintptr_t) Decode);
	a64_br(e, 1);

	// Exit: back to C, neither CPU resumable.
	StubExit = e->p;
	a64_str_x(e, XZR, 19, OFF(jit_resume));
	a64_str_x(e, XZR, 20, OFF(jit_resume));
	a64_ldp_x(e, 19, 20, SP, 16);
	a64_ldp_x(e, 21, 22, SP, 32);
	a64_ldp_x(e, 23, 24, SP, 48);
	a64_ldp_x(e, 25, 26, SP, 64);
	a64_ldp_x_post(e, 29, 30, SP, 96);
	a64_ret(e);

	// Dispatch: into the block for x19's state, else Exit.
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
	fix[nfix++] = a64_bcond(e, A64_NE);
	a64_ldr_w(e, 13, 12, offsetof(struct Entry, pipe_id));
	a64_ldr_w(e, 14, 19, OFF(Pipe_ID));
	a64_cmp_w(e, 13, 14);
	fix[nfix++] = a64_bcond(e, A64_NE);
	a64_ldr_w(e, 13, 12, offsetof(struct Entry, pipe_if));
	a64_ldr_w(e, 14, 19, OFF(Pipe_IF));
	a64_cmp_w(e, 13, 14);
	fix[nfix++] = a64_bcond(e, A64_NE);
	a64_ldr_w(e, 13, 19, OFF(timestamp));
	a64_ldr_w(e, 14, 19, OFF(FRT_WDT_NextTS));
	a64_cmp_w(e, 13, 14);
	fix[nfix++] = a64_bcond(e, A64_GE);
	a64_ldr_x(e, 13, 12, offsetof(struct Entry, code));
	fix[nfix++] = a64_cbz_x(e, 13);
	a64_br(e, 13);

	// SwitchToSlave (x30: where the master goes on)
	StubSwitchToSlave = e->p;
	a64_str_x(e, 30, 19, OFF(jit_resume));
	a64_mov_x(e, 10, 19);
	a64_mov_x(e, 19, 20);
	a64_mov_x(e, 20, 10);
	a64_ldr_x(e, 10, 19, OFF(jit_resume));
	uint32_t* toDispatch = a64_cbz_x(e, 10);
	a64_str_x(e, XZR, 19, OFF(jit_resume));
	a64_br(e, 10);

	// YieldToMaster (x30: where the slave goes on)
	StubYieldToMaster = e->p;
	a64_ldr_x(e, 10, 20, OFF(jit_resume));
	fix[nfix++] = a64_cbz_x(e, 10);
	a64_str_x(e, 30, 19, OFF(jit_resume));
	a64_mov_x(e, 11, 19);
	a64_mov_x(e, 19, 20);
	a64_mov_x(e, 20, 11);
	a64_str_x(e, XZR, 19, OFF(jit_resume));
	a64_br(e, 10);

	for (unsigned i = 0; i < nfix; i++) {
		a64_patch(fix[i], StubExit);
	}
	a64_patch(toDispatch, StubDispatch);
	CodeBlocks = e->p;
	__builtin___clear_cache((char*) Code, (char*) e->p);
}

void sh2JitInit(const int32_t* next_event_ts)
{
	NextEvent = next_event_ts;
	Decode = sh2DecodeTab();
	if (!Code) {
		void* p = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) {
			sh2JitOn = false;
			return;
		}
		Code = p;
	}
	makeStubs();
	CodeNext = CodeBlocks;
	memset(Table, 0, sizeof(Table));
	for (unsigned w = 0; w < 2; w++) {
		CPU[w].jit_table = Table[w];
		CPU[w].jit_resume = NULL;
	}
	// Off by default until it is faster than the interpreter (ARMSAT_JIT=1 turns it on).
	sh2JitOn = getenv("ARMSAT_JIT") && atoi(getenv("ARMSAT_JIT"));
	WantStats = getenv("ARMSAT_JITSTATS") != NULL;
}

void sh2JitPrintStats(void)
{
	static const char* const names[ST__COUNT] = { "instructions", "exit other CPU", "exit event", "exit timers", "exit Pipe_ID", "exit Pipe_IF", "exit branch", "exit block end" };
	for (unsigned w = 0; w < 2; w++) {
		printf("%s:", w ? "slave" : "master");
		for (unsigned i = 0; i < ST__COUNT; i++) {
			printf(" %s %llu", names[i], (unsigned long long) Stats[w][i]);
		}
		printf("\n");
	}
}

void sh2JitEnable(bool on)
{
	sh2JitOn = on && Code;
}

void sh2JitStats(uint64_t* blocks, uint64_t* runs, uint64_t* instrs)
{
	*blocks = StatBlocks;
	*runs = StatRuns;
	*instrs = StatInstrs;
}

// ---- Emission helpers

struct Call {
	uint32_t* at;
	uint32_t* target;
};

struct Ctx {
	struct A64 e;
	uint64_t* stats;
	unsigned which;
	uint32_t* exits[BLOCK_MAX * 8];
	unsigned nexits;
	struct Call calls[BLOCK_MAX * 2 + 4];
	unsigned ncalls;
};

static void stat(struct Ctx* x, unsigned what)
{
	if (!WantStats) {
		return;
	}
	a64_mov_x_imm(&x->e, 16, (uintptr_t) &x->stats[what]);
	a64_ldr_x(&x->e, 17, 16, 0);
	a64_add_x_imm(&x->e, 17, 17, 1);
	a64_str_x(&x->e, 17, 16, 0);
}

// A conditional exit through a counting stub when counting.
static void exitIfCounted(struct Ctx* x, int cond, unsigned what);

static void exitIf(struct Ctx* x, uint32_t* br)
{
	if (x->nexits < sizeof(x->exits) / sizeof(x->exits[0])) {
		x->exits[x->nexits++] = br;
	} else {
		x->e.full = true;
	}
}

static void ld(struct Ctx* x, int rt, uint32_t off) { a64_ldr_w(&x->e, rt, RC, off); }
static void st(struct Ctx* x, int rt, uint32_t off) { a64_str_w(&x->e, rt, RC, off); }
static void imm(struct Ctx* x, int rd, uint32_t v) { a64_mov_w_imm(&x->e, rd, v); }

static void callHelper(struct Ctx* x, const void* fn)
{
	a64_mov_x(&x->e, 0, RC);
	a64_mov_x_imm(&x->e, 16, (uint64_t) (uintptr_t) fn);
	a64_blr(&x->e, 16);
}

// timestamp = max(timestamp, WB_until[r])
static void wbCheck(struct Ctx* x, unsigned r)
{
	ld(x, 9, OFF(timestamp));
	ld(x, 10, OFF_WB(r));
	a64_cmp_w(&x->e, 9, 10);
	a64_csel_w(&x->e, 9, 10, 9, A64_LT);
	st(x, 9, OFF(timestamp));
}

// Pipe_IF = the halfword at addr (through the fast map), w15 gets it.
static void fetchWord(struct Ctx* x, uint32_t addr)
{
	imm(x, 14, addr >> 16);
	a64_ldr_x_reg_lsl3(&x->e, 13, RFMAP, 14);
	imm(x, 14, addr);
	a64_ldrh_w_reg(&x->e, 15, 13, 14);
	st(x, 15, OFF(Pipe_IF));
}

// FetchIF(): the fetch at PC = addr; forceFill: FetchIF_ForceIBufferFill().
static void emitFetchIF(struct Ctx* x, uint32_t addr, bool forceFill)
{
	ld(x, 9, OFF(timestamp));
	ld(x, 11, OFF(MA_until));
	if (!forceFill && (addr & 2)) {
		imm(x, 12, 0x20000000);
		a64_sub_w(&x->e, 12, 11, 12);
		a64_cmp_w(&x->e, 9, 12);
	} else {
		a64_cmp_w(&x->e, 9, 11);
	}
	a64_csel_w(&x->e, 9, 11, 9, A64_LT);
	a64_add_w_imm(&x->e, 9, 9, 1);
	st(x, 9, OFF(timestamp));
	fetchWord(x, addr);
}

// DoID(false) with the decoded word known: Pipe_ID = word | op << 24 | EPending.
static void emitDoIDConst(struct Ctx* x, uint16_t word)
{
	ld(x, 9, OFF(EPending));
	imm(x, 10, word | ((uint32_t) Decode[word] << 24));
	a64_orr_w(&x->e, 10, 10, 9);
	st(x, 10, OFF(Pipe_ID));
}

// DoID(false) from the current Pipe_IF (decoded at run time).
static void emitDoIDDynamic(struct Ctx* x)
{
	ld(x, 10, OFF(Pipe_IF));
	a64_ldrb_w_reg(&x->e, 11, RDEC, 10);
	a64_lsl_w_imm(&x->e, 11, 11, 24);
	a64_orr_w(&x->e, 10, 10, 11);
	ld(x, 9, OFF(EPending));
	a64_orr_w(&x->e, 10, 10, 9);
	st(x, 10, OFF(Pipe_ID));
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

// The run loop's work after this CPU's step, then whether the next step is the compiled one: if not,
// leave (with the state as the interpreter would have it).
static void emitLoopWork(struct Ctx* x)
{
	struct A64* e = &x->e;
	if (x->which == 0) {
		ld(x, 9, OFF(timestamp));
		ld(x, 10, OFF(DMA_PenaltyKludgeAccum));
		a64_add_w(e, 9, 9, 10);
		st(x, 9, OFF(timestamp));
		st(x, WZR, OFF(DMA_PenaltyKludgeAccum));
		a64_ldr_w(e, 11, ROTHER, OFF(timestamp));
		a64_cmp_w(e, 9, 11);
		{
			// The slave's turn (the run loop's catch-up): on to it, back here when it has caught up.
			uint32_t* skip = a64_bcond(e, A64_LE);
			stat(x, ST_X_OTHER);
			x->calls[x->ncalls++] = (struct Call) { a64_bl(e), StubSwitchToSlave };
			ld(x, 9, OFF(timestamp));
			a64_patch(skip, e->p);
		}
		a64_ldr_w(e, 12, RMEM, 0);
		a64_cmp_w(e, 12, 9);
		a64_csel_w(e, 12, 12, 9, A64_GT);
		a64_str_w(e, 12, RMEM, 0);
		a64_ldr_w(e, 13, REVENT, 0);
		a64_cmp_w(e, 12, 13);
		exitIfCounted(x, A64_GE, ST_X_EVENT);
	} else {
		ld(x, 9, OFF(timestamp));
		a64_ldr_w(e, 11, ROTHER, OFF(timestamp));
		a64_cmp_w(e, 9, 11);
		{
			// Caught up: back to the master (or to C), on from here next time.
			uint32_t* skip = a64_bcond(e, A64_LT);
			stat(x, ST_X_OTHER);
			x->calls[x->ncalls++] = (struct Call) { a64_bl(e), StubYieldToMaster };
			ld(x, 9, OFF(timestamp));
			a64_patch(skip, e->p);
		}
	}
	ld(x, 14, OFF(FRT_WDT_NextTS));
	a64_cmp_w(e, 9, 14);
	exitIfCounted(x, A64_GE, ST_X_FRT);
}

static void emitBoundary(struct Ctx* x, uint32_t nextPipeID, uint32_t nextPipeIF)
{
	struct A64* e = &x->e;
	emitLoopWork(x);
	ld(x, 10, OFF(Pipe_ID));
	imm(x, 11, nextPipeID);
	a64_cmp_w(e, 10, 11);
	exitIfCounted(x, A64_NE, ST_X_PIPEID);
	ld(x, 10, OFF(Pipe_IF));
	imm(x, 11, nextPipeIF);
	a64_cmp_w(e, 10, 11);
	exitIfCounted(x, A64_NE, ST_X_PIPEIF);
}

static void exitIfCounted(struct Ctx* x, int cond, unsigned what)
{
	if (!WantStats) {
		exitIf(x, a64_bcond(&x->e, cond));
		return;
	}
	uint32_t* skip = a64_bcond(&x->e, cond ^ 1);
	stat(x, what);
	exitIf(x, a64_b(&x->e));
	a64_patch(skip, x->e.p);
}

// The run loop's work, then on into the block compiled for the state at PC = pc when there is one.
static void emitChain(struct Ctx* x, uint32_t pc)
{
	struct A64* e = &x->e;
	emitLoopWork(x);
	a64_mov_x_imm(e, 16, (uintptr_t) &Table[x->which][TABLE_INDEX(pc)]);
	a64_ldr_w(e, 10, 16, offsetof(struct Entry, pc));
	imm(x, 11, pc);
	a64_cmp_w(e, 10, 11);
	exitIf(x, a64_bcond(e, A64_NE));
	a64_ldr_w(e, 10, 16, offsetof(struct Entry, pipe_id));
	ld(x, 11, OFF(Pipe_ID));
	a64_cmp_w(e, 10, 11);
	exitIf(x, a64_bcond(e, A64_NE));
	a64_ldr_w(e, 10, 16, offsetof(struct Entry, pipe_if));
	ld(x, 11, OFF(Pipe_IF));
	a64_cmp_w(e, 10, 11);
	exitIf(x, a64_bcond(e, A64_NE));
	a64_ldr_x(e, 17, 16, offsetof(struct Entry, code));
	exitIf(x, a64_cbz_x(e, 17));
	a64_br(e, 17);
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
		return true;
	}
	return false;
}

// WB_READx(n, ea in w1)
static void emitWbRead(struct Ctx* x, unsigned n, unsigned size)
{
	callHelper(x, size == 1 ? (const void*) sh2JitRead8 : size == 2 ? (const void*) sh2JitRead16 : (const void*) sh2JitRead32);
	if (size == 1) {
		a64_sxtb_w(&x->e, 0, 0);
	} else if (size == 2) {
		a64_sxth_w(&x->e, 0, 0);
	}
	st(x, 0, OFF_R(n));
	ld(x, 9, OFF(MA_until));
	a64_add_w_imm(&x->e, 9, 9, 1);
	st(x, 9, OFF_WB(n));
}

// MemWriteN(ea in w1, value in w2)
static void emitWrite(struct Ctx* x, unsigned size)
{
	callHelper(x, size == 1 ? (const void*) sh2JitWrite8 : size == 2 ? (const void*) sh2JitWrite16 : (const void*) sh2JitWrite32);
}

// The body of a simple op (after its DoIDIF), with the instruction word w.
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
	}
}

static uint16_t wordAt(uint32_t A)
{
	return *(const uint16_t*) (SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS] + A);
}

// Code where the fast map is plain memory: the BIOS and work RAM, cached or cache-through.
static bool compilableAddr(uint32_t A)
{
	if ((A >> 29) > 1) {
		return false;
	}
	A &= 0x07FFFFFF;
	return A < 0x00080000 || (A >= 0x00200000 && A < 0x00300000) || (A >= 0x06000000 && A < 0x06100000);
}

static void* compile(struct Sh2* c, unsigned which)
{
	if (CodeNext + 8192 > Code + CODE_SIZE / 4) {
		// Full: start over.
		CodeNext = CodeBlocks;
		memset(Table, 0, sizeof(Table));
	}
	const uint32_t A0 = c->PC - 4;
	if (!compilableAddr(A0) || (c->Pipe_ID >> 16) != (uint32_t) Decode[(uint16_t) c->Pipe_ID] << 8 || Decode[(uint16_t) c->Pipe_ID] >= 0x80) {
		return NULL;
	}
	if ((uint16_t) c->Pipe_IF != c->Pipe_IF || wordAt(A0 + 2) != c->Pipe_IF || wordAt(A0) != (uint16_t) c->Pipe_ID) {
		return NULL;
	}

	struct Ctx x;
	memset(&x, 0, sizeof(x));
	x.which = which;
	x.stats = Stats[which];
	x.e.p = CodeNext;
	x.e.end = Code + CODE_SIZE / 4;
	uint32_t* const start = CodeNext;
	struct A64* e = &x.e;


	unsigned count = 0;
	uint32_t A = A0;
	for (;;) {
		const uint16_t w = wordAt(A);
		const uint16_t w1 = wordAt(A + 2);
		const unsigned op = Decode[w];
		if (count && !isSimpleOp(op) && op != OP_BF && op != OP_BT && op != OP_BRA && op != OP_MOV_W_PCREL_REG && op != OP_MOV_L_PCREL_REG) {
			break;
		}
		if (count) {
			emitBoundary(&x, w | ((uint32_t) op << 24), w1);
		}
		stat(&x, ST_INSTR);
		if (isSimpleOp(op) || op == OP_MOV_W_PCREL_REG || op == OP_MOV_L_PCREL_REG) {
			emitDoIDConst(&x, w1);
			emitFetchIF(&x, A + 4, false);
			if (op == OP_MOV_W_PCREL_REG) {
				imm(&x, 1, (A + 4) + ((w & 0xFF) << 1));
				callHelper(&x, (const void*) sh2JitRead16I);
				a64_sxth_w(e, 0, 0);
				st(&x, 0, OFF_R((w >> 8) & 0xF));
				ld(&x, 9, OFF(MA_until));
				a64_add_w_imm(e, 9, 9, 1);
				st(&x, 9, OFF_WB((w >> 8) & 0xF));
			} else if (op == OP_MOV_L_PCREL_REG) {
				imm(&x, 1, ((A + 4) & ~3u) + ((w & 0xFF) << 2));
				callHelper(&x, (const void*) sh2JitRead32I);
				st(&x, 0, OFF_R((w >> 8) & 0xF));
				ld(&x, 9, OFF(MA_until));
				a64_add_w_imm(e, 9, 9, 1);
				st(&x, 9, OFF_WB((w >> 8) & 0xF));
			} else {
				emitSimpleBody(&x, op, w);
			}
			imm(&x, 10, A + 6);
			st(&x, 10, OFF(PC));
			count++;
			A += 2;
			if (count >= BLOCK_MAX || !compilableAddr(A + 4)) {
				break;
			}
			continue;
		}
		if (op == OP_BF || op == OP_BT) {
			const uint32_t target = (A + 4) + ((uint32_t) (int8_t) w << 1);
			if (!compilableAddr(target) || !compilableAddr(target + 2)) {
				break;
			}
			emitDoIDConst(&x, w1);
			emitFetchIF(&x, A + 4, false);
			ld(&x, 10, OFF(SR));
			uint32_t* notTaken = op == OP_BF ? a64_tbnz(e, 10, 0) : a64_tbz(e, 10, 0);
			// Branch(): the fetch at the target, then DoIDIF at target + 2.
			emitFetchIF(&x, target, true);
			emitDoIDDynamic(&x);
			emitFetchIF(&x, target + 2, false);
			imm(&x, 10, target + 4);
			st(&x, 10, OFF(PC));
			stat(&x, ST_X_BRANCH);
			emitChain(&x, target + 4);
			a64_patch(notTaken, e->p);
			imm(&x, 10, A + 6);
			st(&x, 10, OFF(PC));
			count++;
			A += 2;
			if (count >= BLOCK_MAX || !compilableAddr(A + 4)) {
				break;
			}
			continue;
		}
		if (op == OP_BRA) {
			const uint32_t target = (A + 4) + ((uint32_t) ((int32_t) ((uint32_t) w << 20) >> 20) << 1);
			const unsigned slotOp = Decode[w1];
			if (!compilableAddr(target) || !compilableAddr(target + 2) || !isSimpleOp(slotOp)) {
				break;
			}
			// UCDelayBranch(): the slot instruction (Pipe_IF) to Pipe_ID marked as a slot, the fetch
			// at the target.
			imm(&x, 10, w1 | ((uint32_t) (slotOp | 0x80) << 24));
			st(&x, 10, OFF(Pipe_ID));
			ld(&x, 9, OFF(timestamp));
			a64_add_w_imm(e, 9, 9, 1);
			st(&x, 9, OFF(timestamp));
			emitFetchIF(&x, target, true);
			imm(&x, 10, target + 2);
			st(&x, 10, OFF(PC));
			count++;
			// The slot instruction's step (no Pipe check: Pipe_ID is the one just set, Pipe_IF the
			// target's word as fetched).
			emitLoopWork(&x);
			emitDoIDDynamic(&x);
			emitFetchIF(&x, target + 2, false);
			stat(&x, ST_INSTR);
			emitSimpleBody(&x, slotOp, w1);
			imm(&x, 10, target + 4);
			st(&x, 10, OFF(PC));
			count++;
			break;
		}
		break;
	}
	if (!count) {
		return NULL;
	}

	stat(&x, ST_X_END);
	// Every exit lands here, then goes on through the Exit stub.
	uint32_t* const epilogue = e->p;
	x.calls[x.ncalls++] = (struct Call) { a64_b(e), StubExit };
	if (e->full) {
		CodeNext = CodeBlocks;
		memset(Table, 0, sizeof(Table));
		return NULL;
	}
	for (unsigned i = 0; i < x.nexits; i++) {
		a64_patch(x.exits[i], epilogue);
	}
	for (unsigned i = 0; i < x.ncalls; i++) {
		a64_patch(x.calls[i].at, x.calls[i].target);
	}
	__builtin___clear_cache((char*) start, (char*) e->p);
	CodeNext = e->p;
	StatBlocks++;
	StatInstrs += count;
	return start;
}

bool sh2JitRun(struct Sh2* c, unsigned which)
{
	struct Entry* en = &Table[which][((c->PC >> 1) ^ (c->PC >> 17) ^ (c->PC >> 25)) & ((1u << TABLE_BITS) - 1)];
	if (LIKELY(en->code && en->pc == c->PC && en->pipe_id == c->Pipe_ID && en->pipe_if == c->Pipe_IF)) {
		if (UNLIKELY(c->timestamp >= c->FRT_WDT_NextTS)) {
			return false;
		}
		StatRuns++;
		EnterStub(c, en->code);
		return true;
	}
	// Only a normal step (no exception bits, not a delay slot) can start a block.
	if ((c->Pipe_ID & 0x80FF0000) != 0) {
		return false;
	}
	if (en->pc != c->PC || en->pipe_id != c->Pipe_ID || en->pipe_if != c->Pipe_IF) {
		en->pc = c->PC;
		en->pipe_id = c->Pipe_ID;
		en->pipe_if = c->Pipe_IF;
		en->seen = 0;
		en->tried = false;
		en->code = NULL;
	}
	// Compiled the second time the same state comes up (once-only code stays interpreted).
	if (!en->tried && ++en->seen >= 2) {
		en->tried = true;
		en->code = compile(c, which);
	}
	return false;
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

#endif
