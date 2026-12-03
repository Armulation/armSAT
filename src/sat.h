/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the Saturn's parts share: types, the event list (after Mednafen's ss.h/ss.cpp) and memory. */
#ifndef SAT_H
#define SAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define INLINE inline __attribute__((always_inline))
#define NO_INLINE __attribute__((noinline))

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "armSAT expects a little-endian host"
#endif

typedef int32_t sscpu_timestamp_t;

enum {
	SS_EVENT__SYNFIRST = 0,
	SS_EVENT_SH2_M_DMA,
	SS_EVENT_SH2_S_DMA,
	SS_EVENT_SCU_DMA,
	SS_EVENT_SCU_DSP,
	SS_EVENT_SMPC,
	SS_EVENT_VDP1,
	SS_EVENT_VDP2,
	SS_EVENT_CDB,
	SS_EVENT_SOUND,
	SS_EVENT_CART,
	SS_EVENT_MIDSYNC,
	SS_EVENT__SYNLAST,
	SS_EVENT__COUNT,
};

typedef sscpu_timestamp_t (*ss_event_handler)(const sscpu_timestamp_t timestamp);

struct event_list_entry {
	sscpu_timestamp_t event_time;
	struct event_list_entry* prev;
	struct event_list_entry* next;
	ss_event_handler event_handler;
};

extern struct event_list_entry events[SS_EVENT__COUNT];
#define SS_EVENT_DISABLED_TS 0x7FFFFFFF

void SS_SetEventNT(struct event_list_entry* e, const sscpu_timestamp_t next_timestamp);
void SS_RequestMLExit(void);
void SS_RequestEHLExit(void);
void ForceEventUpdates(const sscpu_timestamp_t timestamp);
void SS_Reset(bool powering_up);
// Runs the events due by the bus time (for memory handlers whose state the events change).
void satCheckEventsByMemTS(void);

// Memory as the SH-2s see it: 16-bit units in host order, each a big-endian halfword (Mednafen's
// ne16 layout), so a halfword read is one load and the fast map serves instruction fetches.
#define SH7095_EXT_MAP_GRAN_BITS 16
extern uintptr_t SH7095_FastMap[1u << (32 - SH7095_EXT_MAP_GRAN_BITS)];
void SS_SetPhysMemMap(uint32_t Astart, uint32_t Aend, uint16_t* ptr, uint32_t length, bool is_writeable);

static INLINE uint8_t ne16_rbo_be8(const void* base, size_t off) { return ((const uint8_t*) base)[off ^ 1]; }
static INLINE uint16_t ne16_rbo_be16(const void* base, size_t off) { return *(const uint16_t*) ((const uint8_t*) base + off); }
static INLINE uint32_t ne16_rbo_be32(const void* base, size_t off)
{
	const uint16_t* p = (const uint16_t*) ((const uint8_t*) base + off);
	return (uint32_t) p[0] << 16 | p[1];
}
static INLINE void ne16_wbo_be8(void* base, size_t off, uint8_t v) { ((uint8_t*) base)[off ^ 1] = v; }
static INLINE void ne16_wbo_be16(void* base, size_t off, uint16_t v) { *(uint16_t*) ((uint8_t*) base + off) = v; }
static INLINE void ne16_wbo_be32(void* base, size_t off, uint32_t v)
{
	uint16_t* p = (uint16_t*) ((uint8_t*) base + off);
	p[0] = v >> 16;
	p[1] = v;
}

// Bus access from the SH-2s' bus controller (sat.c): the data bus value DB in and out.
void satBusCs0(uint32_t A, uint32_t* DB, unsigned size, bool write, bool burstHax, int32_t* dmaHax);
void satBusCs12(uint32_t A, uint32_t* DB, unsigned size, bool write, bool burstHax, int32_t* dmaHax);
void satBusCs3(uint32_t A, uint32_t* DB, unsigned size, bool write, bool burstHax, int32_t* dmaHax);

// Save states: a flat stream of named blocks.
struct StateMem {
	uint8_t* data;
	size_t len;
	size_t pos;
	bool failed;
};
void stateBytes(struct StateMem* sm, bool load, void* p, size_t n);
#define STATE_VAR(sm, load, v) stateBytes((sm), (load), &(v), sizeof(v))

// How closely the emulation follows the hardware. Exact gives Mednafen's results. Balanced runs the
// chips in longer steps: DMA that isn't running doesn't tick, the sound CPU and chip catch up every 512
// cycles instead of 128, and the slave SH-2 runs in turns of 64 cycles behind the master, on its own
// bus time. Fast takes turns of 256 and leaves out the SH-2s' data cache for the work RAMs and the BIOS
// (reads come from memory, at a hit's time). Fastest is Fast without the timing the others share: with
// the recompiler, an instruction takes one cycle whatever it waits on in the others, the work RAM is
// read and written in line, and a turn ends only where a block of code does. It trades accuracy for
// speed and is not checked against the others. Set before satInit(); satModeNamed() takes "fastest",
// "fast", "balanced" or "exact" (any case), else Exact.
enum { SAT_MODE_FASTEST = -1, SAT_MODE_FAST, SAT_MODE_BALANCED, SAT_MODE_EXACT };
// The SH-2s' turn in cycles (0 in Exact).
int satTurn(void);
extern int satMode;

