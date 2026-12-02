/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <miniz.h>
#include "zsrc.h"

enum { POINT_SPACING = 2 << 20, IN_BUF = 1 << 16 };

// The decompressor at some place in a member, enough to go on from there.
struct Point {
	int64_t outPos, inPos;
	uint32_t dictOfs;
	tinfl_decompressor inf;
	uint8_t dict[TINFL_LZ_DICT_SIZE];
};

// A reader going forward through a deflated member.
struct Cursor {
	struct Point p;
	FILE* file;
	bool done, bad;
	uint8_t in[IN_BUF];
	size_t inAt, inHave;
};

struct Src {
	FILE* file;        // a file of its own, or the archive's for a stored member
	int64_t size;      // of the contents
	int64_t dataOfs;   // a member's data in the archive
	int64_t compSize;
	bool deflated;
	volatile bool indexed;  // its points are all made (or can't be)
	char path[1024];   // the archive
	pthread_mutex_t lock;  // the points (the archive's thread adds them)
	struct Point** points;
	int npoints, cpoints;
	struct Cursor* cur;
};

struct Member {
	char* name;
	int method;
	int64_t compSize, size, headerOfs;
	struct Src* src;
};

struct ZipArc {
	char path[1024];
	FILE* file;
	struct Member* members;
	int count;
	pthread_t thread;
	bool threaded;
	volatile bool quit;
};

static uint32_t rd16(const uint8_t* p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24; }
static uint64_t rd64(const uint8_t* p) { return rd32(p) | (uint64_t) rd32(p + 4) << 32; }

struct Src* srcOpenFile(const char* path)
{
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	struct Src* s = calloc(1, sizeof *s);
	s->file = f;
	fseeko(f, 0, SEEK_END);
	s->size = ftello(f);
	return s;
}

int64_t srcSize(const struct Src* s)
{
	return s->size;
}

// ---- Deflated members

static void cursorStart(struct Cursor* c, const struct Point* from)
{
	if (from) {
		c->p = *from;
	} else {
		c->p.outPos = 0;
		c->p.inPos = 0;
		c->p.dictOfs = 0;
		tinfl_init(&c->p.inf);
	}
	c->inAt = c->inHave = 0;
	c->done = c->bad = false;
}

// The next piece of the contents (in the cursor's window, at *at, *len bytes; 0 at the end).
static bool cursorStep(struct Src* s, struct Cursor* c, const uint8_t** at, size_t* len)
{
	*len = 0;
	if (c->done || c->bad) {
		return !c->bad;
	}
	for (;;) {
		if (c->inAt == c->inHave && c->p.inPos < s->compSize) {
			const int64_t left = s->compSize - c->p.inPos;
			const size_t want = left < IN_BUF ? (size_t) left : IN_BUF;
			if (fseeko(c->file, s->dataOfs + c->p.inPos, SEEK_SET) || fread(c->in, 1, want, c->file) != want) {
				c->bad = true;
				return false;
			}
			c->inAt = 0;
			c->inHave = want;
		}
		size_t inSize = c->inHave - c->inAt;
		size_t outSize = TINFL_LZ_DICT_SIZE - c->p.dictOfs;
		const bool more = c->p.inPos + (int64_t) inSize < s->compSize;
		const tinfl_status st = tinfl_decompress(&c->p.inf, c->in + c->inAt, &inSize, c->p.dict, c->p.dict + c->p.dictOfs, &outSize, more ? TINFL_FLAG_HAS_MORE_INPUT : 0);
		c->inAt += inSize;
		c->p.inPos += inSize;
		if (st < TINFL_STATUS_DONE) {
			c->bad = true;
			return false;
		}
		if (st == TINFL_STATUS_DONE) {
			c->done = true;
		}
		if (outSize || c->done) {
			*at = c->p.dict + c->p.dictOfs;
			*len = outSize;
			c->p.outPos += outSize;
			c->p.dictOfs = (c->p.dictOfs + outSize) & (TINFL_LZ_DICT_SIZE - 1);
			return true;
		}
	}
}

// A point where the cursor is, if it's far enough past the last one.
static void addPoint(struct Src* s, const struct Cursor* c)
{
	pthread_mutex_lock(&s->lock);
	const int64_t last = s->npoints ? s->points[s->npoints - 1]->outPos : 0;
	if (c->p.outPos >= last + POINT_SPACING) {
		if (s->npoints == s->cpoints) {
			s->cpoints = s->cpoints ? s->cpoints * 2 : 64;
			s->points = realloc(s->points, s->cpoints * sizeof *s->points);
		}
		struct Point* p = malloc(sizeof *p);
		*p = c->p;
		s->points[s->npoints++] = p;
	}
	pthread_mutex_unlock(&s->lock);
}

