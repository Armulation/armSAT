/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vdp1_gl.h"
#include "vdp2_render.h"

#include "compose.frag.h"
#include "compose.vert.h"
#include "show.frag.h"
#include "show.vert.h"
#include "vdp1.frag.h"
#include "vdp1.vert.h"
#include "vdp1lines.comp.h"
#include "vdp1points.frag.h"
#include "vdp1points.vert.h"
#include "fetch_vdp1points.frag.h"
#include "vdp1resolve.frag.h"
#include "wide_vdp1lines.comp.h"
#include "wide_vdp1resolve.frag.h"

enum { FB_W = 512, FB_H = 256, ATLAS_W = 2048, ATLAS_H = 1024, GRID_MOST = 16, VERTS_MOST = 24576, KEPT = 4096 };
// vdp1.frag's flags.
enum { F_TEXTURED = 1, F_MESH = 2, F_GOURAUD = 4, F_HALF_FG = 8, F_HALF_BG = 16, F_MSB_ON = 32, F_CLIP_IN = 64, F_CLIP_OUT = 128 };

// The device everything here draws with (NULL: none).
static GfxDevice* D;

static struct {
	bool on;
	int scale;
	// The two frame buffers (R16UI, the VDP1's words), a copy of what's under a command that reads the frame
	// buffer, and the sprites' textures (R32UI).
	GfxTexture *fb[2], *back, *atlasTex;
	GfxProgram* program;
	// The commands not drawn yet: their vertices, all into one frame buffer.
	float* verts;
	int nverts, batchWhich;
	// The sprites' textures, kept in the atlas (filled in rows) until it's full: where each is, by its
	// key, and the atlas's rows not on the GPU yet.
	uint32_t* atlas;
	int atlasX, atlasY, atlasRow, dirty0, dirty1;
	struct Kept {
		uint64_t key;
		uint16_t x, y;
	} kept[KEPT];
	int keptCount;
	// The frame buffer whose pass is open (-1: none).
	int open;
	int shown, readWidth;
	bool readStale;
	GfxReadback* readback;
	const uint16_t* read;  // the displayed frame buffer as read back: readWidth * scale words a row
} G = { .shown = 1, .open = -1 };

// At 1x, the commands' own lines (vdp1GlDrawLines): vdp1lines.comp steps each into a list of the pixels
// it draws, in the VDP1's order, and vdp1points draws them as points in that order. A batch's lines and
// commands are kept here until it's drawn, 8 words each (the layouts are vdp1lines.comp's).
enum { LINES_MOST = 32768, COMMANDS_MOST = 8192, PIXELS_MOST = 1 << 20 };

static struct {
	bool on, off;  // on: the programs are made and the scale is 1; off: vdp1GlSetExact(false)
	GfxProgram *stepper, *points, *fetching, *resolve;
	// A batch of commands that don't read the frame buffer is drawn without points where the GPU can read
	// storage buffers in fragment programs: vdp1lines.comp leaves the last word drawn at each pixel in
	// winners (tagged, so they needn't be cleared between batches), and vdp1resolve writes those. A batch
	// holds only commands that read the frame buffer, or only ones that don't. Where the GPU has 64-bit
	// atomics (wide), each winner keeps its word beside it, and the compute pass writes nothing else.
	GfxBuffer* winners;
	size_t winnerBytes;
	bool wide;
	uint32_t tag;
	bool batchReads;
	GfxBuffer* pixels;
	uint32_t pixelRoom;
	// (LINES_MOST and COMMANDS_MOST of them, made only when the path is on.)
	uint32_t *lineWords, *commandWords;
	// Each command's first pixel (and the batch's end after the last), and whether it reads the frame buffer.
	uint32_t* first;
	bool* reads;
	// The pixels of the lines vdp1.c made itself, two words each, written into the list after the dispatch.
	uint32_t* madeWords;
	uint32_t madeCount, madeRoom;
	int lines, commands, which;
	uint32_t pixelCount;
} X;

static const struct GfxState pointsState = {
	.topology = GFX_POINTS,
	.stride = 2 * sizeof(uint32_t),
	.attributes = { { GFX_UINT2, 0, 0 } },
};

// A vertex: its place in the frame buffer, its texel in the atlas, its shading, then what its command
// draws with (the same at each of its vertices): the flags, an untextured one's word, the system clip's
// far corner and the user clip.
enum { VERTEX_FLOATS = 15 };

static const struct GfxState drawState = {
	.stride = VERTEX_FLOATS * sizeof(float),
	.attributes = { { GFX_FLOAT2, 0, 0 }, { GFX_FLOAT2, 1, 8 }, { GFX_FLOAT3, 2, 16 }, { GFX_FLOAT4, 3, 28 }, { GFX_FLOAT4, 4, 44 } },
};

static GfxTexture* texture(int w, int h, enum GfxFormat format, unsigned usage)
{
	return gfxCreateTexture(D, &(struct GfxTextureInfo) { w, h, format, usage, 1 });
}

// When it's made, and when the batches' tag has gone round.
static void clearWinners(void)
{
	void* zeros = X.winners ? calloc(1, X.winnerBytes) : NULL;
	if (zeros) {
		gfxUpdateBuffer(D, X.winners, 0, zeros, X.winnerBytes);
		free(zeros);
	}
}

// The VDP2's mixing on the GPU (at the end of this file).
static struct {
	GfxProgram* program;
	GfxTexture *texA, *texB, *texPal, *texMix, *texParams;
	float* verts;
	bool failed;  // it couldn't be made: not tried again
} C;

// satrun's target of its own (vdp1GlTarget) and its readback.
static struct {
	GfxTexture* tex;
	GfxReadback* readback;
	int w, h;
} T;

