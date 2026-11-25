/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A C port of Mednafen 1.32.1's 68000 (hw_cpu/m68k/m68k.cpp):
 *
 *   Mednafen - Multi-system Emulator
 *   Copyright (C) 2015-2021 Mednafen Team
 *
 *   This program is free software; you can redistribute it and/or modify it under the terms of the
 *   GNU General Public License as published by the Free Software Foundation; either version 2 of the
 *   License, or (at your option) any later version.
 *
 * Mednafen's HAM<T, mode> addressing-mode templates are a struct here whose size and mode are set from
 * constants in each opcode's case, so the always-inline functions below specialize the same way.
 * Mednafen's TODOs: prefetch; flags on divide by zero; CHK; predec/postinc order for the same address
 * register; MOVEM; NMI handling. */
#include "m68k.h"

typedef int8_t int8;
typedef int16_t int16;
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;

#include <assert.h>
#include <string.h>

#define INLINE inline __attribute__((always_inline))
#define NO_INLINE __attribute__((noinline))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)

enum AddressMode {
	DATA_REG_DIR,
	ADDR_REG_DIR,
	ADDR_REG_INDIR,
	ADDR_REG_INDIR_POST,
	ADDR_REG_INDIR_PRE,
	ADDR_REG_INDIR_DISP,
	ADDR_REG_INDIR_INDX,
	ABS_SHORT,
	ABS_LONG,
	PC_DISP,
	PC_INDEX,
	IMMEDIATE,
};

enum {
	VECNUM_RESET_SSP = 0,
	VECNUM_RESET_PC = 1,
	VECNUM_BUS_ERROR = 2,
	VECNUM_ADDRESS_ERROR = 3,
	VECNUM_ILLEGAL = 4,
	VECNUM_ZERO_DIVIDE = 5,
	VECNUM_CHK = 6,
	VECNUM_TRAPV = 7,
	VECNUM_PRIVILEGE = 8,
	VECNUM_TRACE = 9,
	VECNUM_LINEA = 10,
	VECNUM_LINEF = 11,
	VECNUM_UNINI_INT = 15,
	VECNUM_SPURIOUS_INT = 24,
	VECNUM_INT_BASE = 24,
	VECNUM_TRAP_BASE = 32,
};

enum {
	EXCEPTION_RESET = 0,
	EXCEPTION_BUS_ERROR,
	EXCEPTION_ADDRESS_ERROR,
	EXCEPTION_ILLEGAL,
	EXCEPTION_ZERO_DIVIDE,
	EXCEPTION_CHK,
	EXCEPTION_TRAPV,
	EXCEPTION_PRIVILEGE,
	EXCEPTION_TRACE,
	EXCEPTION_INT,
	EXCEPTION_TRAP,
};

static void Dummy_BusRESET(bool state)
{
	(void) state;
}

void m68kSignalDTACKHalted(struct M68K* z, uint32_t addr)
{
	(void) addr;
	z->XPending |= XPENDING_MASK_DTACKHALTED;
}

void m68kSignalAddressError(struct M68K* z, uint32_t addr, uint8_t type)
{
	(void) addr, (void) type;
	if (z->XPending & (XPENDING_MASK_ADDRESS | XPENDING_MASK_BUS | XPENDING_MASK_RESET)) {
		z->XPending |= XPENDING_MASK_ERRORHALTED;
	}
	z->XPending |= XPENDING_MASK_ADDRESS;
}

static INLINE void RecalcInt(struct M68K* z)
{
	z->XPending &= ~XPENDING_MASK_INT;
	if (z->IPL > (z->SRHB & 0x7)) {
		z->XPending |= XPENDING_MASK_INT;
	}
}

void m68kSetIPL(struct M68K* z, uint8_t ipl_new)
{
	if (z->IPL < 0x7 && ipl_new == 0x7) {
		z->XPending |= XPENDING_MASK_NMI;
	} else if (ipl_new < 0x7) {
		z->XPending &= ~XPENDING_MASK_NMI;
	}
	z->IPL = ipl_new;
	RecalcInt(z);
}

void m68kSetExtHalted(struct M68K* z, bool state)
{
	z->XPending &= ~XPENDING_MASK_EXTHALTED;
	if (state) {
		z->XPending |= XPENDING_MASK_EXTHALTED;
	}
}

// ---- Sizes (Mednafen's T: 1, 2 or 4 bytes; 0 for std::tuple<>, no data)

static INLINE uint32_t szmask(unsigned sz)
{
	return sz == 1 ? 0xFF : sz == 2 ? 0xFFFF : 0xFFFFFFFF;
}

static INLINE uint32_t sext(unsigned sz, uint32_t v)
{
	return sz == 1 ? (uint32_t) (int8_t) v : sz == 2 ? (uint32_t) (int16_t) v : v;
}

static INLINE uint32_t Read(struct M68K* z, unsigned sz, uint32_t addr)
{
	if (sz == 4) {
		uint32_t ret;
		ret = (uint32_t) z->BusRead16(addr) << 16;
		ret |= z->BusRead16(addr + 2);
		return ret;
	} else if (sz == 2) {
		return z->BusRead16(addr);
	}
	return z->BusRead8(addr);
}

static INLINE uint16_t ReadOp(struct M68K* z)
{
	uint16_t ret = z->BusReadInstr(z->PC);
	z->PC += 2;
	return ret;
}

static INLINE void Write(struct M68K* z, unsigned sz, uint32_t addr, const uint32_t val, bool long_dec)
{
	if (sz == 4) {
		if (long_dec) {
			z->BusWrite16(addr + 2, val);
			z->BusWrite16(addr, val >> 16);
		} else {
			z->BusWrite16(addr, val >> 16);
			z->BusWrite16(addr + 2, val);
		}
	} else if (sz == 2) {
		z->BusWrite16(addr, val);
	} else {
		z->BusWrite8(addr, val);
	}
}

static INLINE void Push(struct M68K* z, unsigned sz, const uint32_t value)
{
	z->A[7] -= sz;
	Write(z, sz, z->A[7], value, true);
}

static INLINE uint32_t Pull(struct M68K* z, unsigned sz)
{
	uint32_t ret = Read(z, sz, z->A[7]);
	z->A[7] += sz;
	return ret;
}

// ---- Addressing modes. MOVE byte and word: a 2-cycle penalty for a source predecrement only; 2
// cycles for (d8, An, Xn) as source or destination; 2 cycles for (d8, PC, Xn) as destination. HAMs
// are made source first, then destination.

struct HAM {
	uint32_t ea;
	uint32_t ext;
	unsigned reg;
	bool have_ea;
	unsigned sz;
	int am;
};

