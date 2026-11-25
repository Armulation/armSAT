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
enum { RC = 19, ROTHER = 20, RPAGE = 21, RTS = 22, RMEMP = 23, RMEM = 24, REVENT = 25, RFRT = 26, RMA = 27, REP = 28, RSNAP = 29 };

#define OFF(f) ((uint32_t) offsetof(struct Sh2, f))
#define OFF_R(n) (OFF(R) + 4 * (n))
#define OFF_WB(n) (OFF(WB_until) + 4 * (n))

#define CODE_SIZE (32u << 20)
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
static uint32_t* StubExit;
static uint32_t* StubDispatch;
static uint32_t* StubExitLazy[2];  // x9: the boundary's state writer
static uint32_t* StubExitMem[2];
static uint32_t* StubSwitch[2];    // x9: the state writer or 0, x30: where to go on
static uint32_t* StubResume;
static uint32_t* CodeBlocks;

static uint32_t* Code;
static uint32_t* CodeNext;
static const int32_t* NextEvent;
static const uint8_t* Decode;
static uint64_t StatBlocks, StatRuns, StatInstrs, StatFlushes, StatBytes;
enum { ST_INSTR, ST_X_OTHER, ST_X_EVENT, ST_X_FRT, ST_X_PIPE, ST_X_CHAIN, ST_X_END, ST__COUNT };
static uint64_t Stats[2][ST__COUNT];
static bool WantStats;

static void stubReload(struct A64* e)
{
	a64_ldr_w(e, RTS, RC, OFF(timestamp));
	a64_ldr_w(e, RMEM, RMEMP, 0);
	a64_ldr_x(e, 16, RC, OFF(jit_next_event));
	a64_ldr_w(e, REVENT, 16, 0);
	a64_ldr_w(e, RFRT, RC, OFF(FRT_WDT_NextTS));
	a64_ldr_w(e, RMA, RC, OFF(MA_until));
	a64_ldr_w(e, REP, RC, OFF(EPending));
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
	struct A64 a = { Code, Code + 4096, false };
	struct A64* e = &a;
	uint32_t* toExit[32];
	unsigned nExit = 0;
	uint32_t* toDispatch[2];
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
	a64_br(e, 1);

	// Exit: back to C (this CPU's state already written; the other's written by its jit_mat if it
	// is switched out), neither CPU resumable.
	StubExit = e->p;
	a64_ldr_x(e, 10, 20, OFF(jit_resume));
	uint32_t* noOther = a64_cbz_x(e, 10);
	a64_ldr_x(e, 11, 20, OFF(jit_mat));
	uint32_t* noMat = a64_cbz_x(e, 11);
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
	a64_ldr_x(e, 13, 12, offsetof(struct Entry, code));
	toExit[nExit++] = a64_cbz_x(e, 13);
	a64_br(e, 13);

	// Resume: a CPU's registers again after the other's turn, then on where it left (jit_back).
	StubResume = e->p;
	stubReload(e);
	a64_ldr_w(e, RSNAP, RC, OFF(jit_snap));
	a64_ldr_x(e, RPAGE, RC, OFF(jit_page));
	a64_ldr_x(e, 30, RC, OFF(jit_back));
	a64_br(e, 30);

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
		a64_str_w(e, RSNAP, RC, OFF(jit_snap));
		a64_str_x(e, RPAGE, RC, OFF(jit_page));
		a64_str_x(e, 9, RC, OFF(jit_mat));
		a64_str_x(e, 30, RC, OFF(jit_back));
		if (w == 1) {
			a64_ldr_x(e, 10, ROTHER, OFF(jit_resume));
			uint32_t* masterThere = a64_cbnz_x(e, 10);
			// Back to C: this slave's pipeline state written (x9 if lazy), not resumable.
			uint32_t* noMat = a64_cbz_x(e, 9);
			a64_mov_x(e, 0, RC);
			a64_mov_w(e, 1, RSNAP);
			a64_blr(e, 9);
			a64_patch(noMat, e->p);
			toExit[nExit++] = a64_b(e);
			a64_patch(masterThere, e->p);
		}
		a64_mov_x_imm(e, 10, (uintptr_t) StubResume);
		a64_str_x(e, 10, RC, OFF(jit_resume));
		a64_mov_x(e, 10, RC);
		a64_mov_x(e, RC, ROTHER);
		a64_mov_x(e, ROTHER, 10);
		a64_ldr_x(e, 10, RC, OFF(jit_resume));
		if (w == 0) {
			toDispatch[nDispatch++] = a64_cbz_x(e, 10);
		}
		a64_str_x(e, XZR, RC, OFF(jit_resume));
		a64_br(e, 10);
	}

	for (unsigned i = 0; i < nExit; i++) {
		a64_patch(toExit[i], StubExit);
	}
	for (unsigned i = 0; i < nDispatch; i++) {
		a64_patch(toDispatch[i], StubDispatch);
	}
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
		CPU[w].jit_mem_ts = &SH7095_mem_timestamp;
		CPU[w].jit_next_event = NextEvent;
	}
	// Off by default until it is faster than the interpreter (ARMSAT_JIT=1 turns it on).
	sh2JitOn = getenv("ARMSAT_JIT") && atoi(getenv("ARMSAT_JIT"));
	WantStats = getenv("ARMSAT_JITSTATS") != NULL;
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
	printf("code: %llu flushes, %llu bytes compiled, %.0f bytes per instruction\n", (unsigned long long) StatFlushes, (unsigned long long) StatBytes, StatInstrs ? (double) StatBytes / StatInstrs : 0.0);
}

