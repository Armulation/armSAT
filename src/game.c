/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * What a disc is: its product code, title and areas from its header, Mednafen's ID of it (an MD5
 * of its table of contents and first 512 sectors), its region, and from Mednafen's tables
 * (gamedb.inc) the cartridge it wants and its workarounds. After Mednafen 1.32.1's ss.cpp
 * (CalcGameID, DetectRegion) and db.cpp (DB_Lookup, DB_LookupHH), GPL-2.0-or-later. */
#include <stdio.h>

#include "disc.h"
#include "game.h"
#include "parts.h"

#include "gamedb.inc"

// ---- MD5 (RFC 1321)

struct Md5 {
	uint32_t s[4];
	uint64_t len;
	uint8_t buf[64];
};

static uint32_t rol(uint32_t x, int n)
{
	return (x << n) | (x >> (32 - n));
}

static void md5Block(struct Md5* m, const uint8_t* p)
{
	static const uint32_t K[64] = {
		0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
		0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
		0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
		0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
		0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
		0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
		0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
		0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
	};
	static const int R[16] = { 7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21 };
	uint32_t w[16];
	for (int i = 0; i < 16; i++) {
		w[i] = p[i * 4] | (p[i * 4 + 1] << 8) | (p[i * 4 + 2] << 16) | ((uint32_t) p[i * 4 + 3] << 24);
	}
	uint32_t a = m->s[0], b = m->s[1], c = m->s[2], d = m->s[3];
	for (int i = 0; i < 64; i++) {
		uint32_t f;
		int g;
		if (i < 16) {
			f = (b & c) | (~b & d);
			g = i;
		} else if (i < 32) {
			f = (d & b) | (~d & c);
			g = (5 * i + 1) & 15;
		} else if (i < 48) {
			f = b ^ c ^ d;
			g = (3 * i + 5) & 15;
		} else {
			f = c ^ (b | ~d);
			g = (7 * i) & 15;
		}
		uint32_t t = d;
		d = c;
		c = b;
		b = b + rol(a + f + K[i] + w[g], R[(i >> 4) * 4 + (i & 3)]);
		a = t;
	}
	m->s[0] += a;
	m->s[1] += b;
	m->s[2] += c;
	m->s[3] += d;
}

static void md5Start(struct Md5* m)
{
	m->s[0] = 0x67452301;
	m->s[1] = 0xefcdab89;
	m->s[2] = 0x98badcfe;
	m->s[3] = 0x10325476;
	m->len = 0;
}

static void md5Update(struct Md5* m, const void* data, size_t n)
{
	const uint8_t* p = data;
	while (n) {
		size_t at = m->len & 63;
		size_t take = MIN(n, 64 - at);
		memcpy(m->buf + at, p, take);
		m->len += take;
		p += take;
		n -= take;
		if (!(m->len & 63)) {
			md5Block(m, m->buf);
		}
	}
}

static void md5U32(struct Md5* m, uint32_t v)
{
	uint8_t b[4] = { (uint8_t) v, (uint8_t) (v >> 8), (uint8_t) (v >> 16), (uint8_t) (v >> 24) };
	md5Update(m, b, 4);
}

static void md5Finish(struct Md5 m, uint8_t out[16])
{
	uint64_t bits = m.len * 8;
	static const uint8_t pad[64] = { 0x80 };
	md5Update(&m, pad, ((m.len & 63) < 56 ? 56 : 120) - (m.len & 63));
	for (int i = 0; i < 8; i++) {
		uint8_t b = bits >> (i * 8);
		md5Update(&m, &b, 1);
	}
	for (int i = 0; i < 4; i++) {
		for (int j = 0; j < 4; j++) {
			out[i * 4 + j] = m.s[i] >> (j * 8);
		}
	}
}

// ---- The disc

// A data sector's 2048 bytes (Mednafen's CDInterface::ReadSectors): its mode, 0 when it isn't
// mode 1 or mode 2 form 1 (no EDC check here).
static int readSector(struct Disc* d, const struct Toc* toc, int32_t lba, uint8_t* out)
{
	static const uint8_t sync[12] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
	uint8_t raw[2352 + 96];
	int track = tocFindTrackByLba(toc, lba);
	if (!track || !(toc->tracks[track].control & SUBQ_CTRLF_DATA)) {
		return 0;
	}
	discReadRaw(d, lba, raw);
	if (memcmp(raw, sync, 12)) {
		return 0;
	}
	int mode = raw[15];
	if (mode != 1 && mode != 2) {
		return 0;
	}
	if (mode == 2 && (raw[18] & 0x20)) {
		return 0;
	}
	memcpy(out, raw + (mode == 2 ? 24 : 16), 2048);
	return mode;
}

static void trim(char* s)
{
	for (char* p = s; *p; p++) {
		if ((unsigned char) *p < 0x20) {
			*p = ' ';
		}
	}
	size_t n = strlen(s);
	while (n && s[n - 1] == ' ') {
		s[--n] = 0;
	}
	size_t lead = strspn(s, " ");
	memmove(s, s + lead, strlen(s + lead) + 1);
}