static INLINE struct HAM hamMake0(struct M68K* z, unsigned sz, int am)
{
	struct HAM h = { 0, 0, 0, false, sz, am };
	switch (am) {
	case PC_DISP:  // (d16, PC)
	case PC_INDEX:  // PC with index
		h.ea = z->PC;
		h.ext = ReadOp(z);
		break;
	case ABS_SHORT:  // (xxxx).W
		h.ext = ReadOp(z);
		break;
	case ABS_LONG:  // (xxxx).L
		h.ext = (uint32_t) ReadOp(z) << 16;
		h.ext |= ReadOp(z);
		break;
	case IMMEDIATE:
		if (sz == 4) {
			h.ext = (uint32_t) ReadOp(z) << 16;
			h.ext |= ReadOp(z);
		} else {
			h.ext = ReadOp(z);
		}
		break;
	}
	return h;
}

static INLINE struct HAM hamMake1(struct M68K* z, unsigned sz, int am, uint32_t arg)
{
	struct HAM h = { 0, 0, arg, false, sz, am };
	switch (am) {
	case ADDR_REG_INDIR_DISP:  // (d16, An)
	case ADDR_REG_INDIR_INDX:  // (d8, An, Xn)
		h.ext = ReadOp(z);
		break;
	case IMMEDIATE:  // quick
		h.ext = arg;
		break;
	}
	return h;
}

static INLINE void hamCalcEA(struct M68K* z, struct HAM* h, const int predec_penalty)
{
	if (h->have_ea) {
		return;
	}
	h->have_ea = true;
	switch (h->am) {
	default:
		break;
	case ADDR_REG_INDIR:
		h->ea = z->A[h->reg];
		break;
	case ADDR_REG_INDIR_POST:
		h->ea = z->A[h->reg];
		z->A[h->reg] += (h->sz == 1 && h->reg == 0x7) ? 2 : h->sz;
		break;
	case ADDR_REG_INDIR_PRE:
		z->timestamp += predec_penalty;
		z->A[h->reg] -= (h->sz == 1 && h->reg == 0x7) ? 2 : h->sz;
		h->ea = z->A[h->reg];
		break;
	case ADDR_REG_INDIR_DISP:
		h->ea = z->A[h->reg] + (int16_t) h->ext;
		break;
	case ADDR_REG_INDIR_INDX:
		z->timestamp += 2;
		h->ea = z->A[h->reg] + (int8_t) h->ext + ((h->ext & 0x800) ? z->DA[h->ext >> 12] : (uint32_t) (int16_t) z->DA[h->ext >> 12]);
		break;
	case ABS_SHORT:
		h->ea = (int16_t) h->ext;
		break;
	case ABS_LONG:
		h->ea = h->ext;
		break;
	case PC_DISP:
		h->ea = h->ea + (int16_t) h->ext;
		break;
	case PC_INDEX:
		z->timestamp += 2;
		h->ea = h->ea + (int8_t) h->ext + ((h->ext & 0x800) ? z->DA[h->ext >> 12] : (uint32_t) (int16_t) z->DA[h->ext >> 12]);
		break;
	}
}

// Mednafen TODO: the pre-decrement 32-bit -> 2x 16-bit write order.
static INLINE void hamWrite(struct M68K* z, struct HAM* h, uint32_t val, const int predec_penalty)
{
	const uint32_t m = szmask(h->sz);
	switch (h->am) {
	case ADDR_REG_DIR:
		z->A[h->reg] = val;
		break;
	case DATA_REG_DIR:
		z->D[h->reg] = (z->D[h->reg] & ~m) | (val & m);
		break;
	case ADDR_REG_INDIR:
	case ADDR_REG_INDIR_POST:
	case ADDR_REG_INDIR_PRE:
	case ADDR_REG_INDIR_DISP:
	case ADDR_REG_INDIR_INDX:
	case ABS_SHORT:
	case ABS_LONG:
		hamCalcEA(z, h, predec_penalty);
		Write(z, h->sz, h->ea, val & m, h->am == ADDR_REG_INDIR_PRE);
		break;
	}
}

static INLINE uint32_t hamRead(struct M68K* z, struct HAM* h, const int predec_penalty)
{
	const uint32_t m = szmask(h->sz);
	switch (h->am) {
	case DATA_REG_DIR:
		return z->D[h->reg] & m;
	case ADDR_REG_DIR:
		return z->A[h->reg] & m;
	case IMMEDIATE:
		return h->ext & m;
	default:
		hamCalcEA(z, h, predec_penalty);
		return Read(z, h->sz, h->ea);
	}
}

#define READ(h) hamRead(z, (h), 2)
#define WRITE(h, v) hamWrite(z, (h), (v), 2)

static INLINE void hamRmw(struct M68K* z, struct HAM* h, M68KRmwCallback cb)
{
	switch (h->am) {
	case DATA_REG_DIR: {
		uint8_t tmp = cb(z, z->D[h->reg]);
		z->D[h->reg] = (z->D[h->reg] & ~0xFFu) | tmp;
		break;
	}
	default:
		hamCalcEA(z, h, 2);
		z->BusRMW(h->ea, cb);
		break;
	}
}

static INLINE void hamJump(struct M68K* z, struct HAM* h)
{
	hamCalcEA(z, h, 0);
	z->PC = h->ea;
}

static INLINE uint32_t hamGetEA(struct M68K* z, struct HAM* h)
{
	hamCalcEA(z, h, 0);
	return h->ea;
}

// ---- Flags and status

static INLINE void SetCX(struct M68K* z, bool val)
{
	z->Flag_C = val;
	z->Flag_X = val;
}

// Z_OnlyClear for ADDX, SUBX, NEGX, ABCD, SBCD, NBCD.
static INLINE void CalcZN(struct M68K* z, unsigned sz, const uint32_t v, bool Z_OnlyClear)
{
	const uint32_t val = v & szmask(sz);
	if (Z_OnlyClear) {
		if (val != 0) {
			z->Flag_Z = false;
		}
	} else {
		z->Flag_Z = (val == 0);
	}
	z->Flag_N = (val >> (sz * 8 - 1)) & 1;
}

static INLINE uint8_t GetCCR(struct M68K* z)
{
	return (z->Flag_C << 0) | (z->Flag_V << 1) | (z->Flag_Z << 2) | (z->Flag_N << 3) | (z->Flag_X << 4);
}

static INLINE void SetCCR(struct M68K* z, uint8_t val)
{
	z->Flag_C = (val >> 0) & 1;
	z->Flag_V = (val >> 1) & 1;
	z->Flag_Z = (val >> 2) & 1;
	z->Flag_N = (val >> 3) & 1;
	z->Flag_X = (val >> 4) & 1;
}