void sh2JitEnable(bool on)
{
	sh2JitOn = on && Code;
}

void sh2JitCodeRange(uintptr_t* start, uintptr_t* blocks, uintptr_t* end)
{
	*start = (uintptr_t) Code;
	*blocks = (uintptr_t) CodeBlocks;
	*end = (uintptr_t) (Code + CODE_SIZE / 4);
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
};

// Out-of-line pieces emitted after the block's main path.
enum { TH_FMISS, TH_MAT, TH_EXITLAZY };

struct Thunk {
	unsigned kind;
	uint32_t* site;    // FMISS: the branch to it; MAT: the ADR of it; EXITLAZY: the first branch
	uint32_t* back;    // FMISS: where it goes on
	struct State st;
	unsigned mat;      // EXITLAZY: its state writer's thunk
	uint32_t* sites[4];
	unsigned nsites;
	uint32_t* adrs[4];
	unsigned nadrs;
};

struct Ctx {
	struct A64 e;
	uint64_t* stats;
	unsigned which;
	uint32_t pageAddr;  // the SH-2 address x21 points at
	uint32_t* fastEntry;
	uint32_t* thunkStart;
	struct Thunk thunks[BLOCK_MAX * 4 + 16];
	unsigned nthunks;
	uint32_t* memExits[BLOCK_MAX * 8 + 16];  // to the block's one ExitMem trampoline
	unsigned nmemExits;
};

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

static void memExit(struct Ctx* x, uint32_t* br)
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
	ld(x, RTS, OFF(timestamp));
	a64_ldr_w(&x->e, RMEM, RMEMP, 0);
	a64_ldr_x(&x->e, 16, RC, OFF(jit_next_event));
	a64_ldr_w(&x->e, REVENT, 16, 0);
	ld(x, RFRT, OFF(FRT_WDT_NextTS));
	ld(x, RMA, OFF(MA_until));
	ld(x, REP, OFF(EPending));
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

// PC and the pipeline of a lazy state into memory: of the CPU at base, the snapshot in snap.
static void writeStateAt(struct Ctx* x, const struct State* s, int base, int snap)
{
	struct A64* e = &x->e;
	imm(x, 9, s->pc);
	a64_str_w(e, 9, base, OFF(PC));
	a64_lsr_w_imm(e, 10, snap, 1);
	a64_lsl_w_imm(e, 10, 10, 1);
	imm(x, 9, s->pid);
	a64_orr_w(e, 9, 9, 10);
	a64_str_w(e, 9, base, OFF(Pipe_ID));
	uint32_t* skip = a64_tbnz(e, snap, 0);
	imm(x, 9, s->pif);
	a64_str_w(e, 9, base, OFF(Pipe_IF));
	a64_patch(skip, e->p);
}

static void writeState(struct Ctx* x, const struct State* s)
{
	writeStateAt(x, s, RC, RSNAP);
}

// A memory access through a helper (arguments in w1, w2): the registers written back, then reloaded.
static void callHelper(struct Ctx* x, const void* fn)
{
	writeBack(x);
	a64_mov_x(&x->e, 0, RC);
	a64_mov_x_imm(&x->e, 16, (uintptr_t) fn);
	a64_blr(&x->e, 16);
	a64_mov_w(&x->e, 17, 0);
	reloadRegs(x);
	a64_mov_w(&x->e, 0, 17);
}

// timestamp = max(timestamp, WB_until[r])
static void wbCheck(struct Ctx* x, unsigned r)
{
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
	if (!forceFill && (addr & 2)) {
		a64_movz_w(e, 9, 0x2000, 1);
		a64_sub_w(e, 9, RMA, 9);
		a64_cmp_w(e, RTS, 9);
	} else {
		a64_cmp_w(e, RTS, RMA);
	}
	a64_csel_w(e, RTS, RMA, RTS, A64_LT);
	a64_add_w_imm(e, RTS, RTS, 1);
}