static void flush(void);
static void passOff(void);

// The finished picture, on its way into the frontend's.
static struct {
	GfxProgram* program;
	GfxTexture* tex;
	int w, h;
} P;

bool vdp1GlShow(const uint32_t* pixels, int w, int h, GfxTexture* target)
{
	if (!D || !target) {
		return false;
	}
	if (!P.program) {
		P.program = gfxCreateProgram(D, &(struct GfxProgramInfo) { .vertex = GFX_CODE(show_vert), .fragment = GFX_CODE(show_frag),
		                                                          .bindings = { GFX_BIND_TEXTURE }, .name = "arqSAT picture" });
		if (!P.program) {
			return false;
		}
	}
	if (w > P.w || h > P.h) {
		if (P.tex) {
			gfxDestroyTexture(D, P.tex);
		}
		P.w = w > P.w ? w : P.w;
		P.h = h > P.h ? h : P.h;
		P.tex = texture(P.w, P.h, GFX_FORMAT_BGRA8, GFX_TEXTURE_SAMPLED);
		if (!P.tex) {
			P.w = P.h = 0;
			return false;
		}
	}
	flush();
	passOff();
	gfxUploadTexture(D, P.tex, 0, 0, w, h, pixels, 0);
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { target, GFX_DISCARD, false, { 0 } } }, .area = { 0, 0, w, h } });
	gfxViewport(D, 0, 0, (float) w, (float) h);
	gfxScissor(D, 0, 0, w, h);
	gfxUse(D, P.program, &(struct GfxState) { 0 });
	gfxBindTexture(D, 0, P.tex, (struct GfxSampler) { 0 });
	gfxDraw(D, 3, 0);
	gfxEndPass(D);
	return true;
}

bool vdp1GlInit(GfxDevice* device, int scale, char* error, size_t errorSize)
{
	vdp1GlShutdown();
	D = device;
	if (!D) {
		snprintf(error, errorSize, "no device");
		return false;
	}
	G.scale = scale < 1 ? 1 : scale > 8 ? 8 : scale;
	const int w = FB_W * G.scale, h = FB_H * G.scale;
	G.program = gfxCreateProgram(D, &(struct GfxProgramInfo) { .vertex = GFX_CODE(vdp1_vert), .fragment = GFX_CODE(vdp1_frag),
	                                                          .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
	                                                          .constantBytes = sizeof(float), .name = "arqSAT VDP1" });
	// At 1x, the lines' path, where there's compute (it's left out if its programs can't be made).
	if (G.scale == 1) {
		const char* const wide = getenv("ARQ_SAT_VDP1_WIDE");
		X.wide = gfxCaps(D)->atomics64 && gfxCaps(D)->fragmentStores && !(wide && !atoi(wide));
		const struct GfxCode stepping = GFX_CODE(vdp1lines_comp), wideStepping = GFX_CODE(wide_vdp1lines_comp);
		const struct GfxCode resolving = GFX_CODE(vdp1resolve_frag), wideResolving = GFX_CODE(wide_vdp1resolve_frag);
		X.stepper = gfxCreateProgram(D, &(struct GfxProgramInfo) { .compute = X.wide ? wideStepping : stepping,
		                                                         .bindings = { GFX_BIND_STORAGE, GFX_BIND_STORAGE, GFX_BIND_STORAGE, GFX_BIND_TEXTURE,
		                                                                       GFX_BIND_STORAGE },
		                                                         .constantBytes = 2 * sizeof(uint32_t), .name = "arqSAT VDP1 lines" });
		X.winnerBytes = (size_t) FB_W * FB_H * (X.wide ? sizeof(uint64_t) : sizeof(uint32_t));
		X.winners = gfxCreateBuffer(D, &(struct GfxBufferInfo) { X.winnerBytes, GFX_BUFFER_STORAGE, GFX_MEMORY_GPU });
		if (X.stepper && X.winners && gfxCaps(D)->fragmentStores) {
			X.resolve = gfxCreateProgram(D, &(struct GfxProgramInfo) { .vertex = GFX_CODE(show_vert),
			                                                           .fragment = X.wide ? wideResolving : resolving,
			                                                           .bindings = { GFX_BIND_STORAGE, GFX_BIND_STORAGE },
			                                                           .constantBytes = sizeof(uint32_t), .name = "arqSAT VDP1 last words" });
		}
		clearWinners();
		X.points = X.stepper ? gfxCreateProgram(D, &(struct GfxProgramInfo) { .vertex = GFX_CODE(vdp1points_vert), .fragment = GFX_CODE(vdp1points_frag),
		                                                                    .bindings = { GFX_BIND_TEXTURE }, .specs = 1, .name = "arqSAT VDP1 pixels" })
		                   : NULL;
		if (X.points && gfxCaps(D)->framebufferFetch) {
			X.fetching = gfxCreateProgram(D, &(struct GfxProgramInfo) { .vertex = GFX_CODE(vdp1points_vert), .fragment = GFX_CODE(fetch_vdp1points_frag),
			                                                            .bindings = { GFX_BIND_TARGET }, .specs = 1, .name = "arqSAT VDP1 pixels reading" });
		}
		if (X.stepper && X.points) {
			X.lineWords = malloc((size_t) LINES_MOST * 8 * sizeof *X.lineWords);
			X.commandWords = malloc((size_t) COMMANDS_MOST * 8 * sizeof *X.commandWords);
			X.first = malloc((size_t) (COMMANDS_MOST + 1) * sizeof *X.first);
			X.reads = malloc((size_t) COMMANDS_MOST * sizeof *X.reads);
		}
		// (Without them the smooth path draws at 1x too.)
		X.on = X.stepper && X.points && X.winners && X.lineWords && X.commandWords && X.first && X.reads;
	}
	for (int i = 0; i < 2; i++) {
		G.fb[i] = texture(w, h, GFX_FORMAT_R16UI, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED | (X.fetching ? GFX_TEXTURE_FETCHED : 0));
	}
	G.back = texture(w, h, GFX_FORMAT_R16UI, GFX_TEXTURE_SAMPLED);
	G.atlasTex = texture(ATLAS_W, ATLAS_H, GFX_FORMAT_R32UI, GFX_TEXTURE_SAMPLED);
	G.readback = gfxCreateReadback(D, (size_t) w * h * sizeof(uint16_t));
	if (!G.program || !G.fb[0] || !G.fb[1] || !G.back || !G.atlasTex || !G.readback) {
		snprintf(error, errorSize, "%s", gfxError(D));
		return false;
	}
	// (Black, as the frame buffers start.)
	for (int i = 0; i < 2; i++) {
		gfxClearTexture(D, G.fb[i], (const float[4]) { 0, 0, 0, 0 });
	}
	G.verts = malloc((size_t) VERTS_MOST * VERTEX_FLOATS * sizeof(float));
	G.atlas = malloc((size_t) ATLAS_W * ATLAS_H * sizeof *G.atlas);
	G.dirty0 = ATLAS_H;
	G.readStale = true;
	G.on = G.verts && G.atlas;
	if (!G.on) {
		snprintf(error, errorSize, "out of memory");
	}
	return G.on;
}

