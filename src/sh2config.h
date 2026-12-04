/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The Saturn's side of the SH-2 core: what the core calls, and where it finds the machine's state. */
#ifndef SH2CONFIG_H
#define SH2CONFIG_H

#include "sat.h"

// The bus controller's three areas (A: the external address; DB: the data bus in and out).
#define SH2_BUS_CS0(A, DB, size, write, burstHax, dmaHax) satBusCs0((A), (DB), (size), (write), (burstHax), (dmaHax))
#define SH2_BUS_CS12(A, DB, size, write, burstHax, dmaHax) satBusCs12((A), (DB), (size), (write), (burstHax), (dmaHax))
#define SH2_BUS_CS3(A, DB, size, write, burstHax, dmaHax) satBusCs3((A), (DB), (size), (write), (burstHax), (dmaHax))

// The SH-2s' DMA runs as a machine event, at a timestamp or disabled.
#define SH2_TS_DISABLED SS_EVENT_DISABLED_TS
#define SH2_DMA_EVENT(c, ts) SS_SetEventNT(&events[(c)->event_id_dma], (ts))

#define SH2_MODE satMode
#define SH2_TURN() satTurn()
#define SH2_NO_DMA_PENALTY (ss_horrible_hacks & HORRIBLEHACK_NOSH2DMAPENALTY)
// The RAM the recompiler reads and writes in line (the high work RAM, 1 MiB at 0x06000000).
#define SH2_JIT_RAM WorkRAMH
extern uint16_t WorkRAMH[0x80000];

#define SH2_DBG(...) SS_DBG(SS_DBG_WARNING | SS_DBG_SH2, __VA_ARGS__)

#define SH2_STATE struct StateMem
#define SH2_STATE_BYTES(sm, load, p, n) stateBytes((sm), (load), (p), (n))

#endif