static INLINE uint16_t GetSR(struct M68K* z)
{
	return GetCCR(z) | (z->SRHB << 8);
}

static INLINE void SetSR(struct M68K* z, uint16_t val)
{
	const uint8_t new_srhb = (val >> 8) & 0xA7;
	SetCCR(z, val);
	if ((z->SRHB ^ new_srhb) & 0x20) {
		// Supervisor mode change
		uint32_t t = z->A[7];
		z->A[7] = z->SP_Inactive;
		z->SP_Inactive = t;
	}
	z->SRHB = new_srhb;
	RecalcInt(z);
}

static INLINE void SetIMask(struct M68K* z, uint8_t val)
{
	SetSR(z, (GetSR(z) & ~0x0700) | ((val & 0x7) << 8));
}

static INLINE bool GetSVisor(struct M68K* z)
{
	return (bool) (GetSR(z) & 0x2000);
}

static INLINE void SetSVisor(struct M68K* z, bool value)
{
	SetSR(z, (GetSR(z) & ~0x2000) | (value << 13));
}

static INLINE void SetTrace(struct M68K* z, bool value)
{
	SetSR(z, (GetSR(z) & ~0x8000) | (value << 15));
}

// Instruction traps (TRAP, TRAPV, CHK, DIVS, DIVU): the saved PC is after the instruction. Privilege
// violation: the saved PC is the instruction's. Base exception timing is 34 cycles? (Mednafen)
static NO_INLINE void Exception(struct M68K* z, unsigned which, unsigned vecnum)
{
	const uint32_t PC_save = z->PC;
	const uint16_t SR_save = GetSR(z);

	SetSVisor(z, true);
	SetTrace(z, false);
	if (which == EXCEPTION_BUS_ERROR || which == EXCEPTION_ADDRESS_ERROR || which == EXCEPTION_ZERO_DIVIDE || which == EXCEPTION_CHK || which == EXCEPTION_INT) {
		z->timestamp += 6;
	}
	Write(z, 2, z->A[7] - 2, PC_save, false);
	if (which == EXCEPTION_INT) {
		unsigned evn;
		SetIMask(z, z->IPL);
		evn = z->BusIntAck(z->IPL);
		if (evn > 255) {
			vecnum = vecnum + z->IPL;
		} else {
			vecnum = evn;
		}
		z->timestamp += 4;
	}
	Write(z, 2, z->A[7] - 6, SR_save, false);
	Write(z, 2, z->A[7] - 4, PC_save >> 16, false);
	z->A[7] -= 6;
	if (UNLIKELY(which == EXCEPTION_BUS_ERROR || which == EXCEPTION_ADDRESS_ERROR)) {
		Push(z, 2, 0);  // Mednafen TODO: instruction register
		Push(z, 4, 0);  // Mednafen TODO: access address
		Push(z, 2, 0);  // Mednafen TODO: R/W, I/N, function code
		z->timestamp += 2;
	}
	z->PC = Read(z, 4, vecnum << 2);
	// Mednafen TODO: prefetch
	ReadOp(z);
	z->timestamp += 2;
	ReadOp(z);
	z->PC -= 4;
}

// ---- Instructions

static INLINE void ADD(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	const unsigned dsz = dst->sz;
	uint32_t const src_data = sext(src->sz, READ(src)) & szmask(dsz);
	uint32_t const dst_data = READ(dst);
	uint64_t const result = (uint64_t) dst_data + src_data;
	if (dst->am == ADDR_REG_DIR) {
		if (src->sz != 4 || src->am == DATA_REG_DIR || src->am == ADDR_REG_DIR || src->am == IMMEDIATE) {
			z->timestamp += 4;
		} else {
			z->timestamp += 2;
		}
	} else if (dst->am == DATA_REG_DIR && dsz == 4) {
		if (src->am == DATA_REG_DIR || src->am == ADDR_REG_DIR || src->am == IMMEDIATE) {
			z->timestamp += 4;
		} else {
			z->timestamp += 2;
		}
	}
	if (dst->am != ADDR_REG_DIR) {
		CalcZN(z, dsz, result, false);
		SetCX(z, (result >> (dsz * 8)) & 1);
		z->Flag_V = (((~(dst_data ^ src_data)) & (dst_data ^ result)) >> (dsz * 8 - 1)) & 1;
	}
	WRITE(dst, result);
}

static INLINE void ADDX(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	const unsigned sz = src->sz;
	uint32_t const src_data = READ(src);
	uint32_t const dst_data = hamRead(z, dst, 0);
	uint64_t const result = (uint64_t) dst_data + src_data + z->Flag_X;
	if (dst->am == DATA_REG_DIR && sz == 4) {
		z->timestamp += 4;
	}
	CalcZN(z, sz, result, true);
	SetCX(z, (result >> (sz * 8)) & 1);
	z->Flag_V = (((~(dst_data ^ src_data)) & (dst_data ^ result)) >> (sz * 8 - 1)) & 1;
	WRITE(dst, result);
}

// SUB, SUBA, SUBX, NEG, NEGX
static INLINE uint32_t Subtract(struct M68K* z, bool X_form, struct HAM* src, struct HAM* dst)
{
	const unsigned sz = src->sz, dsz = dst->sz;
	const int SAM = src->am, DAM = dst->am;
	uint32_t const src_data = sext(sz, READ(src)) & szmask(dsz);
	uint32_t const dst_data = READ(dst);
	const uint64_t result = (uint64_t) dst_data - src_data - (X_form ? z->Flag_X : 0);

	if (DAM == ADDR_REG_DIR) {
		// SUBA, SUBQ(A) only
		if (sz != 4 || SAM == DATA_REG_DIR || SAM == ADDR_REG_DIR || SAM == IMMEDIATE) {
			z->timestamp += 4;
		} else {
			z->timestamp += 2;
		}
	} else if (DAM == DATA_REG_DIR) {
		// SUB, SUBQ, SUBX only
		if (dsz == 4) {
			if (SAM == DATA_REG_DIR || SAM == ADDR_REG_DIR || SAM == IMMEDIATE) {
				z->timestamp += 4;
			} else {
				z->timestamp += 2;
			}
		}
	} else if (DAM == IMMEDIATE) {
		// NEG, NEGX only and always
		if (sz == 4 && SAM == DATA_REG_DIR) {
			z->timestamp += 2;
		}
	} else if (SAM != IMMEDIATE && SAM != ADDR_REG_DIR && SAM != DATA_REG_DIR) {
		// SUBX m,m
		z->timestamp += 2;
	}
	if (DAM != ADDR_REG_DIR) {
		CalcZN(z, dsz, result, X_form);
		SetCX(z, (result >> (dsz * 8)) & 1);
		z->Flag_V = ((((dst_data ^ src_data)) & (dst_data ^ result)) >> (dsz * 8 - 1)) & 1;
	}
	return result;
}