void vdp1GlShutdown(void)
{
	if (D) {
		passOff();
		GfxTexture* textures[] = { G.fb[0], G.fb[1], G.back, G.atlasTex, C.texA, C.texB, C.texPal, C.texMix, C.texParams, P.tex, T.tex };
		for (size_t i = 0; i < sizeof textures / sizeof *textures; i++) {
			if (textures[i]) {
				gfxDestroyTexture(D, textures[i]);
			}
		}
		GfxProgram* programs[] = { G.program, C.program, P.program, X.stepper, X.points, X.fetching, X.resolve };
		for (size_t i = 0; i < sizeof programs / sizeof *programs; i++) {
			if (programs[i]) {
				gfxDestroyProgram(D, programs[i]);
			}
		}
		if (G.readback) {
			gfxDestroyReadback(D, G.readback);
		}
		if (X.pixels) {
			gfxDestroyBuffer(D, X.pixels);
		}
		if (X.winners) {
			gfxDestroyBuffer(D, X.winners);
		}
		if (T.readback) {
			gfxDestroyReadback(D, T.readback);
		}
	}
	free(X.lineWords);
	free(X.commandWords);
	free(X.first);
	free(X.reads);
	free(X.madeWords);
	const bool off = X.off;
	memset(&X, 0, sizeof X);
	X.off = off;
	free(C.verts);
	memset(&C, 0, sizeof C);
	memset(&P, 0, sizeof P);
	memset(&T, 0, sizeof T);
	free(G.verts);
	free(G.atlas);
	memset(&G, 0, sizeof G);
	G.shown = 1;
	G.open = -1;
	D = NULL;
}

bool vdp1GlOn(void)
{
	return G.on;
}

int vdp1GlScale(void)
{
	return G.scale;
}

// From here on drawing into frame buffer `which`: its pass open (what's drawn into the displayed one has to
// be read back again).
static void passOn(int which)
{
	if (which == G.shown) {
		G.readStale = true;
	}
	if (G.open == which) {
		return;
	}
	passOff();
	const int w = FB_W * G.scale, h = FB_H * G.scale;
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { G.fb[which], GFX_LOAD, false, { 0 } } } });
	gfxViewport(D, 0, 0, (float) w, (float) h);
	gfxScissor(D, 0, 0, w, h);
	G.open = which;
}

static void passOff(void)
{
	if (G.open >= 0) {
		gfxEndPass(D);
		G.open = -1;
	}
}

static void atlasUpload(void)
{
	if (G.dirty1 > G.dirty0) {
		gfxUploadTexture(D, G.atlasTex, 0, G.dirty0, ATLAS_W, G.dirty1 - G.dirty0, G.atlas + (size_t) G.dirty0 * ATLAS_W, 0);
		G.dirty0 = ATLAS_H;
		G.dirty1 = 0;
	}
}

static void flushLines(void);

// The waiting commands drawn, in their order, in one go.
static void flush(void)
{
	flushLines();
	if (!G.nverts) {
		return;
	}
	atlasUpload();
	passOn(G.batchWhich);
	GfxRef ref;
	size_t const bytes = (size_t) G.nverts * VERTEX_FLOATS * sizeof(float);
	float* to = gfxStream(D, bytes, 4, &ref);
	if (to) {
		memcpy(to, G.verts, bytes);
		gfxUse(D, G.program, &drawState);
		gfxBindTexture(D, 0, G.atlasTex, (struct GfxSampler) { 0 });
		gfxBindTexture(D, 1, G.back, (struct GfxSampler) { 0 });
		float const scale = (float) G.scale;
		gfxConstants(D, &scale, sizeof scale);
		gfxBindVertices(D, ref);
		gfxDraw(D, G.nverts, 0);
	}
	G.nverts = 0;
}

static struct Kept* keptFind(uint64_t key)
{
	for (unsigned i = (unsigned) (key * 0x9E3779B97F4A7C15ull >> 52);; i = (i + 1) & (KEPT - 1)) {
		struct Kept* k = &G.kept[i & (KEPT - 1)];
		if (!k->key || k->key == key) {
			return k;
		}
	}
}

