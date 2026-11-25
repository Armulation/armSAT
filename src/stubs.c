/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Temporary stand-ins for the parts not ported yet (VDP1, CD block, SCSP, cartridge slot), so the
 * rest runs. Each goes when its port lands. */
#include "parts.h"

// ---- VDP1: an idle VDP1 with nothing drawn
void VDP1_Init(void) {}
void VDP1_Reset(bool powering_up) { (void) powering_up; }
sscpu_timestamp_t VDP1_Update(sscpu_timestamp_t timestamp) { return timestamp + 1000; }
void VDP1_AdjustTS(int32_t delta) { (void) delta; }
void VDP1_Write_CheckDrawSlowdown(uint32_t A, sscpu_timestamp_t time_thing) { (void) A, (void) time_thing; }
void VDP1_Read_CheckDrawSlowdown(uint32_t A, sscpu_timestamp_t time_thing) { (void) A, (void) time_thing; }
void VDP1_Write8_DB(uint32_t A, uint16_t DB) { (void) A, (void) DB; }
void VDP1_Write16_DB(uint32_t A, uint16_t DB) { (void) A, (void) DB; }
uint16_t VDP1_Read16_DB(uint32_t A)
{
	// EDSR: the last drawing ended.
	if ((A & 0x1FFFFF) == 0x100010) {
		return 0x0002;
	}
	return 0;
}
void VDP1_SetHBVB(sscpu_timestamp_t event_timestamp, bool new_hb_status, bool new_vb_status) { (void) event_timestamp, (void) new_hb_status, (void) new_vb_status; }
bool VDP1_GetLine(int line, uint16_t* buf, unsigned w, uint32_t rot_x, uint32_t rot_y, uint32_t rot_xinc, uint32_t rot_yinc)
{
	(void) line, (void) rot_x, (void) rot_y, (void) rot_xinc, (void) rot_yinc;
	memset(buf, 0, w * sizeof(*buf));
	return false;
}

// ---- CD block: no disc, the tray closed
void CDB_Init(void) {}
void CDB_SetDisc(bool tray_open, struct Disc* disc) { (void) tray_open, (void) disc; }
void CDB_Write_DBM(uint32_t offset, uint16_t DB, uint16_t mask) { (void) offset, (void) DB, (void) mask; }
uint16_t CDB_Read(uint32_t offset) { (void) offset; return 0; }
void CDB_Reset(bool powering_up) { (void) powering_up; }
sscpu_timestamp_t CDB_Update(sscpu_timestamp_t timestamp) { return timestamp + 100000; }
void CDB_ResetTS(void) {}
void CDB_SetClockRatio(uint32_t ratio) { (void) ratio; }

// ---- SCSP and 68000: silent
void SOUND_Init(void) {}
void SOUND_Reset(bool powering_up) { (void) powering_up; }
void SOUND_Reset68K(void) {}
void SOUND_Set68KActive(bool active) { (void) active; }
uint16_t SOUND_Read16(uint32_t A) { (void) A; return 0; }
void SOUND_Write8(uint32_t A, uint8_t V) { (void) A, (void) V; }
void SOUND_Write16(uint32_t A, uint16_t V) { (void) A, (void) V; }
sscpu_timestamp_t SOUND_Update(sscpu_timestamp_t timestamp) { return timestamp + 100000; }
void SOUND_AdjustTS(int32_t delta) { (void) delta; }
void SOUND_StartFrame(void) {}
int32_t SOUND_FlushOutput(int16_t* buf, int32_t capacity) { (void) buf, (void) capacity; return 0; }
void SOUND_SetClockRatio(uint32_t ratio) { (void) ratio; }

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
