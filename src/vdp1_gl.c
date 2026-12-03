/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vdp1_gl.h"
#include "vdp2_render.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

typedef unsigned GLenum;
typedef unsigned GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned GLbitfield;
typedef unsigned char GLboolean;
typedef intptr_t GLsizeiptr;

enum {
	GL_TEXTURE_2D = 0x0DE1, GL_TEXTURE0 = 0x84C0, GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_MAG_FILTER = 0x2800,
	GL_TEXTURE_WRAP_S = 0x2802, GL_TEXTURE_WRAP_T = 0x2803, GL_NEAREST = 0x2600, GL_CLAMP_TO_EDGE = 0x812F,
	GL_RGBA = 0x1908, GL_RGBA8 = 0x8058, GL_UNSIGNED_BYTE = 0x1401, GL_FLOAT = 0x1406, GL_FALSE = 0,
	GL_FRAMEBUFFER = 0x8D40, GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9, GL_COLOR_ATTACHMENT0 = 0x8CE0,
	GL_FRAMEBUFFER_COMPLETE = 0x8CD5, GL_COLOR_BUFFER_BIT = 0x4000, GL_SCISSOR_TEST = 0x0C11, GL_BLEND = 0x0BE2,
	GL_ARRAY_BUFFER = 0x8892, GL_STREAM_DRAW = 0x88E0, GL_STATIC_DRAW = 0x88E4, GL_TRIANGLES = 0x0004, GL_VERTEX_SHADER = 0x8B31,
	GL_FRAGMENT_SHADER = 0x8B30, GL_COMPILE_STATUS = 0x8B81, GL_LINK_STATUS = 0x8B82, GL_DEPTH_TEST = 0x0B71,
	GL_PACK_ALIGNMENT = 0x0D05, GL_PACK_ROW_LENGTH = 0x0D02, GL_UNPACK_ALIGNMENT = 0x0CF5,
};

static struct {
	void (*GenTextures)(GLsizei, GLuint*);
	void (*DeleteTextures)(GLsizei, const GLuint*);
	void (*BindTexture)(GLenum, GLuint);
	void (*ActiveTexture)(GLenum);
	void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*);
	void (*TexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void*);
	void (*TexParameteri)(GLenum, GLenum, GLint);
	void (*GenFramebuffers)(GLsizei, GLuint*);
	void (*DeleteFramebuffers)(GLsizei, const GLuint*);
	void (*BindFramebuffer)(GLenum, GLuint);
	void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
	GLenum (*CheckFramebufferStatus)(GLenum);
	void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum);
	void (*Viewport)(GLint, GLint, GLsizei, GLsizei);
	void (*Scissor)(GLint, GLint, GLsizei, GLsizei);
	void (*Enable)(GLenum);
	void (*Disable)(GLenum);
	void (*ClearColor)(float, float, float, float);
	void (*Clear)(GLbitfield);
	GLuint (*CreateShader)(GLenum);
	void (*ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*);
	void (*CompileShader)(GLuint);
	void (*GetShaderiv)(GLuint, GLenum, GLint*);
	void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei*, char*);
	void (*DeleteShader)(GLuint);
	GLuint (*CreateProgram)(void);
	void (*AttachShader)(GLuint, GLuint);
	void (*LinkProgram)(GLuint);
	void (*GetProgramiv)(GLuint, GLenum, GLint*);
	void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei*, char*);
	void (*UseProgram)(GLuint);
	void (*DeleteProgram)(GLuint);
	GLint (*GetUniformLocation)(GLuint, const char*);
	void (*Uniform1i)(GLint, GLint);
	void (*Uniform1f)(GLint, float);
	void (*Uniform2f)(GLint, float, float);
	void (*GenVertexArrays)(GLsizei, GLuint*);
	void (*DeleteVertexArrays)(GLsizei, const GLuint*);
	void (*BindVertexArray)(GLuint);
	void (*GenBuffers)(GLsizei, GLuint*);
	void (*DeleteBuffers)(GLsizei, const GLuint*);
	void (*BindBuffer)(GLenum, GLuint);
	void (*BufferData)(GLenum, GLsizeiptr, const void*, GLenum);
	void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void*);
	void (*EnableVertexAttribArray)(GLuint);
	void (*DrawArrays)(GLenum, GLint, GLsizei);
	void (*PixelStorei)(GLenum, GLint);
	void (*ReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*);
} gl;

enum { FB_W = 512, FB_H = 256, ATLAS_W = 2048, ATLAS_H = 1024, GRID_MOST = 16, VERTS_MOST = 24576, KEPT = 4096 };
// The fragment shader's uFlags.
enum { F_TEXTURED = 1, F_MESH = 2, F_GOURAUD = 4, F_HALF_FG = 8, F_HALF_BG = 16, F_MSB_ON = 32, F_CLIP_IN = 64, F_CLIP_OUT = 128 };

static struct {
	bool on;
	int scale;
	GLuint fbTex[2], fbo[2], backTex, backFbo, spriteTex, program, vao, vbo;
	GLint uScale, uTex, uBack;
	// The commands not drawn yet: their vertices, and their textures in the atlas (filled in rows).
	float* verts;
	int nverts, batchWhich;
	// The sprites' textures, kept in the atlas (filled in rows) until it's full: where each is, by its
	// key, and the atlas's rows not on the GPU yet.
	uint8_t* atlas;
	int atlasX, atlasY, atlasRow, dirty0, dirty1;
	struct Kept {
		uint64_t key;
		uint16_t x, y;
	} kept[KEPT];
	int keptCount;
	int shown, readWidth;
	bool readStale;
	uint8_t* read;      // the displayed frame buffer as read back (RGBA)
} G = { .shown = 1 };

// A vertex: its place in the frame buffer, its texel in the atlas, its shading, then what its command
// draws with (the same at each of its vertices): the flags, an untextured one's word, the system clip's
// far corner and the user clip.
enum { VERTEX_FLOATS = 15 };