// DoIDIF() inside the block: the snapshot of EPending, the fetch at addr checked against the
// compiled word (a different word: Pipe_IF written, x29 bit 0 set, the boundary leaves).
static void emitDoIDIF(struct Ctx* x, uint32_t addr, uint16_t want)
{
	struct A64* e = &x->e;
	a64_mov_w(e, RSNAP, REP);
	fetchTiming(x, addr, false);
	a64_ldrh_w(e, 15, RPAGE, addr - x->pageAddr);
	imm(x, 9, want);
	a64_cmp_w(e, 15, 9);
	struct Thunk* t = newThunk(x, TH_FMISS);
	t->site = a64_bcond(e, A64_NE);
	t->back = e->p;
}

// The run loop's work after this CPU's step (s: where the state is), then the checks of the next
// step: the timers, and for a lazy state the pipeline (x29).
static void emitLoopWork(struct Ctx* x, const struct State* s)
{
	struct A64* e = &x->e;
	struct Thunk* mat = NULL;
	struct Thunk* ex = NULL;
	if (s->lazy) {
		mat = newThunk(x, TH_MAT);
		mat->st = *s;
		ex = newThunk(x, TH_EXITLAZY);
		ex->st = *s;
		ex->mat = mat - x->thunks;
	}
	// The other CPU's turn.
	if (x->which == 0) {
		ld(x, 9, OFF(DMA_PenaltyKludgeAccum));
		uint32_t* none = a64_cbz_w(e, 9);
		a64_add_w(e, RTS, RTS, 9);
		st(x, WZR, OFF(DMA_PenaltyKludgeAccum));
		a64_patch(none, e->p);
	}
	a64_ldr_w(e, 10, ROTHER, OFF(timestamp));
	a64_cmp_w(e, RTS, 10);
	uint32_t* skip = a64_bcond(e, x->which == 0 ? A64_LE : A64_LT);
	stat(x, ST_X_OTHER);
	if (mat) {
		if (mat->nadrs < 4) {
			mat->adrs[mat->nadrs++] = a64_adr(e, 9);
		}
	} else {
		a64_mov_x(e, 9, XZR);
	}
	a64_patch(a64_bl(e), StubSwitch[x->which]);
	a64_patch(skip, e->p);
	if (x->which == 0) {
		a64_cmp_w(e, RMEM, RTS);
		a64_csel_w(e, RMEM, RMEM, RTS, A64_GT);
		a64_cmp_w(e, RMEM, REVENT);
		if (ex) {
			ex->sites[ex->nsites++] = a64_bcond(e, A64_GE);
		} else {
			memExit(x, a64_bcond(e, A64_GE));
		}
	}
	a64_cmp_w(e, RTS, RFRT);
	if (ex) {
		ex->sites[ex->nsites++] = a64_bcond(e, A64_GE);
		ex->sites[ex->nsites++] = a64_cbnz_w(e, RSNAP);
	} else {
		memExit(x, a64_bcond(e, A64_GE));
	}
}