static INLINE void SUB(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	WRITE(dst, Subtract(z, false, src, dst));
}

static INLINE void SUBX(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	WRITE(dst, Subtract(z, true, src, dst));
}

static INLINE void NEG(struct M68K* z, struct HAM* dst)
{
	struct HAM dummy_zero = hamMake1(z, dst->sz, IMMEDIATE, 0);
	WRITE(dst, Subtract(z, false, dst, &dummy_zero));
}

static INLINE void NEGX(struct M68K* z, struct HAM* dst)
{
	struct HAM dummy_zero = hamMake1(z, dst->sz, IMMEDIATE, 0);
	WRITE(dst, Subtract(z, true, dst, &dummy_zero));
}

static INLINE void CMP(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	// Doesn't affect X
	const unsigned sz = src->sz, dsz = dst->sz;
	uint32_t const src_data = sext(sz, READ(src)) & szmask(dsz);
	uint32_t const dst_data = READ(dst);
	uint64_t const result = (uint64_t) dst_data - src_data;
	if ((sz == 4 || dsz == 4) && (dst->am == DATA_REG_DIR || dst->am == ADDR_REG_DIR)) {
		z->timestamp += 2;
	}
	CalcZN(z, dsz, result, false);
	z->Flag_C = (result >> (dsz * 8)) & 1;
	z->Flag_V = ((((dst_data ^ src_data)) & (dst_data ^ result)) >> (dsz * 8 - 1)) & 1;
}

// An exception on dst < 0 || dst > src
static INLINE void CHK(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	const unsigned sz = src->sz;
	uint32_t const src_data = READ(src);
	uint32_t const dst_data = READ(dst);
	z->timestamp += 6;
	CalcZN(z, sz, dst_data, false);
	if (z->Flag_N) {
		Exception(z, EXCEPTION_CHK, VECNUM_CHK);
	} else {
		uint64_t const result = (uint64_t) dst_data - src_data;
		CalcZN(z, sz, result, false);
		z->Flag_C = (result >> (sz * 8)) & 1;
		z->Flag_V = ((((dst_data ^ src_data)) & (dst_data ^ result)) >> (sz * 8 - 1)) & 1;
		if (z->Flag_N == z->Flag_V && !z->Flag_Z) {
			Exception(z, EXCEPTION_CHK, VECNUM_CHK);
		}
	}
}

static INLINE void LogicOp(struct M68K* z, struct HAM* src, struct HAM* dst, int op)
{
	const unsigned sz = src->sz;
	uint32_t const src_data = READ(src);
	uint32_t const dst_data = READ(dst);
	uint32_t const result = (op == 0 ? (dst_data | src_data) : op == 1 ? (dst_data ^ src_data) : (dst_data & src_data)) & szmask(sz);
	if (sz == 4 && dst->am == DATA_REG_DIR) {
		if (src->am == IMMEDIATE || src->am == DATA_REG_DIR) {
			z->timestamp += 4;
		} else {
			z->timestamp += 2;
		}
	}
	CalcZN(z, sz, result, false);
	z->Flag_C = false;
	z->Flag_V = false;
	WRITE(dst, result);
}

static INLINE void OR(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	LogicOp(z, src, dst, 0);
}

static INLINE void EOR(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	LogicOp(z, src, dst, 1);
}

static INLINE void AND(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	LogicOp(z, src, dst, 2);
}

static INLINE void ImmCCR(struct M68K* z, int op, bool sr)
{
	const uint16_t imm = ReadOp(z);
	if (sr) {
		SetSR(z, op == 0 ? (GetSR(z) | imm) : op == 1 ? (GetSR(z) & imm) : (GetSR(z) ^ imm));
	} else {
		const uint8_t imm8 = imm;
		SetCCR(z, op == 0 ? (GetCCR(z) | imm8) : op == 1 ? (GetCCR(z) & imm8) : (GetCCR(z) ^ imm8));
	}
	z->timestamp += 8;
	ReadOp(z);
	z->PC -= 2;
}

static INLINE void ORI_CCR(struct M68K* z) { ImmCCR(z, 0, false); }
static INLINE void ORI_SR(struct M68K* z) { ImmCCR(z, 0, true); }
static INLINE void ANDI_CCR(struct M68K* z) { ImmCCR(z, 1, false); }
static INLINE void ANDI_SR(struct M68K* z) { ImmCCR(z, 1, true); }
static INLINE void EORI_CCR(struct M68K* z) { ImmCCR(z, 2, false); }
static INLINE void EORI_SR(struct M68K* z) { ImmCCR(z, 2, true); }

static INLINE void MULU(struct M68K* z, struct HAM* src, const unsigned dr)
{
	// Doesn't affect X
	uint32_t const src_data = READ(src) & 0xFFFF;
	uint32_t const result = (uint32_t) (uint16_t) z->D[dr] * src_data;
	z->timestamp += 34;
	for (uint32_t tmp = src_data; tmp; tmp &= tmp - 1) {
		z->timestamp += 2;
	}
	CalcZN(z, 4, result, false);
	z->Flag_C = false;
	z->Flag_V = false;
	z->D[dr] = result;
}

static INLINE void MULS(struct M68K* z, struct HAM* src, const unsigned dr)
{
	// Doesn't affect X
	uint32_t const src_data = READ(src) & 0xFFFF;
	uint32_t const result = (int16_t) z->D[dr] * (int16_t) src_data;
	z->timestamp += 34;
	for (uint32_t tmp = src_data << 1, i = 0; i < 16; tmp >>= 1, i++) {
		z->timestamp += (tmp ^ (tmp << 1)) & 2;
	}
	CalcZN(z, 4, result, false);
	z->Flag_C = false;
	z->Flag_V = false;
	z->D[dr] = result;
}