bool vdp1GlTextureKept(uint64_t key)
{
	return G.on && key && keptFind(key)->key == key;
}

void vdp1GlUpload(int which, const uint16_t* fb)
{
	if (!G.on) {
		return;
	}
	flush();
	passOff();
	// A line at a time, each pixel a square of the scale.
	const int s = G.scale;
	uint16_t* row = malloc((size_t) FB_W * s * s * sizeof *row);
	if (!row) {
		return;
	}
	for (int y = 0; y < FB_H; y++) {
		for (int x = 0; x < FB_W * s; x++) {
			row[x] = fb[(y << 9) + x / s];
		}
		for (int k = 1; k < s; k++) {
			memcpy(row + (size_t) k * FB_W * s, row, (size_t) FB_W * s * sizeof *row);
		}
		gfxUploadTexture(D, G.fb[which], 0, y * s, FB_W * s, s, row, 0);
	}
	free(row);
	if (which == G.shown) {
		G.readStale = true;
	}
}

void vdp1GlErase(int which, int x0, int y0, int x1, int y1, uint16_t word)
{
	if (!G.on || x1 <= x0 || y1 < y0) {
		return;
	}
	flush();
	passOn(which);
	const int s = G.scale;
	x1 = x1 > FB_W ? FB_W : x1;
	y1 = y1 >= FB_H ? FB_H - 1 : y1;
	gfxClearRect(D, 0, x0 * s, y0 * s, (x1 - x0) * s, (y1 - y0 + 1) * s, (const float[4]) { (float) word, 0, 0, 0 });
}

void vdp1GlPoke(int which, int x, int y, uint16_t word)
{
	vdp1GlErase(which, x, y, x + 1, y, word);
}

void vdp1GlDisplay(int which)
{
	G.shown = which;
	G.readStale = true;
}

bool vdp1GlLine(int line, int width, uint16_t* rows)
{
	if (!G.on) {
		return false;
	}
	const int s = G.scale, w = FB_W * s;
	width = width > FB_W ? FB_W : width;
	if (G.readStale || width > G.readWidth || !G.read) {
		// (Only as wide as the picture shows.)
		flush();
		passOff();
		gfxReadTexture(D, G.readback, G.fb[G.shown], 0, 0, width * s, FB_H * s);
		G.read = gfxReadbackWait(D, G.readback);
		G.readStale = false;
		G.readWidth = width;
		if (!G.read) {
			return false;
		}
	}
	// (Its rows one after another, as wide as was read.)
	for (int r = 0; r < s; r++) {
		memcpy(rows + (size_t) r * w, G.read + ((size_t) (line & 0xFF) * s + r) * G.readWidth * s, (size_t) width * s * sizeof *rows);
	}
	return true;
}

// A corner pushed out to its pixel's far edge when it lies on the far side of the shape (a pixel at
// x covers x to x + 1), so the shape takes in the pixels the VDP1's lines would.
static float edge(int32_t v, float centre, bool farByDefault)
{
	return (float) v + (v > centre || (v == centre && farByDefault) ? 1.0f : 0.0f);
}

// A sprite's texture's place in the atlas: where it's kept, or a new place (the atlas started again when
// it or the list is full, once what uses it is drawn). False when it isn't kept and q has no texels.
static bool atlasPlace(const struct Vdp1GlQuad* q, int* x, int* y)
{
	const int tw = q->w > 512 ? 512 : q->w, th = q->h > 256 ? 256 : q->h;
	const uint64_t key = q->textureKey ? q->textureKey : 1;
	struct Kept* k = keptFind(key);
	if (k->key != key) {
		if (!q->texels) {
			return false;
		}
		if (G.atlasX + tw > ATLAS_W) {
			G.atlasX = 0;
			G.atlasY += G.atlasRow;
			G.atlasRow = 0;
		}
		if (G.atlasY + th > ATLAS_H || G.keptCount >= KEPT * 3 / 4) {
			flush();
			memset(G.kept, 0, sizeof G.kept);
			G.keptCount = 0;
			G.atlasX = G.atlasY = G.atlasRow = 0;
			k = keptFind(key);
		}
		// (The texels as they come: the word, and the flags vdp1.c's GpuSprite() gives it.)
		for (int r = 0; r < th; r++) {
			memcpy(G.atlas + (size_t) (G.atlasY + r) * ATLAS_W + G.atlasX, q->texels + (size_t) r * q->w, (size_t) tw * sizeof *G.atlas);
		}
		k->key = key;
		k->x = G.atlasX;
		k->y = G.atlasY;
		G.keptCount++;
		G.dirty0 = G.atlasY < G.dirty0 ? G.atlasY : G.dirty0;
		G.dirty1 = G.atlasY + th > G.dirty1 ? G.atlasY + th : G.dirty1;
		G.atlasX += tw;
		G.atlasRow = th > G.atlasRow ? th : G.atlasRow;
	}
	*x = k->x;
	*y = k->y;
	return true;
}

