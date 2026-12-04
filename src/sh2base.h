/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What the SH-2 core shares with the machine around it: helpers, how memory is laid out for the fast
 * map, and the accuracy modes. */
#ifndef SH2BASE_H
#define SH2BASE_H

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
#error "the SH-2 core expects a little-endian host"
#endif

// Memory as the SH-2s see it: 16-bit units in host order, each a big-endian halfword (Mednafen's
// ne16 layout), so a halfword read is one load and the fast map serves instruction fetches. The
// machine fills the fast map: for each 64 KiB of the 27-bit external space, the host address of its
// memory minus the SH-2 address (a dummy page where there's none).
#define SH7095_EXT_MAP_GRAN_BITS 16
extern uintptr_t SH7095_FastMap[1u << (32 - SH7095_EXT_MAP_GRAN_BITS)];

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

// How closely the SH-2s follow the hardware (the machine's choice; see its own description).
enum { SH2_MODE_FASTEST = -1, SH2_MODE_FAST, SH2_MODE_BALANCED, SH2_MODE_EXACT };

#endif
