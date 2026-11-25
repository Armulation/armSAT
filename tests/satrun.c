/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * satrun bios frames [disc]: runs headless. SATRUN_SHOTS=prefix saves pictures (PPM) at
 * SATRUN_AT=frame,frame...; SATRUN_RTC=0 leaves the clock unset; SATRUN_EVERY=n prints the frame, the master SH-2's PC and a hash of the
 * picture every n frames; SATDBG=mask turns on Mednafen's debug messages (sat.h SS_DBG_*). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "disc.h"
#include "parts.h"
#include "sh2.h"

static uint32_t pixels[704 * 576];
static int32_t lineWidths[576];
static int16_t sound[2 * 2048];

static bool atFrame(const char* list, int frame)
{
	for (const char* p = list; p && *p;) {
		if (atoi(p) == frame) {
			return true;
		}
		p = strchr(p, ',');
		if (p) {
			p++;
		}
	}
	return false;
}

static void savePicture(const struct SatFrame* f, const char* path)
{
	int w = 0;
	for (int y = f->y; y < f->y + f->h; y++) {
		if (lineWidths[y] > w) {
			w = lineWidths[y];
		}
	}
	FILE* out = fopen(path, "wb");
	if (!out || !w) {
		if (out) {
			fclose(out);
		}
		return;
	}
	fprintf(out, "P6 %d %d 255\n", w, f->h);
	for (int y = f->y; y < f->y + f->h; y++) {
		const uint32_t* row = pixels + y * f->pitch + f->x;
		for (int x = 0; x < w; x++) {
			uint32_t c = x < lineWidths[y] ? row[x] : 0;
			uint8_t rgb[3] = { (uint8_t) (c >> 16), (uint8_t) (c >> 8), (uint8_t) c };
			fwrite(rgb, 1, 3, out);
		}
	}
	fclose(out);
}

static uint64_t hashPicture(const struct SatFrame* f)
{
	uint64_t h = 1469598103934665603ULL;
	for (int y = f->y; y < f->y + f->h; y++) {
		const uint32_t* row = pixels + y * f->pitch + f->x;
		for (int x = 0; x < lineWidths[y]; x++) {
			h = (h ^ (row[x] & 0xFFFFFF)) * 1099511628211ULL;
		}
	}
	return h;
}

int main(int argc, char** argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: satrun bios frames [disc]\n");
		return 2;
	}
	FILE* bf = fopen(argv[1], "rb");
	if (!bf) {
		fprintf(stderr, "can't read %s\n", argv[1]);
		return 1;
	}
	static uint8_t bios[524288];
	size_t biosSize = fread(bios, 1, sizeof(bios), bf);
	fclose(bf);
	const int frames = atoi(argv[2]);
	if (getenv("SATDBG")) {
		ss_dbg_mask = strtoul(getenv("SATDBG"), NULL, 0);
	}
	// The BIOS's region: Japanese BIOSes (sega_10x) run as Japan, others as North America.
	unsigned area = strstr(argv[1], "sega_10") ? SMPC_AREA_JP : SMPC_AREA_NA;
	if (getenv("SATRUN_AREA")) {
		area = strtoul(getenv("SATRUN_AREA"), NULL, 0);
	}
	if (!satInit(bios, biosSize, area)) {
		fprintf(stderr, "the BIOS isn't 512 KiB\n");
		return 1;
	}
	// The clock set from the host's, as Mednafen does by default (SATRUN_RTC=0 leaves it unset).
	if (!getenv("SATRUN_RTC") || atoi(getenv("SATRUN_RTC"))) {
		time_t now = time(NULL);
		struct tm ht;
		localtime_r(&now, &ht);
		SMPC_SetRTC(&ht, 0);
	}
	if (argc > 3) {
		struct Disc* disc = discOpen(argv[3]);
		if (!disc) {
			fprintf(stderr, "can't open %s\n", argv[3]);
			return 1;
		}
		CDB_SetDisc(false, disc);
	} else {
		CDB_SetDisc(false, NULL);
	}

	const char* shots = getenv("SATRUN_SHOTS");
	const char* at = getenv("SATRUN_AT");
	const int every = getenv("SATRUN_EVERY") ? atoi(getenv("SATRUN_EVERY")) : 0;
	struct SatFrame f = { pixels, 704, lineWidths, 0, 0, 0, 0, sound, 2048, 0, false, false };
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	extern int satTraceBus;
	const int traceAt = getenv("SATRUN_TRACE") ? atoi(getenv("SATRUN_TRACE")) : -1;
	for (int i = 1; i <= frames; i++) {
		satTraceBus = (i == traceAt);
		satEmulateFrame(&f);
		if (shots && atFrame(at, i)) {
			char path[1024];
			snprintf(path, sizeof(path), "%s-%05d.ppm", shots, i);
			savePicture(&f, path);
		}
		if (every && i % every == 0) {
			printf("frame %5d pc %08x slave %08x picture %016llx (%dx%d)\n", i, CPU[0].PC, CPU[1].PC, (unsigned long long) hashPicture(&f), lineWidths[f.y], f.h);
			fflush(stdout);
		}
	}
	clock_gettime(CLOCK_MONOTONIC, &t1);
	double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
	printf("%d frames in %.2f s (%.0f fps), pc %08x\n", frames, s, frames / s, CPU[0].PC);
	return 0;
}
