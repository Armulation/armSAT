/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef VDP1_GL_H
#define VDP1_GL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The VDP1's frame buffers drawn a second time on the GPU, at a multiple of their size: the commands
// the software VDP1 runs (vdp1.c, which keeps the timing and the frame buffers the game reads) are
// drawn here too, and the displayed frame buffer is read back for the VDP2 to mix. A pixel is the
// frame buffer's 16-bit word (its low byte in red, its high byte in green), so palette codes,
// priorities and the MSB survive as they are.
//
// Not drawn here (the software's frame buffer is shown instead while they're on): the 8-bit, rotated
// and double-interlace frame buffer modes.

struct Vdp1GlQuad {
	int32_t x[4], y[4];      // the corners, local coordinates added (A, B, C, D)
	uint16_t mode;           // CMDPMOD
	uint16_t color;          // an untextured one's word
	uint16_t gouraud[4];     // the table's words when mode has gouraud
	bool line;               // corners A and B only: a line
	// A sprite's texture (w and h 0: untextured): the key it's kept under (vdp1GlTextureKept), its
	// w x h words with 0x10000 set where transparent when it isn't kept yet, and which way it lies.
	uint64_t textureKey;
	const uint32_t* texels;
	int w, h;
	bool flipH, flipV;
	int32_t sysClipX, sysClipY, userClip[4];
};

// With a GLES 3 context current on this thread (and on it for every call below). scale 1 to 8.
bool vdp1GlInit(void* (*proc)(const char* name), int scale, char* error, size_t errorSize);
void vdp1GlShutdown(void);
bool vdp1GlOn(void);
int vdp1GlScale(void);
// The frame buffers as the software has them (at the start, and after a state is loaded).
void vdp1GlUpload(int which, const uint16_t* fb);
// Whether a texture is kept under the key (so its words needn't be made again).
bool vdp1GlTextureKept(uint64_t key);
// Into frame buffer `which`.
void vdp1GlDraw(int which, const struct Vdp1GlQuad* q);
void vdp1GlErase(int which, int x0, int y0, int x1, int y1, uint16_t word);
void vdp1GlPoke(int which, int x, int y, uint16_t word);
// Frame buffer `which` is the displayed one from now on.
void vdp1GlDisplay(int which);
// The displayed frame buffer's line into rows: scale rows 512 * scale words apart, the first
// width * scale words of each filled. False when it isn't on.
bool vdp1GlLine(int line, int width, uint16_t* rows);
// The finished picture (w x h 0xRRGGBB words, its top row first) drawn into a frame buffer, for a
// frontend that shows what the core draws in its context; bottomLeft when that frame buffer's first
// row is the bottom one. Works once vdp1GlInit() has found the GL functions, whether or not the rest
// of it succeeded.
bool vdp1GlShow(const uint32_t* pixels, int w, int h, unsigned frameBuffer, bool bottomLeft);

struct Vdp2Compose;
// The frame's lines left for the GPU (vdp2_render.h) mixed with the displayed frame buffer's sprites
// into a frame buffer, at the picture's size: w x h pixels, its lines scale rows each. over: the lines
// mixed on the CPU were drawn there first (vdp1GlShow) and are kept.
bool vdp2GlCompose(const struct Vdp2Compose* c, int w, int h, unsigned frameBuffer, bool bottomLeft, bool over);

// For tests: a frame buffer of its own, w x h, to mix into (kept until the size changes), and its
// pixels read back as 0xRRGGBB words, the top row first (when it was drawn into with bottomLeft false).
unsigned vdp1GlTarget(int w, int h);
void vdp1GlReadTarget(int w, int h, uint32_t* pixels, int pitch);

#endif
