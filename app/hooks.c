/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What magSAT adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"
#include "rc_hash.h"
#include "disc.h"

#include <stdlib.h>
#include <string.h>

static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	(void) data;
	(void) size;
	return RC_CONSOLE_SATURN;
}

// The disc read for its achievements' hash as the core reads it (every format it opens): a track by
// number, or the first data one, the last or the largest, and its sectors' data.
struct Track {
	struct Disc* disc;
	uint32_t start;
};

static void* openTrack(const char* path, uint32_t track) {
	struct Disc* disc = discOpen(path);
	if (!disc) return NULL;
	struct Toc toc;
	discToc(disc, &toc);
	int chosen = 0;
	uint32_t largest = 0;
	for (int t = toc.first_track; t <= toc.last_track; t++) {
		if (!toc.tracks[t].valid) continue;
		uint32_t end = t < toc.last_track ? toc.tracks[t + 1].lba : toc.tracks[100].lba, length = end - toc.tracks[t].lba;
		bool data = toc.tracks[t].control & 4;
		if ((track == RC_HASH_CDTRACK_FIRST_DATA && data && !chosen) || track == (uint32_t) t || track == RC_HASH_CDTRACK_LAST ||
		    (track == RC_HASH_CDTRACK_LARGEST && length > largest)) {
			chosen = t;
			largest = length;
		}
	}
	if (!chosen) {
		discClose(disc);
		return NULL;
	}
	struct Track* handle = malloc(sizeof *handle);
	if (!handle) {
		discClose(disc);
		return NULL;
	}
	handle->disc = disc;
	handle->start = toc.tracks[chosen].lba;
	return handle;
}

static size_t readSector(void* handle, uint32_t sector, void* buffer, size_t bytes) {
	struct Track* t = handle;
	uint8_t raw[2352 + 96];
	size_t done = 0;
	while (done < bytes) {
		discReadRaw(t->disc, (int32_t) sector++, raw);
		// The user data: after the header, and a mode 2 sector's subheader
		size_t at = raw[15] == 2 ? 24 : 16, n = bytes - done < 2048 ? bytes - done : 2048;
		memcpy((uint8_t*) buffer + done, raw + at, n);
		done += n;
	}
	return done;
}

static void closeTrack(void* handle) {
	struct Track* t = handle;
	discClose(t->disc);
	free(t);
}

static uint32_t firstSector(void* handle) {
	return ((struct Track*) handle)->start;
}

static struct rc_hash_cdreader cdreader = { openTrack, readSector, closeTrack, firstSector, NULL };

const struct AppHooks appHooks = {
	.cheevosConsole = cheevosConsole,
	.cheevosCdreader = &cdreader,
};
