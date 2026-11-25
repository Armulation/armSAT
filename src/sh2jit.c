/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The SH-2 recompiler for AArch64, subroutine-threaded. A block, compiled for one CPU's state at a
 * step boundary (PC and Pipe_ID), is a list of calls: for each instruction, the interpreter's own
 * step for that op (sh2Handlers, the interpreter specialised to the op), then the run loop's work
 * between steps (sh2RunSlice: the DMA timing kludge, the slave catching up, the bus time, the next
 * event) and a check that the next step's Pipe_ID is the compiled one (no exception or interrupt
 * pending, the code unchanged). Everything stays in memory, so the results are the interpreter's;
 * the gain is no op dispatch through a switch, no decoding, and about 20 bytes of code per
 * instruction (the handlers are shared and stay in the caches). The slave's catch-up runs from the
 * master's boundary as the run loop runs it, its own blocks nested. */
#include "sh2jit.h"

#include <stdio.h>
#include <stdlib.h>

bool sh2JitOn;

#if defined(__aarch64__)

#include <sys/mman.h>

#include "a64emit.h"

enum {
	OP_ILLEGAL = 0x00, OP_BF = 0x64, OP_BF_S = 0x65, OP_BT = 0x66, OP_BT_S = 0x67, OP_BRA = 0x68, OP_BRAF_REG = 0x69,
	OP_BSR = 0x6a, OP_BSRF_REG = 0x6b, OP_JMP_REGINDIR = 0x6c, OP_JSR_REGINDIR = 0x6d, OP_RTS = 0x6e, OP_RTE = 0x76,
	OP_SLEEP = 0x78, OP_TRAPA = 0x7d,
};

// Registers in blocks: x19 the CPU, x20 the other CPU. The handlers are C (x0 the CPU).
enum { RC = 19, ROTHER = 20 };

#define OFF(f) ((uint32_t) offsetof(struct Sh2, f))
#define CODE_SIZE (64u << 20)
#define BLOCK_MAX 64

struct Entry {
	uint32_t pc, pipe_id;
	uint16_t seen;
	bool tried;
	uint8_t pad;
	uint32_t pad2;
	void* code;
	void* pad3;
};
_Static_assert(sizeof(struct Entry) == 32, "Entry size");

#define TABLE_BITS 16
static struct Entry Table[2][1u << TABLE_BITS];
#define TABLE_INDEX(pc) ((((pc) >> 1) ^ ((pc) >> 17) ^ ((pc) >> 25)) & ((1u << TABLE_BITS) - 1))

static void (*EnterStub)(struct Sh2* c, void* code);
static uint32_t* StubExit;
static uint32_t* StubDispatch;
static uint32_t* StubBoundary[2];    // w9: the next Pipe_ID expected
static uint32_t* StubBoundaryNC[2];  // the loop's work only
static uint32_t* Veneer[128];        // to sh2Handlers[op] (out of a BL's reach)
static uint32_t* CodeBlocks;

static uint32_t* Code;
static uint32_t* CodeNext;
static const uint8_t* Decode;
static unsigned Depth;  // native runs in progress (the slave's nest in the master's)
static uint64_t StatBlocks, StatRuns, StatInstrs, StatFlushes, StatBytes;
static uint16_t Threshold = 2;

// The run loop's slave catch-up, from the master's boundary.
static void SlaveCatchUp(void)
{
	while (LIKELY(CPU[0].timestamp > CPU[1].timestamp)) {
		if (!sh2JitRun(&CPU[1], 1)) {
			sh2StepCpu(&CPU[1]);
		}
	}
}

