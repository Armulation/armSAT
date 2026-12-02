/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ZSRC_H
#define ZSRC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A disc image's file: on its own, or a member of a .zip read in place. A deflated member is read
// through points kept every 2 MiB of its contents (the decompressor's state and window), which a
// thread of the archive's makes ahead of the game, so a read anywhere costs at most that much
// decompression once the points exist.
struct Src;
struct ZipArc;

struct Src* srcOpenFile(const char* path);
int64_t srcSize(const struct Src* s);
// n bytes at off; false (and zeros) when they can't all be read.
bool srcRead(struct Src* s, int64_t off, void* buf, size_t n);
void srcClose(struct Src* s);

struct ZipArc* zipOpen(const char* path);
// The members' count and names; a member by its name without folders (any case), -1 if none.
int zipCount(struct ZipArc* a);
const char* zipName(struct ZipArc* a, int index);
int zipFind(struct ZipArc* a, const char* name);
// A member (stored or deflated), NULL for any other. Its Src lives until zipClose().
struct Src* zipMember(struct ZipArc* a, int index);
// Starts the thread that makes the points of the members asked for so far.
void zipIndex(struct ZipArc* a);
// A whole small member, with a 0 after it (the caller frees it).
char* zipText(struct ZipArc* a, int index);
void zipClose(struct ZipArc* a);

#endif
