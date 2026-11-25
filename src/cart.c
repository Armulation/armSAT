/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The cartridge slot. A C port of Mednafen 1.32.1's ss/cart.cpp and cart/backup.cpp, extram.cpp,
 * rom.cpp and cs1ram.cpp:
 *
 *   Mednafen Sega Saturn Emulation Module
 *   Copyright (C) 2016-2019 Mednafen Team
 *
 *   This program is free software; you can redistribute it and/or modify it under the terms of the
 *   GNU General Public License as published by the Free Software Foundation; either version 2 of the
 *   License, or (at your option) any later version.
 *
 * Not ported: the Action Replay, ST-V and bootable ROM cartridges. */
#include <stdlib.h>

#include "parts.h"

typedef void (*CartRW)(uint32_t A, uint16_t* DB);

static struct {
	CartRW Read16, Write8, Write16;
} CS01_RW[0x30], CS2M_RW[0x20];  // CS0/CS1 by A >> 20; CS2 by (A >> 1) & 0x1F

static int CartType;
static void (*CartReset)(bool powering_up);
static void (*CartState)(struct StateMem* sm, bool load);

static void DummyRead(uint32_t A, uint16_t* DB)
{
	// *DB stays as it is (open bus).
	(void) DB;
	SS_DBG(SS_DBG_WARNING, "[CART] Unknown read from 0x%08x\n", A);
}

static void DummyWrite(uint32_t A, uint16_t* DB)
{
	SS_DBG(SS_DBG_WARNING, "[CART] Unknown write to 0x%08x(DB=0x%04x)\n", A, *DB);
}

static void CS01_SetRW8W16(uint32_t Astart, uint32_t Aend, CartRW r16, CartRW w8, CartRW w16)
{
	for (unsigned i = (Astart - 0x02000000) >> 20; i <= (Aend - 0x02000000) >> 20; i++) {
		if (r16) {
			CS01_RW[i].Read16 = r16;
		}
		if (w8) {
			CS01_RW[i].Write8 = w8;
		}
		if (w16) {
			CS01_RW[i].Write16 = w16;
		}
	}
}

static void CS2M_SetRW8W16(uint8_t Ostart, uint8_t Oend, CartRW r16, CartRW w8, CartRW w16)
{
	for (int i = Ostart >> 1; i <= Oend >> 1; i++) {
		if (r16) {
			CS2M_RW[i].Read16 = r16;
		}
		if (w8) {
			CS2M_RW[i].Write8 = w8;
		}
		if (w16) {
			CS2M_RW[i].Write16 = w16;
		}
	}
}

// ---- Backup memory (512 KiB, on the odd bytes)

static uint8_t ExtBackupRAM[0x80000];
static bool ExtBackupRAM_Dirty;

// (Mednafen TODO: check mirroring.)
static void ExtBackupRAM_Read16(uint32_t A, uint16_t* DB)
{
	uint8_t* const ptr = ExtBackupRAM + ((A >> 1) & 0x7FFFF);
	*DB = (*ptr << 0) | 0xFF00;
	if ((A & ~1) == 0x04FFFFFE) {
		*DB = 0x21;
	}
}

static void ExtBackupRAM_Write(uint32_t A, uint16_t* DB)
{
	uint8_t* const ptr = ExtBackupRAM + ((A >> 1) & 0x7FFFF);
	if (A & 1) {
		if (*ptr != (uint8_t) *DB) {
			ExtBackupRAM_Dirty = true;
			*ptr = (uint8_t) *DB;
		}
	}
}

static void ExtBackupRAM_State(struct StateMem* sm, bool load)
{
	STATE_VAR(sm, load, ExtBackupRAM);
	if (load) {
		ExtBackupRAM_Dirty = true;
	}
}

static void Backup_Init(void)
{
	static const uint8_t init[0x10] = { 0x42, 0x61, 0x63, 0x6B, 0x55, 0x70, 0x52, 0x61, 0x6D, 0x20, 0x46, 0x6F, 0x72, 0x6D, 0x61, 0x74 };
	memset(ExtBackupRAM, 0x00, sizeof(ExtBackupRAM));
	for (unsigned i = 0; i < 0x200; i += 0x10) {
		memcpy(ExtBackupRAM + i, init, 0x10);
	}
	ExtBackupRAM_Dirty = false;
	CS01_SetRW8W16(0x04000000, 0x04FFFFFF, ExtBackupRAM_Read16, ExtBackupRAM_Write, ExtBackupRAM_Write);
	CartState = ExtBackupRAM_State;
}