static bool readDeflated(struct Src* s, int64_t off, uint8_t* buf, size_t n)
{
	struct Cursor* c = s->cur;
	if (!c) {
		c = s->cur = malloc(sizeof *c);
		c->file = fopen(s->path, "rb");
		cursorStart(c, NULL);
		if (!c->file) {
			c->bad = true;
		}
	}
	// From where the cursor is, or from the last point at or before off when that's nearer.
	pthread_mutex_lock(&s->lock);
	const struct Point* best = NULL;
	for (int lo = 0, hi = s->npoints; lo < hi;) {
		const int mid = (lo + hi) / 2;
		if (s->points[mid]->outPos <= off) {
			best = s->points[mid];
			lo = mid + 1;
		} else {
			hi = mid;
		}
	}
	if (c->file && (c->bad || c->p.outPos > off || (best && best->outPos > c->p.outPos))) {
		cursorStart(c, best);
	}
	pthread_mutex_unlock(&s->lock);
	while (n) {
		const uint8_t* at;
		size_t len;
		const int64_t start = c->p.outPos;
		if (!cursorStep(s, c, &at, &len) || (!len && c->done)) {
			return false;
		}
		if (start + (int64_t) len > off) {
			const size_t skip = (size_t) (off - start);
			const size_t take = len - skip < n ? len - skip : n;
			memcpy(buf, at + skip, take);
			buf += take;
			off += take;
			n -= take;
		}
		addPoint(s, c);
	}
	return true;
}

bool srcRead(struct Src* s, int64_t off, void* buf, size_t n)
{
	bool ok = off >= 0 && off + (int64_t) n <= s->size;
	if (ok && s->deflated) {
		ok = readDeflated(s, off, buf, n);
	} else if (ok) {
		ok = !fseeko(s->file, s->dataOfs + off, SEEK_SET) && fread(buf, 1, n, s->file) == n;
	}
	if (!ok) {
		memset(buf, 0, n);
	}
	return ok;
}

static void srcFree(struct Src* s, bool ownFile)
{
	if (s->cur) {
		if (s->cur->file) {
			fclose(s->cur->file);
		}
		free(s->cur);
	}
	for (int i = 0; i < s->npoints; i++) {
		free(s->points[i]);
	}
	free(s->points);
	if (s->deflated) {
		pthread_mutex_destroy(&s->lock);
	}
	if (ownFile && s->file) {
		fclose(s->file);
	}
	free(s);
}

void srcClose(struct Src* s)
{
	if (s) {
		srcFree(s, true);
	}
}

// ---- Archives

// The points of the members asked for so far, the largest member first.
static void* indexer(void* arg)
{
	struct ZipArc* a = arg;
	struct Cursor* c = malloc(sizeof *c);
	c->file = fopen(a->path, "rb");
	for (;;) {
		struct Src* s = NULL;
		for (int i = 0; i < a->count; i++) {
			struct Src* m = a->members[i].src;
			if (m && m->deflated && !m->indexed && (!s || m->size > s->size)) {
				s = m;
			}
		}
		if (!s || !c->file || a->quit) {
			break;
		}
		pthread_mutex_lock(&s->lock);
		if (s->npoints) {
			cursorStart(c, s->points[s->npoints - 1]);
		} else {
			cursorStart(c, NULL);
		}
		pthread_mutex_unlock(&s->lock);
		const uint8_t* at;
		size_t len;
		while (!a->quit && cursorStep(s, c, &at, &len) && !c->done) {
			addPoint(s, c);
		}
		if (c->bad || c->done) {
			s->indexed = true;
		}
	}
	if (c->file) {
		fclose(c->file);
	}
	free(c);
	return NULL;
}

