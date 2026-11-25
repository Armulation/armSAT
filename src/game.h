/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GAME_H
#define GAME_H

#include <stdbool.h>
#include <stdint.h>

struct Disc;

struct SatGame {
	char sgid[17];       // product code
	char sgname[0x71];   // title
	char sgarea[0x11];   // area letters
	uint8_t fdId[16];    // Mednafen's ID of the (first) disc
	bool saturn;         // a Saturn disc header with a known area
	unsigned area;       // SMPC_AREA_*
	int cartType;        // CART_*, when cartKnown
	bool cartKnown;
	uint32_t hacks;      // HORRIBLEHACK_*
};

void satIdentify(struct Disc* d, struct SatGame* g);

#endif