// ---- Extended RAM (1 or 4 MiB)

static uint16_t ExtRAM[0x200000];
static size_t ExtRAM_Mask;
static uint8_t Cart_ID;

static INLINE void ExtRAM_RW(uint32_t A, uint16_t* DB, unsigned size, bool IsWrite)
{
	const uint32_t mask = (size == 2) ? 0xFFFF : (0xFF << (((A & 1) ^ 1) << 3));
	uint16_t* const ptr = (uint16_t*) ((uint8_t*) ExtRAM + (A & ExtRAM_Mask));
	if (IsWrite) {
		*ptr = (*ptr & ~mask) | (*DB & mask);
	} else {
		*DB = *ptr;
	}
}

static void ExtRAM_Read16(uint32_t A, uint16_t* DB) { ExtRAM_RW(A, DB, 2, false); }
static void ExtRAM_Write8(uint32_t A, uint16_t* DB) { ExtRAM_RW(A, DB, 1, true); }
static void ExtRAM_Write16(uint32_t A, uint16_t* DB) { ExtRAM_RW(A, DB, 2, true); }

static void CartID_Read(uint32_t A, uint16_t* DB)
{
	if ((A & ~1) == 0x04FFFFFE) {
		*DB = Cart_ID;
	}
}

static void ExtRAM_Reset(bool powering_up)
{
	if (powering_up) {
		memset(ExtRAM, 0, sizeof(ExtRAM));  // (Mednafen TODO: test.)
	}
}

static void ExtRAM_State(struct StateMem* sm, bool load)
{
	const size_t pcount = (Cart_ID == 0x5C) ? 0x100000 : 0x040000;
	stateBytes(sm, load, &ExtRAM[0x000000], pcount * sizeof(uint16_t));
	stateBytes(sm, load, &ExtRAM[0x100000], pcount * sizeof(uint16_t));
}

static void ExtRAM_Init(bool R4MiB)
{
	if (R4MiB) {
		Cart_ID = 0x5C;
		ExtRAM_Mask = 0x3FFFFE;
	} else {
		Cart_ID = 0x5A;
		ExtRAM_Mask = 0x27FFFE;
	}
	SS_SetPhysMemMap(0x02400000, 0x025FFFFF, ExtRAM + (0x000000 / sizeof(uint16_t)), (R4MiB ? 0x200000 : 0x080000), true);
	SS_SetPhysMemMap(0x02600000, 0x027FFFFF, ExtRAM + (0x200000 / sizeof(uint16_t)), (R4MiB ? 0x200000 : 0x080000), true);
	CS01_SetRW8W16(0x02400000, 0x027FFFFF, ExtRAM_Read16, ExtRAM_Write8, ExtRAM_Write16);
	CS01_SetRW8W16(0x04F00000, 0x04FFFFFF, CartID_Read, NULL, NULL);
	CartReset = ExtRAM_Reset;
	CartState = ExtRAM_State;
}

// ---- ROM (2 MiB)

static uint16_t ROM[0x100000];

static void ROM_Read(uint32_t A, uint16_t* DB)
{
	// (Mednafen TODO: check mirroring.)
	*DB = *(uint16_t*) ((uint8_t*) ROM + (A & 0x1FFFFE));
}

static void ROM_Init(const uint8_t* rom, size_t size)
{
	memset(ROM, 0xFF, sizeof(ROM));
	for (size_t i = 0; i < 0x100000 && i * 2 + 1 < size; i++) {
		ROM[i] = (uint16_t) rom[i * 2] << 8 | rom[i * 2 + 1];
	}
	SS_SetPhysMemMap(0x02000000, 0x03FFFFFF, ROM, 0x200000, false);
	CS01_SetRW8W16(0x02000000, 0x03FFFFFF, ROM_Read, NULL, NULL);
}

// ---- 16 MiB of RAM on CS1

static uint16_t* CS1RAM;

static INLINE void CS1RAM_RW(uint32_t A, uint16_t* DB, unsigned size, bool IsWrite)
{
	const uint32_t mask = (size == 2) ? 0xFFFF : (0xFF << (((A & 1) ^ 1) << 3));
	uint16_t* const ptr = (uint16_t*) ((uint8_t*) CS1RAM + (A & 0x00FFFFFE));
	if (IsWrite) {
		*ptr = (*ptr & ~mask) | (*DB & mask);
	} else {
		*DB = *ptr;
	}
}