struct ZipArc* zipOpen(const char* path)
{
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseeko(f, 0, SEEK_END);
	const int64_t fileSize = ftello(f);
	// The end record, in the last 64 KiB and a bit.
	const size_t tailSize = fileSize < 65536 + 22 ? (size_t) fileSize : 65536 + 22;
	uint8_t* tail = malloc(tailSize ? tailSize : 1);
	int64_t end = -1;
	if (tailSize >= 22 && !fseeko(f, fileSize - tailSize, SEEK_SET) && fread(tail, 1, tailSize, f) == tailSize) {
		for (int64_t i = (int64_t) tailSize - 22; i >= 0; i--) {
			if (rd32(tail + i) == 0x06054B50) {
				end = i;
				break;
			}
		}
	}
	if (end < 0) {
		free(tail);
		fclose(f);
		return NULL;
	}
	uint64_t count = rd16(tail + end + 10), dirSize = rd32(tail + end + 12), dirOfs = rd32(tail + end + 16);
	if (count == 0xFFFF || dirSize == 0xFFFFFFFF || dirOfs == 0xFFFFFFFF) {
		// Zip64: the locator before the end record, then its own end record.
		uint8_t r[56];
		if (end < 20 || rd32(tail + end - 20) != 0x07064B50 || fseeko(f, rd64(tail + end - 20 + 8), SEEK_SET) || fread(r, 1, 56, f) != 56 || rd32(r) != 0x06064B50) {
			free(tail);
			fclose(f);
			return NULL;
		}
		count = rd64(r + 32);
		dirSize = rd64(r + 40);
		dirOfs = rd64(r + 48);
	}
	free(tail);
	uint8_t* dir = malloc(dirSize ? dirSize : 1);
	if (count > 65536 || dirSize > (64u << 20) || fseeko(f, dirOfs, SEEK_SET) || fread(dir, 1, dirSize, f) != dirSize) {
		free(dir);
		fclose(f);
		return NULL;
	}
	struct ZipArc* a = calloc(1, sizeof *a);
	snprintf(a->path, sizeof a->path, "%s", path);
	a->file = f;
	a->members = calloc(count ? count : 1, sizeof *a->members);
	uint64_t at = 0;
	while (a->count < (int) count && at + 46 <= dirSize && rd32(dir + at) == 0x02014B50) {
		const uint8_t* e = dir + at;
		const uint32_t nameLen = rd16(e + 28), extraLen = rd16(e + 30), commentLen = rd16(e + 32);
		if (at + 46 + nameLen + extraLen + commentLen > dirSize) {
			break;
		}
		struct Member* m = &a->members[a->count++];
		m->method = rd16(e + 10);
		m->compSize = rd32(e + 20);
		m->size = rd32(e + 24);
		m->headerOfs = rd32(e + 42);
		m->name = malloc(nameLen + 1);
		memcpy(m->name, e + 46, nameLen);
		m->name[nameLen] = 0;
		// The Zip64 field: the sizes and the offset that didn't fit, in this order.
		const uint8_t* x = e + 46 + nameLen;
		for (uint32_t i = 0; i + 4 <= extraLen;) {
			const uint32_t id = rd16(x + i), len = rd16(x + i + 2);
			if (id == 1 && i + 4 + len <= extraLen) {
				const uint8_t* v = x + i + 4;
				const uint8_t* const vEnd = v + len;
				if (m->size == 0xFFFFFFFF && v + 8 <= vEnd) { m->size = rd64(v); v += 8; }
				if (m->compSize == 0xFFFFFFFF && v + 8 <= vEnd) { m->compSize = rd64(v); v += 8; }
				if (m->headerOfs == 0xFFFFFFFF && v + 8 <= vEnd) { m->headerOfs = rd64(v); }
			}
			i += 4 + len;
		}
		at += 46 + nameLen + extraLen + commentLen;
	}
	free(dir);
	return a;
}

int zipCount(struct ZipArc* a)
{
	return a->count;
}

const char* zipName(struct ZipArc* a, int index)
{
	return a->members[index].name;
}

static const char* baseName(const char* name)
{
	const char* slash = strrchr(name, '/');
	const char* back = strrchr(name, '\\');
	if (back && (!slash || back > slash)) {
		slash = back;
	}
	return slash ? slash + 1 : name;
}

int zipFind(struct ZipArc* a, const char* name)
{
	name = baseName(name);
	for (int i = 0; i < a->count; i++) {
		if (!strcasecmp(baseName(a->members[i].name), name)) {
			return i;
		}
	}
	return -1;
}

struct Src* zipMember(struct ZipArc* a, int index)
{
	struct Member* m = &a->members[index];
	if (m->src) {
		return m->src;
	}
	uint8_t h[30];
	if ((m->method != 0 && m->method != 8) || fseeko(a->file, m->headerOfs, SEEK_SET) || fread(h, 1, 30, a->file) != 30 || rd32(h) != 0x04034B50) {
		return NULL;
	}
	struct Src* s = calloc(1, sizeof *s);
	s->file = a->file;
	s->size = m->size;
	s->compSize = m->compSize;
	s->dataOfs = m->headerOfs + 30 + rd16(h + 26) + rd16(h + 28);
	s->deflated = m->method == 8;
	snprintf(s->path, sizeof s->path, "%s", a->path);
	if (s->deflated) {
		pthread_mutex_init(&s->lock, NULL);
	}
	m->src = s;
	return s;
}

char* zipText(struct ZipArc* a, int index)
{
	struct Src* s = zipMember(a, index);
	if (!s || s->size > (16 << 20)) {
		return NULL;
	}
	char* text = malloc(s->size + 1);
	if (!srcRead(s, 0, text, s->size)) {
		free(text);
		return NULL;
	}
	text[s->size] = 0;
	return text;
}

// (Once the members a disc uses have been asked for.)
void zipIndex(struct ZipArc* a)
{
	if (!a->threaded) {
		a->threaded = pthread_create(&a->thread, NULL, indexer, a) == 0;
	}
}

void zipClose(struct ZipArc* a)
{
	if (!a) {
		return;
	}
	if (a->threaded) {
		a->quit = true;
		pthread_join(a->thread, NULL);
	}
	for (int i = 0; i < a->count; i++) {
		if (a->members[i].src) {
			srcFree(a->members[i].src, false);
		}
		free(a->members[i].name);
	}
	free(a->members);
	fclose(a->file);
	free(a);
}