static void makeStubs(void)
{
	struct A64 a = { Code, Code + 16384, false };
	struct A64* e = &a;
	uint32_t* toExit[32];
	unsigned nExit = 0;

	// EnterStub(c, code)
	EnterStub = (void (*)(struct Sh2*, void*)) (void*) e->p;
	a64_stp_x_pre(e, 29, 30, SP, -32);
	a64_stp_x(e, 19, 20, SP, 16);
	a64_mov_x(e, RC, 0);
	a64_mov_x_imm(e, ROTHER, (uintptr_t) &CPU[0]);
	a64_mov_x_imm(e, 10, (uintptr_t) &CPU[1]);
	a64_cmp_x(e, RC, ROTHER);
	a64_csel_x(e, ROTHER, 10, ROTHER, A64_EQ);
	a64_br(e, 1);

	// Exit: back to C (the state is in memory).
	StubExit = e->p;
	a64_ldp_x(e, 19, 20, SP, 16);
	a64_ldp_x_post(e, 29, 30, SP, 32);
	a64_ret(e);

	// Dispatch: into the block for x19's state, else Exit.
	StubDispatch = e->p;
	a64_ldr_w(e, 10, RC, OFF(PC));
	a64_lsr_w_imm(e, 11, 10, 1);
	a64_lsr_w_imm(e, 12, 10, 17);
	a64_eor_w(e, 11, 11, 12);
	a64_lsr_w_imm(e, 12, 10, 25);
	a64_eor_w(e, 11, 11, 12);
	a64_ubfm_w(e, 11, 11, 0, TABLE_BITS - 1);
	a64_ldr_x(e, 12, RC, OFF(jit_table));
	a64_add_x_lsl(e, 12, 12, 11, 5);
	a64_ldr_w(e, 13, 12, offsetof(struct Entry, pc));
	a64_cmp_w(e, 13, 10);
	toExit[nExit++] = a64_bcond(e, A64_NE);
	a64_ldr_w(e, 13, 12, offsetof(struct Entry, pipe_id));
	a64_ldr_w(e, 14, RC, OFF(Pipe_ID));
	a64_cmp_w(e, 13, 14);
	toExit[nExit++] = a64_bcond(e, A64_NE);
	a64_ldr_x(e, 13, 12, offsetof(struct Entry, code));
	toExit[nExit++] = a64_cbz_x(e, 13);
	a64_br(e, 13);

	// Boundary (master): ts += the DMA kludge; the slave's catch-up; the bus time; the next event;
	// (checked) Pipe_ID the one expected. Back (x30) or out.
	for (unsigned check = 0; check < 2; check++) {
		uint32_t* const start = e->p;
		a64_ldr_w(e, 10, RC, OFF(timestamp));
		a64_ldr_w(e, 11, RC, OFF(DMA_PenaltyKludgeAccum));
		uint32_t* none = a64_cbz_w(e, 11);
		a64_add_w(e, 10, 10, 11);
		a64_str_w(e, 10, RC, OFF(timestamp));
		a64_str_w(e, WZR, RC, OFF(DMA_PenaltyKludgeAccum));
		a64_patch(none, e->p);
		a64_ldr_w(e, 12, ROTHER, OFF(timestamp));
		a64_cmp_w(e, 10, 12);
		uint32_t* ahead = a64_bcond(e, A64_LE);
		a64_stp_x_pre(e, 9, 30, SP, -16);
		a64_mov_x_imm(e, 16, (uintptr_t) SlaveCatchUp);
		a64_blr(e, 16);
		a64_ldp_x_post(e, 9, 30, SP, 16);
		a64_ldr_w(e, 10, RC, OFF(timestamp));
		a64_patch(ahead, e->p);
		a64_ldr_x(e, 16, RC, OFF(jit_mem_ts));
		a64_ldr_w(e, 13, 16, 0);
		a64_cmp_w(e, 13, 10);
		a64_csel_w(e, 13, 13, 10, A64_GT);
		a64_str_w(e, 13, 16, 0);
		a64_ldr_x(e, 16, RC, OFF(jit_next_event));
		a64_ldr_w(e, 14, 16, 0);
		a64_cmp_w(e, 13, 14);
		toExit[nExit++] = a64_bcond(e, A64_GE);
		if (check) {
			a64_ldr_w(e, 11, RC, OFF(Pipe_ID));
			a64_cmp_w(e, 11, 9);
			toExit[nExit++] = a64_bcond(e, A64_NE);
		}
		a64_ret(e);
		if (check) {
			StubBoundary[0] = start;
		} else {
			StubBoundaryNC[0] = start;
		}
	}
	// Boundary (slave): caught up with the master: back to its boundary (out of the nested run).
	for (unsigned check = 0; check < 2; check++) {
		uint32_t* const start = e->p;
		a64_ldr_w(e, 10, RC, OFF(timestamp));
		a64_ldr_w(e, 12, ROTHER, OFF(timestamp));
		a64_cmp_w(e, 10, 12);
		toExit[nExit++] = a64_bcond(e, A64_GE);
		if (check) {
			a64_ldr_w(e, 11, RC, OFF(Pipe_ID));
			a64_cmp_w(e, 11, 9);
			toExit[nExit++] = a64_bcond(e, A64_NE);
		}
		a64_ret(e);
		if (check) {
			StubBoundary[1] = start;
		} else {
			StubBoundaryNC[1] = start;
		}
	}

	// Veneers to the handlers: LDR x16, [pc + 8]; BR x16; the address.
	for (unsigned k = 0; k < 128; k++) {
		Veneer[k] = e->p;
		a64(e, 0x58000050);  // ldr x16, #8
		a64_br(e, 16);
		const uint64_t h = (uintptr_t) sh2Handlers[k];
		a64(e, (uint32_t) h);
		a64(e, (uint32_t) (h >> 32));
	}

	for (unsigned i = 0; i < nExit; i++) {
		a64_patch(toExit[i], StubExit);
	}
	CodeBlocks = e->p;
	__builtin___clear_cache((char*) Code, (char*) e->p);
}

