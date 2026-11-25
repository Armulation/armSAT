/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The SCSP's 68000: a C port of Mednafen 1.32.1's hw_cpu/m68k (m68k.h, m68k.cpp, m68k_instr.inc;
 * Copyright (C) 2015-2021 Mednafen Team, GPL-2.0-or-later). */
#ifndef M68K_H
#define M68K_H

#include <stdbool.h>
#include <stdint.h>

struct M68K;
typedef uint8_t (*M68KRmwCallback)(struct M68K*, uint8_t);

enum {
	XPENDING_MASK_INT = 0x0001,
	XPENDING_MASK_NMI = 0x0002,
	XPENDING_MASK_RESET = 0x0010,
	XPENDING_MASK_ADDRESS = 0x0020,
	XPENDING_MASK_BUS = 0x0040,
	XPENDING_MASK_STOPPED = 0x0100,       // via STOP
	XPENDING_MASK_ERRORHALTED = 0x0400,   // address/bus error during address/bus error handling
	XPENDING_MASK_DTACKHALTED = 0x0800,
	XPENDING_MASK_EXTHALTED = 0x1000,
	XPENDING_MASK__VALID = XPENDING_MASK_INT | XPENDING_MASK_NMI | XPENDING_MASK_RESET | XPENDING_MASK_ADDRESS | XPENDING_MASK_BUS | XPENDING_MASK_STOPPED | XPENDING_MASK_ERRORHALTED | XPENDING_MASK_DTACKHALTED | XPENDING_MASK_EXTHALTED,
};

struct M68K {
	union {
		uint32_t DA[16];
		struct {
			uint32_t D[8];
			uint32_t A[8];
		};
	};
	int32_t timestamp;
	uint32_t PC;
	uint8_t SRHB;
	uint8_t IPL;
	bool Flag_Z, Flag_N;
	bool Flag_X, Flag_C, Flag_V;
	uint32_t SP_Inactive;
	uint32_t XPending;
	// Not saved:
	bool Revision_E;
	// The bus; each call adds >= 4 to timestamp.
	uint16_t (*BusReadInstr)(uint32_t A);
	uint8_t (*BusRead8)(uint32_t A);
	uint16_t (*BusRead16)(uint32_t A);
	void (*BusWrite8)(uint32_t A, uint8_t V);
	void (*BusWrite16)(uint32_t A, uint16_t V);
	void (*BusRMW)(uint32_t A, M68KRmwCallback cb);
	unsigned (*BusIntAck)(uint8_t level);   // > 255: autovector
	void (*BusRESET)(bool state);           // Calling m68kReset(false) from it is allowed.
};

void m68kInit(struct M68K* z, bool rev_e);
void m68kRun(struct M68K* z, int32_t run_until_time);
void m68kStep(struct M68K* z);
void m68kReset(struct M68K* z, bool powering_up);
void m68kSetIPL(struct M68K* z, uint8_t ipl_new);
void m68kSetExtHalted(struct M68K* z, bool state);
// From the bus handlers, followed by a longjmp back above m68kRun()/m68kStep().
void m68kSignalDTACKHalted(struct M68K* z, uint32_t addr);
void m68kSignalAddressError(struct M68K* z, uint32_t addr, uint8_t type);

#endif