// After the loop work at a memory state: on into the block for PC = pc when there is one, else exit.
static void emitChainOrExit(struct Ctx* x, uint32_t pc, unsigned what)
{
	struct A64* e = &x->e;
	stat(x, what);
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

static void emitThunks(struct Ctx* x)
{
	struct A64* e = &x->e;
	// The block's memory-state exits.
	uint32_t* memTramp = e->p;
	a64_patch(a64_b(e), StubExitMem[x->which]);
	for (unsigned i = 0; i < x->nmemExits; i++) {
		a64_patch(x->memExits[i], memTramp);
	}
	for (unsigned i = 0; i < x->nthunks; i++) {
		struct Thunk* t = &x->thunks[i];
		switch (t->kind) {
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
		case TH_EXITLAZY:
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
	a64_add_w_imm(&x->e, 9, RMA, 1);
	st(x, 9, OFF_WB(n));
}

// MemWriteN(ea in w1, value in w2)
static void emitWrite(struct Ctx* x, unsigned size)
{
	callHelper(x, size == 1 ? (const void*) sh2JitWrite8 : size == 2 ? (const void*) sh2JitWrite16 : (const void*) sh2JitWrite32);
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

// Within the block's page (x21 + a small offset, the same fast-map granule).
static bool inPage(const struct Ctx* x, uint32_t A)
{
	return (A >> SH7095_EXT_MAP_GRAN_BITS) == (x->pageAddr >> SH7095_EXT_MAP_GRAN_BITS) && A - x->pageAddr < 4000 && compilableAddr(A);
}

static void* compile(struct Sh2* c, unsigned which, void** fast)
{
	if (CodeNext + 16384 > Code + CODE_SIZE / 4) {
		StatFlushes++;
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

	static struct Ctx x;
	memset(&x, 0, sizeof(x));
	x.which = which;
	x.stats = Stats[which];
	x.pageAddr = A0;
	x.e.p = CodeNext;
	x.e.end = Code + CODE_SIZE / 4;
	uint32_t* const start = CodeNext;
	struct A64* e = &x.e;

	// Full entry: the registers from memory; fast entry: only x21.
	reloadRegs(&x);
	x.fastEntry = e->p;
	setPage(&x);

	unsigned count = 0;
	uint32_t A = A0;
	for (;;) {
		const uint16_t w = wordAt(A);
		const uint16_t w1 = wordAt(A + 2);
		const uint16_t w2 = wordAt(A + 4);
		const unsigned op = Decode[w];
		bool ok = isSimpleOp(op) || op == OP_MOV_W_PCREL_REG || op == OP_MOV_L_PCREL_REG;
		if (op == OP_BF || op == OP_BT) {
			const uint32_t target = (A + 4) + ((uint32_t) (int8_t) w << 1);
			ok = compilableAddr(target) && compilableAddr(target + 2);
		} else if (op == OP_BRA) {
			const uint32_t target = (A + 4) + ((uint32_t) ((int32_t) ((uint32_t) w << 20) >> 20) << 1);
			ok = compilableAddr(target) && compilableAddr(target + 2) && isSimpleOp(Decode[w1]);
		}
		// The state before this instruction (lazy).
		const struct State before = { true, A + 4, w | ((uint32_t) op << 24), w1 };
		if (count && (!ok || !inPage(&x, A + 4) || count >= BLOCK_MAX)) {
			// Block end: the state written, the loop's work, then on into the next block if any.
			stat(&x, ST_X_END);
			emitLoopWork(&x, &before);
			writeState(&x, &before);
			emitChainOrExit(&x, A + 4, ST__COUNT);
			break;
		}
		if (count) {
			emitLoopWork(&x, &before);
		}
		if (!ok || !inPage(&x, A + 4)) {
			break;
		}
		stat(&x, ST_INSTR);
		if (op == OP_BRA) {
			const uint32_t target = (A + 4) + ((uint32_t) ((int32_t) ((uint32_t) w << 20) >> 20) << 1);
			const unsigned slotOp = Decode[w1];
			// UCDelayBranch(): the slot instruction (Pipe_IF) to Pipe_ID marked as a slot, the fetch
			// at the target. From here the state is in memory.
			const uintptr_t host = SH7095_FastMap[target >> SH7095_EXT_MAP_GRAN_BITS] + target;
			imm(&x, 9, w1 | ((uint32_t) (slotOp | 0x80) << 24));
			st(&x, 9, OFF(Pipe_ID));
			a64_add_w_imm(e, RTS, RTS, 1);
			fetchTiming(&x, target, true);
			a64_mov_x_imm(e, 16, host);
			a64_ldrh_w(e, 15, 16, 0);
			st(&x, 15, OFF(Pipe_IF));
			imm(&x, 9, target + 2);
			st(&x, 9, OFF(PC));
			count++;
			const struct State mem = { false, 0, 0, 0 };
			emitLoopWork(&x, &mem);
			// The slot instruction: DoIDIF from the target's words.
			stat(&x, ST_INSTR);
			ld(&x, 10, OFF(Pipe_IF));
			a64_mov_x_imm(e, 16, (uintptr_t) Decode);
			a64_ldrb_w_reg(e, 11, 16, 10);
			a64_lsl_w_imm(e, 11, 11, 24);
			a64_orr_w(e, 10, 10, 11);
			a64_orr_w(e, 10, 10, REP);
			st(&x, 10, OFF(Pipe_ID));
			fetchTiming(&x, target + 2, false);
			a64_mov_x_imm(e, 16, host);
			a64_ldrh_w(e, 15, 16, 2);
			st(&x, 15, OFF(Pipe_IF));
			emitSimpleBody(&x, slotOp, w1);
			imm(&x, 9, target + 4);
			st(&x, 9, OFF(PC));
			count++;
			emitLoopWork(&x, &mem);
			emitChainOrExit(&x, target + 4, ST_X_CHAIN);
			break;
		}
		emitDoIDIF(&x, A + 4, w2);
		if (op == OP_BF || op == OP_BT) {
			const uint32_t target = (A + 4) + ((uint32_t) (int8_t) w << 1);
			ld(&x, 10, OFF(SR));
			uint32_t* notTaken = op == OP_BF ? a64_tbnz(e, 10, 0) : a64_tbz(e, 10, 0);
			{
				// Branch(): the fetch at the target, PC on, DoIDIF at target + 2; the state into memory.
				const uintptr_t host = SH7095_FastMap[target >> SH7095_EXT_MAP_GRAN_BITS] + target;
				fetchTiming(&x, target, true);
				a64_mov_x_imm(e, 16, host);
				a64_ldrh_w(e, 10, 16, 0);
				a64_mov_x_imm(e, 17, (uintptr_t) Decode);
				a64_ldrb_w_reg(e, 11, 17, 10);
				a64_lsl_w_imm(e, 11, 11, 24);
				a64_orr_w(e, 10, 10, 11);
				a64_orr_w(e, 10, 10, REP);
				st(&x, 10, OFF(Pipe_ID));
				fetchTiming(&x, target + 2, false);
				a64_ldrh_w(e, 15, 16, 2);
				st(&x, 15, OFF(Pipe_IF));
				imm(&x, 9, target + 4);
				st(&x, 9, OFF(PC));
				const struct State mem = { false, 0, 0, 0 };
				emitLoopWork(&x, &mem);
				emitChainOrExit(&x, target + 4, ST_X_CHAIN);
			}
			a64_patch(notTaken, e->p);
		} else if (op == OP_MOV_W_PCREL_REG) {
			imm(&x, 1, (A + 4) + ((w & 0xFF) << 1));
			callHelper(&x, (const void*) sh2JitRead16I);
			a64_sxth_w(e, 0, 0);
			st(&x, 0, OFF_R((w >> 8) & 0xF));
			a64_add_w_imm(e, 9, RMA, 1);
			st(&x, 9, OFF_WB((w >> 8) & 0xF));
		} else if (op == OP_MOV_L_PCREL_REG) {
			imm(&x, 1, ((A + 4) & ~3u) + ((w & 0xFF) << 2));
			callHelper(&x, (const void*) sh2JitRead32I);
			st(&x, 0, OFF_R((w >> 8) & 0xF));
			a64_add_w_imm(e, 9, RMA, 1);
			st(&x, 9, OFF_WB((w >> 8) & 0xF));
		} else {
			emitSimpleBody(&x, op, w);
		}
		count++;
		A += 2;
	}
	if (!count) {
		return NULL;
	}
	if (e->p[-1] != 0xD61F0220) {
		// Every way through ends in the chain's BR x17; anything else is a mistake here.
		return NULL;
	}
	x.thunkStart = e->p;
	emitThunks(&x);
	if (e->full) {
		return NULL;
	}
	__builtin___clear_cache((char*) start, (char*) e->p);
	StatBytes += (uintptr_t) e->p - (uintptr_t) start;
	// ARMSAT_JITDUMP=file: the 200th block compiled, raw, with its SH-2 address in a comment line.
	if (StatBlocks == 200 && getenv("ARMSAT_JITDUMP")) {
		FILE* f = fopen(getenv("ARMSAT_JITDUMP"), "wb");
		if (f) {
			fwrite(start, 1, (uintptr_t) e->p - (uintptr_t) start, f);
			fclose(f);
			printf("dumped block at %08x (%u instructions, main path %u bytes)\n", A0, count, (unsigned) ((uintptr_t) x.thunkStart - (uintptr_t) start));
		}
	}
	CodeNext = e->p;
	StatBlocks++;
	StatInstrs += count;
	*fast = x.fastEntry;
	return start;
}

bool sh2JitRun(struct Sh2* c, unsigned which)
{
	struct Entry* en = &Table[which][TABLE_INDEX(c->PC)];
	if (LIKELY(en->code && en->pc == c->PC && en->pipe_id == c->Pipe_ID && en->pipe_if == c->Pipe_IF)) {
		if (UNLIKELY(c->timestamp >= c->FRT_WDT_NextTS)) {
			return false;
		}
		StatRuns++;
		EnterStub(c, en->code);
		return true;
	}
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
		en->fast = NULL;
	}
	if (!en->tried && ++en->seen >= 2) {
		en->tried = true;
		void* fast = NULL;
		en->code = compile(c, which, &fast);
		en->fast = en->code ? fast : NULL;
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

void sh2JitCodeRange(uintptr_t* start, uintptr_t* blocks, uintptr_t* end)
{
	*start = *blocks = *end = 0;
}

#endif