static NO_INLINE void Divide(struct M68K* z, bool sdiv, uint16_t divisor, const unsigned dr)
{
	uint32_t dividend = z->D[dr];
	bool neg_quotient = false;
	bool neg_remainder = false;
	bool oflow = false;

	if (!divisor) {
		Exception(z, EXCEPTION_ZERO_DIVIDE, VECNUM_ZERO_DIVIDE);
		return;
	}
	z->timestamp += 4;
	if (sdiv) {
		neg_quotient = (dividend >> 31) ^ (divisor >> 15);
		if (dividend & 0x80000000) {
			dividend = -dividend;
			neg_remainder = true;
			z->timestamp += 2;
		}
		if (divisor & 0x8000) {
			divisor = -divisor;
		}
	}
	const uint32_t divisor_sl16 = (uint32_t) divisor << 16;
	uint32_t tmp = dividend;
	if (dividend >= divisor_sl16) {
		z->timestamp += 2;
		oflow = true;
		if (sdiv) {
			z->timestamp += 6;
		}
	} else {
		if (sdiv) {
			z->timestamp += 14;
			if (neg_remainder || neg_quotient) {
				z->timestamp += 2;
			}
			if (neg_remainder && neg_quotient) {
				z->timestamp += 2;
			}
		}
		bool carry = false;
		for (int i = 0; i < 16; i++) {
			bool lb;
			z->timestamp += 4;
			if (!carry) {
				z->timestamp += 2;
				carry |= (tmp >= divisor_sl16);
			}
			if (carry) {
				tmp -= divisor_sl16;
			} else {
				z->timestamp += 2;
			}
			lb = carry;
			carry = (tmp >> 31) & 1;
			tmp = (tmp << 1) | lb;
		}
		carry |= (tmp >= divisor_sl16);
		if (carry) {
			tmp -= divisor_sl16;
		}
		tmp = (uint16_t) (tmp << 1) | carry | (tmp & 0xFFFF0000);
		if (sdiv) {
			if ((tmp & 0xFFFF) > (uint32_t) (0x7FFF + neg_quotient)) {
				oflow = true;
			} else {
				if (neg_quotient) {
					tmp = ((-tmp) & 0xFFFF) | (tmp & 0xFFFF0000);
				}
				if (neg_remainder) {
					tmp = (((-(tmp >> 16)) << 16) & 0xFFFF0000) | (tmp & 0xFFFF);
				}
			}
		}
	}
	// Doesn't affect X
	z->Flag_C = false;
	if (oflow) {
		z->Flag_Z = false;
		z->Flag_N = true;
		z->Flag_V = true;
	} else {
		CalcZN(z, 2, tmp, false);
		z->Flag_V = false;
		z->D[dr] = tmp;
	}
}

static INLINE void DIVU(struct M68K* z, struct HAM* src, const unsigned dr)
{
	Divide(z, false, READ(src), dr);
}

static INLINE void DIVS(struct M68K* z, struct HAM* src, const unsigned dr)
{
	Divide(z, true, READ(src), dr);
}

static INLINE void ABCD(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	bool V = false;
	uint8_t const src_data = READ(src);
	uint8_t const dst_data = hamRead(z, dst, 0);
	uint32_t tmp;
	tmp = dst_data + src_data + z->Flag_X;
	if (((dst_data ^ src_data ^ tmp) & 0x10) || (tmp & 0xF) >= 0x0A) {
		uint8_t prev_tmp = tmp;
		tmp += 0x06;
		V |= ((~prev_tmp & 0x80) & (tmp & 0x80));
	}
	if (tmp >= 0xA0) {
		uint8_t prev_tmp = tmp;
		tmp += 0x60;
		V |= ((~prev_tmp & 0x80) & (tmp & 0x80));
	}
	CalcZN(z, 1, tmp, true);
	SetCX(z, (bool) (tmp >> 8));
	z->Flag_V = V;
	if (dst->am == DATA_REG_DIR) {
		z->timestamp += 2;
	}
	WRITE(dst, tmp);
}

static INLINE uint8_t DecimalSubtractX(struct M68K* z, const uint8_t src_data, const uint8_t dst_data)
{
	bool V = false;
	uint32_t tmp;
	tmp = dst_data - src_data - z->Flag_X;
	const bool adj0 = ((dst_data ^ src_data ^ tmp) & 0x10);
	const bool adj1 = (tmp & 0x100);
	if (adj0) {
		uint8_t prev_tmp = tmp;
		tmp -= 0x06;
		V |= (prev_tmp & 0x80) & (~tmp & 0x80);
	}
	if (adj1) {
		uint8_t prev_tmp = tmp;
		tmp -= 0x60;
		V |= (prev_tmp & 0x80) & (~tmp & 0x80);
	}
	z->Flag_V = V;
	CalcZN(z, 1, tmp, true);
	SetCX(z, (bool) (tmp >> 8));
	return tmp;
}

static INLINE void SBCD(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	uint8_t const src_data = READ(src);
	uint8_t const dst_data = hamRead(z, dst, 0);
	if (dst->am == DATA_REG_DIR) {
		z->timestamp += 2;
	}
	WRITE(dst, DecimalSubtractX(z, src_data, dst_data));
}

static INLINE void NBCD(struct M68K* z, struct HAM* dst)
{
	uint8_t const dst_data = READ(dst);
	if (dst->am == DATA_REG_DIR) {
		z->timestamp += 2;
	}
	WRITE(dst, DecimalSubtractX(z, dst_data, 0));
}

static INLINE void MOVEP(struct M68K* z, unsigned sz, bool reg_to_mem, const unsigned ar, const unsigned dr)
{
	const int16_t ext = ReadOp(z);
	uint32_t ea = z->A[ar] + (int16_t) ext;
	unsigned shift = (sz - 1) << 3;
	for (unsigned i = 0; i < sz; i++) {
		if (reg_to_mem) {
			Write(z, 1, ea, (uint8_t) (z->D[dr] >> shift), false);
		} else {
			z->D[dr] &= ~(0xFFu << shift);
			z->D[dr] |= Read(z, 1, ea) << shift;
		}
		ea += 2;
		shift -= 8;
	}
}

static INLINE void BTST(struct M68K* z, struct HAM* targ, unsigned wb)
{
	uint32_t const src_data = READ(targ);
	wb &= (targ->sz << 3) - 1;
	if ((targ->sz == 4 && targ->am == DATA_REG_DIR) || targ->am == IMMEDIATE) {
		z->timestamp += 2;
	}
	z->Flag_Z = ((src_data >> wb) & 1) == 0;
}

static INLINE void BitOp(struct M68K* z, struct HAM* targ, unsigned wb, int op)
{
	uint32_t const src_data = READ(targ);
	wb &= (targ->sz << 3) - 1;
	if (targ->sz == 4 && targ->am == DATA_REG_DIR) {
		z->timestamp += (op == 1) ? 4 : 2;  // BCLR 4, BCHG/BSET 2
		z->timestamp += (wb >> 3) & 2;
	}
	z->Flag_Z = ((src_data >> wb) & 1) == 0;
	WRITE(targ, op == 0 ? (src_data ^ (1u << wb)) : op == 1 ? (src_data & ~(1u << wb)) : (src_data | (1u << wb)));
}