void sh2JitInit(const int32_t* next_event_ts)
{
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
		CPU[w].jit_mem_ts = &SH7095_mem_timestamp;
		CPU[w].jit_next_event = next_event_ts;
	}
	// Off by default until it is faster than the interpreter (ARMSAT_JIT=1 turns it on).
	sh2JitOn = getenv("ARMSAT_JIT") && atoi(getenv("ARMSAT_JIT"));
	if (getenv("ARMSAT_JITHOT")) {
		Threshold = atoi(getenv("ARMSAT_JITHOT"));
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

void sh2JitPrintStats(void)
{
	printf("code: %llu flushes, %llu bytes compiled, %.0f bytes per instruction\n", (unsigned long long) StatFlushes, (unsigned long long) StatBytes, StatInstrs ? (double) StatBytes / StatInstrs : 0.0);
}

void sh2JitCodeRange(uintptr_t* start, uintptr_t* blocks, uintptr_t* end)
{
	*start = (uintptr_t) Code;
	*blocks = (uintptr_t) CodeBlocks;
	*end = (uintptr_t) (Code + CODE_SIZE / 4);
}

// ---- Compiling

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

static bool isDelayedUC(unsigned op)
{
	return op == OP_BRA || op == OP_BSR || op == OP_BRAF_REG || op == OP_BSRF_REG || op == OP_JMP_REGINDIR || op == OP_JSR_REGINDIR || op == OP_RTS || op == OP_RTE;
}

static bool isBranch(unsigned op)
{
	return isDelayedUC(op) || op == OP_BF || op == OP_BT || op == OP_BF_S || op == OP_BT_S;
}

// Ops a block can run: everything but the pseudo-ops and the ones that end in an exception.
static bool isRunnable(unsigned op)
{
	return op != OP_ILLEGAL && op < 0x7E && op != OP_SLEEP && op != OP_TRAPA;
}

static uint32_t pipeID(uint16_t w, bool slot)
{
	return w | ((uint32_t) (Decode[w] | (slot ? 0x80 : 0)) << 24);
}

static void callOp(struct A64* e, unsigned op)
{
	a64_mov_x(e, 0, RC);
	a64_patch(a64_bl(e), Veneer[op & 0x7F]);
}

static void boundary(struct A64* e, unsigned which, bool check, uint32_t next)
{
	if (check) {
		a64_movz_w(e, 9, next & 0xFFFF, 0);
		a64_movk_w(e, 9, next >> 16, 1);
	}
	a64_patch(a64_bl(e), check ? StubBoundary[which] : StubBoundaryNC[which]);
}

static void toDispatch(struct A64* e)
{
	a64_patch(a64_b(e), StubDispatch);
}

// The slot instruction after a delayed branch (Pipe_ID: its word marked as a slot), then on.
static void slotAndOn(struct A64* e, unsigned which, uint16_t slot)
{
	callOp(e, Decode[slot]);
	boundary(e, which, false, 0);
	toDispatch(e);
}

static bool slotOk(unsigned op1)
{
	return op1 < 0x80 && isRunnable(op1) && !isBranch(op1);
}

static void* compile(struct Sh2* c, unsigned which)
{
	const uint32_t A0 = c->PC - 4;
	const unsigned op0 = c->Pipe_ID >> 24;
	if (!compilableAddr(A0) || (c->Pipe_ID & 0x00FF0000) || op0 >= 0x80 || !isRunnable(op0) || wordAt(A0) != (uint16_t) c->Pipe_ID) {
		return NULL;
	}
	if (CodeNext + 4096 > Code + CODE_SIZE / 4) {
		if (Depth) {
			return NULL;  // native code is running: not now
		}
		StatFlushes++;
		CodeNext = CodeBlocks;
		memset(Table, 0, sizeof(Table));
	}
	struct A64 ea = { CodeNext, Code + CODE_SIZE / 4, false };
	struct A64* e = &ea;
	uint32_t* const start = e->p;
	unsigned count = 0;
	uint32_t A = A0;
	for (;;) {
		const uint16_t w = wordAt(A);
		const uint16_t w1 = wordAt(A + 2);
		const unsigned op = Decode[w];
		const unsigned op1 = Decode[w1];
		callOp(e, op);
		count++;
		if (op == OP_BF || op == OP_BT || op == OP_BF_S || op == OP_BT_S) {
			// Not taken: on with the next instruction (also the slot of BF/S, BT/S, as an ordinary
			// one); taken: (BF/S, BT/S) its slot, then on; else the block for the target.
			boundary(e, which, false, 0);
			a64_ldr_w(e, 10, RC, OFF(Pipe_ID));
			if ((op == OP_BF_S || op == OP_BT_S) && slotOk(op1)) {
				a64_movz_w(e, 11, pipeID(w1, true) & 0xFFFF, 0);
				a64_movk_w(e, 11, pipeID(w1, true) >> 16, 1);
				a64_cmp_w(e, 10, 11);
				uint32_t* notSlot = a64_bcond(e, A64_NE);
				slotAndOn(e, which, w1);
				a64_patch(notSlot, e->p);
			}
			a64_movz_w(e, 11, pipeID(w1, false) & 0xFFFF, 0);
			a64_movk_w(e, 11, pipeID(w1, false) >> 16, 1);
			a64_cmp_w(e, 10, 11);
			uint32_t* fall = a64_bcond(e, A64_EQ);
			toDispatch(e);
			a64_patch(fall, e->p);
		} else if (isDelayedUC(op)) {
			if (slotOk(op1)) {
				boundary(e, which, true, pipeID(w1, true));
				slotAndOn(e, which, w1);
			} else {
				boundary(e, which, false, 0);
				toDispatch(e);
			}
			break;
		} else {
			// Sequential: the next instruction if it's the one expected and can be compiled here.
			if (count >= BLOCK_MAX || !compilableAddr(A + 2) || op1 >= 0x80 || !isRunnable(op1)) {
				boundary(e, which, false, 0);
				toDispatch(e);
				break;
			}
			boundary(e, which, true, pipeID(w1, false));
		}
		A += 2;
		if (count >= BLOCK_MAX || !compilableAddr(A) || !isRunnable(Decode[wordAt(A)])) {
			// (After a not-taken conditional branch.)
			toDispatch(e);
			break;
		}
	}
	if (e->full) {
		return NULL;
	}
	__builtin___clear_cache((char*) start, (char*) e->p);
	StatBytes += (uintptr_t) e->p - (uintptr_t) start;
	CodeNext = e->p;
	StatBlocks++;
	StatInstrs += count;
	return start;
}

// The entry with native code for this CPU's state, compiled the Threshold-th time the state comes
// up.
static struct Entry* lookupOrCompile(struct Sh2* c, unsigned which)
{
	if (c->Pipe_ID & 0x80FF0000) {
		return NULL;
	}
	struct Entry* en = &Table[which][TABLE_INDEX(c->PC)];
	if (LIKELY(en->code && en->pc == c->PC && en->pipe_id == c->Pipe_ID)) {
		return en;
	}
	if (en->pc != c->PC || en->pipe_id != c->Pipe_ID) {
		en->pc = c->PC;
		en->pipe_id = c->Pipe_ID;
		en->seen = 0;
		en->tried = false;
		en->code = NULL;
	}
	if (!en->tried && ++en->seen >= Threshold) {
		en->tried = true;
		en->code = compile(c, which);
		return en->code ? en : NULL;
	}
	return NULL;
}

bool sh2JitRun(struct Sh2* c, unsigned which)
{
	struct Entry* en = lookupOrCompile(c, which);
	if (!en) {
		return false;
	}
	StatRuns++;
	Depth++;
	EnterStub(c, en->code);
	Depth--;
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
