/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A recompiler for the SCU DSP with the interpreter's results: the shared front end (each
 * architecture's backend in scudsp_jit/<arch>/backend.c compiles). A block starts where the
 * instruction at PC - 1 is the one about to run, not looped, and runs to a jump, BTM or MVI to the PC
 * (with its delay slot), or up to an instruction it leaves to the interpreter (DMA, END/ENDI, LPS).
 * Every instruction takes two cycles, and the block leaves where the interpreter's loop would stop.
 * Program RAM changes throw all blocks away. */
#include <stdlib.h>
#include <string.h>

#include "scudsp_jit-internal.h"

int dspJitOn;

#if DSPJIT_NATIVE

void* Block[256];
uint8_t NoComp[256];
const struct ScuDsp* Prog;
static bool Ready;

bool simple(uint32_t instr)
{
	const unsigned top = instr >> 28;
	return top < 8 || (top < 0xC && ((instr >> 26) & 0xF) != 0xC);
}

void dspJitFlush(void)
{
	if (!Ready) {
		return;
	}
	memset(Block, 0, sizeof(Block));
	memset(NoComp, 0, sizeof(NoComp));
	backendDspReset();
}

void dspJitInit(void)
{
	const char* env = getenv("ARQ_SAT_DSPJIT");
	dspJitOn = env ? atoi(env) : 1;
	if (!dspJitOn) {
		return;
	}
	if (!Ready) {
		Ready = backendDspInit();
		if (!Ready) {
			dspJitOn = 0;
			return;
		}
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
		c = backendDspCompile(a);
		if (!c && backendDspFull()) {
			dspJitFlush();
			c = backendDspCompile(a);
		}
		if (!c) {
			NoComp[a] = 1;
			return false;
		}
		Block[a] = c;
	}
	backendDspEnter(d, c);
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
