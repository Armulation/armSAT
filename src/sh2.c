/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * A C port of Mednafen 1.32.1's SH7095 emulation (src/ss/sh7095.inc):
 *
 *   Mednafen Sega Saturn Emulation Module
 *   Copyright (C) 2015-2021 Mednafen Team
 *
 *   This program is free software; you can redistribute it and/or modify it under the terms of the
 *   GNU General Public License as published by the Free Software Foundation; either version 2 of the
 *   License, or (at your option) any later version.
 *
 * Mednafen's notes on what it leaves approximate apply here too: overall timing, DMA timing and
 * bus priority, misaligned accesses, address errors one instruction early, SCI/UBC/BSC mostly
 * unemulated. The data cache is emulated in every mode but Fast and Fastest's work RAM reads. In
 * Exact, instruction fetches go through the cache too and the slave catches up with the master at
 * its bus accesses (Mednafen's instruction-cache emulation, which it turns on only for a few games),
 * here for every game, with the slave as a coroutine instead of Mednafen's resumable loop. */
#include "sh2.h"
#include "sh2jit.h"

#include <assert.h>

#include "libco.h"
#include <stdlib.h>

struct Sh2 CPU[2];
uintptr_t SH7095_FastMap[1u << (32 - SH7095_EXT_MAP_GRAN_BITS)];
int32_t SH7095_mem_timestamp;
uint32_t SH7095_BusLock;
uint32_t SH7095_DB;

// Exact: the slave runs on its own coroutine up to a bound (the master's timestamp). It hands back
// before a bus access at or past the bound (Mid), or after an instruction that reaches it. Fresh: its
// coroutine starts over at its next run (after a reset or a state load: no instruction is half done).
static bool Sync;
static cothread_t MainCo, SlaveCo;
static int32_t SlaveBound;
static bool SlaveFresh = true, SlaveInside, SlaveMid, SlaveFinish;

static void RecalcPendingIntPEX(struct Sh2* c);
static void FRT_WDT_Recalc_NET(struct Sh2* c);
static void SetCCR(struct Sh2* c, uint8_t V);
static void icClear(struct Sh2* c);
static INLINE void icDrop(struct Sh2* c, unsigned s);
// By A >> 19 of a line in region 0, its key's high bits (icKey): the BIOS 0x400, the low work RAM
// 0x800, the high work RAM 0xC00, elsewhere 0xFFFF (no key).
static uint16_t IcArea[1024];

// Wait loops (see "Wait loops" further down). Anything from outside that reads or changes a CPU first
// tells that code: IDLE_HOOK at the top of each such function.
enum { IDLE_OFF, IDLE_DETECT, IDLE_ON };
static unsigned IdleMode[2];
// A loop's code may have changed (bit 0 the master's, 1 the slave's): set by bus accesses (the SH-2s'
// and their DMA's) and at the start of each slice (after events).
static uint8_t IdleDirty;
static void idleHook(struct Sh2* c);
static void idleReset(void);
static bool idleQuietIRL(struct Sh2* c, unsigned level);
#define IDLE_HOOK(c) \
	do { \
		if (UNLIKELY(IdleMode[0] | IdleMode[1])) \
			idleHook(c); \
	} while (0)

static INLINE void SetPEX(struct Sh2* c, unsigned which)
{
	c->EPending |= 1u << (which + EPENDING_PEXBITS_SHIFT);
	c->EPending |= EPENDING_OP_OR;
}

static INLINE void ClearPEX(struct Sh2* c, unsigned which)
{
	c->EPending &= ~(1u << (which + EPENDING_PEXBITS_SHIFT));
	if (!(c->EPending & (0xFFu << EPENDING_PEXBITS_SHIFT))) {
		c->EPending = 0;
	}
}

void sh2SetExtHalt(struct Sh2* c, bool state)
{
	IDLE_HOOK(c);
	c->ExtHalt = state;
	if (c->ExtHalt) {
		// Only SetPEX() here; ClearPEX() is called in the pseudo exception handling as necessary.
		SetPEX(c, PEX_PSEUDO_EXTHALT);
	}
	c->ExtHaltDMA = (c->ExtHaltDMA & ~1) | state;
}

void sh2SetExtHaltDMAKludgeFromVDP2(struct Sh2* c, bool state)
{
	IDLE_HOOK(c);
	c->ExtHaltDMA = (c->ExtHaltDMA & ~2) | (state << 1);
}

void sh2Init(struct Sh2* c, unsigned which, unsigned dmaEvent, uint8_t (*exIVecFetch)(void))
{
	memset(c, 0, sizeof(*c));
	for (unsigned h = 0; h < 1024; h++) {
		IcArea[h] = (h | 1) == 0xC1 ? 0xC00 : (h | 1) == 0x5 ? 0x800 : !h ? 0x400 : 0xFFFF;
	}
	icClear(c);
	sh2IcOk[which] = c->ic_ok;
	sh2IcK[which] = c->ic_k;
	c->ic_area = IcArea;
	sh2IcWay[which] = c->ic_way;
	c->which = which;
	c->event_id_dma = dmaEvent;
	c->ExIVecFetch = exIVecFetch;
	c->timestamp = 0;
	c->FRT.FTI = false;
	c->FRT.FTCI = false;
	c->IRL = 0;
	c->NMILevel = false;
	c->BSC.BCR1 &= 0x7FFF;
	c->ExtHalt = false;
	c->ExtHaltDMA = 0;
	idleReset();
	sh2TruePowerOn(c);
}

static void DMA_RecalcRunning(struct Sh2* c);

// Everything initialized for determinism, especially state left undefined by reset/power exception
// handling.
void sh2TruePowerOn(struct Sh2* c)
{
	IDLE_HOOK(c);
	for (unsigned i = 0; i < 16; i++) {
		c->R[i] = 0;
		c->WB_until[i] = c->timestamp;
	}
	c->UCRead_IF_Kludge = 0;
	c->MA_until = c->timestamp;
	c->MM_until = c->timestamp;
	c->write_finish_timestamp = c->timestamp;
	c->PC = 0;
	c->SR = c->GBR = c->VBR = 0;
	c->MACH = c->MACL = c->PR = 0;
	c->EPending = 0;
	c->Pipe_ID = 0;
	c->Pipe_IF = 0;
	c->IBuffer = 0;
	memset(c->Cache, 0, sizeof(c->Cache));
	memset(c->Cache_LRU, 0, sizeof(c->Cache_LRU));
	c->CCRC_Replace_OR[0] = 0;
	c->CCRC_Replace_OR[1] = 0;
	c->CCRC_Replace_AND = 0;
	c->CCR = 0;
	c->jit_ram = NULL;
	c->IPRA = c->IPRB = c->VCRWDT = c->VCRA = c->VCRB = c->VCRC = c->VCRD = c->ICR = 0;
	c->BSC.BCR1 &= 0x8000;
	c->BSC.BCR2 = 0;
	c->BSC.WCR = 0;
	c->BSC.MCR = 0;
	c->BSC.RTCSR = 0;
	c->BSC.RTCSRM = 0;
	c->BSC.RTCNT = 0;
	c->BSC.RTCOR = 0;
	c->BSC.sdram_finish_time = c->timestamp;
	c->BSC.last_mem_time = c->timestamp;
	c->BSC.last_mem_addr = 0;
	c->BSC.last_mem_type = 0;
	c->SBYCR = 0;
	c->Standby = false;
	c->FRT.lastts = c->timestamp;
	// FRT.FTI and FRT.FTCI unchanged here.
	c->FRT.FRC = 0;
	c->FRT.OCR[0] = c->FRT.OCR[1] = 0;
	c->FRT.FICR = 0;
	c->FRT.TIER = 0;
	c->FRT.FTCSR = 0;
	c->FRT.FTCSRM = 0;
	c->FRT.TCR = 0;
	c->FRT.TOCR = 0;
	c->FRT.RW_Temp = 0;
	c->FRT_WDT_ClockDivider = 0;
	c->WDT.WTCSR = c->WDT.WTCSRM = c->WDT.WTCNT = c->WDT.RSTCSR = c->WDT.RSTCSRM = 0;
	FRT_WDT_Recalc_NET(c);
	c->DMA_Timestamp = c->timestamp;
	c->DMA_SGEndTimestamp = c->timestamp;
	c->DMA_RoundRobinRockinBoppin = 0;
	c->DMA_PenaltyKludgeAmount = 0;
	c->DMA_PenaltyKludgeAccum = 0;
	memset(c->DMACH, 0, sizeof(c->DMACH));
	c->DMAOR = 0;
	c->DMAORM = 0;
	DMA_RecalcRunning(c);
	c->divide_finish_timestamp = c->timestamp;
	c->DVSR = c->DVDNT = c->DVDNTH = c->DVDNTL = c->DVDNTH_Shadow = c->DVDNTL_Shadow = 0;
	c->VCRDIV = 0;
	c->DVCR = 0;
	memset(&c->SCI, 0, sizeof(c->SCI));
}

void sh2SetActive(struct Sh2* c, bool active)
{
	IDLE_HOOK(c);
	if (active && c->timestamp == SH2_TS_DISABLED) {
		c->timestamp = SH7095_mem_timestamp;
		c->FRT.lastts = c->timestamp;
		c->DMA_Timestamp = SH7095_mem_timestamp;
		c->DMA_SGEndTimestamp = SH7095_mem_timestamp;
		SH2_DMA_EVENT(c, SH7095_mem_timestamp + 1);
		sh2Reset(c, true, false);
	} else if (!active && c->timestamp != SH2_TS_DISABLED) {
		sh2Reset(c, true, false);
		c->timestamp = SH2_TS_DISABLED;
		SH2_DMA_EVENT(c, SH2_TS_DISABLED);
	}
}

void sh2AdjustTS(struct Sh2* c, int32_t delta)
{
	IDLE_HOOK(c);
	if (UNLIKELY(c->timestamp == SH2_TS_DISABLED)) {
		return;
	}
	c->timestamp += delta;
	c->FRT.lastts += delta;
#define ATSD(v) v = MAX(-1000000, (v) + (delta))
	ATSD(c->DMA_Timestamp);
	ATSD(c->DMA_SGEndTimestamp);
	ATSD(c->MA_until);
	ATSD(c->MM_until);
	for (unsigned i = 0; i < 16; i++) {
		ATSD(c->WB_until[i]);
	}
	ATSD(c->write_finish_timestamp);
	ATSD(c->divide_finish_timestamp);
	ATSD(c->BSC.sdram_finish_time);
	ATSD(c->BSC.last_mem_time);
#undef ATSD
	c->FRT_WDT_ClockDivider &= 0x00FFFFFF;
	FRT_WDT_Recalc_NET(c);
}

// ---- DMA controller

// de=1, dme=1, te=0, nmif=0, ae=0
static INLINE bool DMA_RunCond(struct Sh2* c, unsigned ch)
{
	return ((c->DMAOR & 0x07) == 0x01) && ((c->DMACH[ch].CHCR & 0x03) == 0x01);
}

static bool DMA_InBurst(struct Sh2* c)
{
	if ((c->DMAOR & 0x08) && DMA_RunCond(c, 0) && DMA_RunCond(c, 1)) {
		return (c->DMACH[0].CHCR | c->DMACH[1].CHCR) & 0x10;
	}
	if (DMA_RunCond(c, 0)) {
		return c->DMACH[0].CHCR & 0x10;
	} else if (DMA_RunCond(c, 1)) {
		return c->DMACH[1].CHCR & 0x10;
	}
	return false;
}

static void DMA_CheckEnterBurstHack(struct Sh2* c)
{
	if (DMA_InBurst(c)) {
		SetPEX(c, PEX_PSEUDO_DMABURST);
	}
}

// ---- Bus state controller and the external bus

static INLINE void busCs(uint32_t A, uint32_t* DB, unsigned size, bool write, bool burstHax, int32_t* dmaHax)
{
	if (A < 0x02000000) {
		SH2_BUS_CS0(A, DB, size, write, burstHax, dmaHax);
	} else if (A >= 0x06000000) {
		SH2_BUS_CS3(A, DB, size, write, burstHax, dmaHax);
	} else {
		SH2_BUS_CS12(A, DB, size, write, burstHax, dmaHax);
	}
}

static INLINE void BSC_BusWrite(struct Sh2* c, uint32_t A, uint32_t V, unsigned size, bool BurstHax, int32_t* SH2DMAHax)
{
	IdleDirty = 3;
	uint32_t DB = SH7095_DB;
	if (!BurstHax) {
		SH7095_mem_timestamp += (SH7095_mem_timestamp == c->BSC.last_mem_time) & c->BSC.last_mem_type;
	}
	if (A < 0x02000000) {
		// CS0, configured as 16-bit
		if (size == 4) {
			DB = (DB & 0xFFFF0000) | (V >> 16);
			SH2_BUS_CS0(A, &DB, 2, true, BurstHax, SH2DMAHax);
			DB = (DB & 0xFFFF0000) | (uint16_t) V;
			SH2_BUS_CS0(A | 2, &DB, 2, true, BurstHax, SH2DMAHax);
		} else {
			const uint32_t shift = ((A & 1) ^ (2 - size)) << 3;
			const uint32_t mask = (0xFFFFu >> ((2 - size) * 8)) << shift;
			DB = (DB & ~mask) | (V << shift);
			SH2_BUS_CS0(A, &DB, size, true, BurstHax, SH2DMAHax);
		}
	} else if (A >= 0x06000000) {
		// CS3; 32-bit
		const uint32_t shift = ((A & 3) ^ (4 - size)) << 3;
		const uint32_t mask = (0xFFFFFFFFu >> ((4 - size) * 8)) << shift;
		DB = (DB & ~mask) | (V << shift);
		SH2_BUS_CS3(A, &DB, size, true, BurstHax, SH2DMAHax);
		if (!BurstHax) {
			if (!SH2DMAHax) {
				if (SH7095_mem_timestamp < c->BSC.sdram_finish_time) {
					SH7095_mem_timestamp = c->BSC.sdram_finish_time;
				}
				SH7095_mem_timestamp += 2;
				c->BSC.sdram_finish_time = SH7095_mem_timestamp + 2;
			} else {
				*SH2DMAHax += 3;
			}
		}
	} else {
		// CS1, CS2; 32-bit
		const uint32_t shift = ((A & 3) ^ (4 - size)) << 3;
		const uint32_t mask = (0xFFFFFFFFu >> ((4 - size) * 8)) << shift;
		DB = (DB & ~mask) | (V << shift);
		SH2_BUS_CS12(A, &DB, size, true, BurstHax, SH2DMAHax);
	}
	SH7095_DB = DB;
	if (!BurstHax) {
		c->BSC.last_mem_addr = A;
		c->BSC.last_mem_type = 0;
		c->BSC.last_mem_time = SH7095_mem_timestamp;
	}
}

static INLINE uint32_t BSC_BusRead(struct Sh2* c, uint32_t A, unsigned size, bool BurstHax, int32_t* SH2DMAHax)
{
	uint32_t DB = SH7095_DB;
	uint32_t ret;
	const uint32_t typeMask = size == 4 ? 0xFFFFFFFF : size == 2 ? 0xFFFF : 0xFF;
	if (!BurstHax) {
		SH7095_mem_timestamp += (SH7095_mem_timestamp == c->BSC.last_mem_time) & (bool) ((c->BSC.last_mem_addr ^ A) & 0x06000000);
	}
	if (A < 0x02000000) {
		if (size == 4) {
			SH2_BUS_CS0(A, &DB, 2, false, BurstHax, SH2DMAHax);
			ret = DB << 16;
			SH2_BUS_CS0(A | 2, &DB, 2, false, BurstHax, SH2DMAHax);
			ret |= (uint16_t) DB;
		} else {
			SH2_BUS_CS0(A, &DB, size, false, BurstHax, SH2DMAHax);
			ret = (DB >> (((A & 1) ^ (2 - size)) << 3)) & typeMask;
		}
	} else if (A >= 0x06000000) {
		SH2_BUS_CS3(A, &DB, size, false, BurstHax, SH2DMAHax);
		ret = (DB >> (((A & 3) ^ (4 - size)) << 3)) & typeMask;
		if (!BurstHax) {
			if (!SH2DMAHax) {
				if (SH7095_mem_timestamp < c->BSC.sdram_finish_time) {
					SH7095_mem_timestamp = c->BSC.sdram_finish_time;
				}
				SH7095_mem_timestamp += 7;
			} else {
				*SH2DMAHax += 6;
			}
		}
	} else {
		SH2_BUS_CS12(A, &DB, size, false, BurstHax, SH2DMAHax);
		ret = (DB >> (((A & 3) ^ (4 - size)) << 3)) & typeMask;
	}
	SH7095_DB = DB;
	if (!BurstHax) {
		c->BSC.last_mem_addr = A;
		c->BSC.last_mem_type = 1;
		c->BSC.last_mem_time = SH7095_mem_timestamp;
	}
	return ret;
}

static NO_INLINE uint32_t ExtBusRead(struct Sh2* c, uint32_t A, unsigned size, bool BurstHax)
{
	c->park_ops++;
	IdleDirty = 3;  // (in case a read has side effects)
	A &= (1u << 27) - 1;
	if (c->timestamp > SH7095_mem_timestamp) {
		SH7095_mem_timestamp = c->timestamp;
	}
	if (!BurstHax) {
		c->DMA_PenaltyKludgeAccum += c->DMA_PenaltyKludgeAmount;
	}
	return BSC_BusRead(c, A, size, BurstHax, NULL);
}

static NO_INLINE void ExtBusWrite(struct Sh2* c, uint32_t A, uint32_t V, unsigned size)
{
	c->park_ops++;
	A &= (1u << 27) - 1;
	if (c->timestamp > SH7095_mem_timestamp) {
		SH7095_mem_timestamp = c->timestamp;
	}
	c->DMA_PenaltyKludgeAccum += c->DMA_PenaltyKludgeAmount;
	BSC_BusWrite(c, A, V, size, false, NULL);
	c->write_finish_timestamp = SH7095_mem_timestamp;
}

// Exact, before an external bus access: the master lets the slave catch up to it first; the slave
// hands back when it has reached the master (Mednafen's CHECK_EXIT_RESUME).
void sh2RunSlaveUntil(int32_t bound);
static INLINE void ExitResume(struct Sh2* c)
{
	if (LIKELY(!Sync)) {
		return;
	}
	if (c == &CPU[0]) {
		if (!SlaveInside) {
			sh2RunSlaveUntil(c->timestamp);
		}
	} else if (c->timestamp >= SlaveBound && !SlaveFinish) {
		SlaveMid = true;
		SlaveInside = false;
		co_switch(MainCo);
		SlaveInside = true;
		SlaveMid = false;
	}
}

// RecalcPendingIntPEX() is called higher up, at the end of DMA_Update(). SH7095_Bus* directly
// instead of through ExtBusRead (Mednafen: until the timestamps are worked out properly).
static INLINE void DMA_DoTransfer(struct Sh2* c, unsigned ch)
{
	static const int8_t ainc[3][4] = {
		{ 0, 1, -1, -1 },
		{ 0, 2, -2, -2 },
		{ 0, 4, -4, -4 },
	};
	const unsigned ts = (c->DMACH[ch].CHCR >> 10) & 3;
	const unsigned sm = (c->DMACH[ch].CHCR >> 12) & 3;
	const unsigned dm = (c->DMACH[ch].CHCR >> 14) & 3;
	uint32_t sar = c->DMACH[ch].SAR;
	uint32_t dar = c->DMACH[ch].DAR;
	uint32_t tcr = c->DMACH[ch].TCR;

	switch (ts) {
	case 0x00: {
		uint8_t buffer = BSC_BusRead(c, sar & 0x07FFFFFF, 1, false, &c->DMA_Timestamp);
		BSC_BusWrite(c, dar & 0x07FFFFFF, buffer, 1, false, &c->DMA_Timestamp);
		sar += ainc[0][sm];
		dar += ainc[0][dm];
		tcr = (tcr - 1) & 0xFFFFFF;
		break;
	}
	case 0x01: {
		uint16_t buffer = BSC_BusRead(c, sar & 0x07FFFFFE, 2, false, &c->DMA_Timestamp);
		BSC_BusWrite(c, dar & 0x07FFFFFE, buffer, 2, false, &c->DMA_Timestamp);
		if (UNLIKELY((sar | dar) & 0x1)) {
			c->DMAOR |= 4;
			c->DMAORM |= 4;
			DMA_RecalcRunning(c);
			SetPEX(c, PEX_DMAADDR);
		}
		sar += ainc[1][sm];
		dar += ainc[1][dm];
		tcr = (tcr - 1) & 0xFFFFFF;
		break;
	}
	case 0x02: {
		uint32_t buffer = BSC_BusRead(c, sar & 0x07FFFFFC, 4, false, &c->DMA_Timestamp);
		BSC_BusWrite(c, dar & 0x07FFFFFC, buffer, 4, false, &c->DMA_Timestamp);
		if (UNLIKELY((sar | dar) & 0x3)) {
			c->DMAOR |= 4;
			c->DMAORM |= 4;
			DMA_RecalcRunning(c);
			SetPEX(c, PEX_DMAADDR);
		}
		sar += ainc[2][sm];
		dar += ainc[2][dm];
		tcr = (tcr - 1) & 0xFFFFFF;
		break;
	}
	case 0x03: {
		// 4 * 32-bit, a mess...
		uint32_t buffer[4];
		if (UNLIKELY((sar | dar) & 0x3)) {
			c->DMAOR |= 4;
			c->DMAORM |= 4;
			DMA_RecalcRunning(c);
			SetPEX(c, PEX_DMAADDR);
		}
		for (unsigned i = 0; i < 4; i++) {
			buffer[i] = BSC_BusRead(c, (sar + (i << 2)) & 0x07FFFFFC, 4, (bool) i, &c->DMA_Timestamp);
		}
		sar += 0x10;
		for (unsigned i = 0; i < 4; i++) {
			BSC_BusWrite(c, dar & 0x07FFFFFC, buffer[i], 4, false, &c->DMA_Timestamp);
			dar += ainc[2][dm];
			tcr = (tcr - 1) & 0xFFFFFF;
			if (UNLIKELY(!tcr)) {
				break;
			}
		}
		break;
	}
	}

	if (!tcr) {
		c->DMACH[ch].CHCR |= 2;
		c->DMACH[ch].CHCRM |= 2;
		DMA_RecalcRunning(c);
	}
	c->DMACH[ch].SAR = sar;
	c->DMACH[ch].DAR = dar;
	c->DMACH[ch].TCR = tcr;
}

static int32_t DMA_Update(struct Sh2* c, int32_t et);

int32_t sh2DmaUpdate(struct Sh2* c, int32_t et)
{
	if (UNLIKELY(IdleMode[c->which] == IDLE_ON)) {
		// With no DMA running, an update that leaves EPending as it was only moves DMA_Timestamp,
		// which a wait loop doesn't look at: the loop goes on.
		if (!DMA_RunCond(c, 0) && !DMA_RunCond(c, 1)) {
			const uint32_t ep = c->EPending;
			const int32_t dts = c->DMA_Timestamp;
			const uint32_t ops = c->park_ops;
			const int32_t r = DMA_Update(c, et);
			c->park_ops = ops;
			if (c->EPending == ep) {
				return r;
			}
			c->EPending = ep;
			c->DMA_Timestamp = dts;
		}
	}
	IDLE_HOOK(c);
	return DMA_Update(c, et);
}

static int32_t DMA_Update(struct Sh2* c, int32_t et)
{
	if (UNLIKELY(et < c->DMA_Timestamp)) {
		return c->DMA_Timestamp + 32;
	} else if (UNLIKELY(c->ExtHaltDMA)) {
		c->DMA_Timestamp = et;
		if (SH2_MODE != SH2_MODE_EXACT && !DMA_RunCond(c, 0) && !DMA_RunCond(c, 1)) {
			return SH2_TS_DISABLED;
		}
		return c->DMA_Timestamp + 128;
	} else {
		bool rr = c->DMA_RoundRobinRockinBoppin;
		if (c->DMAOR & 0x08) {
			// Round robin
			while (DMA_RunCond(c, 0) || DMA_RunCond(c, 1)) {
				if (DMA_RunCond(c, rr)) {
					if (c->DMA_Timestamp >= et) {
						goto TimeOver;
					}
					DMA_DoTransfer(c, rr);
				}
				rr = !rr;
			}
		} else {
			// ch 0 > ch1
			while (DMA_RunCond(c, 0)) {
				if (c->DMA_Timestamp >= et) {
					goto TimeOver;
				}
				DMA_DoTransfer(c, 0);
			}
			while (DMA_RunCond(c, 1)) {
				if (c->DMA_Timestamp >= et) {
					goto TimeOver;
				}
				DMA_DoTransfer(c, 1);
			}
		}
	TimeOver:
		c->DMA_RoundRobinRockinBoppin = rr;
		c->DMA_Timestamp = MAX(c->DMA_Timestamp, et - 128);
		DMA_CheckEnterBurstHack(c);
		RecalcPendingIntPEX(c);
	}
	// Balanced and Fast: with no channel running, no ticks until a CHCR or DMAOR write starts one.
	if (SH2_MODE != SH2_MODE_EXACT && !DMA_RunCond(c, 0) && !DMA_RunCond(c, 1)) {
		return SH2_TS_DISABLED;
	}
	return et + ((et < c->DMA_SGEndTimestamp) ? 32 : 128);
}

// Paired with a sh2DmaUpdate(SH7095_mem_timestamp) somewhere before.
static void DMA_StartSG(struct Sh2* c)
{
	c->DMA_SGEndTimestamp = c->DMA_Timestamp + 192;
	SH2_DMA_EVENT(c, SH7095_mem_timestamp + 32);
	DMA_CheckEnterBurstHack(c);
}

// After DMACH[0].CHCR, DMACH[1].CHCR or DMAOR changes. When DMA_RunCond() is false, that channel's
// SAR, DAR and TCR are not to be used (DMA_DoTransfer() caches them).
static NO_INLINE void DMA_RecalcRunning(struct Sh2* c)
{
	c->DMA_PenaltyKludgeAmount = 0;
	for (unsigned ch = 0; ch < 2; ch++) {
		if (DMA_RunCond(c, ch)) {
			const int32_t npka = (((c->DMACH[ch].CHCR >> 10) & 3) == 3 && (c->DMACH[ch].SAR & c->DMACH[ch].DAR & 0x06000000) != 0x06000000) ? 23 : 19;
			c->DMA_PenaltyKludgeAmount = MAX((int32_t) c->DMA_PenaltyKludgeAmount, npka);
		}
	}
	if (UNLIKELY(SH2_NO_DMA_PENALTY)) {
		c->DMA_PenaltyKludgeAmount = 0;
	}
}

void sh2DmaBusTimingKludge(struct Sh2* c)
{
	IDLE_HOOK(c);
	c->timestamp += c->DMA_PenaltyKludgeAccum;
	c->DMA_PenaltyKludgeAccum = 0;
}

// ---- Free-running timer and watchdog timer

static NO_INLINE void FRT_Reset(struct Sh2* c)
{
	c->FRT.FRC = 0x00;
	c->FRT.OCR[0] = c->FRT.OCR[1] = 0x00;
	c->FRT.FICR = 0x00;
	c->FRT.TIER = 0x00;
	c->FRT.FTCSR = 0x00;
	c->FRT.FTCSRM = 0x00;
	c->FRT.TCR = 0x00;
	c->FRT.TOCR = 0x00;
	c->FRT.RW_Temp = 0x00;
	FRT_WDT_Recalc_NET(c);
	RecalcPendingIntPEX(c);
}

static INLINE void FRT_CheckOCR(struct Sh2* c)
{
	if (c->FRT.FRC == c->FRT.OCR[0]) {
		// OCRA
		if (c->FRT.FTCSR & 0x0001) {
			c->FRT.FRC = 0;
		}
		if (!(c->FRT.FTCSR & 0x08)) {
			c->FRT.FTCSR |= 0x08;
			c->FRT.FTCSRM |= 0x08;
			RecalcPendingIntPEX(c);
		}
	}
	if (c->FRT.FRC == c->FRT.OCR[1]) {
		// OCRB
		if (!(c->FRT.FTCSR & 0x04)) {
			c->FRT.FTCSR |= 0x04;
			c->FRT.FTCSRM |= 0x04;
			RecalcPendingIntPEX(c);
		}
	}
}

static INLINE void FRT_ClockFRC(struct Sh2* c)
{
	c->FRT.FRC++;
	if (!c->FRT.FRC) {
		if (!(c->FRT.FTCSR & 0x02)) {
			c->FRT.FTCSR |= 0x02;  // OVF
			c->FRT.FTCSRM |= 0x02;
			RecalcPendingIntPEX(c);
		}
	}
	FRT_CheckOCR(c);
}

// n FRC clocks: between overflows and compare matches a clock only counts, so FRC jumps to the next.
static void FRT_ClockFRCs(struct Sh2* c, uint32_t n)
{
	while (n) {
		const uint32_t f = c->FRT.FRC;
		uint32_t k = 0x10000 - f;
		k = MIN(k, ((c->FRT.OCR[0] - f - 1) & 0xFFFF) + 1u);
		k = MIN(k, ((c->FRT.OCR[1] - f - 1) & 0xFFFF) + 1u);
		if (k > n) {
			c->FRT.FRC = f + n;
			return;
		}
		c->FRT.FRC = f + k - 1;
		n -= k;
		FRT_ClockFRC(c);
	}
}

static const uint8_t wdt_cstab[8] = { 1, 6, 7, 8, 9, 10, 12, 13 };

// After WDT.WTCSR, WDT.WTCNT, FRT.TCR, FRT.OCR[0], FRT.OCR[1] change by a register write or similar,
// and when timestamp >= FRT_WDT_NextTS (after FRT_WDT_Update()).
static void FRT_WDT_Recalc_NET(struct Sh2* c)
{
	int32_t rt = 1000;
	if ((c->FRT.TCR & 0x3) != 0x3) {
		// When == 3, counts on the rising edge of the external clock (not handled here).
		const uint32_t frt_clockshift = 3 + ((c->FRT.TCR & 0x3) << 1);  // /8, /32, /128, count at falling edge
		int32_t next_frc = 0x10000;
		if (c->FRT.OCR[0] > c->FRT.FRC) {
			next_frc = c->FRT.OCR[0];
		}
		if (c->FRT.OCR[1] > c->FRT.FRC) {
			next_frc = c->FRT.OCR[1];
		}
		rt = ((next_frc - c->FRT.FRC) << frt_clockshift) - (c->FRT_WDT_ClockDivider & ((1 << frt_clockshift) - 1));
	}
	if (c->WDT.WTCSR & 0x28) {
		// TME (0x20) and the internal standby NMI recover bit (0x08)
		const unsigned wdt_clockshift = wdt_cstab[c->WDT.WTCSR & 0x7];
		int32_t wdt_rt = ((0x100 - c->WDT.WTCNT) << wdt_clockshift) - (c->FRT_WDT_ClockDivider & ((1 << wdt_clockshift) - 1));
		rt = MIN(rt, wdt_rt);
	}
	assert(rt > 0);
	c->FRT_WDT_NextTS = c->timestamp + rt;
}

static void FRT_WDT_Update(struct Sh2* c)
{
	assert(c->timestamp >= c->FRT.lastts);
	uint32_t clocks = c->timestamp - c->FRT.lastts;
	c->FRT.lastts = c->timestamp;
	const uint32_t PreAddCD = c->FRT_WDT_ClockDivider;
	c->FRT_WDT_ClockDivider += clocks;
	if ((c->FRT.TCR & 0x3) != 0x3) {
		const uint32_t frt_clockshift = 3 + ((c->FRT.TCR & 0x3) << 1);
		uint32_t divided_clocks = (c->FRT_WDT_ClockDivider >> frt_clockshift) - (PreAddCD >> frt_clockshift);
		FRT_ClockFRCs(c, divided_clocks);
	}
	if (c->WDT.WTCSR & 0x28) {
		const unsigned wdt_clockshift = wdt_cstab[c->WDT.WTCSR & 0x7];
		uint32_t divided_clocks = (c->FRT_WDT_ClockDivider >> wdt_clockshift) - (PreAddCD >> wdt_clockshift);
		uint32_t tmp_counter = c->WDT.WTCNT;
		tmp_counter += divided_clocks;
		c->WDT.WTCNT = tmp_counter;
		if (UNLIKELY(tmp_counter >= 0x100)) {
			if (UNLIKELY(c->WDT.WTCSR & 0x08)) {
				c->Standby = false;
				c->WDT.WTCNT = 0x00;
				c->WDT.WTCSR &= ~0x08;
			} else if (UNLIKELY(c->WDT.WTCSR & 0x40)) {
				// Watchdog timer mode
				SH2_DBG("[SH2-%u] WDT overflow in WDT mode!\n", c->which);
				c->WDT.RSTCSR |= 0x80;
				c->WDT.WTCNT = 0;
				c->WDT.WTCSR = 0;
				if (c->WDT.RSTCSR & 0x40) {
					// RSTE
					sh2Reset(c, !(c->WDT.RSTCSR & 0x20), true);
				}
			} else if (!(c->WDT.WTCSR & 0x80)) {
				c->WDT.WTCSR |= 0x80;
				c->WDT.WTCSRM |= 0x80;
				RecalcPendingIntPEX(c);
			}
		}
	}
}

void sh2SetFTI(struct Sh2* c, bool state)
{
	IDLE_HOOK(c);
	if (UNLIKELY(c->timestamp == SH2_TS_DISABLED)) {
		c->FRT.FTI = state;
		return;
	}
	FRT_WDT_Update(c);
	bool prev = c->FRT.FTI;
	c->FRT.FTI = state;
	if ((prev ^ state) & (prev ^ (c->FRT.TCR >> 7))) {
		c->FRT.FICR = c->FRT.FRC;
		if (!(c->FRT.FTCSR & 0x80)) {
			c->FRT.FTCSR |= 0x80;
			c->FRT.FTCSRM |= 0x80;
		}
		RecalcPendingIntPEX(c);
	}
}

void sh2SetFTCI(struct Sh2* c, bool state)
{
	IDLE_HOOK(c);
	bool prev = c->FRT.FTCI;
	c->FRT.FTCI = state;
	if ((c->FRT.TCR & 0x3) == 0x3) {
		if (!prev && state) {
			FRT_ClockFRC(c);
		}
	}
}

static NO_INLINE void WDT_Reset(struct Sh2* c, bool from_internal_wdt)
{
	c->WDT.WTCSR = 0x00;
	c->WDT.WTCSRM = 0x00;
	c->WDT.WTCNT = 0x00;
	if (!from_internal_wdt) {
		c->WDT.RSTCSR = 0x00;
		c->WDT.RSTCSRM = 0x00;
	}
	FRT_WDT_Recalc_NET(c);
	RecalcPendingIntPEX(c);
}

static NO_INLINE void WDT_StandbyReset(struct Sh2* c)
{
	c->WDT.WTCSR &= 0x1F;
	c->WDT.WTCSRM &= 0x1F;
	c->WDT.RSTCSR = 0x00;
	c->WDT.RSTCSRM = 0x00;
	FRT_WDT_Recalc_NET(c);
	RecalcPendingIntPEX(c);
}

// ---- Division unit

static INLINE uint64_t DIVU64_Partial(uint64_t dividend, uint32_t divisor)
{
	bool M, Q;
	Q = dividend >> 63;
	M = divisor >> 31;
	for (unsigned x = 0; x < 3; x++) {
		if (!(Q ^ M)) {
			dividend -= (uint64_t) divisor << 32;
		} else {
			dividend += (uint64_t) divisor << 32;
		}
		Q = dividend >> 63;
		dividend <<= 1;
		dividend |= Q ^ 1 ^ M;
	}
	return dividend;
}

static INLINE void DIVU_S32_S32(struct Sh2* c)
{
	if (!c->DVSR) {
		c->divide_finish_timestamp = c->MA_until + 2 + 6;
		c->DVCR |= 1;
		RecalcPendingIntPEX(c);
		c->DVDNTH = (int32_t) c->DVDNT >> 29;
		if (!(c->DVCR & 2)) {
			c->DVDNT = c->DVDNTL = 0x7FFFFFFF + ((int32_t) c->DVDNT < 0);
		} else {
			c->DVDNT = c->DVDNTL = (c->DVDNT << 3) | (((int32_t) ~c->DVDNT >> 31) & 7);
		}
	} else {
		c->divide_finish_timestamp = c->MA_until + 1 + 39;
		if (c->DVSR == 0xFFFFFFFF && c->DVDNTL == 0x80000000) {
			c->DVDNT = c->DVDNTL = 0x80000000;
			c->DVDNTH = 0;
		} else {
			c->DVDNTH = (int32_t) c->DVDNTL % (int32_t) c->DVSR;
			c->DVDNT = c->DVDNTL = (int32_t) c->DVDNTL / (int32_t) c->DVSR;
		}
	}
	c->DVDNTH_Shadow = c->DVDNTH;
	c->DVDNTL_Shadow = c->DVDNTL;
}

static INLINE void DIVU_S64_S32(struct Sh2* c)
{
	const int32_t divisor = c->DVSR;
	const int64_t dividend = ((int64_t) c->DVDNTH << 32) | c->DVDNTL;
	int64_t quotient;

	if (!divisor) {
		goto Overflow;
	}
	if ((uint64_t) dividend == (1ULL << 63) && (uint32_t) divisor == ~(uint32_t) 0) {
		goto Overflow;
	}
	quotient = dividend / divisor;
	if (quotient == 2147483648LL && divisor < 0 && (dividend % divisor) == 0) {
		goto SkipOVCheck;
	}
	if (quotient < -2147483647LL || quotient > 2147483647LL) {
	Overflow:
		c->divide_finish_timestamp = c->timestamp + 6;
		c->DVCR |= 1;
		RecalcPendingIntPEX(c);
		uint64_t tmp = DIVU64_Partial(dividend, divisor);
		c->DVDNTH = tmp >> 32;
		if (c->DVCR & 2) {
			c->DVDNT = c->DVDNTL = tmp;
		} else {
			c->DVDNT = c->DVDNTL = 0x7FFFFFFF + ((int32_t) ((dividend >> 32) ^ divisor) < 0);
		}
	} else {
	SkipOVCheck:
		c->divide_finish_timestamp = c->timestamp + 39;
		c->DVDNTH = dividend % divisor;
		c->DVDNT = c->DVDNTL = quotient;
	}
	c->DVDNTH_Shadow = c->DVDNTH;
	c->DVDNTL_Shadow = c->DVDNTL;
}

static void SCI_Reset(struct Sh2* c)
{
	c->SCI.SMR = 0x00;
	c->SCI.BRR = 0xFF;
	c->SCI.SCR = 0x00;
	c->SCI.TDR = 0xFF;
	c->SCI.SSR = 0x84;
	c->SCI.SSRM = 0x00;
	c->SCI.RDR = 0x00;
	c->SCI.RSR = 0x00;
	c->SCI.TSR = 0x00;
	RecalcPendingIntPEX(c);
}

// ---- On-chip registers. Misaligned or wrong-sized accesses aren't handled correctly (Mednafen:
// "it's a mess, but probably doesn't matter").

static NO_INLINE void OnChipRegWrite(struct Sh2* c, uint32_t A, uint32_t V, unsigned size)
{
	c->park_ops++;
	if (A & 0x100) {
		if (size == 2) {
			A &= 0xFE;
		} else {
			A &= 0xFC;
		}
		if (size == 1) {
			SetPEX(c, PEX_CPUADDR);
			V |= (uint8_t) V << 8;
		}
		if (A < 0x40) {
			// A write to the division unit waits for a division in progress (SH7604 manual 10.4.1).
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
		}
		switch (A) {
		default:
			SH2_DBG("[SH2-%u] Unhandled %u-byte write to on-chip high register area; address=0x%08x value=0x%08x\n", c->which, size, A, V);
			break;

		// Division unit
		case 0x20:
		case 0x00:
			c->DVSR = V;
			break;
		case 0x24:
		case 0x04:
			c->DVDNT = V;
			c->DVDNTL = V;
			c->DVDNTH = (int32_t) V >> 31;
			DIVU_S32_S32(c);
			break;
		case 0x28:
		case 0x08:
			c->DVCR = V & 0x3;
			if (SH2_MODE != SH2_MODE_EXACT) {
				// (Exact leaves this to the DMA controller's next tick, as Mednafen does.)
				RecalcPendingIntPEX(c);
			}
			break;
		case 0x2C:
		case 0x0C:
			c->VCRDIV = V;
			break;
		case 0x30:
		case 0x10:
			c->DVDNTH = V;
			break;
		case 0x34:
		case 0x14:
			c->DVDNTL = V;
			DIVU_S64_S32(c);
			break;
		case 0x38:
		case 0x18:
			c->DVDNTH_Shadow = V;
			break;
		case 0x3C:
		case 0x1C:
			c->DVDNTL_Shadow = V;
			break;

		// DMA
		case 0x80:
		case 0x90:
			c->DMACH[(A >> 4) & 1].SAR = V;
			break;
		case 0x84:
		case 0x94:
			c->DMACH[(A >> 4) & 1].DAR = V;
			break;
		case 0x88:
		case 0x98:
			c->DMACH[(A >> 4) & 1].TCR = V & 0xFFFFFF;
			break;
		case 0x8C:
		case 0x9C: {
			sh2DmaUpdate(c, SH7095_mem_timestamp);
			const unsigned ch = (A >> 4) & 1;
			c->DMACH[ch].CHCR = (V & ~2) | (c->DMACH[ch].CHCR & (V | c->DMACH[ch].CHCRM) & 2);
			if ((c->DMACH[ch].CHCR & 0x1) && (c->DMACH[ch].CHCR & 0x3E8) != 0x200) {
				SH2_DBG("[SH2-%u] Unhandled CHCR on DMA channel %u: 0x%08x\n", c->which, ch, c->DMACH[ch].CHCR);
			}
			DMA_RecalcRunning(c);
			DMA_StartSG(c);
			RecalcPendingIntPEX(c);
			break;
		}
		case 0xA0:
		case 0xA8:
			c->DMACH[(A >> 3) & 1].VCR = V;
			break;
		case 0xB0:
			sh2DmaUpdate(c, SH7095_mem_timestamp);
			c->DMAOR = (V & 0x9) | (c->DMAOR & (V | c->DMAORM) & 0x6);
			DMA_RecalcRunning(c);
			DMA_StartSG(c);
			break;

		// Bus state controller
		case 0xE0:
			if (size == 4 && (V & 0xFFFF0000) == 0xA55A0000) {
				c->BSC.BCR1 = (c->BSC.BCR1 & 0x8000) | (V & 0x1FF7);
			}
			break;
		case 0xE4:
			if (size == 4 && (V & 0xFFFF0000) == 0xA55A0000) {
				c->BSC.BCR2 = V & 0xFC;
			}
			break;
		case 0xE8:
			if (size == 4 && (V & 0xFFFF0000) == 0xA55A0000) {
				c->BSC.WCR = V & 0xFFFF;
			}
			break;
		case 0xEC:
			if (size == 4 && (V & 0xFFFF0000) == 0xA55A0000) {
				c->BSC.MCR = V & 0xFEFC;
			}
			break;
		case 0xF0:
			if (size == 4 && (V & 0xFFFF0000) == 0xA55A0000) {
				c->BSC.RTCSR = (V & 0x78) | (c->BSC.RTCSR & 0x80 & (V | ~c->BSC.RTCSRM));
			}
			break;
		case 0xF4:
			if (size == 4 && (V & 0xFFFF0000) == 0xA55A0000) {
				c->BSC.RTCNT = V & 0xFF;
			}
			break;
		case 0xF8:
			if (size == 4 && (V & 0xFFFF0000) == 0xA55A0000) {
				c->BSC.RTCOR = V & 0xFF;
			}
			break;
		}
	} else {
		unsigned mask = 0xFFFF;
		unsigned shift = 0;
		if (size != 2) {
			shift = ((A & 1) ^ 1) << 3;
			mask = 0xFF << shift;
			if (size == 4) {
				shift ^= 8;
			}
		}
		if (size == 4) {
			SetPEX(c, PEX_CPUADDR);
		}
		switch (A & 0xFF) {
		default:
			SH2_DBG("[SH2-%u] Unhandled %u-byte write to on-chip low register area; address=0x%08x value=0x%08x\n", c->which, size, A, V);
			break;

		// Free-running timer
		case 0x10:
			FRT_WDT_Update(c);
			c->FRT.TIER = V;
			RecalcPendingIntPEX(c);
			break;
		case 0x11:
			FRT_WDT_Update(c);
			c->FRT.FTCSR = (c->FRT.FTCSR & (c->FRT.FTCSRM | V) & 0x8E) | (V & 0x01);
			RecalcPendingIntPEX(c);
			FRT_CheckOCR(c);
			break;
		case 0x12:
			c->FRT.RW_Temp = V;
			break;
		case 0x13:
			FRT_WDT_Update(c);
			c->FRT.FRC = (c->FRT.RW_Temp << 8) | (V & 0xFF);
			FRT_CheckOCR(c);
			FRT_WDT_Recalc_NET(c);
			break;
		case 0x14:
			c->FRT.RW_Temp = V;
			break;
		case 0x15:
			FRT_WDT_Update(c);
			c->FRT.OCR[(c->FRT.TOCR >> 4) & 1] = (c->FRT.RW_Temp << 8) | (V & 0xFF);
			FRT_CheckOCR(c);
			FRT_WDT_Recalc_NET(c);
			break;
		case 0x16:
			FRT_WDT_Update(c);
			c->FRT.TCR = V;
			FRT_WDT_Recalc_NET(c);
			break;
		case 0x17:
			c->FRT.TOCR = V & 0x1F;
			break;

		case 0x71:
		case 0x72:
			c->DMACH[(A & 1) ^ 1].DRCR = V & 0x3;
			break;

		// Watchdog timer
		case 0x80:
		case 0x88:
			FRT_WDT_Update(c);
			if (size == 2) {
				if ((V & 0xFF00) == 0x5A00) {
					if (c->WDT.WTCSR & 0x20) {
						c->WDT.WTCNT = V;
					}
				} else if ((V & 0xFF00) == 0xA500) {
					c->WDT.WTCSR = (c->WDT.WTCSR & (c->WDT.WTCSRM | V) & 0x80) | (V & 0x67);
					if (c->WDT.WTCSR & 0x20) {
						c->SBYCR &= 0x7F;
					} else {
						c->WDT.WTCSR &= ~0x80;  // Seemingly undocumented
						c->WDT.WTCNT = 0;
					}
				}
			}
			c->WDT.RSTCSRM = 0;
			FRT_WDT_Recalc_NET(c);
			RecalcPendingIntPEX(c);
			break;
		case 0x82:
		case 0x8A:
			FRT_WDT_Update(c);
			if (size == 2) {
				if (V == 0xA500) {
					// Clear OVF bit
					c->WDT.RSTCSR &= ~c->WDT.RSTCSRM;
				} else if ((V & 0xFF00) == 0x5A00) {
					// Write RSTE and RSTS bits
					c->WDT.RSTCSR = (c->WDT.RSTCSR & 0x80) | (V & 0x60);
				}
			}
			c->WDT.RSTCSRM = 0;
			break;
		case 0x81:
		case 0x83:
		case 0x84:
		case 0x85:
		case 0x86:
		case 0x87:
		case 0x89:
		case 0x8B:
		case 0x8C:
		case 0x8D:
		case 0x8E:
		case 0x8F:
			c->WDT.RSTCSRM = 0;
			break;

		case 0x91:
			c->SBYCR = V;
			if (c->WDT.WTCSR & 0x20) {
				c->SBYCR &= 0x7F;
			}
			break;
		case 0x92:  // No 0x93...0x9F mirrors for writes.
			SetCCR(c, V);
			break;

		// Interrupt controller
		case 0x60:
		case 0x61:
			c->IPRB = (c->IPRB & ~mask) | ((V << shift) & mask & 0xFF00);
			RecalcPendingIntPEX(c);
			break;
		case 0x62:
		case 0x63:
			c->VCRA = (c->VCRA & ~mask) | ((V << shift) & mask & 0x7F7F);
			break;
		case 0x64:
		case 0x65:
			c->VCRB = (c->VCRB & ~mask) | ((V << shift) & mask & 0x7F7F);
			break;
		case 0x66:
		case 0x67:
			c->VCRC = (c->VCRC & ~mask) | ((V << shift) & mask & 0x7F7F);
			break;
		case 0x68:
		case 0x69:
			c->VCRD = (c->VCRD & ~mask) | ((V << shift) & mask & 0x7F00);
			break;
		case 0xE0:
		case 0xE1:
			c->ICR = (c->ICR & ~mask) | ((V << shift) & mask & 0x0101);
			RecalcPendingIntPEX(c);
			break;
		case 0xE2:
		case 0xE3:
			c->IPRA = (c->IPRA & ~mask) | ((V << shift) & mask & 0xFFF0);
			RecalcPendingIntPEX(c);
			break;
		case 0xE4:
		case 0xE5:
			c->VCRWDT = (c->VCRWDT & ~mask) | ((V << shift) & mask & 0x7F7F);
			break;
		}
	}
}

static INLINE uint32_t OnChipRegRead(struct Sh2* c, uint32_t A, unsigned size)
{
	if (A & 0x100) {
		uint32_t ret = 0;
		c->MA_until++;
		if (size == 2) {
			A &= 0xFE;
		} else {
			A &= 0xFC;
		}
		if (size == 1) {
			SetPEX(c, PEX_CPUADDR);
		}
		switch (A) {
		default:
			SH2_DBG("[SH2-%u] Unhandled %u-byte read from on-chip high register area; address=0x%08x\n", c->which, size, A);
			break;
		case 0x20:
		case 0x22:
		case 0x00:
		case 0x02:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->DVSR;
			break;
		case 0x24:
		case 0x26:
		case 0x04:
		case 0x06:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->DVDNT;
			break;
		case 0x28:
		case 0x2A:
		case 0x08:
		case 0x0A:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->DVCR;
			break;
		case 0x2C:
		case 0x2E:
		case 0x0C:
		case 0x0E:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->VCRDIV;
			break;
		case 0x30:
		case 0x32:
		case 0x10:
		case 0x12:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->DVDNTH;
			break;
		case 0x34:
		case 0x36:
		case 0x14:
		case 0x16:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->DVDNTL;
			break;
		case 0x38:
		case 0x3A:
		case 0x18:
		case 0x1A:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->DVDNTH_Shadow;
			break;
		case 0x3C:
		case 0x3E:
		case 0x1C:
		case 0x1E:
			c->MA_until = MAX(c->MA_until, c->divide_finish_timestamp);
			ret = c->DVDNTL_Shadow;
			break;
		case 0x80:
		case 0x90:
			ret = c->DMACH[(A >> 4) & 1].SAR;
			break;
		case 0x84:
		case 0x94:
			ret = c->DMACH[(A >> 4) & 1].DAR;
			break;
		case 0x88:
		case 0x98:
			ret = c->DMACH[(A >> 4) & 1].TCR;
			break;
		case 0x8C:
		case 0x9C: {
			const unsigned ch = (A >> 4) & 1;
			ret = c->DMACH[ch].CHCR;
			c->DMACH[ch].CHCRM = 0;
			break;
		}
		case 0xA0:
		case 0xA8:
			ret = c->DMACH[(A >> 3) & 1].VCR;
			break;
		case 0xB0:
			ret = c->DMAOR;
			c->DMAORM = 0;
			break;
		case 0xE0:
		case 0xE2:
			ret = c->BSC.BCR1;
			break;
		case 0xE4:
		case 0xE6:
			ret = c->BSC.BCR2;
			break;
		case 0xE8:
		case 0xEA:
			ret = c->BSC.WCR;
			break;
		case 0xEC:
		case 0xEE:
			ret = c->BSC.MCR;
			break;
		case 0xF0:
		case 0xF2:
			ret = c->BSC.RTCSR;
			c->BSC.RTCSRM = c->BSC.RTCSR & 0x80;
			break;
		case 0xF4:
		case 0xF6:
			ret = c->BSC.RTCNT;
			break;
		case 0xF8:
		case 0xFA:
			ret = c->BSC.RTCOR;
			break;
		}
		if (size == 1) {
			ret >>= ((A & 1) ^ 1) << 3;
		}
		return size == 1 ? (uint8_t) ret : size == 2 ? (uint16_t) ret : ret;
	} else {
		const unsigned Am = (uint8_t) A;
		const unsigned shift = ((size != 2) ? (((A & 1) ^ 1) << 3) : 0);
		uint16_t ret = 0;

		if (Am < 0x20) {
			c->MA_until = (c->MA_until + 11) & ~1;  // Mednafen: "not quite right"
		} else if ((Am >= 0x60 && Am < 0xA0) || Am >= 0xE0) {
			c->MA_until += 3;
		} else {
			c->MA_until += 1;
		}

		if (size == 4) {
			SetPEX(c, PEX_CPUADDR);
		} else {
			switch (Am) {
			default:
				SH2_DBG("[SH2-%u] Unhandled %u-byte read from on-chip low register area; address=0x%08x\n", c->which, size, A);
				break;
			// FRT; 16-bit reads' upper-byte weirdness is not emulated.
			case 0x10:
				ret = c->FRT.TIER | 1;
				break;
			case 0x11:
				FRT_WDT_Update(c);
				ret = c->FRT.FTCSR;
				c->FRT.FTCSRM = 0x00;
				break;
			case 0x12:
				c->park_ops++;  // the time, which a parked loop mustn't look at
				FRT_WDT_Update(c);
				c->FRT.RW_Temp = c->FRT.FRC;
				ret = c->FRT.FRC >> 8;
				break;
			case 0x13:
				ret = c->FRT.RW_Temp;
				break;
			case 0x14:
				ret = c->FRT.OCR[(c->FRT.TOCR >> 4) & 1] >> 8;
				break;
			case 0x15:
				ret = c->FRT.OCR[(c->FRT.TOCR >> 4) & 1] & 0xFF;
				break;
			case 0x16:
				ret = c->FRT.TCR;
				break;
			case 0x17:
				ret = c->FRT.TOCR | 0xE0;
				break;
			case 0x18:
				c->FRT.RW_Temp = c->FRT.FICR;
				ret = c->FRT.FICR >> 8;
				break;
			case 0x19:
				ret = c->FRT.RW_Temp;
				break;
			case 0x71:
			case 0x72:
				ret = c->DMACH[(A & 1) ^ 1].DRCR;
				break;
			case 0x80:
			case 0x88:
				FRT_WDT_Update(c);
				ret = c->WDT.WTCSR | 0x18;
				c->WDT.WTCSRM = 0x00;
				break;
			case 0x81:
			case 0x89:
				c->park_ops++;
				FRT_WDT_Update(c);
				ret = c->WDT.WTCNT;
				break;
			case 0x82:
			case 0x85:
			case 0x86:
			case 0x87:
			case 0x8A:
			case 0x8D:
			case 0x8E:
			case 0x8F:
				ret = 0xFF;
				break;
			case 0x83:
			case 0x8B:
				FRT_WDT_Update(c);
				ret = c->WDT.RSTCSR | 0x1F;
				c->WDT.RSTCSRM = (c->WDT.RSTCSR & 0x80);
				break;
			case 0x91:
				ret = c->SBYCR;
				break;
			case 0x92 ... 0x9F:
				ret = c->CCR | (c->CCR << 8);
				break;
			case 0x60:
			case 0x61:
				ret = c->IPRB >> shift;
				break;
			case 0x62:
			case 0x63:
				ret = c->VCRA >> shift;
				break;
			case 0x64:
			case 0x65:
				ret = c->VCRB >> shift;
				break;
			case 0x66:
			case 0x67:
				ret = c->VCRC >> shift;
				break;
			case 0x68:
			case 0x69:
				ret = c->VCRD >> shift;
				break;
			case 0x6A ... 0x6F:
				ret = 0xFFFF >> shift;
				break;
			case 0xE0:
			case 0xE1:
				ret = (c->ICR | (c->NMILevel << 15)) >> shift;
				break;
			case 0xE2:
			case 0xE3:
				ret = c->IPRA >> shift;
				break;
			case 0xE4:
			case 0xE5:
				ret = c->VCRWDT >> shift;
				break;
			case 0xE6 ... 0xFF:
				ret = 0xFFFF >> shift;
				break;
			}
		}
		return size == 1 ? (uint8_t) ret : ret;
	}
}

// ---- Cache

static const struct {
	uint8_t AND;
	uint8_t OR;
} LRU_Update_Tab[4] = {
	{ (1 << 2) | (1 << 1) | (1 << 0), (0 << 5) | (0 << 4) | (0 << 3) },  // Way 0
	{ (1 << 4) | (1 << 3) | (1 << 0), (1 << 5) | (0 << 2) | (0 << 1) },  // Way 1
	{ (1 << 5) | (1 << 3) | (1 << 1), (1 << 4) | (1 << 2) | (0 << 0) },  // Way 2
	{ (1 << 5) | (1 << 4) | (1 << 2), (1 << 3) | (1 << 1) | (1 << 0) },  // Way 3
};

static const int8_t LRU_Replace_Tab[0x40] = {
	/* 0x00 */ 0x03, 0x02, -1, 0x02, 0x03, -1, 0x01, 0x01, -1, 0x02, -1, 0x02, -1, -1, 0x01, 0x01,
	/* 0x10 */ 0x03, -1, -1, -1, 0x03, -1, 0x01, 0x01, -1, -1, -1, -1, -1, -1, 0x01, 0x01,
	/* 0x20 */ 0x03, 0x02, -1, 0x02, 0x03, -1, -1, -1, -1, 0x02, -1, 0x02, -1, -1, -1, -1,
	/* 0x30 */ 0x03, -1, -1, -1, 0x03, -1, -1, -1, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

// A cache line's bytes are four host-order 32-bit words, each a big-endian word.
static INLINE unsigned lineIndex(unsigned size, uint32_t off)
{
	return size == 1 ? (off ^ 3) : size == 2 ? ((off & ~1) ^ 2) : (off & ~3);
}

static INLINE uint32_t lineRead(const uint8_t* line, uint32_t off, unsigned size)
{
	const uint8_t* p = line + lineIndex(size, off & 0xF);
	if (size == 1) {
		return *p;
	} else if (size == 2) {
		uint16_t v;
		memcpy(&v, p, 2);
		return v;
	}
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}

static INLINE void lineWrite(uint8_t* line, uint32_t off, uint32_t V, unsigned size)
{
	uint8_t* p = line + lineIndex(size, off & 0xF);
	if (size == 1) {
		*p = V;
	} else if (size == 2) {
		uint16_t v = V;
		memcpy(p, &v, 2);
	} else {
		memcpy(p, &V, 4);
	}
}

static INLINE void Cache_AssocPurge(struct Sh2* c, const uint32_t A)
{
	const uint32_t ATM = A & (0x7FFFFu << 10);
	struct Sh2CacheEntry* cent = &c->Cache[(A >> 4) & 0x3F];
	icDrop(c, (A >> 4) & 0x3F);
	for (unsigned k = 0; k < 4; k++) {
		c->ic_way[(A >> 4) & 0x3F][k] = 1;
	}
	// The two-way-mode bit in CCR is ignored here.
	cent->Tag[0] |= (ATM == cent->Tag[0]);
	cent->Tag[1] |= (ATM == cent->Tag[1]);
	cent->Tag[2] |= (ATM == cent->Tag[2]);
	cent->Tag[3] |= (ATM == cent->Tag[3]);
}

static INLINE int Cache_FindWay(struct Sh2CacheEntry* const cent, const uint32_t ATM)
{
	int way_match = -1;
	way_match = ATM == cent->Tag[0] ? 0 : way_match;
	way_match = ATM == cent->Tag[1] ? 1 : way_match;
	way_match = ATM == cent->Tag[2] ? 2 : way_match;
	way_match = ATM == cent->Tag[3] ? 3 : way_match;
	return way_match;
}

static INLINE void Cache_WriteUpdate(struct Sh2* c, uint32_t A, uint32_t V, unsigned size)
{
	const uint32_t ATM = A & (0x7FFFFu << 10);
	const unsigned ena = (A >> 4) & 0x3F;
	struct Sh2CacheEntry* cent = &c->Cache[ena];
	const int way_match = Cache_FindWay(cent, ATM);
	if (LIKELY(way_match >= 0)) {
		if ((A & ~0xFu) != c->ic_ok[ena]) {
			icDrop(c, ena);
		}
		// Cache hit; the CCR OD bit is ignored here.
		c->Cache_LRU[ena] = (c->Cache_LRU[ena] & LRU_Update_Tab[way_match].AND) | LRU_Update_Tab[way_match].OR;
		lineWrite(cent->Data[way_match], A, V, size);
	}
}

// The LRU bits' update for a hit in a way: AND in the low byte, OR in the next.
uint32_t sh2LruUpdate(unsigned way)
{
	return LRU_Update_Tab[way].AND | (uint32_t) LRU_Update_Tab[way].OR << 8;
}

void sh2CacheWriteUpdate8(struct Sh2* c, uint32_t A, uint8_t V)
{
	IDLE_HOOK(c);
	Cache_WriteUpdate(c, A, V, 1);
}

static INLINE void Cache_WriteAddressArray(struct Sh2* c, uint32_t A, uint32_t V)
{
	const unsigned way = (c->CCR >> 6) & 0x3;
	const unsigned ena = (A >> 4) & 0x3F;
	icClear(c);
	c->Cache[ena].Tag[way] = (A & (0x7FFFFu << 10)) | (!(A & 0x4));
	c->Cache_LRU[ena] = (V >> 4) & 0x3F;
}

static INLINE uint32_t Cache_ReadAddressArray(struct Sh2* c, uint32_t A)
{
	const unsigned way = (c->CCR >> 6) & 0x3;
	const unsigned ena = (A >> 4) & 0x3F;
	return (c->Cache[ena].Tag[way] & (0x7FFFFu << 10)) | ((~c->Cache[ena].Tag[way] & 1) << 2) | (c->Cache_LRU[ena] << 4);
}

static INLINE uint32_t MemRead(struct Sh2* c, uint32_t A, unsigned size, int isInstr);

uint32_t* sh2IcOk[2];
static INLINE uint32_t icKey(uint32_t A)
{
	return IcArea[(A >> 19) & 0x3FF] | ((A >> 10) & 0x3FF);
}
uint16_t* sh2IcK[2];
uint32_t (*sh2IcWay[2])[4];
uint8_t sh2IcLines[0x10000];

static INLINE void icDrop(struct Sh2* c, unsigned s)
{
	c->ic_ok[s] = 1;
	c->ic_k[s] = 0;
}

static void icClear(struct Sh2* c)
{
	for (unsigned s = 0; s < 64; s++) {
		icDrop(c, s);
		for (unsigned k = 0; k < 4; k++) {
			c->ic_way[s][k] = 1;
		}
	}
}

// Whether a cache line holds what line L (a work RAM's or the BIOS's) does in memory.
static INLINE bool icSame(const uint8_t* line, uint32_t L)
{
	if (((L >> 21) & 0x3F) != 1 && (L & 0x06000000) != 0x06000000 && (L & 0x07F00000)) {
		return false;
	}
	const uintptr_t m = SH7095_FastMap[L >> SH7095_EXT_MAP_GRAN_BITS];
	for (unsigned i = 0; i < 16; i += 4) {
		uint32_t w;
		memcpy(&w, line + i, 4);
		if (w != ne16_rbo_be32((const void*) m, L + i)) {
			return false;
		}
	}
	return true;
}

// After an instruction fetch's lookup of line A in a work RAM or the BIOS: the line is noted when it
// holds what memory does.
static INLINE void icNote(struct Sh2* c, uint32_t A, unsigned way)
{
	const unsigned s = (A >> 4) & 0x3F;
	const uint8_t* const line = c->Cache[s].Data[way];
	c->ic_ptr[s] = line;
	icDrop(c, s);
	c->ic_way[s][way] = 1;
	if (icSame(line, A & 0x07FFFFF0)) {
		c->ic_ok[s] = c->ic_way[s][way] = A & ~0xFu;
		c->ic_k[s] = icKey(A);
		sh2IcLines[(A >> 4) & 0xFFFF] = 1;
	}
}

// An instruction fetch through the cache (Exact): a fetch within the line the last one went through
// is a hit that changes nothing, so it skips the lookup.
static INLINE uint32_t FetchLine(struct Sh2* c, uint32_t A)
{
	if (LIKELY((A & ~0xFu) == c->ic_ok[(A >> 4) & 0x3F])) {
		uint32_t v;
		c->timestamp = MAX(c->MA_until, c->timestamp);
		memcpy(&v, c->ic_ptr[(A >> 4) & 0x3F] + (A & 0xC), 4);
		return v;
	}
	return MemRead(c, A, 4, 1);
}

static INLINE uint32_t typeMask(unsigned size)
{
	return size == 4 ? 0xFFFFFFFF : size == 2 ? 0xFFFF : 0xFF;
}

// A data read (isInstr 0); a read that CCR's OD/ID bits treat as an instruction fetch although it
// happens in the memory stage (isInstr -1: MOV.W/MOV.L @(disp,PC), exception vectors and RTE's
// pops, as a hardware-tested SH-2 model has it); or an instruction fetch through the cache (1,
// Exact: it waits for the bus itself, where the others only mark when their data is there).
static INLINE uint32_t MemRead(struct Sh2* c, uint32_t A, unsigned size, int isInstr)
{
	uint32_t retval = 0;
	const uint32_t unmasked_A = A;
	const unsigned region = A >> 29;

	if (isInstr > 0) {
		c->timestamp = MAX(c->MA_until, c->timestamp);
	} else {
		if (UNLIKELY(A & (size - 1))) {
			A &= ~(size - 1);
			SetPEX(c, PEX_CPUADDR);
		}
		c->MA_until = MAX(c->MA_until, c->timestamp + 1);
	}

	switch (region) {
	case 0:
		if (LIKELY(c->CCR & CCR_CE)) {
			if (SH2_MODE <= SH2_MODE_FAST && (((A >> 21) & 0x3F) == 1 || (A & 0x06000000) == 0x06000000 || !(A & 0x07F00000))) {
				// Fast: no data cache. A read of the work RAMs or the BIOS is a hit, from memory.
				const uint32_t A27 = A & 0x07FFFFFF;
				const uintptr_t m = SH7095_FastMap[A27 >> SH7095_EXT_MAP_GRAN_BITS];
				retval = size == 1 ? ne16_rbo_be8((const void*) m, A27) : size == 2 ? ne16_rbo_be16((const void*) m, A27) : ne16_rbo_be32((const void*) m, A27);
				break;
			}
			const uint32_t ATM = A & (0x7FFFFu << 10);
			struct Sh2CacheEntry* cent = &c->Cache[(A >> 4) & 0x3F];
			int way_match = Cache_FindWay(cent, ATM);
			if (UNLIKELY(way_match < 0)) {
				// Cache miss
				way_match = LRU_Replace_Tab[c->Cache_LRU[(A >> 4) & 0x3F] & c->CCRC_Replace_AND] | c->CCRC_Replace_OR[isInstr != 0];
				if (UNLIKELY(way_match < 0)) {
					goto EBRCase;
				}
				// Load the cache line.
				cent->Tag[way_match] = ATM;
				c->ic_way[(A >> 4) & 0x3F][way_match] = 1;
				ExitResume(c);
				{
					unsigned di = (A + 4 + 0) & 0xC;
					uint32_t w = ExtBusRead(c, (A & ~0xF) + di, 4, false);
					memcpy(&cent->Data[way_match][di], &w, 4);
				}
				if ((A & 0x06000000) == 0x06000000) {
					// The burst's other reads from high work RAM are only reads.
					const uint32_t L = A & 0x07FFFFF0;
					const uintptr_t m = SH7095_FastMap[L >> SH7095_EXT_MAP_GRAN_BITS];
					uint32_t w = 0;
					for (unsigned i = 4; i < 16; i += 4) {
						unsigned di = (A + 4 + i) & 0xC;
						w = ne16_rbo_be32((const void*) m, L + di);
						memcpy(&cent->Data[way_match][di], &w, 4);
					}
					SH7095_DB = w;
					c->park_ops += 3;
				} else {
					for (unsigned i = 4; i < 16; i += 4) {
						unsigned di = (A + 4 + i) & 0xC;
						uint32_t w = ExtBusRead(c, (A & ~0xF) + di, 4, true);
						memcpy(&cent->Data[way_match][di], &w, 4);
					}
				}
				if (isInstr > 0) {
					c->timestamp = SH7095_mem_timestamp;
				} else {
					c->MA_until = MAX(c->MA_until, SH7095_mem_timestamp + 1);
				}
			}
			c->Cache_LRU[(A >> 4) & 0x3F] = (c->Cache_LRU[(A >> 4) & 0x3F] & LRU_Update_Tab[way_match].AND) | LRU_Update_Tab[way_match].OR;
			if (isInstr > 0) {
				icNote(c, A, way_match);
			} else if ((A & ~0xFu) != c->ic_ok[(A >> 4) & 0x3F]) {
				icDrop(c, (A >> 4) & 0x3F);
			}
			retval = lineRead(cent->Data[way_match], A, size);
			break;
		}
		// Fall through
	case 1:
	EBRCase:
		ExitResume(c);
		retval = ExtBusRead(c, A, size, false);
		if (isInstr > 0) {
			c->timestamp = SH7095_mem_timestamp;
			c->UCRead_IF_Kludge = true;
		} else {
			c->MA_until = MAX(c->MA_until, SH7095_mem_timestamp + 1);
		}
		break;
	case 2:
	case 5:
		// Associative purge (apparently returns open bus of some sort)
		c->park_ops++;
		Cache_AssocPurge(c, A);
		retval = ~0u;
		break;
	case 3:
		// Direct cache address/tag access; bits 0, 1, 3, 29, 30, 31 are some sort of open bus
		// (unemulated).
		retval = Cache_ReadAddressArray(c, A);
		if (size != 4) {
			// A byte or word read sees the low halfword on both halves of the bus (hardware-tested).
			retval = ((retval & 0xFFFF) * 0x10001u) >> ((4 - size - (A & 3)) * 8);
		}
		break;
	case 4:
	case 6:
		// Direct cache data access
		retval = lineRead(c->Cache[(A >> 4) & 0x3F].Data[(A >> 10) & 0x3], A, size);
		break;
	case 7:
		retval = OnChipRegRead(c, unmasked_A, size);
		break;
	}
	return retval & typeMask(size);
}

static INLINE void MemWrite(struct Sh2* c, uint32_t A, uint32_t V, unsigned size)
{
	const uint32_t unmasked_A = A;
	const unsigned region = A >> 29;
	V &= typeMask(size);

	if (UNLIKELY(A & (size - 1))) {
		A &= ~(size - 1);
		SetPEX(c, PEX_CPUADDR);
	}
	c->MA_until = MAX(c->MA_until, c->timestamp + 1);

	switch (region) {
	case 0:
		if (LIKELY(c->CCR & CCR_CE)) {
			Cache_WriteUpdate(c, A, V, size);
		}
		// Fall through
	case 1:
		c->MA_until = MAX(c->MA_until, c->write_finish_timestamp + 1);
		if (!SH7095_BusLock) {
			ExitResume(c);
		}
		ExtBusWrite(c, A, V, size);
		break;
	case 2:
	case 5:
		c->park_ops++;
		Cache_AssocPurge(c, A);
		break;
	case 3:
		// Direct cache address/tag access (Mednafen TODO: non-32-bit access)
		c->park_ops++;
		c->timestamp++;
		c->MA_until = MAX(c->MA_until, c->timestamp + 1);
		Cache_WriteAddressArray(c, A, V);
		break;
	case 4:
	case 6:
		c->park_ops++;
		icDrop(c, (A >> 4) & 0x3F);
		c->ic_way[(A >> 4) & 0x3F][(A >> 10) & 0x3] = 1;
		lineWrite(c->Cache[(A >> 4) & 0x3F].Data[(A >> 10) & 0x3], A, V, size);
		break;
	case 7:
		OnChipRegWrite(c, unmasked_A, V, size);
		break;
	}
}


static void SetCCR(struct Sh2* c, uint8_t V)
{
	// (A hit's lookup is the same whatever the replacement and way bits say.)
	if ((V & CCR_CP) || ((V ^ c->CCR) & CCR_CE)) {
		icClear(c);
	}
	if ((V ^ c->CCR) & (CCR_CE | CCR_ID)) {
		// (Balanced's compiled code fetches through the cache, filling it: it leaves at its next step.)
		c->jit_drop = 1;
	}
	if (V & CCR_CP) {
		for (unsigned entry = 0; entry < 64; entry++) {
			c->Cache_LRU[entry] = 0;
			for (unsigned way = 0; way < 4; way++) {
				c->Cache[entry].Tag[way] |= 1;  // Set the invalid bit.
			}
		}
		V &= ~CCR_CP;
	}
	c->CCR = V;
	c->jit_ram = (V & CCR_CE) ? SH2_JIT_RAM : NULL;
	c->CCRC_Replace_AND = (c->CCR & CCR_TW) ? 0x1 : 0x3F;
	c->CCRC_Replace_OR[0] = (c->CCR & CCR_OD) ? -1 : 0;
	c->CCRC_Replace_OR[1] = (c->CCR & CCR_ID) ? -1 : 0;
}

// ---- Reset and interrupts

static NO_INLINE void INTC_Reset(struct Sh2* c)
{
	c->IPRA = 0;
	c->IPRB = 0;
	c->VCRA = 0;
	c->VCRB = 0;
	c->VCRC = 0;
	c->VCRD = 0;
	c->VCRWDT = 0;
	c->ICR = 0;
	RecalcPendingIntPEX(c);
}

void sh2Reset(struct Sh2* c, bool power_on_reset, bool from_internal_wdt)
{
	IDLE_HOOK(c);
	icClear(c);
	if (c == &CPU[1] && !SlaveInside) {
		SlaveFresh = true;
	}
	if (c->timestamp == SH2_TS_DISABLED) {
		return;
	}
	if (power_on_reset) {
		c->FRT.lastts = c->timestamp;
		c->MA_until = c->timestamp;
		c->MM_until = c->timestamp;
		for (unsigned i = 0; i < 16; i++) {
			c->WB_until[i] = c->timestamp;
		}
		c->UCRead_IF_Kludge = 0;
		c->write_finish_timestamp = c->timestamp;
		c->divide_finish_timestamp = c->timestamp;
		c->DMA_Timestamp = c->timestamp;
		c->DMA_SGEndTimestamp = c->timestamp;
	}
	c->VBR = 0;
	c->SR |= 0xF << 4;
	SetCCR(c, 0);
	if (power_on_reset) {
		c->BSC.BCR1 = (c->BSC.BCR1 & 0x8000) | 0x03F0;
		c->BSC.BCR2 = 0xFC;
		c->BSC.WCR = 0xAAFF;
		c->BSC.MCR = 0x0000;
		c->BSC.sdram_finish_time = c->timestamp;
		c->BSC.last_mem_time = c->timestamp;
		c->BSC.last_mem_addr = 0;
		c->BSC.last_mem_type = 0;
		c->BSC.RTCSR = 0x00;
		c->BSC.RTCSRM = 0x00;
		c->BSC.RTCNT = 0x00;
		c->BSC.RTCOR = 0x00;
	}
	for (unsigned ch = 0; ch < 2; ch++) {
		c->DMACH[ch].CHCR = 0x00;
		c->DMACH[ch].CHCRM = 0x00;
		c->DMACH[ch].DRCR = 0x00;
	}
	c->DMAOR = 0x00;
	DMA_RecalcRunning(c);
	RecalcPendingIntPEX(c);
	INTC_Reset(c);
	c->DVCR = 0;
	RecalcPendingIntPEX(c);
	FRT_Reset(c);
	WDT_Reset(c, from_internal_wdt);
	SCI_Reset(c);
	c->SBYCR = 0;
	c->Standby = false;
	c->EPending = 0;
	SetPEX(c, power_on_reset ? PEX_POWERON : PEX_RESET);
	c->Pipe_ID = c->EPending;
}

void sh2SetNMI(struct Sh2* c, bool level)
{
	IDLE_HOOK(c);
	if (c->NMILevel != level && level == (bool) (c->ICR & 0x100)) {
		SetPEX(c, PEX_NMI);
		if (c->Standby) {
			c->WDT.WTCSR |= 0x08;
			FRT_WDT_Recalc_NET(c);
		} else {
			c->DMAOR |= 0x02;  // Mednafen TODO: NMIF; set always, or only when DMA was active?
			DMA_RecalcRunning(c);
		}
	}
	c->NMILevel = level;
}

void sh2SetMD5(struct Sh2* c, bool level)
{
	IDLE_HOOK(c);
	c->BSC.BCR1 = (c->BSC.BCR1 & 0x7FFF) | (level << 15);
}

void sh2SetIRL(struct Sh2* c, unsigned level)
{
	if (UNLIKELY(IdleMode[c->which] == IDLE_ON) && idleQuietIRL(c, level)) {
		return;
	}
	IDLE_HOOK(c);
	assert(level < 16);
	c->IRL = level;
	RecalcPendingIntPEX(c);
}

void sh2ForceInternalEventUpdates(struct Sh2* c)
{
	IDLE_HOOK(c);
	if (UNLIKELY(c->timestamp == SH2_TS_DISABLED)) {
		return;
	}
	FRT_WDT_Update(c);
	FRT_WDT_Recalc_NET(c);
}

// Default priority (for the same ipr value), highest to lowest: NMI, user break, IRL15...IRL1, DIVU,
// DMAC0, DMAC1, WDT, REF, SCI-ERI, SCI-RXI, SCI-TXI, SCI-TEI, FRT-ICI, FRT-OCI, FRT-OVI.
static INLINE uint8_t GetPendingInt(struct Sh2* c, uint8_t* vecnum_out)
{
	unsigned ipr;
	unsigned vecnum;
	unsigned tmp_ipr;

	ipr = c->IRL;
	vecnum = (c->IRL >> 1) + VECNUM_INT_BASE;
	// The external vector fetch has side effects: only when vecnum_out, ICR & 0x1, and this is the
	// interrupt being serviced.
	if (vecnum_out && (c->ICR & 0x1) && c->IRL > 0) {
		vecnum = ~0u;
	}
	if ((c->DVCR & 0x3) == 0x3 && (tmp_ipr = ((c->IPRA >> 12) & 0xF)) > ipr) {
		ipr = tmp_ipr;
		vecnum = (c->VCRDIV & 0x7F);
	}
	for (unsigned ch = 0; ch < 2; ch++) {
		if ((c->DMACH[ch].CHCR & 0x6) == 0x6 && (tmp_ipr = ((c->IPRA >> 8) & 0xF)) > ipr) {
			ipr = tmp_ipr;
			vecnum = (c->DMACH[ch].VCR & 0x7F);
		}
	}
	if ((c->WDT.WTCSR & 0x80) && (tmp_ipr = ((c->IPRA >> 4) & 0xF)) > ipr) {
		ipr = tmp_ipr;
		vecnum = (c->VCRWDT >> 8) & 0x7F;
	}
	const uint32_t frt_ip_tmp = (c->FRT.FTCSR & c->FRT.TIER & 0x8E);
	if (frt_ip_tmp && (tmp_ipr = ((c->IPRB >> 8) & 0xF)) > ipr) {
		ipr = tmp_ipr;
		if (frt_ip_tmp & 0x80) {
			vecnum = (c->VCRC >> 8) & 0x7F;  // ICI
		} else if (frt_ip_tmp & 0x0C) {
			vecnum = (c->VCRC >> 0) & 0x7F;  // OCIA+OCIB
		} else {
			vecnum = (c->VCRD >> 8) & 0x7F;  // OVI
		}
	}
	if (vecnum_out) {
		if (vecnum == ~0u) {
			vecnum = c->ExIVecFetch();
		}
		*vecnum_out = vecnum;
	}
	return ipr;
}

// After changes to IRL, SR, IPRA, IPRB, DMACH[*].CHCR, DVCR, FRT.FTCSR, FRT.TIER.
static NO_INLINE void RecalcPendingIntPEX(struct Sh2* c)
{
	c->park_ops++;  // (so the level of the interrupt lines matters to a parked loop only through EPending)
	if (GetPendingInt(c, NULL) > ((c->SR >> 4) & 0xF)) {
		SetPEX(c, PEX_INT);
	} else {
		ClearPEX(c, PEX_INT);
	}
}

// ---- The instruction loop: Mednafen's sh7095_ops.inc with its member names on c.

static const uint8_t InstrDecodeTab[65536] = {
#include "sh2_idecodetab.inc"
};

#define R c->R
#define PC c->PC
#define SR c->SR
#define GBR c->GBR
#define VBR c->VBR
#define CtrlRegs c->CtrlRegs
#define MACH c->MACH
#define MACL c->MACL
#define PR c->PR
#define SysRegs c->SysRegs
#define timestamp c->timestamp
#define MA_until c->MA_until
#define MM_until c->MM_until
#define WB_until c->WB_until
#define EPending c->EPending
#define Pipe_ID c->Pipe_ID
#define Pipe_IF c->Pipe_IF
#define UCRead_IF_Kludge c->UCRead_IF_Kludge
#define Standby c->Standby
#define ExtHalt c->ExtHalt
#define DMACH c->DMACH
#define DMAOR c->DMAOR
#define SBYCR c->SBYCR
#define WDT c->WDT
#define cpu_name "SH2"

#define SetT(v) (SR = (SR & ~1u) | (bool) (v))
#define GetT() (SR & 1)
#define GetS() ((bool) (SR & 0x002))
#define GetQ() ((bool) (SR & 0x100))
#define GetM() ((bool) (SR & 0x200))
#define SetQ(v) (SR = (SR & ~0x100u) | ((bool) (v) << 8))
#define SetM(v) (SR = (SR & ~0x200u) | ((bool) (v) << 9))
#define GetMAC64() (MACL | ((uint64_t) MACH << 32))
#define SetMAC64(nv) \
	do { \
		uint64_t nv_ = (nv); \
		MACL = nv_; \
		MACH = nv_ >> 32; \
	} while (0)
#define SetPEX(x) SetPEX(c, (x))
#define ClearPEX(x) ClearPEX(c, (x))
#define RecalcPendingIntPEX() RecalcPendingIntPEX(c)
#define GetPendingInt(p) GetPendingInt(c, (p))
#define FRT_Reset() FRT_Reset(c)
#define WDT_StandbyReset() WDT_StandbyReset(c)
#define SCI_Reset() SCI_Reset(c)
#define DMA_RecalcRunning() DMA_RecalcRunning(c)
#define DMA_InBurst() DMA_InBurst(c)

#define MDFN_LIKELY LIKELY
#define MDFN_UNLIKELY UNLIKELY
#define SS_DBGTI(...) ((void) 0)
// Mednafen's messages in sh2_ops.inc go to the machine's.
#define SS_DBG(which, ...) SH2_DBG(__VA_ARGS__)
#define DBG_AddBranchTrace(...) ((void) 0)
#define DebugMode 0
#define EmulateICache eic
#define sign_x_to_s32(bits, v) ((int32_t) ((uint32_t) (v) << (32 - (bits))) >> (32 - (bits)))

typedef uint8_t uint8;
typedef int8_t int8;
typedef uint16_t uint16;
typedef int16_t int16;
typedef uint32_t uint32;
typedef int32_t int32;
typedef uint64_t uint64;
typedef int64_t int64;

#define MemRead8(A, outval) { outval = MemRead(c, (A), 1, 0); }
#define MemRead16(A, outval) { outval = MemRead(c, (A), 2, 0); }
#define MemRead32(A, outval) { outval = MemRead(c, (A), 4, 0); }
#define MemRead16_I(A, outval) { outval = MemRead(c, (A), 2, (c->CCR & CCR_CE) ? -1 : 0); }
#define MemRead32_I(A, outval) { outval = MemRead(c, (A), 4, (c->CCR & CCR_CE) ? -1 : 0); }
#define MemWrite8(A, V) MemWrite(c, (A), (V), 1);
#define MemWrite16(A, V) MemWrite(c, (A), (V), 2);
#define MemWrite32(A, V) MemWrite(c, (A), (V), 4);
#define CHECK_EXIT_RESUME() ((void) 0)
#define ExtBusRead(T, BurstHax, A) ExtBusRead(c, (A), sizeof(T), (BurstHax))
#define CONST_VAR(T, n) const T n
#define RESUME_VAR(T, n) T n

// With instruction-cache emulation (Exact), a 32-bit fetch through the cache every other
// instruction, into IBuffer. Without, fetches read memory directly through the fast map (the cache
// data array for addresses with bit 31 set).
#define FetchIF() \
	{ \
		if (EmulateICache) { \
			Pipe_IF = (uint16_t) c->IBuffer; \
			if (!(PC & 0x2)) { \
				c->IBuffer = FetchLine(c, PC); \
				Pipe_IF = c->IBuffer >> 16; \
			} \
		} else { \
			if (timestamp < (MA_until - ((int32_t) (PC & 0x2) << 28))) \
				timestamp = MA_until; \
			Pipe_IF = *(uint16_t*) (SH7095_FastMap[PC >> SH7095_EXT_MAP_GRAN_BITS] + PC); \
			if (UNLIKELY((int32_t) PC < 0)) \
				Pipe_IF = lineRead(c->Cache[(PC >> 4) & 0x3F].Data[(PC >> 10) & 0x3], PC, 2); \
		} \
		timestamp++; \
	}

#define FetchIF_ForceIBufferFill() \
	{ \
		if (EmulateICache) { \
			c->IBuffer = FetchLine(c, PC & ~2u); \
			Pipe_IF = (uint16_t) c->IBuffer; \
			if (!(PC & 0x2)) \
				Pipe_IF = c->IBuffer >> 16; \
		} else { \
			if (timestamp < MA_until) \
				timestamp = MA_until; \
			Pipe_IF = *(uint16_t*) (SH7095_FastMap[PC >> SH7095_EXT_MAP_GRAN_BITS] + PC); \
			if (UNLIKELY((int32_t) PC < 0)) \
				Pipe_IF = lineRead(c->Cache[(PC >> 4) & 0x3F].Data[(PC >> 10) & 0x3], PC, 2); \
		} \
		timestamp++; \
	}

#define DoID(IntPreventNext) \
	{ \
		uint32_t op = InstrDecodeTab[Pipe_IF]; \
		uint32_t epo = EPending; \
		if (IntPreventNext) { \
			epo &= ~(1u << (PEX_INT + EPENDING_PEXBITS_SHIFT)); \
			if (!(epo & (0xFFu << EPENDING_PEXBITS_SHIFT))) \
				epo = 0; \
		} \
		Pipe_ID = Pipe_IF | (op << 24) | epo; \
	}

#define DoIDIF(IntPreventNext) \
	{ \
		DoID(IntPreventNext); \
		FetchIF(); \
	}

// Not totally correct, but simplifies things (Mednafen).
#define DelayBranch(target_) \
	{ \
		PC = (target_); \
		/* Redecoded from the 16-bit instruction so exceptions aren't taken in the delay slot, and */ \
		/* the second half of the table gives illegal slot instruction exceptions. */ \
		Pipe_ID = (uint16_t) Pipe_ID; \
		Pipe_ID |= (InstrDecodeTab[Pipe_ID] | 0x80) << 24; \
		if (UNLIKELY(PC & 1)) { \
			SetPEX(PEX_CPUADDR); \
		} else { \
			if (EmulateICache) \
				UCRead_IF_Kludge = false; \
			FetchIF_ForceIBufferFill() \
			if (EmulateICache) \
				timestamp -= (PC >> 1) & UCRead_IF_Kludge; \
		} \
	}

#define Branch(need_addbt, target_) \
	{ \
		PC = (target_); \
		if (UNLIKELY(PC & 1)) { \
			SetPEX(PEX_CPUADDR); \
			DoID(false); \
		} else { \
			if (EmulateICache) \
				UCRead_IF_Kludge = false; \
			FetchIF_ForceIBufferFill(); \
			if (EmulateICache) \
				timestamp -= (PC >> 1) & UCRead_IF_Kludge; \
			PC += 2; \
			DoIDIF(false); \
		} \
	}

#define UCDelayBranch(target) \
	{ \
		PC = (target); \
		Pipe_ID = Pipe_IF | ((InstrDecodeTab[Pipe_IF] | 0x80) << 24); \
		timestamp++; \
		if (UNLIKELY(PC & 1)) { \
			SetPEX(PEX_CPUADDR); \
		} else { \
			FetchIF_ForceIBufferFill(); \
		} \
	}

#define UCRelDelayBranch(disp) UCDelayBranch(PC + (disp))

#define CondRelBranch(cond, disp) \
	{ \
		if (cond) \
			Branch(DebugMode, PC + (disp)); \
	}

#define CondRelDelayBranch(cond, disp) \
	{ \
		if (cond) \
			DelayBranch(PC + (disp)); \
	}

#define Exception_ResPow(exnum, vecnum, new_PC) \
	{ \
		timestamp += 2; \
		timestamp = MAX(MA_until, timestamp); \
		MemRead32_I(((vecnum) + 0) << 2, new_PC); \
		MemRead32_I(((vecnum) + 1) << 2, R[15]); \
	}

#define Exception(exnum, vecnum, new_PC) \
	{ \
		timestamp += 2; \
		timestamp = MAX(MA_until, timestamp); \
		R[15] -= 4; \
		MemWrite32(R[15], SR); \
		timestamp++; \
		R[15] -= 4; \
		MemWrite32(R[15], PC); \
		timestamp++; \
		timestamp++; \
		MemRead32_I(VBR + ((vecnum) << 2), new_PC); \
		timestamp++; \
		if (SH2_MODE == SH2_MODE_FASTEST) { \
			c->storm_rte = stormHandler(new_PC); \
		} \
	}

// Fastest: whether the code at A is RTE; NOP.
static bool stormHandler(uint32_t A)
{
	const uintptr_t m = SH7095_FastMap[A >> SH7095_EXT_MAP_GRAN_BITS];
	return !(A & 1) && *(const uint16_t*) (m + A) == 0x002B && *(const uint16_t*) (m + A + 2) == 0x0009;
}

// One step; sel: the op to run (a constant, for the recompiler's per-op handlers), or 0x100 for the
// one in Pipe_ID (the interpreter; it looks again after a spurious exception, SPEPRecover).
#define SH2_OPSEL (sel == 0x100 ? (Pipe_ID >> 24) : sel)
static INLINE void sh2StepSel(struct Sh2* const c, const unsigned sel, const bool eic)
{
SPEPRecover:
	if (UNLIKELY(timestamp >= c->FRT_WDT_NextTS)) {
		FRT_WDT_Update(c);
		FRT_WDT_Recalc_NET(c);
	}
	const uint32_t instr = (uint16_t) Pipe_ID;
	const unsigned instr_nyb1 = (instr >> 4) & 0xF;
	const unsigned instr_nyb2 = (instr >> 8) & 0xF;
	(void) instr_nyb1, (void) instr_nyb2;
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#include "sh2_ops.inc"
#pragma GCC diagnostic pop
}
#undef SH2_OPSEL

static INLINE void sh2Step(struct Sh2* const c)
{
	sh2StepSel(c, 0x100, false);
}

// Exact's step: instruction fetches through the cache.
static NO_INLINE void sh2StepIc(struct Sh2* const c)
{
	sh2StepSel(c, 0x100, true);
}

void sh2StepMaster(void)
{
	sh2Step(&CPU[0]);
}

void sh2StepSlave(void)
{
	sh2Step(&CPU[1]);
}

// One interpreter step of either CPU: with the recompiler on, the only copy of the interpreter in
// use (several inlined copies don't fit the instruction cache together).
static bool TurnIc;
NO_INLINE void sh2StepCpu(struct Sh2* c)
{
	if (TurnIc) sh2StepIc(c); else sh2Step(c);
}


#undef R
#undef PC
#undef SR
#undef GBR
#undef VBR
#undef CtrlRegs
#undef MACH
#undef MACL
#undef PR
#undef SysRegs
#undef timestamp
#undef MA_until
#undef MM_until
#undef WB_until
#undef EPending
#undef Pipe_ID
#undef Pipe_IF
#undef UCRead_IF_Kludge
#undef Standby
#undef ExtHalt
#undef DMACH
#undef DMAOR
#undef SBYCR
#undef WDT

static void slaveEntry(void)
{
	for (;;) {
		SlaveInside = true;
		while (CPU[1].timestamp < SlaveBound) {
			sh2StepIc(&CPU[1]);
		}
		SlaveInside = false;
		co_switch(MainCo);
	}
}

// Exact: the slave on until its timestamp reaches bound (it may stop before a bus access).
void sh2RunSlaveUntil(int32_t bound)
{
	if (CPU[1].timestamp >= bound) {
		return;
	}
	if (SlaveFresh) {
		if (SlaveCo) {
			co_delete(SlaveCo);
		}
		SlaveCo = co_create(1 << 20, slaveEntry);
		SlaveFresh = false;
		SlaveMid = false;
	}
	MainCo = co_active();
	SlaveBound = bound;
	co_switch(SlaveCo);
}

// Before a state is saved: a slave stopped before a bus access finishes its instruction, so the state
// holds whole instructions (as ares synchronizes its threads to save).
void sh2SlaveSettle(void)
{
	if (!SlaveMid || SlaveFresh) {
		return;
	}
	SlaveFinish = true;
	SlaveBound = CPU[1].timestamp;
	MainCo = co_active();
	co_switch(SlaveCo);
	SlaveFinish = false;
}

// ---- Save states

void sh2StateAction(struct Sh2* c, SH2_STATE* sm, bool load)
{
	IDLE_HOOK(c);
	// The CPU's state up to its fixed identity (which, event, vector function).
	SH2_STATE_BYTES(sm, load, c, offsetof(struct Sh2, which));
	if (load) {
		SetCCR(c, c->CCR);
		icClear(c);
		if (c == &CPU[1]) {
			SlaveFresh = true;
		}
	}
}

// ---- For the recompiler (sh2jit.c): the interpreter's decode table, memory access and one step.

const uint8_t* sh2DecodeTab(void)
{
	return InstrDecodeTab;
}

uint32_t sh2JitRead8(struct Sh2* c, uint32_t A) { return MemRead(c, A, 1, 0); }
uint32_t sh2JitRead16(struct Sh2* c, uint32_t A) { return MemRead(c, A, 2, 0); }
uint32_t sh2JitRead32(struct Sh2* c, uint32_t A) { return MemRead(c, A, 4, 0); }
// Balanced's instruction fetch of the 32 bits at A through the cache, for the recompiler's code.
uint32_t sh2JitFetch(struct Sh2* c, uint32_t A)
{
	c->IBuffer = MemRead(c, A, 4, 1);
	return c->IBuffer;
}
// The fetch for code that took the words at A from memory when it was compiled: not done (1) when
// the cache holds that line with other words.
uint32_t sh2JitFetchIf(struct Sh2* c, uint32_t A)
{
	if (!(A >> 29) && (c->CCR & CCR_CE)) {
		struct Sh2CacheEntry* cent = &c->Cache[(A >> 4) & 0x3F];
		const int way = Cache_FindWay(cent, A & (0x7FFFFu << 10));
		if (way >= 0 && !icSame(cent->Data[way], A & 0x07FFFFF0)) {
			return 1;
		}
	}
	sh2JitFetch(c, A);
	return 0;
}
// Whether the cache holds line A or line A + 2 with words other than memory's (nothing done).
uint32_t sh2JitStale(struct Sh2* c, uint32_t A)
{
	for (uint32_t a = A; a <= A + 2; a += 2) {
		struct Sh2CacheEntry* cent = &c->Cache[(a >> 4) & 0x3F];
		const int way = Cache_FindWay(cent, a & (0x7FFFFu << 10));
		if (way >= 0 && !icSame(cent->Data[way], a & 0x07FFFFF0)) {
			return 1;
		}
	}
	return 0;
}
uint32_t sh2JitRead16I(struct Sh2* c, uint32_t A) { return MemRead(c, A, 2, (c->CCR & CCR_CE) ? -1 : 0); }
uint32_t sh2JitRead32I(struct Sh2* c, uint32_t A) { return MemRead(c, A, 4, (c->CCR & CCR_CE) ? -1 : 0); }
void sh2JitWrite8(struct Sh2* c, uint32_t A, uint32_t V) { MemWrite(c, A, V, 1); }
void sh2JitWrite16(struct Sh2* c, uint32_t A, uint32_t V) { MemWrite(c, A, V, 2); }
void sh2JitWrite32(struct Sh2* c, uint32_t A, uint32_t V) { MemWrite(c, A, V, 4); }

#ifdef SH2_PCPROF
// A profiling build's count of steps by PC (SH2_PCPROF), printed by sh2PcProfReport().
static struct { uint32_t pc; uint64_t n; } PcProf[2][1 << 20];
static uint64_t PcProfTotal[2];
void sh2PcProf(unsigned w, uint32_t pc)
{
	unsigned i = (pc >> 1) & ((1 << 20) - 1);
	while (PcProf[w][i].n && PcProf[w][i].pc != pc) {
		i = (i + 1) & ((1 << 20) - 1);
	}
	PcProf[w][i].pc = pc;
	PcProf[w][i].n++;
	PcProfTotal[w]++;
}

void sh2PcProfReport(void)
{
	for (unsigned w = 0; w < 2; w++) {
		printf("%s: %llu steps\n", w ? "slave" : "master", (unsigned long long) PcProfTotal[w]);
		for (int k = 0; k < 30; k++) {
			unsigned best = 0;
			for (unsigned i = 0; i < (1u << 20); i++) {
				if (PcProf[w][i].n > PcProf[w][best].n) {
					best = i;
				}
			}
			if (!PcProf[w][best].n) {
				break;
			}
			const uint32_t pc = PcProf[w][best].pc - 4;
			const uint16_t word = *(const uint16_t*) (SH7095_FastMap[pc >> SH7095_EXT_MAP_GRAN_BITS] + pc);
			printf("  %08x %04x op %02x %5.2f%%\n", pc, word, InstrDecodeTab[word], 100.0 * PcProf[w][best].n / PcProfTotal[w]);
			PcProf[w][best].n = 0;
		}
	}
}
#endif

// ---- Wait loops
//
// Much of the SH-2s' time goes to wait loops that look only at their own CPU: the slave polling its
// free-running timer's flags for the master's signal, the master polling a flag in its cache for an
// interrupt handler to set. Each time round such a loop leaves the CPU as it was, its times aside (and
// registers that only count the turns), so stepping through it is wasted work. A loop is found when a
// CPU comes back to the same PC three times (A, B, C) and C is B moved on as B was from A, checked
// byte for byte, with no bus access, register write or timer read in the turn (park_ops).
//
// The slave then parks: it stops being stepped while the master runs on, noting the time the slave
// would have caught up to. Before anything could tell the difference (the end of the frame's run,
// anything from outside reading or changing it, its timer or watchdog nearing an event, its loop's
// code changing) it's brought up to date: whole turns by arithmetic, the rest by real steps.
//
// The master, which drives the time, skips instead: at its loop's head, whole turns go by arithmetic
// up to just before the next event (or the parked slave's or its own timer's limit), and it steps on
// from there as usual, reaching the event at the same step as without skipping. Only while the slave
// is parked or off, so nothing else touches the bus meanwhile. Anything from outside that changes the
// master ends it.
//
// Exact: the same state and the same order of everything as without. What reaches a CPU from outside
// without changing what it does (its DMA controller's idle updates, a new interrupt level that leaves
// EPending as it was) doesn't end either.

enum { IDLE_WINDOW = 64 };

// The times (int32_t fields) that move on with the CPU; FRT.lastts and the counters go separately.
static const uint16_t IdleTimeOffs[] = {
	offsetof(struct Sh2, timestamp),
	offsetof(struct Sh2, MA_until),
	offsetof(struct Sh2, MM_until),
	offsetof(struct Sh2, write_finish_timestamp),
	offsetof(struct Sh2, WB_until[0]),
	offsetof(struct Sh2, WB_until[1]),
	offsetof(struct Sh2, WB_until[2]),
	offsetof(struct Sh2, WB_until[3]),
	offsetof(struct Sh2, WB_until[4]),
	offsetof(struct Sh2, WB_until[5]),
	offsetof(struct Sh2, WB_until[6]),
	offsetof(struct Sh2, WB_until[7]),
	offsetof(struct Sh2, WB_until[8]),
	offsetof(struct Sh2, WB_until[9]),
	offsetof(struct Sh2, WB_until[10]),
	offsetof(struct Sh2, WB_until[11]),
	offsetof(struct Sh2, WB_until[12]),
	offsetof(struct Sh2, WB_until[13]),
	offsetof(struct Sh2, WB_until[14]),
	offsetof(struct Sh2, WB_until[15]),
	offsetof(struct Sh2, divide_finish_timestamp),
	// Only bus accesses and the DMA controller use these, and neither happens in the loop.
	offsetof(struct Sh2, BSC.sdram_finish_time),
	offsetof(struct Sh2, BSC.last_mem_time),
	offsetof(struct Sh2, DMA_Timestamp),
	offsetof(struct Sh2, DMA_SGEndTimestamp),
};
enum { IDLE_NTIMES = sizeof(IdleTimeOffs) / sizeof(IdleTimeOffs[0]), IDLE_NCORE = 21 };

static struct IdleLoop {
	uint32_t countdown;  // ticks (idleTick()) to the next try
	uint32_t backoff;
	uint32_t head;       // the PC it comes back to
	unsigned arrivals;
	unsigned budget;     // steps left to come back in
	uint32_t ops;        // park_ops at A
	int32_t D;           // the time once round
	int32_t dt[IDLE_NTIMES];
	int32_t dlast;       // FRT.lastts's
	uint32_t dR[16];     // the registers' (counters that nothing in the loop looks at)
	// The fields that move (times and counters, all 32-bit): offsets and amounts once round.
	unsigned nmove;
	uint16_t moveOff[IDLE_NTIMES + 16];
	uint32_t moveBy[IDLE_NTIMES + 16];
	int32_t evts, evNextTS;  // idleEventTS() for FRT_WDT_NextTS == evNextTS
	uint32_t minPC, maxPC;
	const uint8_t* code; // the loop's code, and a copy
	unsigned codeLen;
	uint8_t codeCopy[IDLE_WINDOW];
	struct Sh2 a, b;
	uint64_t found, turns;
} Idle[2];

static bool MasterTried;

// The parked slave's.
static struct {
	int32_t target;  // the master's time the slave would have caught up to
	int32_t evts;    // its timer's or watchdog's next event, or the next FRT_WDT_NextTS
	int32_t limit;   // parked while the target stays under this
	uint64_t steps;
} Park;

bool sh2IdleOn = true;

static void idleReset(void)
{
	for (unsigned w = 0; w < 2; w++) {
		IdleMode[w] = IDLE_OFF;
		Idle[w].countdown = Idle[w].backoff = 1;
	}
}

// From B: the memory around the head, where its code is.
static void idleWatch(struct IdleLoop* I)
{
	const uint32_t lo = I->head - IDLE_WINDOW / 2;
	I->code = NULL;
	if ((int32_t) lo >= 0 && (lo >> SH7095_EXT_MAP_GRAN_BITS) == ((lo + IDLE_WINDOW - 1) >> SH7095_EXT_MAP_GRAN_BITS)) {
		I->code = (const uint8_t*) (SH7095_FastMap[lo >> SH7095_EXT_MAP_GRAN_BITS] + lo);
		memcpy(I->codeCopy, I->code, IDLE_WINDOW);
	}
}

static INLINE int32_t* idleTime(struct Sh2* c, unsigned i)
{
	return (int32_t*) ((uint8_t*) c + IdleTimeOffs[i]);
}

// The parts compared: everything saved but the cache lines (changed only by counted operations).
static void idleCopy(struct Sh2* d, const struct Sh2* c)
{
	memcpy(d, c, offsetof(struct Sh2, Cache));
	memcpy(&d->Cache_LRU, &c->Cache_LRU, offsetof(struct Sh2, which) - offsetof(struct Sh2, Cache_LRU));
}

static bool idleSame(const struct Sh2* d, const struct Sh2* c)
{
	return !memcmp(d, c, offsetof(struct Sh2, Cache)) &&
	       !memcmp(&d->Cache_LRU, &c->Cache_LRU, offsetof(struct Sh2, which) - offsetof(struct Sh2, Cache_LRU));
}

// FRT_WDT_Update() over clocks with no event on the way: the counters move on by what they count.
static void idleClocks(struct Sh2* c, uint32_t clocks)
{
	const uint32_t pre = c->FRT_WDT_ClockDivider;
	c->FRT_WDT_ClockDivider += clocks;
	c->FRT.lastts += clocks;
	if ((c->FRT.TCR & 0x3) != 0x3) {
		const unsigned s = 3 + ((c->FRT.TCR & 0x3) << 1);
		c->FRT.FRC += (c->FRT_WDT_ClockDivider >> s) - (pre >> s);
	}
	if (c->WDT.WTCSR & 0x28) {
		const unsigned s = wdt_cstab[c->WDT.WTCSR & 0x7];
		c->WDT.WTCNT += (c->FRT_WDT_ClockDivider >> s) - (pre >> s);
	}
}

// n more turns of the loop.
static void idleTurns(const struct IdleLoop* I, struct Sh2* c, int32_t n)
{
	for (unsigned i = 0; i < I->nmove; i++) {
		uint32_t* const f = (uint32_t*) ((uint8_t*) c + I->moveOff[i]);
		*f += (uint32_t) n * I->moveBy[i];
	}
	if (I->dlast) {
		idleClocks(c, (uint32_t) n * I->D);
	}
}

static void idleMoves(struct IdleLoop* I)
{
	I->nmove = 0;
	for (unsigned i = 0; i < 16; i++) {
		if (I->dR[i]) {
			I->moveOff[I->nmove] = offsetof(struct Sh2, R[0]) + i * 4;
			I->moveBy[I->nmove++] = I->dR[i];
		}
	}
	for (unsigned i = 0; i < IDLE_NTIMES; i++) {
		if (I->dt[i]) {
			I->moveOff[I->nmove] = IdleTimeOffs[i];
			I->moveBy[I->nmove++] = I->dt[i];
		}
	}
}

// When the free-running timer next matches a compare register or overflows, or the watchdog
// overflows (FRT_ClockFRC(), FRT_WDT_Update()), or the step's own check comes due.
static int32_t idleEventTS(const struct Sh2* c)
{
	int64_t ev = c->FRT_WDT_NextTS;
	if ((c->FRT.TCR & 0x3) != 0x3) {
		const unsigned s = 3 + ((c->FRT.TCR & 0x3) << 1);
		uint32_t k = 0x10000 - c->FRT.FRC;
		for (unsigned i = 0; i < 2; i++) {
			uint32_t ki = (uint16_t) (c->FRT.OCR[i] - c->FRT.FRC);
			k = MIN(k, ki ? ki : 0x10000u);
		}
		ev = MIN(ev, c->FRT.lastts + ((int64_t) k << s) - (c->FRT_WDT_ClockDivider & ((1u << s) - 1)));
	}
	if (c->WDT.WTCSR & 0x28) {
		const unsigned s = wdt_cstab[c->WDT.WTCSR & 0x7];
		ev = MIN(ev, c->FRT.lastts + ((int64_t) (0x100 - c->WDT.WTCNT) << s) - (c->FRT_WDT_ClockDivider & ((1u << s) - 1)));
	}
	return (int32_t) MAX(ev, INT32_MIN + 1);
}

// Whole turns from c's time while staying under bound and two turns clear of its timer's next event.
static int64_t idleTurnsUnder(const struct IdleLoop* I, const struct Sh2* c, int64_t bound, int32_t evts)
{
	const int64_t n = (bound - 1 - c->timestamp) / I->D;
	return MIN(n, ((int64_t) evts - c->timestamp) / I->D - 2);
}

// The general registers an instruction reads (bit 16: it's add #imm,Rn, which reads only its own Rn),
// for the few kinds a wait loop is made of; -1 for anything else.
static int32_t idleReads(uint16_t w)
{
	const unsigned n = (w >> 8) & 0xF, m = (w >> 4) & 0xF;
	switch (w >> 12) {
	case 0x0:
		if (w == 0x0009 || (w & 0xF0FF) == 0x0029) {
			return 0;  // nop, movt
		}
		if ((w & 0xF) >= 0xC && (w & 0xF) <= 0xE) {
			return (1 << m) | 1;  // mov.x @(R0,Rm),Rn
		}
		return -1;
	case 0x2:
		if ((w & 0xF) >= 0x8 && (w & 0xF) <= 0xB) {
			return (1 << m) | (1 << n);  // tst, and, xor, or
		}
		return -1;
	case 0x3:
		switch (w & 0xF) {
		case 0x0: case 0x2: case 0x3: case 0x6: case 0x7: case 0x8: case 0xC:
			return (1 << m) | (1 << n);  // cmp/xx, sub, add
		}
		return -1;
	case 0x4:
		if ((w & 0xFF) == 0x11 || (w & 0xFF) == 0x15) {
			return 1 << n;  // cmp/pz, cmp/pl
		}
		return -1;
	case 0x5:
		return 1 << m;  // mov.l @(disp,Rm),Rn
	case 0x6:
		return 1 << m;  // mov.x @Rm(+),Rn, mov, not, swap, negc, neg, extu, exts
	case 0x7:
		return (1 << n) | 0x10000;  // add #imm,Rn
	case 0x8:
		switch (n) {
		case 0x4: case 0x5:
			return 1 << m;  // mov.b/w @(disp,Rm),R0
		case 0x8:
			return 1;  // cmp/eq #imm,R0
		case 0x9: case 0xB: case 0xD: case 0xF:
			return 0;  // bt, bf, bt/s, bf/s
		}
		return -1;
	case 0x9: case 0xA: case 0xD: case 0xE:
		return 0;  // mov.w @(disp,PC),Rn, bra, mov.l @(disp,PC),Rn, mov #imm,Rn
	case 0xC:
		switch (n) {
		case 0x4: case 0x5: case 0x6:
			return 0;  // mov.x @(disp,GBR),R0
		case 0x8: case 0x9: case 0xA: case 0xB:
			return 1;  // tst, and, xor, or #imm,R0
		}
		return -1;
	}
	return -1;
}

// Registers that change by the same amount every turn are counters the loop may skip ahead in only
// when nothing in the loop reads them but their own add #imm.
static bool idleCountersOk(const struct IdleLoop* I, const uint8_t* code, uint32_t lo, uint32_t first, uint32_t last)
{
	uint32_t counters = 0;
	for (unsigned i = 0; i < 16; i++) {
		counters |= (uint32_t) (I->dR[i] != 0) << i;
	}
	if (!counters) {
		return true;
	}
	for (uint32_t A = first; A <= last; A += 2) {
		uint16_t w;
		memcpy(&w, code + (A - lo), 2);
		const int32_t r = idleReads(w);
		if (r < 0) {
			return false;
		}
		if ((r & 0xFFFF & counters) && !(r & 0x10000)) {
			return false;
		}
	}
	return true;
}

static void idleFail(unsigned w)
{
	IdleMode[w] = IDLE_OFF;
	Idle[w].backoff = MIN(Idle[w].backoff * 2, 256u);
	Idle[w].countdown = Idle[w].backoff;
}

static void idleTry(unsigned w);

// Every IDLE_TICK master steps: each CPU not in a loop counts down (in ticks) to its next try.
static uint32_t IdleTick = 1;
enum { IDLE_TICK = 16 };

static NO_INLINE void idleTick(void)
{
	IdleTick = IDLE_TICK;
	for (unsigned w = 0; w < 2; w++) {
		if (!IdleMode[w] && !--Idle[w].countdown) {
			idleTry(w);
		}
	}
}

static void idleTry(unsigned w)
{
	const struct Sh2* c = &CPU[w];
	struct IdleLoop* I = &Idle[w];
	if (!sh2IdleOn || c->timestamp == SH2_TS_DISABLED || (int32_t) c->PC < 0) {
		I->countdown = 256;
		return;
	}
	IdleMode[w] = IDLE_DETECT;
	I->head = c->PC;
	I->arrivals = 1;
	I->budget = 256;
	I->ops = c->park_ops;
	idleCopy(&I->a, c);
}

// The CPU is back at the head: B, C, or not a loop.
static void idleArrive(unsigned w)
{
	struct Sh2* c = &CPU[w];
	struct IdleLoop* I = &Idle[w];
	if (c->park_ops != I->ops) {
		idleFail(w);
		return;
	}
	if (I->arrivals == 1) {
		idleCopy(&I->b, c);
		idleWatch(I);
		I->arrivals = 2;
		I->budget = 256;
		I->minPC = I->maxPC = c->PC;
		return;
	}
	// C: is it B moved on by one turn as B was from A?
	const struct Sh2* a = &I->a;
	struct Sh2* b = &I->b;
	const int32_t D = b->timestamp - a->timestamp;
	bool ok = D > 0 && D < 0x10000;
	for (unsigned i = 0; ok && i < IDLE_NTIMES; i++) {
		const int32_t d = *idleTime(b, i) - *idleTime((struct Sh2*) a, i);
		ok = d == D || (d == 0 && (i >= IDLE_NCORE || *idleTime(b, i) <= b->timestamp));
		I->dt[i] = d;
	}
	I->dlast = b->FRT.lastts - a->FRT.lastts;
	ok = ok && (I->dlast == 0 || I->dlast == D);
	for (unsigned i = 0; i < 16; i++) {
		I->dR[i] = b->R[i] - a->R[i];
	}
	// Its code (what it fetched, from memory, not the cache's data array) in the window watched since
	// B, unchanged.
	const uint32_t wlo = I->head - IDLE_WINDOW / 2;
	const uint32_t lo = I->minPC - 4, hi = I->maxPC + 6;
	ok = ok && I->code && lo >= wlo && hi <= wlo + IDLE_WINDOW && !memcmp(I->code, I->codeCopy, IDLE_WINDOW) &&
	     idleCountersOk(I, I->codeCopy, wlo, I->minPC - 4, I->maxPC - 2);
	if (ok) {
		I->D = D;
		idleMoves(I);
		idleTurns(I, b, 1);
		ok = idleSame(b, c);
	}
	if (!ok) {
		// Maybe the first turn was different: try again from B and C, a few times.
		if (++I->arrivals > 5) {
			idleFail(w);
			return;
		}
		idleCopy(&I->a, &I->b);
		idleCopy(&I->b, c);
		idleWatch(I);
		I->budget = 256;
		I->minPC = I->maxPC = c->PC;
		return;
	}
	I->code += lo - wlo;
	I->codeLen = hi - lo;
	memmove(I->codeCopy, I->codeCopy + (lo - wlo), I->codeLen);
	I->backoff = 1;
	I->found++;
	I->evNextTS = c->FRT_WDT_NextTS;
	I->evts = idleEventTS(c);
	IdleMode[w] = IDLE_ON;
	if (w) {
		Park.evts = idleEventTS(c);
		Park.limit = (int32_t) MAX((int64_t) Park.evts - 2 * D, INT32_MIN + 1);
	}
}

// Brings the parked slave up to Park.target and unparks it.
static NO_INLINE void parkSync(void)
{
	struct Sh2* c = &CPU[1];
	struct IdleLoop* I = &Idle[1];
	const int32_t target = Park.target;
	IdleMode[1] = IDLE_OFF;
	I->countdown = 1;
	// Its code changed since the last check (by the master's last step or the events before it; it
	// was caught up to the target before both): the old code for the catching up.
	uint8_t now[IDLE_WINDOW];
	const bool changed = memcmp(I->code, I->codeCopy, I->codeLen);
	if (changed) {
		memcpy(now, I->code, I->codeLen);
		memcpy((uint8_t*) I->code, I->codeCopy, I->codeLen);
	}
	const int64_t n = idleTurnsUnder(I, c, target, Park.evts);
	if (n > 0) {
		idleTurns(I, c, (int32_t) n);
		I->turns += n;
	}
	while (target > c->timestamp) {
		sh2StepCpu(c);
		Park.steps++;
	}
	if (changed) {
		memcpy((uint8_t*) I->code, now, I->codeLen);
	}
}

// A new interrupt level that leaves EPending as it was goes in without ending a loop (which looks at
// the level only through EPending: RecalcPendingIntPEX() counts in park_ops).
static bool idleQuietIRL(struct Sh2* c, unsigned level)
{
	const uint8_t irl = c->IRL;
	const uint32_t ep = c->EPending;
	const uint32_t ops = c->park_ops;
	c->IRL = level;
	(RecalcPendingIntPEX)(c);
	c->park_ops = ops;
	if (c->EPending == ep) {
		return true;
	}
	c->IRL = irl;
	c->EPending = ep;
	return false;
}

static void idleHook(struct Sh2* c)
{
	const unsigned w = c->which;
	if (IdleMode[w] == IDLE_ON) {
		if (w) {
			parkSync();
		} else {
			IdleMode[0] = IDLE_OFF;
			Idle[0].countdown = 1;
		}
	} else if (IdleMode[w] == IDLE_DETECT) {
		idleFail(w);
	}
}

// After a master step, with the slave's IdleMode on: detect (stepping it as usual meanwhile), or stay
// parked.
static NO_INLINE void parkAfterMaster(void)
{
	struct Sh2* c = &CPU[1];
	struct IdleLoop* I = &Idle[1];
	if (IdleMode[1] == IDLE_ON) {
		IdleDirty &= ~2;
		if (UNLIKELY(memcmp(I->code, I->codeCopy, I->codeLen))) {
			parkSync();
		} else {
			Park.target = CPU[0].timestamp;
			if (UNLIKELY(Park.target >= Park.limit)) {
				parkSync();
			}
			return;
		}
	}
	while (CPU[0].timestamp > c->timestamp) {
		sh2StepCpu(c);
		if (IdleMode[1] == IDLE_DETECT) {
			I->minPC = MIN(I->minPC, c->PC);
			I->maxPC = MAX(I->maxPC, c->PC);
			if (c->PC == I->head) {
				idleArrive(1);
				if (IdleMode[1] == IDLE_ON) {
					Park.target = CPU[0].timestamp;
					if (Park.target >= Park.limit) {
						parkSync();
						continue;
					}
					return;
				}
			} else if (!--I->budget) {
				idleFail(1);
			}
		}
	}
}

// After a master step, with the master's IdleMode on: detect, or at the loop's head skip whole turns.
static NO_INLINE void masterIdle(const int32_t next_event_ts)
{
	struct Sh2* c = &CPU[0];
	struct IdleLoop* I = &Idle[0];
	if (c->PC != I->head) {
		if (IdleMode[0] == IDLE_DETECT) {
			I->minPC = MIN(I->minPC, c->PC);
			I->maxPC = MAX(I->maxPC, c->PC);
			if (!--I->budget) {
				idleFail(0);
			}
		}
		return;
	}
	if (IdleMode[0] == IDLE_DETECT) {
		idleArrive(0);
		if (IdleMode[0] != IDLE_ON) {
			return;
		}
	}
	// Nothing from outside has changed it since C (that ends this), so it's C some turns on, unless it
	// did something else meanwhile (an event of its timer) or its code changed.
	if (c->park_ops != I->ops || ((IdleDirty & 1) && memcmp(I->code, I->codeCopy, I->codeLen))) {
		IdleMode[0] = IDLE_OFF;
		I->countdown = 1;
		return;
	}
	IdleDirty &= ~1;
	// Skipped steps must all end before the next event (the slice ends at the first that doesn't), and
	// nothing else may use the bus: the slave parked (its target stays under its limit) or off.
	int64_t bound = next_event_ts;
	if (IdleMode[1] == IDLE_ON) {
		bound = MIN(bound, Park.limit);
	} else if (CPU[1].timestamp != SH2_TS_DISABLED) {
		return;
	}
	if (SH7095_mem_timestamp > c->timestamp) {
		return;
	}
	// (Once a slice: the bound stays where it is till the next.)
	MasterTried = true;
	if (c->FRT_WDT_NextTS != I->evNextTS) {
		I->evNextTS = c->FRT_WDT_NextTS;
		I->evts = idleEventTS(c);
	}
	const int64_t n = idleTurnsUnder(I, c, bound, I->evts);
	if (n > 0) {
		idleTurns(I, c, (int32_t) n);
		I->turns += n;
		if (IdleMode[1] == IDLE_ON) {
			Park.target = c->timestamp;
		}
	}
}

void sh2IdleStats(uint64_t found[2], uint64_t turns[2], uint64_t* steps)
{
	for (unsigned w = 0; w < 2; w++) {
		found[w] = Idle[w].found;
		turns[w] = Idle[w].turns;
	}
	*steps = Park.steps;
}

void sh2ParkSync(void)
{
	if (IdleMode[1] == IDLE_ON) {
		parkSync();
	}
}

// Balanced and Fast: the master runs a turn of some cycles, then the slave catches up to it (or stays
// parked), with its own bus time: the bus is the master's again after (no waiting on each other).
static NO_INLINE int32_t runTurns(const int32_t* next_event_ts, const int32_t turn)
{
	int32_t eff_ts;
	IdleDirty = 3;
	MasterTried = false;
	do {
		const int32_t until = MIN(*next_event_ts, CPU[0].timestamp + turn);
		do {
			if (TurnIc) sh2StepIc(&CPU[0]); else sh2Step(&CPU[0]);
			if (UNLIKELY(CPU[0].DMA_PenaltyKludgeAccum)) {
				CPU[0].timestamp += CPU[0].DMA_PenaltyKludgeAccum;
				CPU[0].DMA_PenaltyKludgeAccum = 0;
			}
			if (UNLIKELY(IdleMode[0])) {
				if (IdleMode[0] == IDLE_DETECT || (CPU[0].PC == Idle[0].head && !MasterTried)) {
					masterIdle(*next_event_ts);
				}
			}
			if (UNLIKELY(!--IdleTick)) {
				idleTick();
			}
		} while (CPU[0].timestamp < until && SH7095_mem_timestamp < *next_event_ts);
		if (LIKELY(IdleMode[1] == IDLE_ON && !(IdleDirty & 2) && CPU[0].timestamp < Park.limit)) {
			Park.target = CPU[0].timestamp;
		} else if (CPU[0].timestamp > CPU[1].timestamp) {
			const int32_t bus = SH7095_mem_timestamp;
			SH7095_mem_timestamp = CPU[1].timestamp;
			if (LIKELY(!IdleMode[1])) {
				while (LIKELY(CPU[0].timestamp > CPU[1].timestamp)) {
					if (TurnIc) sh2StepIc(&CPU[1]); else sh2Step(&CPU[1]);
				}
			} else {
				parkAfterMaster();
			}
			SH7095_mem_timestamp = MAX(bus, SH7095_mem_timestamp);
		}
		eff_ts = CPU[0].timestamp;
		if (SH7095_mem_timestamp > eff_ts) {
			eff_ts = SH7095_mem_timestamp;
		} else {
			SH7095_mem_timestamp = eff_ts;
		}
	} while (LIKELY(eff_ts < *next_event_ts));
	return eff_ts;
}

// runTurns with the recompiler: its code ends the master's turns and runs the slave's catch-ups too
// (sh2jit.c Turn); this goes on where it hands back. jit_held: it handed back during a catch-up,
// with the slave's bus time.
//
// Wait loops as in runTurns. A CPU is tried when it comes back here twice near the same PC; while
// one is being checked or is in its loop, the interpreter steps it (what the checks count happens
// there), and with the slave so the master's turns end here (jit_solo).
static uint32_t JitLastPC[2];
static unsigned MasterAway;

static void jitIdleTick(void)
{
	for (unsigned w = 0; w < 2; w++) {
		if (!IdleMode[w]) {
			const uint32_t pc = CPU[w].PC;
			if (pc - JitLastPC[w] + IDLE_WINDOW / 2 < IDLE_WINDOW && !--Idle[w].countdown) {
				idleTry(w);
			}
			JitLastPC[w] = pc;
		}
	}
}

// Fastest: a slave that takes an interrupt whose handler is RTE; NOP, at the same place each time,
// goes nowhere until the interrupt's level drops, which it sees only at its next catch-up: it moves on
// to the master's time (or its timer's next event) at once. Its stack already holds what each round
// writes there; the bus timings of the rounds are left out.
NO_INLINE bool sh2SlaveStorm(int32_t bound)
{
	struct Sh2* const c = &CPU[1];
	if (((c->Pipe_ID >> EPENDING_PEXBITS_SHIFT) & 0xFF) != 1u << PEX_INT) {
		return false;
	}
	if (c->storm_seen && c->storm_rte && c->PC == c->storm_pc && c->SR == c->storm_sr && c->R[15] == c->storm_r15 && (GetPendingInt)(c, NULL) > ((c->SR >> 4) & 0xF)) {
		const int32_t t = MIN(bound, c->FRT_WDT_NextTS);
		if (t > c->timestamp) {
			c->timestamp = t;
			return t >= bound;
		}
		return false;
	}
	c->storm_pc = c->PC;
	c->storm_sr = c->SR;
	c->storm_r15 = c->R[15];
	c->storm_seen = true;
	c->storm_rte = false;
	return false;
}

static NO_INLINE int32_t jitTurns(const int32_t* next_event_ts, const int32_t turn)
{
	struct Sh2* const m = &CPU[0];
	int32_t eff_ts;
	IdleDirty = 3;
	MasterTried = false;
	do {
		m->jit_turn_until = MIN(*next_event_ts, m->timestamp + turn);
		do {
			// (In its loop but with the slave at work, nothing can be skipped: native code.)
			if (UNLIKELY(IdleMode[0]) && (IdleMode[0] == IDLE_DETECT || (!MasterTried && (IdleMode[1] == IDLE_ON || CPU[1].timestamp == SH2_TS_DISABLED)))) {
				sh2StepCpu(m);
				if (UNLIKELY(m->DMA_PenaltyKludgeAccum)) {
					m->timestamp += m->DMA_PenaltyKludgeAccum;
					m->DMA_PenaltyKludgeAccum = 0;
				}
				if (IdleMode[0] == IDLE_DETECT) {
					masterIdle(*next_event_ts);
				} else if (m->PC == Idle[0].head) {
					MasterAway = 0;
					masterIdle(*next_event_ts);
				} else if (++MasterAway > 1024) {
					// It left its loop: native code again.
					MasterAway = 0;
					IdleMode[0] = IDLE_OFF;
					Idle[0].countdown = 1;
				}
				continue;
			}
			m->jit_solo = IdleMode[1] != 0;
			if (!sh2JitRun(m, 0)) {
				sh2StepCpu(m);
			}
			if (UNLIKELY(m->DMA_PenaltyKludgeAccum)) {
				m->timestamp += m->DMA_PenaltyKludgeAccum;
				m->DMA_PenaltyKludgeAccum = 0;
			}
			jitIdleTick();
		} while (!m->jit_held && m->timestamp < m->jit_turn_until && SH7095_mem_timestamp < *next_event_ts);
		if (LIKELY(!m->jit_held && IdleMode[1] == IDLE_ON && !(IdleDirty & 2) && m->timestamp < Park.limit)) {
			Park.target = m->timestamp;
		} else if (m->jit_held || m->timestamp > CPU[1].timestamp) {
			int32_t bus = SH7095_mem_timestamp;
			if (m->jit_held) {
				bus = m->jit_bus;
				m->jit_held = 0;
			} else {
				SH7095_mem_timestamp = CPU[1].timestamp;
			}
			if (LIKELY(!IdleMode[1])) {
				while (LIKELY(m->timestamp > CPU[1].timestamp)) {
					if (UNLIKELY(((CPU[1].Pipe_ID >> 24) | 0x80) == 0xFF) && SH2_MODE == SH2_MODE_FASTEST && sh2SlaveStorm(m->timestamp)) {
						break;
					}
					if (!sh2JitRun(&CPU[1], 1)) {
						sh2StepCpu(&CPU[1]);
					}
				}
			} else {
				parkAfterMaster();
			}
			SH7095_mem_timestamp = MAX(bus, SH7095_mem_timestamp);
		}
		eff_ts = m->timestamp;
		if (SH7095_mem_timestamp > eff_ts) {
			eff_ts = SH7095_mem_timestamp;
		} else {
			SH7095_mem_timestamp = eff_ts;
		}
	} while (LIKELY(eff_ts < *next_event_ts));
	return eff_ts;
}

// The run loop's inner part (sat.c RunLoop, after Mednafen's) with both CPUs' steps inlined: the
// master a step, the slave until it catches up, until the bus time reaches the next event.
int32_t sh2RunSlice(const int32_t* next_event_ts)
{
	int32_t eff_ts;
	Sync = SH2_MODE == SH2_MODE_EXACT;
	TurnIc = SH2_MODE == SH2_MODE_BALANCED;
	if (!Sync) {
		return sh2JitOn ? jitTurns(next_event_ts, SH2_TURN()) : runTurns(next_event_ts, SH2_TURN());
	}
	// Exact (Mednafen's loop with instruction-cache emulation): a master step, then the slave up to
	// it; inside the step the slave catches up before each of the master's bus accesses.
	do {
#ifdef SH2_PCPROF
		sh2PcProf(0, CPU[0].PC);
#endif
		sh2StepIc(&CPU[0]);
		if (UNLIKELY(CPU[0].DMA_PenaltyKludgeAccum)) {
			CPU[0].timestamp += CPU[0].DMA_PenaltyKludgeAccum;
			CPU[0].DMA_PenaltyKludgeAccum = 0;
		}
		sh2RunSlaveUntil(CPU[0].timestamp);
		eff_ts = CPU[0].timestamp;
		if (SH7095_mem_timestamp > eff_ts) {
			eff_ts = SH7095_mem_timestamp;
		} else {
			SH7095_mem_timestamp = eff_ts;
		}
	} while (LIKELY(eff_ts < *next_event_ts));
	return eff_ts;
}

// MAC.W @Rm+,@Rn+ after its DoIDIF (the recompiler's), as sh2_ops.inc does it.
void sh2JitMacW(struct Sh2* c, uint32_t nm)
{
	const unsigned n = (nm >> 4) & 0xF, m = nm & 0xF;
	int16_t m0, m1;
	m1 = MemRead(c, c->R[n], 2, 0);
	c->R[n] += 2;
	m0 = MemRead(c, c->R[m], 2, 0);
	c->R[m] += 2;
	c->MA_until = MAX(c->MA_until, c->MM_until);
	c->MM_until = c->MA_until + 2;
	if (c->SR & 0x002) {
		const int32_t b = (int32_t) m0 * m1;
		uint64_t sum = (int64_t) (int32_t) c->MACL + b;
		if (sum > 0x000000007FFFFFFFULL && sum < 0xFFFFFFFF80000000ULL) {
			c->MACH |= 1;
			sum = b < 0 ? 0x80000000ULL : 0x7FFFFFFFULL;
		}
		c->MACL = (uint32_t) sum;
	} else {
		const uint64_t sum = (c->MACL | ((uint64_t) c->MACH << 32)) + (uint64_t) ((int64_t) m0 * m1);
		c->MACL = (uint32_t) sum;
		c->MACH = (uint32_t) (sum >> 32);
	}
	c->timestamp++;
}

// MAC.L @Rm+,@Rn+ after its DoIDIF (the recompiler's), as sh2_ops.inc does it.
static void MacLSum(struct Sh2* c, int32_t m0, int32_t m1)
{
	uint64_t a, b, sum;
	a = c->MACL | ((uint64_t) c->MACH << 32);
	b = (int64_t) m0 * m1;
	sum = a + b;
	if ((c->SR & 0x002) && sum > 0x00007FFFFFFFFFFFULL && sum < 0xFFFF800000000000ULL) {
		if ((int32_t) (m0 ^ m1) < 0) {
			sum = 0xFFFF800000000000ULL;
		} else {
			sum = 0x00007FFFFFFFFFFFULL;
		}
	}
	c->MACL = sum;
	c->MACH = sum >> 32;
}

void sh2JitMacL(struct Sh2* c, uint32_t nm)
{
	const unsigned n = (nm >> 4) & 0xF, m = nm & 0xF;
	int32_t m0, m1;
	m1 = MemRead(c, c->R[n], 4, 0);
	c->R[n] += 4;
	m0 = MemRead(c, c->R[m], 4, 0);
	c->R[m] += 4;
	c->MA_until = MAX(c->MA_until, c->MM_until);
	c->MM_until = c->MA_until + 4;
	MacLSum(c, m0, m1);
	c->timestamp++;
}

// MAC.L's sum when it saturates (S), for Fastest's compiled code: m1 from @Rn, m0 from @Rm.
void sh2JitMacLSum(struct Sh2* c, uint32_t m1, uint32_t m0)
{
	MacLSum(c, m0, m1);
}

// LDC Rm,SR's body (the recompiler's).
void sh2JitLdcSr(struct Sh2* c, uint32_t v)
{
	c->SR = v & 0x3F3;
	(RecalcPendingIntPEX)(c);
}