// Listed in Mednafen's order of preference for discs of several areas.
static const struct {
	char c;
	unsigned area;
	const char* secstr;
} areas[] = {
	{ 'U', SMPC_AREA_NA, "For USA and CANADA." },
	{ 'J', SMPC_AREA_JP, "For JAPAN." },
	{ 'K', SMPC_AREA_KR, "For KOREA." },
	{ 'E', SMPC_AREA_EU_PAL, "For EUROPE." },
	{ 'B', SMPC_AREA_CSA_NTSC, "For BRAZIL." },
	{ 'T', SMPC_AREA_ASIA_NTSC, "For TAIWAN and PHILIPINES." },
	{ 'A', SMPC_AREA_ASIA_PAL, "For ASIA PAL area." },
	{ 'L', SMPC_AREA_CSA_PAL, "For LATIN AMERICA." },
};

// The areas the header's area letters and its security code's area strings both name.
static bool detectArea(const uint8_t* head, unsigned* area)
{
	if (memcmp(head, "SEGA SEGASATURN ", 16)) {
		return false;
	}
	uint32_t letters = 0, codes = 0;
	const unsigned n = sizeof(areas) / sizeof(areas[0]);
	for (unsigned i = 0; i < 16; i++) {
		for (unsigned a = 0; a < n; a++) {
			if (areas[a].c == head[0x40 + i]) {
				letters |= 1u << a;
				break;
			}
		}
	}
	for (unsigned i = 0; i < 8; i++) {
		const uint8_t* const p = head + 0xE00 + (i << 5);
		for (unsigned a = 0; a < n; a++) {
			uint8_t td[32];
			memset(td, 0x20, sizeof(td));
			td[0] = 0xA0;
			td[1] = 0x0E;
			td[2] = 0x00;
			td[3] = 0x09;
			memcpy(td + 4, areas[a].secstr, MIN(sizeof(td) - 4, strlen(areas[a].secstr)));
			if (!memcmp(p, td, 32)) {
				codes |= 1u << a;
				break;
			}
		}
	}
	for (unsigned a = 0; a < n; a++) {
		if (letters & codes & (1u << a)) {
			*area = areas[a].area;
			return true;
		}
	}
	return false;
}

static uint32_t fnv(const char* s)
{
	uint32_t h = 0x811C9DC5;
	for (; *s; s++) {
		h = (h ^ (uint8_t) *s) * 0x01000193;
	}
	return h;
}

void satIdentify(struct Disc* d, struct SatGame* g)
{
	memset(g, 0, sizeof(*g));
	g->area = SMPC_AREA_NA;
	g->cartType = CART_NONE;
	if (!d) {
		return;
	}

	static uint8_t head[2048 * 16];
	struct Toc toc;
	struct Md5 m;
	discToc(d, &toc);
	md5Start(&m);
	md5U32(&m, toc.first_track);
	md5U32(&m, toc.last_track);
	md5U32(&m, toc.disc_type);
	for (unsigned i = 1; i <= 100; i++) {
		md5U32(&m, toc.tracks[i].adr);
		md5U32(&m, toc.tracks[i].control);
		md5U32(&m, toc.tracks[i].lba);
		md5U32(&m, toc.tracks[i].valid);
	}
	bool headOk = true;
	for (unsigned i = 0; i < 512; i++) {
		uint8_t buf[2048];
		const int mode = readSector(d, &toc, i, buf);
		if (i < 16) {
			memcpy(head + i * 2048, buf, 2048);
			headOk &= mode == 1;
		}
		if (mode) {
			if (i == 0) {
				memcpy(g->sgid, &buf[0x20], 16);
				g->sgid[16] = 0;
				char* tmp = strrchr(g->sgid, 'V');
				if (tmp) {
					do {
						*tmp = 0;
					} while (tmp-- != g->sgid && (signed char) *tmp <= 0x20);
				}
				memcpy(g->sgname, &buf[0x60], 0x70);
				g->sgname[0x70] = 0;
				trim(g->sgname);
				memcpy(g->sgarea, &buf[0x40], 0x10);
				g->sgarea[0x10] = 0;
				trim(g->sgarea);
			}
			md5Update(&m, buf, 2048);
		}
	}
	md5Finish(m, g->fdId);

	if (headOk) {
		g->saturn = detectArea(head, &g->area);
	}
	for (size_t i = 0; i < sizeof(regiondb) / sizeof(regiondb[0]); i++) {
		if (!memcmp(regiondb[i].id, g->fdId, 16)) {
			g->area = regiondb[i].area;
			break;
		}
	}
	for (size_t i = 0; i < sizeof(cartdb) / sizeof(cartdb[0]); i++) {
		bool match;
		if (cartdb[i].sgid) {
			match = !strcmp(cartdb[i].sgid, g->sgid) && (!cartdb[i].sgname_hash || cartdb[i].sgname_hash == fnv(g->sgname));
		} else {
			match = !memcmp(cartdb[i].fd_id, g->fdId, 16);
		}
		if (match) {
			g->cartType = cartdb[i].cart_type;
			g->cartKnown = true;
			break;
		}
	}
	for (size_t i = 0; i < sizeof(hhdb) / sizeof(hhdb[0]); i++) {
		if (!strcmp(hhdb[i].sgid, g->sgid)) {
			g->hacks = hhdb[i].hacks;
			break;
		}
	}
}