static INLINE void BCHG(struct M68K* z, struct HAM* targ, unsigned wb) { BitOp(z, targ, wb, 0); }
static INLINE void BCLR(struct M68K* z, struct HAM* targ, unsigned wb) { BitOp(z, targ, wb, 1); }
static INLINE void BSET(struct M68K* z, struct HAM* targ, unsigned wb) { BitOp(z, targ, wb, 2); }

static INLINE void MOVE(struct M68K* z, struct HAM* src, struct HAM* dst)
{
	uint32_t const tmp = READ(src);
	if (dst->am != ADDR_REG_DIR) {
		CalcZN(z, src->sz, tmp, false);
		z->Flag_V = false;
		z->Flag_C = false;
	}
	hamWrite(z, dst, tmp, 0);
}

static INLINE void MOVEA(struct M68K* z, struct HAM* src, const unsigned ar)
{
	z->A[ar] = sext(src->sz, READ(src));
}

static INLINE void MOVEM_to_MEM(struct M68K* z, bool pseudo_predec, const uint16_t reglist, struct HAM* dst)
{
	const unsigned sz = dst->sz;
	uint32_t ea = hamGetEA(z, dst);
	for (unsigned i = 0; i < 16; i++) {
		if (reglist & (1u << i)) {
			if (pseudo_predec) {
				ea -= sz;
			}
			Write(z, sz, ea, z->DA[(pseudo_predec ? (15 - i) : i)] & szmask(sz), pseudo_predec);
			if (!pseudo_predec) {
				ea += sz;
			}
		}
	}
	if (pseudo_predec) {
		z->A[dst->reg] = ea;
	}
}

static INLINE void MOVEM_to_REGS(struct M68K* z, bool pseudo_postinc, struct HAM* src, const uint16_t reglist)
{
	const unsigned sz = src->sz;
	uint32_t ea = hamGetEA(z, src);
	for (unsigned i = 0; i < 16; i++) {
		if (reglist & (1u << i)) {
			uint32_t tmp = Read(z, sz, ea);
			z->DA[i] = sext(sz, tmp);
			ea += sz;
		}
	}
	Read(z, 2, ea);  // or should be <T>? (Mednafen)
	if (pseudo_postinc) {
		z->A[src->reg] = ea;
	}
}

static INLINE void ShiftBase(struct M68K* z, struct HAM* targ, unsigned count, bool Arithmetic, bool ShiftLeft)
{
	const unsigned sz = targ->sz;
	const uint32_t m = szmask(sz);
	uint32_t vchange = 0;
	uint32_t result = READ(targ);
	count &= 0x3F;
	if (targ->am == DATA_REG_DIR) {
		z->timestamp += (sz == 4) ? 4 : 2;
	}
	if (count == 0) {
		// X is unaffected with a shift count of 0.
		z->Flag_C = false;
	} else {
		bool shifted_out = false;
		do {
			if (targ->am == DATA_REG_DIR) {
				z->timestamp += 2;
			}
			if (ShiftLeft) {
				shifted_out = (result >> (sz * 8 - 1)) & 1;
			} else {
				shifted_out = result & 1;
			}
			if (Arithmetic) {
				const uint32_t prev = result;
				if (ShiftLeft) {
					result = (result << 1) & m;
				} else {
					result = ((uint32_t) ((int32_t) sext(sz, prev) >> 1)) & m;
				}
				vchange |= prev ^ result;
			} else {
				if (ShiftLeft) {
					result = (result << 1) & m;
				} else {
					result = result >> 1;
				}
			}
		} while (--count != 0);
		SetCX(z, shifted_out);
	}
	CalcZN(z, sz, result, false);
	if (Arithmetic) {
		z->Flag_V = (vchange >> (sz * 8 - 1)) & 1;
	} else {
		z->Flag_V = false;
	}
	WRITE(targ, result);
}

static INLINE void ASL(struct M68K* z, struct HAM* targ, unsigned count) { ShiftBase(z, targ, count, true, true); }
static INLINE void ASR(struct M68K* z, struct HAM* targ, unsigned count) { ShiftBase(z, targ, count, true, false); }
static INLINE void LSL(struct M68K* z, struct HAM* targ, unsigned count) { ShiftBase(z, targ, count, false, true); }
static INLINE void LSR(struct M68K* z, struct HAM* targ, unsigned count) { ShiftBase(z, targ, count, false, false); }

static INLINE void RotateBase(struct M68K* z, struct HAM* targ, unsigned count, bool X_Form, bool ShiftLeft)
{
	const unsigned sz = targ->sz;
	const uint32_t m = szmask(sz);
	uint32_t result = READ(targ);
	count &= 0x3F;
	if (targ->am == DATA_REG_DIR) {
		z->timestamp += (sz == 4) ? 4 : 2;
	}
	if (count == 0) {
		if (X_Form) {
			z->Flag_C = z->Flag_X;
		} else {
			z->Flag_C = false;
		}
	} else {
		bool shifted_out = z->Flag_X;
		do {
			const bool shift_in = shifted_out;
			if (targ->am == DATA_REG_DIR) {
				z->timestamp += 2;
			}
			if (ShiftLeft) {
				shifted_out = (result >> (sz * 8 - 1)) & 1;
				result = (result << 1) & m;
				result |= (X_Form ? shift_in : shifted_out);
			} else {
				shifted_out = (result & 1);
				result >>= 1;
				result |= (uint32_t) (X_Form ? shift_in : shifted_out) << (sz * 8 - 1);
			}
		} while (--count != 0);
		z->Flag_C = shifted_out;
		if (X_Form) {
			z->Flag_X = shifted_out;
		}
	}
	CalcZN(z, sz, result, false);
	z->Flag_V = false;
	WRITE(targ, result);
}

static INLINE void ROL(struct M68K* z, struct HAM* targ, unsigned count) { RotateBase(z, targ, count, false, true); }
static INLINE void ROR(struct M68K* z, struct HAM* targ, unsigned count) { RotateBase(z, targ, count, false, false); }
static INLINE void ROXL(struct M68K* z, struct HAM* targ, unsigned count) { RotateBase(z, targ, count, true, true); }
static INLINE void ROXR(struct M68K* z, struct HAM* targ, unsigned count) { RotateBase(z, targ, count, true, false); }

static uint8_t TAS_Callback(struct M68K* z, uint8_t data)
{
	CalcZN(z, 1, data, false);
	z->Flag_C = false;
	z->Flag_V = false;
	data |= 0x80;
	return data;
}

static INLINE void TAS(struct M68K* z, struct HAM* dst)
{
	hamRmw(z, dst, TAS_Callback);
}