void vdp1GlDraw(int which, const struct Vdp1GlQuad* q)
{
	if (!G.on) {
		return;
	}
	const int s = G.scale;
	const uint16_t mode = q->mode;
	int flags = 0;
	if (q->w > 0 && q->h > 0) flags |= F_TEXTURED;
	if (mode & 0x100) flags |= F_MESH;
	if (mode & 0x8000) {
		flags |= F_MSB_ON;
	} else {
		if (mode & 4) flags |= F_GOURAUD;
		if (mode & 2) flags |= F_HALF_FG;
		if (mode & 1) flags |= F_HALF_BG;
	}
	if (mode & 0x400) flags |= (mode & 0x200) ? F_CLIP_OUT : F_CLIP_IN;

	// The corners in frame buffer pixels.
	float px[4], py[4];
	if (q->line) {
		// A line as a strip one pixel wide between its end pixels' centres, half a pixel past each.
		const float x0 = q->x[0] + 0.5f, y0 = q->y[0] + 0.5f, x1 = q->x[1] + 0.5f, y1 = q->y[1] + 0.5f;
		float dx = x1 - x0, dy = y1 - y0;
		const float len = sqrtf(dx * dx + dy * dy);
		if (len < 0.5f) {
			dx = 1;
			dy = 0;
		} else {
			dx /= len;
			dy /= len;
		}
		// (As wide as a step along its longer axis is: a pixel.)
		const float half = 0.5f / (fabsf(dx) > fabsf(dy) ? fabsf(dx) : fabsf(dy));
		const float nx = -dy * half, ny = dx * half, ex = dx * 0.5f, ey = dy * 0.5f;
		px[0] = x0 - ex + nx; py[0] = y0 - ey + ny;
		px[1] = x1 + ex + nx; py[1] = y1 + ey + ny;
		px[2] = x1 + ex - nx; py[2] = y1 + ey - ny;
		px[3] = x0 - ex - nx; py[3] = y0 - ey - ny;
	} else {
		const float cx = (q->x[0] + q->x[1] + q->x[2] + q->x[3]) / 4.0f, cy = (q->y[0] + q->y[1] + q->y[2] + q->y[3]) / 4.0f;
		for (int i = 0; i < 4; i++) {
			px[i] = edge(q->x[i], cx, i == 1 || i == 2);
			py[i] = edge(q->y[i], cy, i >= 2);
		}
	}
	float minX = px[0], maxX = px[0], minY = py[0], maxY = py[0];
	for (int i = 1; i < 4; i++) {
		minX = px[i] < minX ? px[i] : minX;
		maxX = px[i] > maxX ? px[i] : maxX;
		minY = py[i] < minY ? py[i] : minY;
		maxY = py[i] > maxY ? py[i] : maxY;
	}
	// The system clip, as the scissor.
	int sx1 = q->sysClipX + 1, sy1 = q->sysClipY + 1;
	sx1 = sx1 > FB_W ? FB_W : sx1;
	sy1 = sy1 > FB_H ? FB_H : sy1;
	if (maxX <= 0 || maxY <= 0 || minX >= sx1 || minY >= sy1 || sx1 <= 0 || sy1 <= 0) {
		return;
	}

	const bool backdrop = flags & (F_HALF_BG | F_MSB_ON);
	const bool flat = !q->line && q->x[0] == q->x[3] && q->x[1] == q->x[2] && q->y[0] == q->y[1] && q->y[3] == q->y[2];
	int grid = 1;
	if (!flat && !q->line && ((flags & F_TEXTURED) || (flags & F_GOURAUD))) {
		const float span = (maxX - minX) > (maxY - minY) ? (maxX - minX) : (maxY - minY);
		grid = (int) (span / 16.0f) + 2;
		grid = grid > GRID_MOST ? GRID_MOST : grid;
	}
	const bool textured = q->w > 0 && q->h > 0;
	const int tw = textured ? (q->w > 512 ? 512 : q->w) : 0, th = textured ? (q->h > 256 ? 256 : q->h) : 0;
	// One that reads the frame buffer is drawn alone, after what came before it; else it waits with
	// the others while there's room for its vertices.
	if (which != G.batchWhich || backdrop || G.nverts + grid * grid * 6 > VERTS_MOST) {
		flush();
	}
	G.batchWhich = which;

	// Its texture's place in the atlas. u across A to B, v down A to D.
	float u0 = 0, u1 = 0, v0 = 0, v1 = 0;
	if (textured) {
		int kx, ky;
		if (!atlasPlace(q, &kx, &ky)) {
			return;
		}
		// (Just short of its far edges, so a texel of its neighbour's is never fetched.)
		const float ax = (float) kx, ay = (float) ky, fw = (float) tw - 0.01f, fh = (float) th - 0.01f;
		u0 = ax + (q->flipH ? fw : 0);
		u1 = ax + (q->flipH ? 0 : fw);
		v0 = ay + (q->flipV ? fh : 0);
		v1 = ay + (q->flipV ? 0 : fh);
	}

	if (backdrop) {
		// What's under it, for the modes that read the frame buffer.
		int bx0 = (int) floorf(minX) * s, by0 = (int) floorf(minY) * s, bx1 = (int) ceilf(maxX) * s, by1 = (int) ceilf(maxY) * s;
		bx0 = bx0 < 0 ? 0 : bx0;
		by0 = by0 < 0 ? 0 : by0;
		bx1 = bx1 > FB_W * s ? FB_W * s : bx1;
		by1 = by1 > FB_H * s ? FB_H * s : by1;
		passOff();
		if (bx1 > bx0 && by1 > by0) {
			gfxCopyTexture(D, G.back, bx0, by0, G.fb[which], bx0, by0, bx1 - bx0, by1 - by0);
		}
	}

	// A grid over the quad, its corners' positions, texture and shading spread evenly as the VDP1's
	// lines from edge to edge spread them (two triangles would bend a distorted sprite's texture).
	float gr[4][3] = { { 16, 16, 16 }, { 16, 16, 16 }, { 16, 16, 16 }, { 16, 16, 16 } };
	if (flags & F_GOURAUD) {
		for (int i = 0; i < 4; i++) {
			const uint16_t g = q->gouraud[q->line ? (i == 0 || i == 3 ? 0 : 1) : i];
			gr[i][0] = g & 31;
			gr[i][1] = (g >> 5) & 31;
			gr[i][2] = (g >> 10) & 31;
		}
	}
	for (int j = 0; j < grid; j++) {
		for (int i = 0; i < grid; i++) {
			static const int corner[6][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 } };
			for (int k = 0; k < 6; k++) {
				const float a = (float) (i + corner[k][0]) / grid, b = (float) (j + corner[k][1]) / grid;
				// A (0,0), B (1,0), C (1,1), D (0,1).
				const float wa = (1 - a) * (1 - b), wb = a * (1 - b), wc = a * b, wd = (1 - a) * b;
				float* v = G.verts + (size_t) G.nverts++ * VERTEX_FLOATS;
				v[0] = wa * px[0] + wb * px[1] + wc * px[2] + wd * px[3];
				v[1] = wa * py[0] + wb * py[1] + wc * py[2] + wd * py[3];
				v[2] = u0 + (u1 - u0) * a;
				v[3] = v0 + (v1 - v0) * b;
				for (int c = 0; c < 3; c++) {
					v[4 + c] = wa * gr[0][c] + wb * gr[1][c] + wc * gr[2][c] + wd * gr[3][c];
				}
				v[7] = (float) flags;
				v[8] = (float) q->color;
				v[9] = (float) (sx1 - 1);
				v[10] = (float) (sy1 - 1);
				v[11] = (float) q->userClip[0];
				v[12] = (float) q->userClip[1];
				v[13] = (float) q->userClip[2];
				v[14] = (float) q->userClip[3];
			}
		}
	}
	if (backdrop) {
		flush();
	}
}