static void CS1RAM_Read16(uint32_t A, uint16_t* DB) { CS1RAM_RW(A, DB, 2, false); }
static void CS1RAM_Write8(uint32_t A, uint16_t* DB) { CS1RAM_RW(A, DB, 1, true); }
static void CS1RAM_Write16(uint32_t A, uint16_t* DB) { CS1RAM_RW(A, DB, 2, true); }

static void CS1RAM_Reset(bool powering_up)
{
	if (powering_up) {
		memset(CS1RAM, 0, 0x1000000);
	}
}

static void CS1RAM_State(struct StateMem* sm, bool load)
{
	stateBytes(sm, load, CS1RAM, 0x1000000);
}

static void CS1RAM_Init(void)
{
	if (!CS1RAM) {
		CS1RAM = calloc(1, 0x1000000);
	}
	SS_SetPhysMemMap(0x04000000, 0x04FFFFFF, CS1RAM, 0x1000000, true);
	CS01_SetRW8W16(0x04000000, 0x04FFFFFF, CS1RAM_Read16, CS1RAM_Write8, CS1RAM_Write16);
	CartReset = CS1RAM_Reset;
	CartState = CS1RAM_State;
}

// ---- The slot

void CART_Init(int type, const uint8_t* rom, size_t romSize)
{
	CS01_SetRW8W16(0x02000000, 0x04FFFFFF, DummyRead, DummyWrite, DummyWrite);
	CS2M_SetRW8W16(0x00, 0x3F, DummyRead, DummyWrite, DummyWrite);
	CartReset = NULL;
	CartState = NULL;
	CartType = type;
	switch (type) {
	default:
		CartType = CART_NONE;
		break;
	case CART_BACKUP_MEM:
		Backup_Init();
		break;
	case CART_EXTRAM_1M:
	case CART_EXTRAM_4M:
		ExtRAM_Init(type == CART_EXTRAM_4M);
		break;
	case CART_ROM_18811:
	case CART_ROM_19367:
		ROM_Init(rom, romSize);
		break;
	case CART_CS1RAM_16M:
		CS1RAM_Init();
		break;
	}
}

int CART_Type(void)
{
	return CartType;
}

void CART_Reset(bool powering_up)
{
	if (CartReset) {
		CartReset(powering_up);
	}
}

sscpu_timestamp_t CART_Update(sscpu_timestamp_t timestamp)
{
	(void) timestamp;
	return SS_EVENT_DISABLED_TS;
}

void CART_AdjustTS(int32_t delta)
{
	(void) delta;
}

uint8_t* CART_BackupMemory(size_t* size)
{
	*size = CartType == CART_BACKUP_MEM ? sizeof(ExtBackupRAM) : 0;
	return CartType == CART_BACKUP_MEM ? ExtBackupRAM : NULL;
}

bool CART_GetClearNVDirty(void)
{
	bool ret = ExtBackupRAM_Dirty;
	ExtBackupRAM_Dirty = false;
	return ret;
}

void CART_StateAction(struct StateMem* sm, bool load)
{
	int type = CartType;
	STATE_VAR(sm, load, type);
	if (load && type != CartType) {
		sm->failed = true;
		return;
	}
	if (CartState) {
		CartState(sm, load);
	}
}

void CART_CS01_Read16_DB(uint32_t A, uint16_t* DB) { CS01_RW[(A >> 20) - (0x02000000 >> 20)].Read16(A, DB); }
void CART_CS01_Write8_DB(uint32_t A, uint16_t* DB) { CS01_RW[(A >> 20) - (0x02000000 >> 20)].Write8(A, DB); }
void CART_CS01_Write16_DB(uint32_t A, uint16_t* DB) { CS01_RW[(A >> 20) - (0x02000000 >> 20)].Write16(A, DB); }
void CART_CS2_Read16_DB(uint32_t A, uint16_t* DB) { CS2M_RW[(A >> 1) & 0x1F].Read16(A, DB); }
void CART_CS2_Write8_DB(uint32_t A, uint16_t* DB) { CS2M_RW[(A >> 1) & 0x1F].Write8(A, DB); }
void CART_CS2_Write16_DB(uint32_t A, uint16_t* DB) { CS2M_RW[(A >> 1) & 0x1F].Write16(A, DB); }