static INLINE void TST(struct M68K* z, struct HAM* dst)
{
	uint32_t const dst_data = READ(dst);
	CalcZN(z, dst->sz, dst_data, false);
	z->Flag_C = false;
	z->Flag_V = false;
}

static INLINE void CLR(struct M68K* z, struct HAM* dst)
{
	READ(dst);
	if (dst->sz == 4 && dst->am == DATA_REG_DIR) {
		z->timestamp += 2;
	}
	z->Flag_Z = true;
	z->Flag_N = false;
	z->Flag_C = false;
	z->Flag_V = false;
	WRITE(dst, 0);
}

static INLINE void NOT(struct M68K* z, struct HAM* dst)
{
	uint32_t result = READ(dst);
	if (dst->sz == 4 && dst->am == DATA_REG_DIR) {
		z->timestamp += 2;
	}
	result = ~result & szmask(dst->sz);
	CalcZN(z, dst->sz, result, false);
	z->Flag_C = false;
	z->Flag_V = false;
	WRITE(dst, result);
}

static INLINE void EXT(struct M68K* z, struct HAM* dst)
{
	uint32_t result = READ(dst);
	if (dst->sz == 2) {
		result = (uint16_t) (int8_t) result;
	} else {
		result = (uint32_t) (int16_t) result;
	}
	CalcZN(z, dst->sz, result, false);
	z->Flag_C = false;
	z->Flag_V = false;
	WRITE(dst, result);
}

static INLINE void SWAP(struct M68K* z, const unsigned dr)
{
	z->D[dr] = (z->D[dr] << 16) | (z->D[dr] >> 16);
	CalcZN(z, 4, z->D[dr], false);
	z->Flag_C = false;
	z->Flag_V = false;
}

// Doesn't affect flags
static INLINE void EXG(struct M68K* z, uint32_t* a, uint32_t* b)
{
	z->timestamp += 2;
	uint32_t t = *a;
	*a = *b;
	*b = t;
}

static INLINE bool TestCond(struct M68K* z, unsigned cc)
{
	switch (cc) {
	case 0x00:
		return true;  // TRUE
	case 0x01:
		return false;  // FALSE
	case 0x02:
		return !z->Flag_C && !z->Flag_Z;  // HI
	case 0x03:
		return z->Flag_C || z->Flag_Z;  // LS
	case 0x04:
		return !z->Flag_C;  // CC/HS
	case 0x05:
		return z->Flag_C;  // CS/LO
	case 0x06:
		return !z->Flag_Z;  // NE
	case 0x07:
		return z->Flag_Z;  // EQ
	case 0x08:
		return !z->Flag_V;  // VC
	case 0x09:
		return z->Flag_V;  // VS
	case 0x0A:
		return !z->Flag_N;  // PL
	case 0x0B:
		return z->Flag_N;  // MI
	case 0x0C:
		return z->Flag_N == z->Flag_V;  // GE
	case 0x0D:
		return z->Flag_N != z->Flag_V;  // LT
	case 0x0E:
		return z->Flag_N == z->Flag_V && !z->Flag_Z;  // GT
	default:
		return z->Flag_N != z->Flag_V || z->Flag_Z;  // LE
	}
}

// Bcc, BRA, BSR (the 8-bit displacement comes sign-extended)
static INLINE void Bxx(struct M68K* z, unsigned cc, uint32_t disp)
{
	const uint32_t BPC = z->PC;
	if (TestCond(z, (cc == 0x01) ? 0x00 : cc)) {
		const uint16_t disp16 = (int16_t) ReadOp(z);
		if (!disp) {
			disp = (int16_t) disp16;
		} else {
			z->PC -= 2;
		}
		if (cc == 0x01) {
			Push(z, 4, z->PC);
		}
		z->timestamp += 2;
		z->PC = BPC + disp;
	} else {
		if (!disp) {
			ReadOp(z);
		}
		z->timestamp += 4;
	}
}

static INLINE void DBcc(struct M68K* z, unsigned cc, const unsigned dr)
{
	const uint32_t BPC = z->PC;
	uint32_t disp = (int16_t) ReadOp(z);
	if (!TestCond(z, cc)) {
		const uint16_t result = z->D[dr] - 1;
		z->timestamp += 2;
		z->D[dr] = (z->D[dr] & 0xFFFF0000) | result;
		if (result != 0xFFFF) {
			z->PC = BPC + disp;
		} else {
			z->timestamp += 4;
		}
	} else {
		z->timestamp += 4;
	}
}

static INLINE void Scc(struct M68K* z, unsigned cc, struct HAM* dst)
{
	READ(dst);
	uint32_t const result = TestCond(z, cc) ? 0xFF : 0;
	if (dst->am == DATA_REG_DIR && result) {
		z->timestamp += 2;
	}
	WRITE(dst, result);
}

static INLINE void JumpPenalty(struct M68K* z, int TAM)
{
	// Mednafen TODO: prefetch, proper timing of penalty cycles.
	if (TAM == PC_INDEX || TAM == ADDR_REG_INDIR || TAM == ADDR_REG_INDIR_INDX) {
		z->timestamp += 4;
	} else if (TAM == PC_DISP || TAM == ADDR_REG_INDIR_DISP || TAM == ABS_SHORT) {
		z->timestamp += 2;
	}
}

static INLINE void JSR(struct M68K* z, struct HAM* targ)
{
	Push(z, 4, z->PC);
	hamJump(z, targ);
	JumpPenalty(z, targ->am);
}

static INLINE void JMP(struct M68K* z, struct HAM* targ)
{
	hamJump(z, targ);
	JumpPenalty(z, targ->am);
}

static INLINE void MOVE_from_SR(struct M68K* z, struct HAM* dst)
{
	READ(dst);
	if (dst->am == DATA_REG_DIR) {
		z->timestamp += 2;
	}
	WRITE(dst, GetSR(z));
}

static INLINE void MOVE_to_CCR(struct M68K* z, struct HAM* src)
{
	SetCCR(z, READ(src));
	z->timestamp += 8;
}

static INLINE void MOVE_to_SR(struct M68K* z, struct HAM* src)
{
	SetSR(z, READ(src));
	z->timestamp += 4;
	// Mednafen TODO: prefetch
	ReadOp(z);
	z->PC -= 2;
}

static INLINE void MOVE_USP(struct M68K* z, bool direction, const unsigned ar)
{
	if (!direction) {
		z->SP_Inactive = z->A[ar];
	} else {
		z->A[ar] = z->SP_Inactive;
	}
}

static INLINE void LEA(struct M68K* z, struct HAM* src, const unsigned ar)
{
	const uint32_t ea = hamGetEA(z, src);
	if (src->am == ADDR_REG_INDIR_INDX || src->am == PC_INDEX) {
		z->timestamp += 2;
	}
	z->A[ar] = ea;
}