// ---- At 1x: the commands' own lines

bool vdp1GlExact(void)
{
	return G.on && X.on && !X.off;
}

void vdp1GlSetExact(bool on)
{
	flush();
	X.off = !on;
}

void vdp1GlDrawLines(int which, const struct Vdp1GlQuad* q, const struct Vdp1GlLine* lines, int count, const uint32_t* made)
{
	if (!vdp1GlExact() || count <= 0) {
		return;
	}
	if (G.nverts) {
		flush();
	}
	const uint16_t mode = q->mode;
	const bool reads = (mode & 0x8000) || (mode & 1);
	if (X.lines && (which != X.which || (X.resolve && reads != X.batchReads))) {
		flushLines();
	}
	const bool aa = !q->line, textured = q->w > 0 && q->h > 0;
	int ax = 0, ay = 0;
	if (textured && !atlasPlace(q, &ax, &ay)) {
		return;
	}
	X.which = which;
	const uint32_t words[8] = { mode | (uint32_t) q->color << 16,
		                        (uint32_t) ax | (uint32_t) ay << 16,
		                        (uint32_t) q->sysClipX | (uint32_t) q->sysClipY << 16,
		                        (aa ? 1u : 0u) | (textured ? 2u : 0u) | (q->eos ? 4u : 0u),
		                        (uint32_t) q->userClip[0] | (uint32_t) q->userClip[1] << 16,
		                        (uint32_t) q->userClip[2] | (uint32_t) q->userClip[3] << 16,
		                        0,
		                        0 };
	// A command too big for what's left of the batch goes on in the next.
	int c = -1;
	for (int i = 0; i < count; i++) {
		const struct Vdp1GlLine* l = &lines[i];
		const uint32_t n = l->pixels < PIXELS_MOST ? l->pixels : PIXELS_MOST;
		if (X.lines == LINES_MOST || X.pixelCount + n > PIXELS_MOST || (c < 0 && X.commands == COMMANDS_MOST)) {
			flushLines();
			c = -1;
		}
		if (c < 0) {
			if (!X.commands) {
				X.batchReads = reads;
			}
			c = X.commands++;
			memcpy(X.commandWords + (size_t) c * 8, words, sizeof words);
			X.first[c] = X.pixelCount;
			X.reads[c] = reads;
		}
		uint32_t* v = X.lineWords + (size_t) X.lines++ * 8;
		v[0] = l->x0 | (uint32_t) l->y0 << 16;
		v[1] = l->x1 | (uint32_t) l->y1 << 16;
		v[2] = l->g0 | (uint32_t) l->g1 << 16;
		v[3] = l->t0 | (uint32_t) l->t1 << 16;
		v[4] = l->row;
		// (One whose pixels vdp1.c made: where they are in madeWords instead of its texel columns, and the top
		// bit of its row set, so the compute pass only counts them for the winners.)
		if (l->made >= 0 && made) {
			if (X.madeCount + n > X.madeRoom) {
				uint32_t room = X.madeRoom ? X.madeRoom : 4096;
				while (room < X.madeCount + n) {
					room *= 2;
				}
				uint32_t* more = realloc(X.madeWords, (size_t) room * 2 * sizeof *X.madeWords);
				if (!more) {
					X.lines--;
					continue;
				}
				X.madeWords = more;
				X.madeRoom = room;
			}
			memcpy(X.madeWords + (size_t) X.madeCount * 2, made + (size_t) l->made * 2, (size_t) n * 2 * sizeof *made);
			v[3] = X.madeCount;
			v[4] |= 0x80000000u;
			X.madeCount += n;
		}
		v[5] = (uint32_t) c;
		v[6] = X.pixelCount;
		v[7] = n;
		X.pixelCount += n;
	}
}

