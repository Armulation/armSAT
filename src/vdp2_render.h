/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Between the VDP2's timing (vdp2.c) and its picture (vdp2_render.c), after Mednafen 1.32.1's
 * vdp2_render.h and vdp2_common.h (Copyright (C) 2016-2017 Mednafen Team, GPL-2.0-or-later). */
#ifndef VDP2_RENDER_H
#define VDP2_RENDER_H

#include "parts.h"

enum {
	RDBS_UNUSED = 0x0,
	RDBS_COEFF = 0x1,
	RDBS_NAME = 0x2,
	RDBS_CHAR = 0x3,
};

enum {
	VCP_NBG0_NT = 0x0,
	VCP_NBG1_NT = 0x1,
	VCP_NBG2_NT = 0x2,
	VCP_NBG3_NT = 0x3,
	VCP_NBG0_CG = 0x4,
	VCP_NBG1_CG = 0x5,
	VCP_NBG2_CG = 0x6,
	VCP_NBG3_CG = 0x7,
	VCP_NBG0_VCS = 0xC,
	VCP_NBG1_VCS = 0xD,
	VCP_CPU = 0xE,
	VCP_NOP = 0xF,
};

// What the timing side gives each line it has the renderer draw.
struct VDP2Rend_LIB {
	struct {
		uint32_t Xsp, Ysp;  // .10
		uint32_t Xp, Yp;    // .10
		uint32_t dX, dY;    // .10
		int32_t kx, ky;     // .16
		uint32_t KAstAccum;
		uint32_t DKAx;
	} rv[2];
	bool vdp1_hires8;
	bool win_ymet[2];
	uint16_t vdp1_line[352];
	// The GPU's rows for the line (vdp1_scale of them, 512 * vdp1_scale words each), or NULL.
	const uint16_t* vdp1_hi;
	int vdp1_scale;
};

void VDP2REND_Init(bool IsPAL);
// The GPU's rows of the VDP1's line taken for the line's drawing (on the emulation's thread).
void VDP2REND_Vdp1Hi(struct VDP2Rend_LIB* lib, int line, int width);
void VDP2REND_SetThreaded(bool on);
void VDP2REND_SetVideoParams(bool caspect, int sls, int sle, bool show_h_overscan, bool dohblend);
void VDP2REND_StartFrame(struct SatFrame* frame, bool clock28m, int SurfInterlaceField);
void VDP2REND_EndFrame(void);
void VDP2REND_Reset(bool powering_up);
void VDP2REND_SetLayerEnableMask(uint64_t mask);
struct VDP2Rend_LIB* VDP2REND_GetLIB(unsigned line);
void VDP2REND_DrawLine(int vdp2_line, uint32_t crt_line, bool field);
void VDP2REND_Write8_DB(uint32_t A, uint16_t DB);
void VDP2REND_Write16_DB(uint32_t A, uint16_t DB);
// After a state load: the renderer's copies from the timing side's registers, CRAM and VRAM.
void VDP2REND_LoadState(const uint16_t* rr, const uint16_t* cr, const uint16_t* vr);

#endif