static INLINE void PEA(struct M68K* z, struct HAM* src)
{
	const uint32_t ea = hamGetEA(z, src);
	if (src->am == ADDR_REG_INDIR_INDX || src->am == PC_INDEX) {
		z->timestamp += 2;
	}
	Push(z, 4, ea);
}

static INLINE void UNLK(struct M68K* z, const unsigned ar)
{
	z->A[7] = z->A[ar];
	z->A[ar] = Pull(z, 4);
}

static INLINE void LINK(struct M68K* z, const unsigned ar)
{
	const uint32_t disp = (int16_t) ReadOp(z);
	Push(z, 4, z->A[ar]);
	z->A[ar] = z->A[7];
	z->A[7] += disp;
}

static INLINE void RTE(struct M68K* z)
{
	uint16_t new_SR = Pull(z, 2);
	z->PC = Pull(z, 4);
	SetSR(z, new_SR);
	// Mednafen TODO: prefetch
	ReadOp(z);
	z->PC -= 2;
}

static INLINE void RTR(struct M68K* z)
{
	SetCCR(z, Pull(z, 2));
	z->PC = Pull(z, 4);
	ReadOp(z);
	z->PC -= 2;
}

static INLINE void RTS(struct M68K* z)
{
	z->PC = Pull(z, 4);
	ReadOp(z);
	z->PC -= 2;
}

static INLINE void TRAP(struct M68K* z, const unsigned vf)
{
	Exception(z, EXCEPTION_TRAP, VECNUM_TRAP_BASE + vf);
}

static INLINE void TRAPV(struct M68K* z)
{
	if (z->Flag_V) {
		Exception(z, EXCEPTION_TRAPV, VECNUM_TRAPV);
	}
}

static NO_INLINE void ILLEGAL(struct M68K* z, const uint16_t instr)
{
	(void) instr;
	z->PC -= 2;
	Exception(z, EXCEPTION_ILLEGAL, VECNUM_ILLEGAL);
}

static INLINE void LINEA(struct M68K* z)
{
	z->PC -= 2;
	Exception(z, EXCEPTION_ILLEGAL, VECNUM_LINEA);
}

static INLINE void LINEF(struct M68K* z)
{
	z->PC -= 2;
	Exception(z, EXCEPTION_ILLEGAL, VECNUM_LINEF);
}

static INLINE void NOP(struct M68K* z)
{
	(void) z;
}

static INLINE void RESET(struct M68K* z)
{
	z->timestamp += 2;
	z->BusRESET(true);
	z->timestamp += 124;
	z->BusRESET(false);
	z->timestamp += 2;
}

static INLINE void STOP(struct M68K* z)
{
	uint16_t new_SR = ReadOp(z);
	SetSR(z, new_SR);
	z->XPending |= XPENDING_MASK_STOPPED;
}

static INLINE bool CheckPrivilege(struct M68K* z)
{
	if (UNLIKELY(!GetSVisor(z))) {
		z->PC -= 2;
		Exception(z, EXCEPTION_PRIVILEGE, VECNUM_PRIVILEGE);
		return false;
	}
	return true;
}

static NO_INLINE void Pending(struct M68K* z)
{
	if (LIKELY(!(z->XPending & (XPENDING_MASK_ERRORHALTED | XPENDING_MASK_DTACKHALTED | XPENDING_MASK_EXTHALTED)))) {
		if (UNLIKELY(z->XPending & (XPENDING_MASK_RESET | XPENDING_MASK_ADDRESS | XPENDING_MASK_BUS))) {
			if (z->XPending & XPENDING_MASK_RESET) {
				SetSVisor(z, true);
				SetTrace(z, false);
				SetIMask(z, 0x7);
				z->A[7] = Read(z, 4, VECNUM_RESET_SSP << 2);
				z->PC = Read(z, 4, VECNUM_RESET_PC << 2);
				z->XPending &= ~XPENDING_MASK_RESET;
			} else {
				if (z->XPending & XPENDING_MASK_BUS) {
					Exception(z, EXCEPTION_BUS_ERROR, VECNUM_BUS_ERROR);
				} else {
					Exception(z, EXCEPTION_ADDRESS_ERROR, VECNUM_ADDRESS_ERROR);
				}
				// Bus/address error bits cleared only after Exception() returns normally.
				z->XPending &= ~(XPENDING_MASK_BUS | XPENDING_MASK_ADDRESS);
			}
			return;
		} else if (z->XPending & (XPENDING_MASK_INT | XPENDING_MASK_NMI)) {
			z->XPending &= ~(XPENDING_MASK_STOPPED | XPENDING_MASK_INT | XPENDING_MASK_NMI);
			Exception(z, EXCEPTION_INT, VECNUM_INT_BASE);
			return;
		}
	}
	// STOP and ExtHalted fall through:
	z->timestamp += 4;
}

static INLINE void InternalStep(struct M68K* z)
{
	if (UNLIKELY(z->XPending)) {
		Pending(z);
		return;
	}
	uint16_t instr = ReadOp(z);
	const unsigned instr_b11_b9 = (instr >> 9) & 0x7;
	const unsigned instr_b2_b0 = instr & 0x7;
	switch (instr) {
	default:
		ILLEGAL(z, instr);
		break;
#include "m68k_instr.inc"
	}
}

void m68kRun(struct M68K* z, int32_t run_until_time)
{
	while (LIKELY(z->timestamp < run_until_time)) {
		InternalStep(z);
	}
}

void m68kStep(struct M68K* z)
{
	InternalStep(z);
}

// m68kReset() may be called from BusRESET, which RESET calls; it keeps working for that case.
void m68kReset(struct M68K* z, bool powering_up)
{
	if (powering_up) {
		z->PC = 0;
		for (unsigned i = 0; i < 8; i++) {
			z->D[i] = 0;
			z->A[i] = 0;
		}
		z->SP_Inactive = 0;
		SetSR(z, 0);
	}
	z->XPending = (z->XPending & ~(XPENDING_MASK_STOPPED | XPENDING_MASK_NMI | XPENDING_MASK_ADDRESS | XPENDING_MASK_BUS | XPENDING_MASK_ERRORHALTED | XPENDING_MASK_DTACKHALTED)) | XPENDING_MASK_RESET;
}

void m68kInit(struct M68K* z, bool rev_e)
{
	memset(z, 0, sizeof(*z));
	z->Revision_E = rev_e;
	z->BusRESET = Dummy_BusRESET;
	z->timestamp = 0;
	z->XPending = 0;
	z->IPL = 0;
	m68kReset(z, true);
}