// The batch's lines stepped into the list of pixels, then drawn. A batch that doesn't read the frame buffer
// has the last word at each pixel written (vdp1resolve). Otherwise the pixels are drawn as points in order,
// a draw for each run of commands that do or don't read the frame buffer; where the GPU can't read the pixel
// it draws over, each command that reads it reads a copy made just before it, which differs only where it
// draws a pixel twice.
static void flushLines(void)
{
	if (!X.lines) {
		return;
	}
	const int lines = X.lines, commands = X.commands;
	X.lines = X.commands = 0;
	const uint32_t pixels = X.pixelCount, made = X.madeCount;
	X.pixelCount = X.madeCount = 0;
	X.first[commands] = pixels;
	if (!pixels) {
		return;
	}
	atlasUpload();
	passOff();
	if (pixels > X.pixelRoom) {
		if (X.pixels) {
			gfxDestroyBuffer(D, X.pixels);
		}
		uint32_t room = X.pixelRoom ? X.pixelRoom : 65536;
		while (room < pixels) {
			room *= 2;
		}
		X.pixels = gfxCreateBuffer(D, &(struct GfxBufferInfo) { (size_t) room * 8, GFX_BUFFER_STORAGE | GFX_BUFFER_VERTEX, GFX_MEMORY_GPU });
		X.pixelRoom = X.pixels ? room : 0;
		if (!X.pixels) {
			return;
		}
	}
	GfxRef lineRef, commandRef;
	void* lineTo = gfxStream(D, (size_t) lines * 32, 256, &lineRef);
	void* commandTo = gfxStream(D, (size_t) commands * 32, 256, &commandRef);
	if (!lineTo || !commandTo) {
		return;
	}
	memcpy(lineTo, X.lineWords, (size_t) lines * 32);
	memcpy(commandTo, X.commandWords, (size_t) commands * 32);
	// A batch's tag: 12 bits, going round to 1 with the winners cleared.
	const bool resolve = X.resolve && !X.batchReads;
	uint32_t tag = 0;
	if (resolve) {
		X.tag = (X.tag + 1) & 0xFFF;
		if (!X.tag) {
			clearWinners();
			X.tag = 1;
		}
		tag = X.tag << 20;
	}
	// (The lines vdp1.c made go into their places first, for the compute pass to count.)
	for (int l = 0; made && l < lines; l++) {
		const uint32_t* v = X.lineWords + (size_t) l * 8;
		if (v[4] & 0x80000000u) {
			gfxUpdateBuffer(D, X.pixels, (size_t) v[6] * 8, X.madeWords + (size_t) v[3] * 2, (size_t) v[7] * 8);
		}
	}
	gfxUse(D, X.stepper, &(struct GfxState) { 0 });
	gfxBindBuffer(D, 0, lineRef, (size_t) lines * 32);
	gfxBindBuffer(D, 1, commandRef, (size_t) commands * 32);
	gfxBindBuffer(D, 2, (GfxRef) { X.pixels, 0 }, (size_t) pixels * 8);
	gfxBindTexture(D, 3, G.atlasTex, (struct GfxSampler) { 0 });
	gfxBindBuffer(D, 4, (GfxRef) { X.winners, 0 }, X.winnerBytes);
	const uint32_t constants[2] = { (uint32_t) lines, tag };
	gfxConstants(D, constants, sizeof constants);
	gfxDispatch(D, ((uint32_t) lines + 63) / 64, 1, 1);

	const int which = X.which;
	if (resolve) {
		passOn(which);
		gfxUse(D, X.resolve, &(struct GfxState) { 0 });
		gfxBindBuffer(D, 0, (GfxRef) { X.pixels, 0 }, (size_t) pixels * 8);
		gfxBindBuffer(D, 1, (GfxRef) { X.winners, 0 }, X.winnerBytes);
		gfxConstants(D, &tag, sizeof tag);
		gfxDraw(D, 3, 0);
	}
	for (int c = 0; !resolve && c < commands;) {
		const bool reads = X.reads[c];
		int e = c + 1;
		while (e < commands && X.reads[e] == reads && (!reads || X.fetching)) {
			e++;
		}
		if (X.first[e] > X.first[c]) {
			if (reads && !X.fetching) {
				passOff();
				gfxCopyTexture(D, G.back, 0, 0, G.fb[which], 0, 0, FB_W, FB_H);
			}
			passOn(which);
			struct GfxState state = pointsState;
			state.specs[0] = reads;
			gfxUse(D, reads && X.fetching ? X.fetching : X.points, &state);
			if (!(reads && X.fetching)) {
				gfxBindTexture(D, 0, G.back, (struct GfxSampler) { 0 });
			}
			gfxBindVertices(D, (GfxRef) { X.pixels, (size_t) X.first[c] * 8 });
			gfxDraw(D, (int) (X.first[e] - X.first[c]), 0);
		}
		c = e;
	}
}

// ---- The VDP2's mixing on the GPU: T_DrawSpriteData() and T_MixIt() of vdp2_render.c for the lines it left
// (struct Vdp2Compose), a quad a line (compose.vert and compose.frag), the line's registers in a texture