static const char* const vertexText =
	"#version 300 es\n"
	"layout(location = 0) in vec2 aPos;\n"
	"layout(location = 1) in vec2 aUv;\n"
	"layout(location = 2) in vec3 aG;\n"
	"layout(location = 3) in vec4 aMode;\n"
	"layout(location = 4) in vec4 aClip;\n"
	"out vec2 vUv;\n"
	"out vec3 vG;\n"
	"flat out ivec4 vMode;\n"
	"flat out ivec4 vClip;\n"
	"void main() {\n"
	"	vUv = aUv;\n"
	"	vG = aG;\n"
	"	vMode = ivec4(aMode);\n"
	"	vClip = ivec4(aClip);\n"
	"	gl_Position = vec4(aPos.x / 256.0 - 1.0, aPos.y / 128.0 - 1.0, 0.0, 1.0);\n"
	"}\n";

// PlotPixel() of vdp1.c for the 16-bit frame buffer, a word at a time.
static const char* const fragmentText =
	"#version 300 es\n"
	"precision highp float;\n"
	"precision highp int;\n"
	"uniform sampler2D uTex;\n"
	"uniform sampler2D uBack;\n"
	"uniform float uScale;\n"
	"in vec2 vUv;\n"
	"in vec3 vG;\n"
	"flat in ivec4 vMode;\n"
	"flat in ivec4 vClip;\n"
	"out vec4 o;\n"
	"int word(vec4 c) { return int(c.r * 255.0 + 0.5) | (int(c.g * 255.0 + 0.5) << 8); }\n"
	"int gouraud(int pix) {\n"
	"	ivec3 g = ivec3(floor(vG + 0.5));\n"
	"	ivec3 c = clamp(ivec3(pix & 31, (pix >> 5) & 31, (pix >> 10) & 31) + g - 16, 0, 31);\n"
	"	return (pix & 0x8000) | c.r | (c.g << 5) | (c.b << 10);\n"
	"}\n"
	"void main() {\n"
	"	int flags = vMode.x;\n"
	"	ivec2 n = ivec2(floor(gl_FragCoord.xy / uScale));\n"
	"	if (n.x > vMode.z || n.y > vMode.w) discard;\n"
	"	bool inside = n.x >= vClip.x && n.x <= vClip.z && n.y >= vClip.y && n.y <= vClip.w;\n"
	"	if (((flags & 64) != 0 && !inside) || ((flags & 128) != 0 && inside)) discard;\n"
	"	if ((flags & 2) != 0 && ((n.x ^ n.y) & 1) != 0) discard;\n"
	"	int pix = vMode.y;\n"
	"	if ((flags & 1) != 0) {\n"
	"		vec4 t = texelFetch(uTex, ivec2(floor(vUv)), 0);\n"
	"		if (t.a < 0.5) discard;\n"
	"		pix = word(t);\n"
	"	}\n"
	"	bool gour = (flags & 4) != 0, halfFg = (flags & 8) != 0;\n"
	"	if ((flags & 48) != 0) {\n"
	"		int bg = word(texelFetch(uBack, ivec2(gl_FragCoord.xy), 0));\n"
	"		if ((flags & 32) != 0) {\n"
	"			pix = bg | 0x8000;\n"
	"		} else if ((bg & 0x8000) != 0) {\n"
	"			if (halfFg) {\n"
	"				if (gour) pix = gouraud(pix);\n"
	"				pix = ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1;\n"
	"			} else {\n"
	"				pix = gour ? 0 : (((bg & 0x7BDE) >> 1) | (bg & 0x8000));\n"
	"			}\n"
	"		} else if (halfFg) {\n"
	"			if (gour) pix = gouraud(pix);\n"
	"		} else {\n"
	"			pix = gour ? 0 : bg;\n"
	"		}\n"
	"	} else {\n"
	"		if (gour) pix = gouraud(pix);\n"
	"		if (halfFg) pix = ((pix & 0x7BDE) >> 1) | (pix & 0x8000);\n"
	"	}\n"
	"	o = vec4(float(pix & 255) / 255.0, float((pix >> 8) & 255) / 255.0, 0.0, 1.0);\n"
	"}\n";

static GLuint shader(GLenum kind, const char* text, char* error, size_t errorSize)
{
	GLuint s = gl.CreateShader(kind);
	gl.ShaderSource(s, 1, &text, NULL);
	gl.CompileShader(s);
	GLint ok = 0;
	gl.GetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[512] = "";
		gl.GetShaderInfoLog(s, sizeof log, NULL, log);
		snprintf(error, errorSize, "shader: %s", log);
		gl.DeleteShader(s);
		return 0;
	}
	return s;
}

static GLuint texture(int w, int h)
{
	GLuint t;
	gl.GenTextures(1, &t);
	gl.BindTexture(GL_TEXTURE_2D, t);
	gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	gl.TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return t;
}

static GLuint framebuffer(GLuint t)
{
	GLuint f;
	gl.GenFramebuffers(1, &f);
	gl.BindFramebuffer(GL_FRAMEBUFFER, f);
	gl.FramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t, 0);
	return f;
}

// The VDP2's mixing on the GPU (at the end of this file).
enum { C_VEC4S = COMPOSE_PARAMS / 4, C_FLOATS = 2 + COMPOSE_PARAMS };

static struct {
	GLuint program, vao, vbo, texA, texB, texPal, texMix;
	GLint uA, uB, uPal, uSpr, uMix, uScale, uSize, uFlip;
	float* verts;
	bool failed;  // its shader didn't compile: not tried again
} C;

// The finished picture into a frame buffer (the frontend's): its own texture and program.
static struct {
	bool loaded;
	GLuint tex, program, vao, vbo;
	int w, h;
} P;

static const char* const showVertexText =
	"#version 300 es\n"
	"layout(location = 0) in vec2 aPos;\n"
	"out vec2 vUv;\n"
	"uniform float uFlip;\n"
	"void main() {\n"
	"	vUv = vec2(aPos.x, uFlip > 0.5 ? 1.0 - aPos.y : aPos.y);\n"
	"	gl_Position = vec4(aPos * 2.0 - 1.0, 0.0, 1.0);\n"
	"}\n";

// (The picture's pixels are 0xRRGGBB words: blue first in memory.)
static const char* const showFragmentText =
	"#version 300 es\n"
	"precision mediump float;\n"
	"uniform sampler2D uTex;\n"
	"in vec2 vUv;\n"
	"out vec4 o;\n"
	"void main() { o = vec4(texture(uTex, vUv).bgr, 1.0); }\n";

