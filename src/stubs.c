/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Temporary stand-ins for the parts not ported yet (cartridge slot), so the
 * rest runs. Each goes when its port lands. */
#include "parts.h"

// ---- Cartridge slot: empty (open bus)
void CART_Init(void) {}
void CART_Reset(bool powering_up) { (void) powering_up; }
sscpu_timestamp_t CART_Update(sscpu_timestamp_t timestamp) { (void) timestamp; return SS_EVENT_DISABLED_TS; }
void CART_AdjustTS(int32_t delta) { (void) delta; }
void CART_CS01_Read16_DB(uint32_t A, uint16_t* DB) { (void) A, (void) DB; }
void CART_CS01_Write8_DB(uint32_t A, uint16_t* DB) { (void) A, (void) DB; }
void CART_CS01_Write16_DB(uint32_t A, uint16_t* DB) { (void) A, (void) DB; }
void CART_CS2_Read16_DB(uint32_t A, uint16_t* DB) { (void) A, (void) DB; }
void CART_CS2_Write8_DB(uint32_t A, uint16_t* DB) { (void) A, (void) DB; }
void CART_CS2_Write16_DB(uint32_t A, uint16_t* DB) { (void) A, (void) DB; }

// ---- Save states
void stateBytes(struct StateMem* sm, bool load, void* p, size_t n)
{
	if (sm->failed) {
		return;
	}
	if (load) {
		if (sm->pos + n > sm->len) {
			sm->failed = true;
			return;
		}
		memcpy(p, sm->data + sm->pos, n);
	} else if (sm->data) {
		if (sm->pos + n > sm->len) {
			sm->failed = true;
			return;
		}
		memcpy(sm->data + sm->pos, p, n);
	}
	sm->pos += n;
}