bool vdp2GlCompose(const struct Vdp2Compose* c, int w, int h, GfxTexture* target, bool over)
{
	if (!G.on || !c || !target || C.failed) {
		return false;
	}
	flush();
	passOff();
	if (!C.program) {
		C.failed = true;
		C.program = gfxCreateProgram(D, &(struct GfxProgramInfo) { .vertex = GFX_CODE(compose_vert), .fragment = GFX_CODE(compose_frag),
		                                                          .bindings = { GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE,
		                                                                        GFX_BIND_TEXTURE, GFX_BIND_TEXTURE, GFX_BIND_TEXTURE },
		                                                          .constantBytes = 12, .name = "arqSAT VDP2 mixing" });
		C.texA = texture(COMPOSE_WIDTH, 5 * COMPOSE_LINES, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED);
		C.texB = texture(COMPOSE_WIDTH, 5 * COMPOSE_LINES, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED);
		C.texPal = texture(2048, COMPOSE_PALETTES, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED);
		C.texMix = texture(COMPOSE_WIDTH, COMPOSE_LINES, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED);
		C.texParams = texture(COMPOSE_PARAMS, COMPOSE_LINES, GFX_FORMAT_R32F, GFX_TEXTURE_SAMPLED);
		C.verts = malloc((size_t) COMPOSE_LINES * 6 * 3 * sizeof(float));
		if (!C.program || !C.texA || !C.texB || !C.texPal || !C.texMix || !C.texParams || !C.verts) {
			fprintf(stderr, "arqSAT: the VDP2's mixing on the GPU: %s\n", gfxError(D));
			return false;
		}
		C.failed = false;
	}
	// The lines' quads (the line's row in the params texture as their third value), and which rows of the
	// layers and palettes they need.
	const int s = G.scale;
	int n = 0, first = COMPOSE_LINES, last = -1, firstLayers = COMPOSE_LINES, lastLayers = -1;
	for (int line = 0; line < COMPOSE_LINES; line++) {
		if (c->kind[line] != 1) {
			continue;
		}
		first = line < first ? line : first;
		last = line;
		if (c->layers[line]) {
			firstLayers = line < firstLayers ? line : firstLayers;
			lastLayers = line;
		}
		const float* p = c->params[line];
		const float y0 = p[25], y1 = y0 + (float) s;
		const float quad[6][2] = { { 0, y0 }, { (float) w, y0 }, { (float) w, y1 }, { 0, y0 }, { (float) w, y1 }, { 0, y1 } };
		for (int k = 0; k < 6; k++) {
			float* v = C.verts + (size_t) n++ * 3;
			v[0] = quad[k][0];
			v[1] = quad[k][1];
			v[2] = (float) line;
		}
	}
	if (!n) {
		return false;
	}
	for (int k = 0; k < 5 && lastLayers >= 0; k++) {
		gfxUploadTexture(D, C.texA, 0, k * COMPOSE_LINES + firstLayers, COMPOSE_WIDTH, lastLayers - firstLayers + 1, c->a[k][firstLayers], 0);
		gfxUploadTexture(D, C.texB, 0, k * COMPOSE_LINES + firstLayers, COMPOSE_WIDTH, lastLayers - firstLayers + 1, c->b[k][firstLayers], 0);
	}
	if (c->paletteRows > 0) {
		gfxUploadTexture(D, C.texPal, 0, 0, 2048, c->paletteRows, c->palettes, 0);
	}
	gfxUploadTexture(D, C.texMix, 0, first, COMPOSE_WIDTH, last - first + 1, c->mix[first], 0);
	gfxUploadTexture(D, C.texParams, 0, first, COMPOSE_PARAMS, last - first + 1, c->params[first], 0);
	GfxRef ref;
	size_t const bytes = (size_t) n * 3 * sizeof(float);
	float* to = gfxStream(D, bytes, 4, &ref);
	if (!to) {
		return false;
	}
	memcpy(to, C.verts, bytes);
	gfxBeginPass(D, &(struct GfxPass) { .colors = { { target, over ? GFX_LOAD : GFX_CLEAR, false, { 0, 0, 0, 1 } } }, .area = { 0, 0, w, h } });
	gfxViewport(D, 0, 0, (float) w, (float) h);
	gfxScissor(D, 0, 0, w, h);
	static const struct GfxState state = { .stride = 3 * sizeof(float), .attributes = { { GFX_FLOAT2, 0, 0 }, { GFX_FLOAT, 1, 8 } } };
	gfxUse(D, C.program, &state);
	GfxTexture* const bound[6] = { C.texA, C.texB, C.texPal, G.fb[G.shown], C.texMix, C.texParams };
	for (int b = 0; b < 6; b++) {
		gfxBindTexture(D, b, bound[b], (struct GfxSampler) { 0 });
	}
	struct {
		float w, h;
		int32_t scale;
	} const constants = { (float) w, (float) h, s };
	gfxConstants(D, &constants, sizeof constants);
	gfxBindVertices(D, ref);
	gfxDraw(D, n, 0);
	gfxEndPass(D);
	return true;
}

GfxTexture* vdp1GlTarget(int w, int h)
{
	if (!D) {
		return NULL;
	}
	if (w != T.w || h != T.h) {
		if (T.tex) {
			gfxDestroyTexture(D, T.tex);
		}
		if (T.readback) {
			gfxDestroyReadback(D, T.readback);
		}
		T.tex = texture(w, h, GFX_FORMAT_RGBA8, GFX_TEXTURE_TARGET | GFX_TEXTURE_SAMPLED);
		T.readback = gfxCreateReadback(D, (size_t) w * h * 4);
		T.w = w;
		T.h = h;
	}
	return T.tex;
}

void vdp1GlReadTarget(int w, int h, uint32_t* pixels, int pitch)
{
	if (!T.tex || !T.readback) {
		return;
	}
	gfxReadTexture(D, T.readback, T.tex, 0, 0, w, h);
	const uint8_t* rgba = gfxReadbackWait(D, T.readback);
	for (int y = 0; rgba && y < h; y++) {
		const uint8_t* p = rgba + (size_t) y * w * 4;
		uint32_t* to = pixels + (size_t) y * pitch;
		for (int x = 0; x < w; x++) {
			to[x] = (uint32_t) p[x * 4] << 16 | (uint32_t) p[x * 4 + 1] << 8 | p[x * 4 + 2];
		}
	}
}