bool vdp1GlShow(const uint32_t* pixels, int w, int h, unsigned frameBuffer, bool bottomLeft)
{
	if (!P.loaded) {
		return false;
	}
	if (!P.program) {
		char error[256];
		GLuint vs = shader(GL_VERTEX_SHADER, showVertexText, error, sizeof error);
		GLuint fs = vs ? shader(GL_FRAGMENT_SHADER, showFragmentText, error, sizeof error) : 0;
		if (!fs) {
			return false;
		}
		P.program = gl.CreateProgram();
		gl.AttachShader(P.program, vs);
		gl.AttachShader(P.program, fs);
		gl.LinkProgram(P.program);
		gl.DeleteShader(vs);
		gl.DeleteShader(fs);
		static const float quad[12] = { 0, 0, 1, 0, 1, 1, 0, 0, 1, 1, 0, 1 };
		gl.GenVertexArrays(1, &P.vao);
		gl.GenBuffers(1, &P.vbo);
		gl.BindVertexArray(P.vao);
		gl.BindBuffer(GL_ARRAY_BUFFER, P.vbo);
		gl.BufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
		gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, (void*) 0);
		gl.EnableVertexAttribArray(0);
	}
	gl.ActiveTexture(GL_TEXTURE0);
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
	if (w != P.w || h != P.h) {
		if (P.tex) {
			gl.DeleteTextures(1, &P.tex);
		}
		P.tex = texture(w, h);
		P.w = w;
		P.h = h;
	}
	gl.BindTexture(GL_TEXTURE_2D, P.tex);
	gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	gl.BindFramebuffer(GL_FRAMEBUFFER, frameBuffer);
	gl.Viewport(0, 0, w, h);
	gl.Disable(GL_SCISSOR_TEST);
	gl.Disable(GL_BLEND);
	gl.Disable(GL_DEPTH_TEST);
	gl.UseProgram(P.program);
	gl.Uniform1i(gl.GetUniformLocation(P.program, "uTex"), 0);
	gl.Uniform1f(gl.GetUniformLocation(P.program, "uFlip"), bottomLeft ? 1.0f : 0.0f);
	gl.BindVertexArray(P.vao);
	gl.DrawArrays(GL_TRIANGLES, 0, 6);
	// The frontend's context left tidy.
	gl.BindVertexArray(0);
	gl.BindBuffer(GL_ARRAY_BUFFER, 0);
	gl.UseProgram(0);
	gl.BindTexture(GL_TEXTURE_2D, 0);
	return true;
}

bool vdp1GlInit(void* (*proc)(const char* name), int scale, char* error, size_t errorSize)
{
	vdp1GlShutdown();
#define LOAD(name) (*(void**) &gl.name = proc("gl" #name), gl.name != NULL)
	if (!(LOAD(GenTextures) && LOAD(DeleteTextures) && LOAD(BindTexture) && LOAD(ActiveTexture) && LOAD(TexImage2D) &&
	      LOAD(TexSubImage2D) && LOAD(TexParameteri) && LOAD(GenFramebuffers) && LOAD(DeleteFramebuffers) &&
	      LOAD(BindFramebuffer) && LOAD(FramebufferTexture2D) && LOAD(CheckFramebufferStatus) && LOAD(BlitFramebuffer) &&
	      LOAD(Viewport) && LOAD(Scissor) && LOAD(Enable) && LOAD(Disable) && LOAD(ClearColor) && LOAD(Clear) &&
	      LOAD(CreateShader) && LOAD(ShaderSource) && LOAD(CompileShader) && LOAD(GetShaderiv) && LOAD(GetShaderInfoLog) &&
	      LOAD(DeleteShader) && LOAD(CreateProgram) && LOAD(AttachShader) && LOAD(LinkProgram) && LOAD(GetProgramiv) &&
	      LOAD(GetProgramInfoLog) && LOAD(UseProgram) && LOAD(DeleteProgram) && LOAD(GetUniformLocation) && LOAD(Uniform1i) &&
	      LOAD(Uniform1f) && LOAD(Uniform2f) && LOAD(GenVertexArrays) && LOAD(DeleteVertexArrays) && LOAD(BindVertexArray) &&
	      LOAD(GenBuffers) && LOAD(DeleteBuffers) && LOAD(BindBuffer) && LOAD(BufferData) && LOAD(VertexAttribPointer) &&
	      LOAD(EnableVertexAttribArray) && LOAD(DrawArrays) && LOAD(PixelStorei) && LOAD(ReadPixels))) {
		snprintf(error, errorSize, "a GL function is missing");
		return false;
	}
#undef LOAD
	P.loaded = true;
	G.scale = scale < 1 ? 1 : scale > 8 ? 8 : scale;
	const int w = FB_W * G.scale, h = FB_H * G.scale;
	GLuint vs = shader(GL_VERTEX_SHADER, vertexText, error, errorSize);
	GLuint fs = vs ? shader(GL_FRAGMENT_SHADER, fragmentText, error, errorSize) : 0;
	if (!fs) {
		return false;
	}
	G.program = gl.CreateProgram();
	gl.AttachShader(G.program, vs);
	gl.AttachShader(G.program, fs);
	gl.LinkProgram(G.program);
	gl.DeleteShader(vs);
	gl.DeleteShader(fs);
	GLint ok = 0;
	gl.GetProgramiv(G.program, GL_LINK_STATUS, &ok);
	if (!ok) {
		snprintf(error, errorSize, "the program didn't link");
		return false;
	}
	G.uScale = gl.GetUniformLocation(G.program, "uScale");
	G.uTex = gl.GetUniformLocation(G.program, "uTex");
	G.uBack = gl.GetUniformLocation(G.program, "uBack");
	for (int i = 0; i < 2; i++) {
		G.fbTex[i] = texture(w, h);
		G.fbo[i] = framebuffer(G.fbTex[i]);
		if (gl.CheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
			snprintf(error, errorSize, "the frame buffer can't be drawn into");
			return false;
		}
		gl.ClearColor(0, 0, 0, 1);
		gl.Clear(GL_COLOR_BUFFER_BIT);
	}
	G.backTex = texture(w, h);
	G.backFbo = framebuffer(G.backTex);
	G.spriteTex = texture(ATLAS_W, ATLAS_H);
	gl.GenVertexArrays(1, &G.vao);
	gl.GenBuffers(1, &G.vbo);
	gl.BindVertexArray(G.vao);
	gl.BindBuffer(GL_ARRAY_BUFFER, G.vbo);
	static const int sizes[5] = { 2, 2, 3, 4, 4 };
	for (int a = 0, at = 0; a < 5; at += sizes[a++]) {
		gl.VertexAttribPointer(a, sizes[a], GL_FLOAT, GL_FALSE, VERTEX_FLOATS * sizeof(float), (void*) (at * sizeof(float)));
		gl.EnableVertexAttribArray(a);
	}
	G.read = calloc((size_t) w * h, 4);
	G.verts = malloc((size_t) VERTS_MOST * VERTEX_FLOATS * sizeof(float));
	G.atlas = malloc((size_t) ATLAS_W * ATLAS_H * 4);
	G.dirty0 = ATLAS_H;
	G.readStale = true;
	G.on = G.read && G.verts && G.atlas;
	return G.on;
}

