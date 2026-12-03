/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The SCU DSP's state, shared by its interpreter (scu.c) and its recompiler (scudsp_jit.c). */
#ifndef SCUDSP_H
#define SCUDSP_H

#include <stdbool.h>
#include <stdint.h>

union DSPR48 {
	struct {
		uint32_t L;
		uint16_t H;
		uint16_t dummy;
	};
	uint64_t T;  // The upper 16 bits may be garbage.
};

struct ScuDsp {
	int32_t LastTS;
	int32_t CycleCounter;
	int32_t T0_Until;
	int32_t State;
	// The next instruction (upper 32 bits) and whether it runs looped (bit 0).
	uint64_t NextInstr;
	uint8_t PC;
	uint8_t RA;
	bool FlagZ;
	bool FlagS;
	bool FlagV;
	bool FlagC;
	bool FlagEnd;
	uint8_t TOP;
	uint16_t LOP;  // 12 bits
	union DSPR48 AC;
	union DSPR48 P;
	union {
		uint8_t CT[4];  // 6 bits each
		uint32_t CT32;
	};
	uint32_t RX;
	uint32_t RY;
	uint32_t RAO;
	uint32_t WAO;
	uint32_t DataRAM[4][64];
	uint64_t ProgRAM[256];
	uint32_t PRAMDMABuf[256];
	uint32_t PRAMDMABufCount;
};

extern int dspJitOn;  // 0 off, 1 on, 2 each run checked against the interpreter
void dspJitInit(void);
void dspJitFlush(void);
// Runs compiled code from the instruction at PC - 1 while cycles are left; false if there is none.
bool dspJitRun(struct ScuDsp* d);

#endif