// Where the recompiler's code came from in the high work RAM (a byte per word, nonzero where a
// compiled block took its instructions), so a write there drops the code; and, by 256 bytes, how
// often an SH-2 has written over its code there (code that changes itself is compiled to compare
// its instructions with memory as it runs instead).
extern uint8_t satCodeMap[0x80000];
extern uint8_t satCodeSmc[0x1000];
enum { SAT_CODE_SMC = 3 };
extern void (*satCodeDrop)(void);
void satCodeChanged(void);
void satCodeHit(uint32_t A);
// A write to a work RAM: the lines noted in its cache set go for both SH-2s when they may be the one
// written (sh2.h ic_ok, ic_way; compared by the work RAM's offset).
extern uint32_t* satIcOk[2];
extern uint16_t* satIcK[2];
extern uint32_t (*satIcWay[2])[4];
extern uint8_t satIcLines[0x10000];  // nonzero where a line with this offset may be noted
static INLINE void satIcWrite(uint32_t A)
{
	if (LIKELY(!satIcLines[(A >> 4) & 0xFFFF])) {
		return;
	}
	satIcLines[(A >> 4) & 0xFFFF] = 0;
	const unsigned s = (A >> 4) & 0x3F;
	for (unsigned c = 0; c < 2; c++) {
		if (!((satIcOk[c][s] ^ A) & 0x000FFFF0)) {
			satIcOk[c][s] = 1;
			satIcK[c][s] = 0;
		}
		uint32_t* const w = satIcWay[c][s];
		for (unsigned k = 0; k < 4; k++) {
			if (!((w[k] ^ A) & 0x000FFFF0)) {
				w[k] = 1;
			}
		}
	}
}
static INLINE void satCodeWrite(uint32_t A, unsigned size)
{
	satIcWrite(A);
	if (UNLIKELY(satCodeMap[(A & 0xFFFFF) >> 1] | satCodeMap[((A + size - 1) & 0xFFFFF) >> 1])) {
		satCodeChanged();
	}
}
static INLINE void satCodeWriteCpu(uint32_t A, unsigned size)
{
	satIcWrite(A);
	if (UNLIKELY(satCodeMap[(A & 0xFFFFF) >> 1] | satCodeMap[((A + size - 1) & 0xFFFFF) >> 1])) {
		satCodeHit(A);
	}
}
int satModeNamed(const char* name);

// Debug output (SATDBG=mask).
extern uint32_t ss_dbg_mask;
void SS_DBG(uint32_t which, const char* format, ...) __attribute__((format(printf, 2, 3)));
enum {
	SS_DBG_ERROR = 1u << 0,
	SS_DBG_WARNING = 1u << 1,
	SS_DBG_M68K = 1u << 2,
	SS_DBG_SH2 = 1u << 3,
	SS_DBG_SH2_REGW = 1u << 4,
	SS_DBG_SH2_CACHE = 1u << 5,
	SS_DBG_SH2_CACHE_NOISY = 1u << 6,
	SS_DBG_SH2_EXCEPT = 1u << 7,
	SS_DBG_SH2_DMARACE = 1u << 8,
	SS_DBG_SCU = 1u << 9,
	SS_DBG_SCU_REGW = 1u << 10,
	SS_DBG_SCU_INT = 1u << 11,
	SS_DBG_SCU_DSP = 1u << 13,
	SS_DBG_SMPC = 1u << 14,
	SS_DBG_SMPC_REGW = 1u << 15,
	SS_DBG_BIOS = 1u << 16,
	SS_DBG_CDB = 1u << 17,
	SS_DBG_CDB_REGW = 1u << 18,
	SS_DBG_VDP1 = 1u << 19,
	SS_DBG_VDP1_REGW = 1u << 20,
	SS_DBG_VDP1_VRAMW = 1u << 21,
	SS_DBG_VDP1_FBW = 1u << 22,
	SS_DBG_VDP1_RACE = 1u << 23,
	SS_DBG_VDP2 = 1u << 24,
	SS_DBG_VDP2_REGW = 1u << 25,
	SS_DBG_SCSP = 1u << 26,
	SS_DBG_SCSP_REGW = 1u << 27,
	SS_DBG_SCSP_MOBUF = 1u << 28,
};

// Mednafen's per-game workarounds, kept for the games that need them.
enum {
	HORRIBLEHACK_NOSH2DMALINE106 = 1u << 0,
	HORRIBLEHACK_NOSH2DMAPENALTY = 1u << 1,
	HORRIBLEHACK_VDP1VRAM5000FIX = 1u << 2,
	HORRIBLEHACK_VDP1RWDRAWSLOWDOWN = 1u << 3,
	HORRIBLEHACK_VDP1INSTANT = 1u << 4,
};
extern uint32_t ss_horrible_hacks;

#endif