void vdp1GlShutdown(void)
{
	if (G.program) {
		gl.DeleteProgram(G.program);
		gl.DeleteTextures(2, G.fbTex);
		gl.DeleteFramebuffers(2, G.fbo);
		gl.DeleteTextures(1, &G.backTex);
		gl.DeleteFramebuffers(1, &G.backFbo);
		gl.DeleteTextures(1, &G.spriteTex);
		gl.DeleteVertexArrays(1, &G.vao);
		gl.DeleteBuffers(1, &G.vbo);
	}
	if (C.program) {
		gl.DeleteProgram(C.program);
		gl.DeleteVertexArrays(1, &C.vao);
		gl.DeleteBuffers(1, &C.vbo);
		gl.DeleteTextures(1, &C.texA);
		gl.DeleteTextures(1, &C.texB);
		gl.DeleteTextures(1, &C.texPal);
		gl.DeleteTextures(1, &C.texMix);
		free(C.verts);
	}
	memset(&C, 0, sizeof C);
	if (P.program) {
		gl.DeleteProgram(P.program);
		gl.DeleteVertexArrays(1, &P.vao);
		gl.DeleteBuffers(1, &P.vbo);
	}
	if (P.tex) {
		gl.DeleteTextures(1, &P.tex);
	}
	memset(&P, 0, sizeof P);
	free(G.read);
	free(G.verts);
	free(G.atlas);
	memset(&G, 0, sizeof G);
	G.shown = 1;
}

bool vdp1GlOn(void)
{
	return G.on;
}

int vdp1GlScale(void)
{
	return G.scale;
}

static void drawState(int which);

// The waiting commands drawn, in their order, in one go.
static void flush(void)
{
	if (!G.nverts) {
		return;
	}
	drawState(G.batchWhich);
	if (G.dirty1 > G.dirty0) {
		gl.ActiveTexture(GL_TEXTURE0);
		gl.BindTexture(GL_TEXTURE_2D, G.spriteTex);
		gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
		gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, G.dirty0, ATLAS_W, G.dirty1 - G.dirty0, GL_RGBA, GL_UNSIGNED_BYTE, G.atlas + (size_t) G.dirty0 * ATLAS_W * 4);
		G.dirty0 = ATLAS_H;
		G.dirty1 = 0;
	}
	gl.ActiveTexture(GL_TEXTURE0 + 1);
	gl.BindTexture(GL_TEXTURE_2D, G.backTex);
	gl.ActiveTexture(GL_TEXTURE0);
	gl.BindTexture(GL_TEXTURE_2D, G.spriteTex);
	gl.Disable(GL_SCISSOR_TEST);
	gl.UseProgram(G.program);
	gl.Uniform1f(G.uScale, (float) G.scale);
	gl.Uniform1i(G.uTex, 0);
	gl.Uniform1i(G.uBack, 1);
	gl.BindVertexArray(G.vao);
	gl.BindBuffer(GL_ARRAY_BUFFER, G.vbo);
	gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr) ((size_t) G.nverts * VERTEX_FLOATS * sizeof(float)), G.verts, GL_STREAM_DRAW);
	gl.DrawArrays(GL_TRIANGLES, 0, G.nverts);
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

static void drawState(int which)
{
	gl.BindFramebuffer(GL_FRAMEBUFFER, G.fbo[which]);
	gl.Viewport(0, 0, FB_W * G.scale, FB_H * G.scale);
	gl.Disable(GL_BLEND);
	gl.Disable(GL_DEPTH_TEST);
	if (which == G.shown) {
		G.readStale = true;
	}
}

void vdp1GlUpload(int which, const uint16_t* fb)
{
	if (!G.on) {
		return;
	}
	flush();
	// A line at a time, each pixel a square of the scale.
	const int s = G.scale;
	uint8_t* row = malloc((size_t) FB_W * s * s * 4);
	gl.BindTexture(GL_TEXTURE_2D, G.fbTex[which]);
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
	for (int y = 0; y < FB_H; y++) {
		for (int x = 0; x < FB_W * s; x++) {
			const uint16_t word = fb[(y << 9) + x / s];
			uint8_t* p = row + x * 4;
			p[0] = word & 0xFF;
			p[1] = word >> 8;
			p[2] = 0;
			p[3] = 255;
		}
		for (int k = 1; k < s; k++) {
			memcpy(row + (size_t) k * FB_W * s * 4, row, (size_t) FB_W * s * 4);
		}
		gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, y * s, FB_W * s, s, GL_RGBA, GL_UNSIGNED_BYTE, row);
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
	drawState(which);
	const int s = G.scale;
	x1 = x1 > FB_W ? FB_W : x1;
	y1 = y1 >= FB_H ? FB_H - 1 : y1;
	gl.Enable(GL_SCISSOR_TEST);
	gl.Scissor(x0 * s, y0 * s, (x1 - x0) * s, (y1 - y0 + 1) * s);
	gl.ClearColor((word & 0xFF) / 255.0f, (word >> 8) / 255.0f, 0, 1);
	gl.Clear(GL_COLOR_BUFFER_BIT);
	gl.Disable(GL_SCISSOR_TEST);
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
	if (G.readStale || width > G.readWidth) {
		// (Only as wide as the picture shows.)
		flush();
		gl.BindFramebuffer(GL_FRAMEBUFFER, G.fbo[G.shown]);
		// (Its rows one after another, as wide as was read.)
		gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
		gl.ReadPixels(0, 0, width * s, FB_H * s, GL_RGBA, GL_UNSIGNED_BYTE, G.read);
		G.readStale = false;
		G.readWidth = width;
	}
	for (int r = 0; r < s; r++) {
		const uint8_t* p = G.read + ((size_t) (line & 0xFF) * s + r) * G.readWidth * s * 4;
		uint16_t* to = rows + (size_t) r * w;
		int i = 0;
#if defined(__aarch64__)
		// A word from each pixel's red and green bytes, sixteen at a time.
		for (; i + 16 <= width * s; i += 16) {
			const uint8x16x4_t px = vld4q_u8(p + i * 4);
			uint8x16x2_t word = { { px.val[0], px.val[1] } };
			vst2q_u8((uint8_t*) (to + i), word);
		}
#endif
		for (; i < width * s; i++) {
			to[i] = p[i * 4] | p[i * 4 + 1] << 8;
		}
	}
	return true;
}

// A corner pushed out to its pixel's far edge when it lies on the far side of the shape (a pixel at
// x covers x to x + 1), so the shape takes in the pixels the VDP1's lines would.
static float edge(int32_t v, float centre, bool farByDefault)
{
	return (float) v + (v > centre || (v == centre && farByDefault) ? 1.0f : 0.0f);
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

	// Its texture's place in the atlas: where it's kept, or a new place (the atlas started again when
	// it or the list is full, once what uses it is drawn). u across A to B, v down A to D.
	float u0 = 0, u1 = 0, v0 = 0, v1 = 0;
	if (textured) {
		const uint64_t key = q->textureKey ? q->textureKey : 1;
		struct Kept* k = keptFind(key);
		if (k->key != key) {
			if (!q->texels) {
				return;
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
			for (int y = 0; y < th; y++) {
				const uint32_t* src = q->texels + (size_t) y * q->w;
				uint8_t* dst = G.atlas + ((size_t) (G.atlasY + y) * ATLAS_W + G.atlasX) * 4;
				for (int x = 0; x < tw; x++) {
					dst[x * 4] = src[x] & 0xFF;
					dst[x * 4 + 1] = (src[x] >> 8) & 0xFF;
					dst[x * 4 + 2] = 0;
					dst[x * 4 + 3] = (src[x] & 0x10000) ? 0 : 255;
				}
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
		// (Just short of its far edges, so a texel of its neighbour's is never fetched.)
		const float ax = (float) k->x, ay = (float) k->y, fw = (float) tw - 0.01f, fh = (float) th - 0.01f;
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
		gl.Disable(GL_SCISSOR_TEST);
		gl.BindFramebuffer(GL_READ_FRAMEBUFFER, G.fbo[which]);
		gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, G.backFbo);
		gl.BlitFramebuffer(bx0, by0, bx1, by1, bx0, by0, bx1, by1, GL_COLOR_BUFFER_BIT, GL_NEAREST);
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

// ---- The VDP2's mixing on the GPU: T_DrawSpriteData() and T_MixIt() of vdp2_render.c for the lines
// it left (struct Vdp2Compose), a quad a line, the line's registers as its vertices' attributes

static const char* const composeVertexText =
	"#version 300 es\n"
	"layout(location = 0) in vec2 aPos;\n"
	"layout(location = 1) in vec4 a0;\n"
	"layout(location = 2) in vec4 a1;\n"
	"layout(location = 3) in vec4 a2;\n"
	"layout(location = 4) in vec4 a3;\n"
	"layout(location = 5) in vec4 a4;\n"
	"layout(location = 6) in vec4 a5;\n"
	"layout(location = 7) in vec4 a6;\n"
	"layout(location = 8) in vec4 a7;\n"
	"uniform vec2 uSize;\n"
	"uniform float uFlip;\n"
	"out vec2 vPix;\n"
	"flat out vec4 p0;\n"
	"flat out vec4 p1;\n"
	"flat out vec4 p2;\n"
	"flat out vec4 p3;\n"
	"flat out vec4 p4;\n"
	"flat out vec4 p5;\n"
	"flat out vec4 p6;\n"
	"flat out vec4 p7;\n"
	"void main() {\n"
	"	vPix = aPos;\n"
	"	p0 = a0; p1 = a1; p2 = a2; p3 = a3; p4 = a4; p5 = a5; p6 = a6; p7 = a7;\n"
	"	vec2 n = aPos / uSize * 2.0 - 1.0;\n"
	"	gl_Position = vec4(n.x, uFlip > 0.5 ? -n.y : n.y, 0.0, 1.0);\n"
	"}\n";

static const char* const composeFragmentText =
	"#version 300 es\n"
	"precision highp float;\n"
	"precision highp int;\n"
	"uniform sampler2D uA;\n"
	"uniform sampler2D uB;\n"
	"uniform sampler2D uPal;\n"
	"uniform sampler2D uSpr;\n"
	"uniform sampler2D uMix;\n"
	"uniform int uScale;\n"
	"in vec2 vPix;\n"
	"flat in vec4 p0;\n"
	"flat in vec4 p1;\n"
	"flat in vec4 p2;\n"
	"flat in vec4 p3;\n"
	"flat in vec4 p4;\n"
	"flat in vec4 p5;\n"
	"flat in vec4 p6;\n"
	"flat in vec4 p7;\n"
	"out vec4 o;\n"
	// The pixels as the mixer has them: flags (the 64-bit pixel's low word) and color.
	"int fl[8];\n"
	"ivec3 col[8];\n"
	"bool used[8];\n"
	"int rank(int k) { return ((fl[k] >> 8) & 255) + k; }\n"
	// The topmost one not taken yet (the null pixel, 6, stays).
	"int take() {\n"
	"	int best = 6, bestRank = -1;\n"
	"	for (int k = 0; k < 8; k++) {\n"
	"		if (!used[k]) { int r = rank(k); if (r > bestRank) { bestRank = r; best = k; } }\n"
	"	}\n"
	"	if (best != 6) used[best] = true;\n"
	"	return best;\n"
	"}\n"
	"ivec3 rgb24(int v) { return ivec3(v & 255, (v >> 8) & 255, (v >> 16) & 255); }\n"
	// GetCWV() for one value of the sprite window bit.
	"bool cwv(int ctrl, bool x0, bool x1, bool y0, bool y1, bool sw) {\n"
	"	bool logic = (ctrl & 128) != 0;\n"
	"	bool w0 = (ctrl & 2) != 0 ? ((x0 && y0) != ((ctrl & 1) != 0)) : logic;\n"
	"	bool w1 = (ctrl & 8) != 0 ? ((x1 && y1) != ((ctrl & 4) != 0)) : logic;\n"
	"	bool s = (ctrl & 32) != 0 ? (sw != ((ctrl & 16) != 0)) : logic;\n"
	"	return logic ? (w0 && w1 && s) : (w0 || w1 || s);\n"
	"}\n"
	"void main() {\n"
	"	int X = int(vPix.x), Y = int(vPix.y);\n"
	"	int tvxo = int(p0.x), w = int(p0.y), bits = int(p0.w);\n"
	"	int nx = X / uScale + int(p6.x);\n"
	"	if (nx < tvxo || nx >= tvxo + w) { o = vec4(vec3(rgb24(int(p5.w))) / 255.0, 1.0); return; }\n"
	"	int i = nx - tvxo, row = int(p6.z);\n"
	"	bool dual = (bits & 1) != 0;\n"
	"	int special = (bits >> 1) & 7;\n"
	// The line as mixed without sprites: the pixel as it is where there's no sprite to see.
	"	vec4 base = texelFetch(uMix, ivec2(i, row), 0);\n"
	"	o = vec4(base.rgb, 1.0);\n"
	"	if ((bits & 256) == 0) return;\n"
	// The sprite pixel (T_DrawSpriteData).
	"	fl[5] = 0; col[5] = ivec3(0); used[5] = false;\n"
	"	{\n"
	"		int sx = ((X + (int(p6.x) - tvxo) * uScale) >> ((bits >> 6) & 1));\n"
	"		int sy = int(p0.z) * uScale + (Y - int(p6.y));\n"
	"		vec4 t = texelFetch(uSpr, ivec2(sx, sy), 0);\n"
	"		int src = int(t.r * 255.0 + 0.5) | (int(t.g * 255.0 + 0.5) << 8);\n"	"		if (src == 0) return;\n"
	"		bool winEn = (bits & 512) != 0, type8 = (bits & 2048) != 0, winTypes = (bits & 4096) != 0;\n"
	"		int f = int(p1.y), pr = 0, cc = 0;\n"
	"		bool tp = false, sw = false;\n"
	"		ivec3 c;\n"
	"		if ((bits & 1024) != 0 && (src & 0x8000) != 0) {\n"
	"			c = ivec3((src << 3) & 0xF8, (src >> 2) & 0xF8, (src >> 7) & 0xF8);\n"
	"			f |= 1;\n"
	"			if ((bits & 8192) != 0) f |= 16;\n"
	"			if (type8) tp = (src & 255) == 0; else if (winEn && winTypes) tp = (src & 0x7FFF) == 0;\n"
	"		} else {\n"
	"			if (type8) src &= 255;\n"
	"			tp = src == 0;\n"
	"			int fields = int(p1.z), dcMask = int(p1.w);\n"
	"			int prMask = (fields >> 8) & 15, ccMask = (fields >> 16) & 15;\n"
	"			pr = (src >> (fields & 255)) & prMask;\n"
	"			cc = (src >> ((fields >> 12) & 15)) & ccMask;\n"
	"			int dc = src & dcMask;\n"
	"			bool nshad = dc == dcMask - 1;\n"
	"			bool sd = winTypes && (src & 0x8000) != 0;\n"
	"			vec4 pc = texelFetch(uPal, ivec2((int(p1.x) + dc) & 2047, int(p5.z)), 0);\n"
	"			c = ivec3(pc.rgb * 255.0 + 0.5);\n"
	"			if (pc.a > 0.5 && (bits & 8192) != 0) f |= 16;\n"
	"			if (winEn) sw = sd;\n"
	"			if (nshad) {\n"
	"				f |= 64;\n"
	"			} else if (winEn) {\n"
	"				if (winTypes) tp = (src & 0x7FFF) == 0;\n"
	"			} else if (sd) {\n"
	"				if ((src & 0x7FFF) != 0) f |= 128; else if ((bits & 128) != 0) f |= 64; else tp = true;\n"
	"			}\n"
	"		}\n"
	"		int prio = tp ? 0 : ((int(p2.x) >> (pr * 3)) & 7);\n"
	"		int ratio = ((cc < 4 ? int(p2.y) : int(p2.z)) >> ((cc & 3) * 5)) & 31;\n"
	"		f |= (prio << 11) | (ratio << 24) | (((int(p2.w) >> pr) & 1) << 4);\n"
	// Its window (ApplyWin).
	"		int win = int(p7.w);\n"
	"		bool x0 = i >= int(p6.w) && i <= int(p7.x), x1 = i >= int(p7.y) && i <= int(p7.z);\n"
	"		bool y0 = (win & 1) != 0, y1 = (win & 2) != 0;\n"
	"		if (cwv((win >> 8) & 255, x0, x1, y0, y1, sw)) f = 0;\n"
	"		else if (cwv((win >> 16) & 255, x0, x1, y0, y1, sw)) f &= ~16;\n"
	"		fl[5] = f; col[5] = c;\n"
	"	}\n"
	// Where the sprite pixel can't be seen, or is all that's seen, there's no more to mix.
	"	int spriteRank = ((fl[5] >> 8) & 255) + 5, top = int(base.a * 255.0 + 0.5);\n"
	"	if (spriteRank < 8) return;\n"
	"	int pix = fl[5]; ivec3 rgb = col[5];\n"
	"	bool whole = false;\n"
	"	if (spriteRank > (top & 63)) {\n"
	// (A shadow sprite on top: what's under it as mixed, halved where shadows fall.)
	"		if ((pix & 64) != 0) { if (top >= 128) o = vec4(vec3(ivec3(base.rgb * 255.0 + 0.5) >> 1) / 255.0, 1.0); return; }\n"
	"		whole = (pix & 16) != 0;\n"
	"	} else {\n"
	"		if ((top & 64) == 0) return;\n"
	"		whole = true;\n"
	"	}\n"
	"	if (whole) {\n"
	"	for (int k = 0; k < 5; k++) {\n"
	"		vec4 a = texelFetch(uA, ivec2(i, k * 256 + row), 0);\n"
	"		vec4 b = texelFetch(uB, ivec2(i, k * 256 + row), 0);\n"
	"		col[k] = ivec3(a.rgb * 255.0 + 0.5);\n"
	"		fl[k] = int(a.a * 255.0 + 0.5) | (int(b.r * 255.0 + 0.5) << 8) | (int(b.g * 255.0 + 0.5) << 16) | (int(b.b * 255.0 + 0.5) << 24);\n"
	"		if (dual && k < 3) { fl[k] = 0; col[k] = ivec3(0); }\n"
	"		used[k] = false;\n"
	"	}\n"
	"	fl[6] = 0; col[6] = ivec3(0); used[6] = false;\n"
	"	fl[7] = int(p3.y) & 255; fl[7] |= ((int(p3.y) >> 8) & 31) << 24; col[7] = rgb24(int(p3.x)); used[7] = false;\n"
	// T_MixIt.
	"	int st = take();\n"
	"	pix = fl[st]; rgb = col[st];\n"
	"	if ((pix & 64) != 0) { st = take(); pix = fl[st] | 64; rgb = col[st]; }\n"
	"	if ((fl[5] & 64) != 0) used[5] = true;\n"
	"	if ((pix & 16) != 0) {\n"
	"		int s2 = take(), s3 = take();\n"
	"		int pix2 = fl[s2], pix3 = fl[s3];\n"
	"		ivec3 c2 = col[s2], c3 = col[s3];\n"
	"		bool cram0 = special == 2 || special == 4, excc = special >= 2 && special <= 5;\n"
	"		if ((pix & 2) != 0) {\n"
	"			int pix4 = pix3; ivec3 c4 = c3;\n"
	"			ivec3 lineRgb = rgb24(int(p3.z));\n"
	"			pix3 = pix2; c3 = c2;\n"
	"			int lf = int(p3.w);\n"
	"			pix2 = ((lf & 1) << 4) | ((lf & 1) << 17) | (((lf >> 8) & 31) << 24);\n"
	"			c2 = lineRgb;\n"
	"			if (special == 4) {\n"
	"				ivec3 third = c3;\n"
	"				if ((pix3 & 0x20000) != 0) third = third >> 1;\n"
	"				c2 = (lineRgb + third) >> 1;\n"
	"			} else if (special == 5) {\n"
	"				if ((pix3 & 1) != 0) {\n"
	"					ivec3 third = c3;\n"
	"					if ((pix3 & 0x20000) != 0 && (pix4 & 1) != 0) third = (third + c4) >> 1;\n"
	"					c2 = (lineRgb + third) >> 1;\n"
	"				}\n"
	"			}\n"
	"		} else if (excc && (pix2 & 0x20000) != 0 && (cram0 || (pix3 & 1) != 0)) {\n"
	"			c2 = (c2 + c3) >> 1;\n"
	"		}\n"
	"		if (special == 6 && (pix2 & 1) == 0) c2 = rgb;\n"
	"		if ((bits & 32) != 0) {\n"
	"			rgb = min(rgb + c2, ivec3(255));\n"
	"		} else {\n"
	"			int fore = ((((bits & 16) != 0 ? pix2 : pix) >> 24) & 255) ^ 31;\n"
	"			rgb = (rgb * fore + c2 * (32 - fore)) >> 5;\n"
	"		}\n"
	"	}\n"	"	}\n"
	"	if ((pix & 4) != 0) {\n"
	"		vec3 offs = (pix & 8) != 0 ? vec3(p4.w, p5.x, p5.y) : vec3(p4.x, p4.y, p4.z);\n"
	"		rgb = clamp(rgb + ivec3(offs), 0, 255);\n"
	"	}\n"
	"	if ((pix & 255) >= 96) rgb = rgb >> 1;\n"
	"	o = vec4(vec3(rgb) / 255.0, 1.0);\n"
	"}\n";

bool vdp2GlCompose(const struct Vdp2Compose* c, int w, int h, unsigned frameBuffer, bool bottomLeft, bool over)
{
	if (!G.on || !c || C.failed) {
		return false;
	}
	flush();
	if (!C.program) {
		C.failed = true;
		char error[512] = "";
		GLuint vs = shader(GL_VERTEX_SHADER, composeVertexText, error, sizeof error);
		GLuint fs = vs ? shader(GL_FRAGMENT_SHADER, composeFragmentText, error, sizeof error) : 0;
		if (!fs) {
			fprintf(stderr, "magSAT: the mixing shader: %s\n", error);
			return false;
		}
		C.program = gl.CreateProgram();
		gl.AttachShader(C.program, vs);
		gl.AttachShader(C.program, fs);
		gl.LinkProgram(C.program);
		gl.DeleteShader(vs);
		gl.DeleteShader(fs);
		GLint ok = 0;
		gl.GetProgramiv(C.program, GL_LINK_STATUS, &ok);
		if (!ok) {
			gl.GetProgramInfoLog(C.program, sizeof error, NULL, error);
			fprintf(stderr, "magSAT: the mixing program: %s\n", error);
			gl.DeleteProgram(C.program);
			C.program = 0;
			return false;
		}
		C.failed = false;
		C.uA = gl.GetUniformLocation(C.program, "uA");
		C.uB = gl.GetUniformLocation(C.program, "uB");
		C.uPal = gl.GetUniformLocation(C.program, "uPal");
		C.uSpr = gl.GetUniformLocation(C.program, "uSpr");
		C.uMix = gl.GetUniformLocation(C.program, "uMix");
		C.uScale = gl.GetUniformLocation(C.program, "uScale");
		C.uSize = gl.GetUniformLocation(C.program, "uSize");
		C.uFlip = gl.GetUniformLocation(C.program, "uFlip");
		C.texA = texture(COMPOSE_WIDTH, 5 * COMPOSE_LINES);
		C.texB = texture(COMPOSE_WIDTH, 5 * COMPOSE_LINES);
		C.texPal = texture(2048, COMPOSE_PALETTES);
		C.texMix = texture(COMPOSE_WIDTH, COMPOSE_LINES);
		gl.GenVertexArrays(1, &C.vao);
		gl.GenBuffers(1, &C.vbo);
		gl.BindVertexArray(C.vao);
		gl.BindBuffer(GL_ARRAY_BUFFER, C.vbo);
		gl.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, C_FLOATS * sizeof(float), (void*) 0);
		gl.EnableVertexAttribArray(0);
		for (int a = 0; a < C_VEC4S; a++) {
			gl.VertexAttribPointer(1 + a, 4, GL_FLOAT, GL_FALSE, C_FLOATS * sizeof(float), (void*) ((2 + a * 4) * sizeof(float)));
			gl.EnableVertexAttribArray(1 + a);
		}
		C.verts = malloc((size_t) COMPOSE_LINES * 6 * C_FLOATS * sizeof(float));
	}
	// The lines' quads, and which rows of the layers and palettes they need.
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
			float* v = C.verts + (size_t) n++ * C_FLOATS;
			v[0] = quad[k][0];
			v[1] = quad[k][1];
			memcpy(v + 2, p, COMPOSE_PARAMS * sizeof(float));
		}
	}
	if (!n) {
		return false;
	}
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 4);
	gl.ActiveTexture(GL_TEXTURE0);
	gl.BindTexture(GL_TEXTURE_2D, C.texA);
	for (int k = 0; k < 5 && lastLayers >= 0; k++) {
		gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, k * COMPOSE_LINES + firstLayers, COMPOSE_WIDTH, lastLayers - firstLayers + 1, GL_RGBA, GL_UNSIGNED_BYTE, c->a[k][firstLayers]);
	}
	gl.ActiveTexture(GL_TEXTURE0 + 1);
	gl.BindTexture(GL_TEXTURE_2D, C.texB);
	for (int k = 0; k < 5 && lastLayers >= 0; k++) {
		gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, k * COMPOSE_LINES + firstLayers, COMPOSE_WIDTH, lastLayers - firstLayers + 1, GL_RGBA, GL_UNSIGNED_BYTE, c->b[k][firstLayers]);
	}
	gl.ActiveTexture(GL_TEXTURE0 + 2);
	gl.BindTexture(GL_TEXTURE_2D, C.texPal);
	gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 2048, c->paletteRows, GL_RGBA, GL_UNSIGNED_BYTE, c->palettes);
	gl.ActiveTexture(GL_TEXTURE0 + 4);
	gl.BindTexture(GL_TEXTURE_2D, C.texMix);
	gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, first, COMPOSE_WIDTH, last - first + 1, GL_RGBA, GL_UNSIGNED_BYTE, c->mix[first]);
	gl.ActiveTexture(GL_TEXTURE0 + 3);
	gl.BindTexture(GL_TEXTURE_2D, G.fbTex[G.shown]);
	gl.BindFramebuffer(GL_FRAMEBUFFER, frameBuffer);
	gl.Viewport(0, 0, w, h);
	gl.Disable(GL_SCISSOR_TEST);
	gl.Disable(GL_BLEND);
	gl.Disable(GL_DEPTH_TEST);
	if (!over) {
		gl.ClearColor(0, 0, 0, 1);
		gl.Clear(GL_COLOR_BUFFER_BIT);
	}
	gl.UseProgram(C.program);
	gl.Uniform1i(C.uA, 0);
	gl.Uniform1i(C.uB, 1);
	gl.Uniform1i(C.uPal, 2);
	gl.Uniform1i(C.uSpr, 3);
	gl.Uniform1i(C.uMix, 4);
	gl.Uniform1i(C.uScale, s);
	gl.Uniform2f(C.uSize, (float) w, (float) h);
	gl.Uniform1f(C.uFlip, bottomLeft ? 1.0f : 0.0f);
	gl.BindVertexArray(C.vao);
	gl.BindBuffer(GL_ARRAY_BUFFER, C.vbo);
	gl.BufferData(GL_ARRAY_BUFFER, (GLsizeiptr) ((size_t) n * C_FLOATS * sizeof(float)), C.verts, GL_STREAM_DRAW);
	gl.DrawArrays(GL_TRIANGLES, 0, n);
	gl.BindVertexArray(0);
	gl.BindBuffer(GL_ARRAY_BUFFER, 0);
	gl.UseProgram(0);
	for (int u = 4; u >= 0; u--) {
		gl.ActiveTexture(GL_TEXTURE0 + u);
		gl.BindTexture(GL_TEXTURE_2D, 0);
	}
	return true;
}

static struct {
	GLuint tex, fbo;
	int w, h;
	uint8_t* rgba;
} T;

unsigned vdp1GlTarget(int w, int h)
{
	if (w != T.w || h != T.h) {
		if (T.tex) {
			gl.DeleteFramebuffers(1, &T.fbo);
			gl.DeleteTextures(1, &T.tex);
		}
		T.tex = texture(w, h);
		T.fbo = framebuffer(T.tex);
		T.w = w;
		T.h = h;
		free(T.rgba);
		T.rgba = malloc((size_t) w * h * 4);
	}
	return T.fbo;
}

void vdp1GlReadTarget(int w, int h, uint32_t* pixels, int pitch)
{
	gl.BindFramebuffer(GL_FRAMEBUFFER, T.fbo);
	gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
	gl.ReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, T.rgba);
	for (int y = 0; y < h; y++) {
		const uint8_t* p = T.rgba + (size_t) y * w * 4;
		uint32_t* to = pixels + (size_t) y * pitch;
		for (int x = 0; x < w; x++) {
			to[x] = (uint32_t) p[x * 4] << 16 | (uint32_t) p[x * 4 + 1] << 8 | p[x * 4 + 2];
		}
	}
}
