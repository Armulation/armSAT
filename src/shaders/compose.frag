#version 450
// T_DrawSpriteData() and T_MixIt() of vdp2_render.c for the lines it left to the GPU (struct Vdp2Compose): the
// displayed frame buffer's sprite pixel mixed with the line's layers, over the line as mixed without sprites.
layout(set = 0, binding = 0) uniform sampler2D uA;    // the layers' colors and flags, five layers of 256 rows
layout(set = 0, binding = 1) uniform sampler2D uB;    // their priority, bits 16 to 23 and ratio
layout(set = 0, binding = 2) uniform sampler2D uPal;  // the color RAM as colors, a row each time it changed
layout(set = 0, binding = 3) uniform usampler2D uSpr; // R16UI: the displayed frame buffer, the VDP1's words
layout(set = 0, binding = 4) uniform sampler2D uMix;  // the lines mixed without sprites
layout(push_constant) uniform Compose {
	vec2 size;
	int scale;
} u;
layout(location = 0) in vec2 vPix;
layout(location = 1) flat in vec4 p0;
layout(location = 2) flat in vec4 p1;
layout(location = 3) flat in vec4 p2;
layout(location = 4) flat in vec4 p3;
layout(location = 5) flat in vec4 p4;
layout(location = 6) flat in vec4 p5;
layout(location = 7) flat in vec4 p6;
layout(location = 8) flat in vec4 p7;
layout(location = 0) out vec4 o;

// The pixels as the mixer has them: flags (the 64-bit pixel's low word) and color.
int fl[8];
ivec3 col[8];
bool used[8];
int rank(int k) { return ((fl[k] >> 8) & 255) + k; }
// The topmost one not taken yet (the null pixel, 6, stays).
int take() {
	int best = 6, bestRank = -1;
	for (int k = 0; k < 8; k++) {
		if (!used[k]) { int r = rank(k); if (r > bestRank) { bestRank = r; best = k; } }
	}
	if (best != 6) used[best] = true;
	return best;
}
ivec3 rgb24(int v) { return ivec3(v & 255, (v >> 8) & 255, (v >> 16) & 255); }
// GetCWV() for one value of the sprite window bit.
bool cwv(int ctrl, bool x0, bool x1, bool y0, bool y1, bool sw) {
	bool logic = (ctrl & 128) != 0;
	bool w0 = (ctrl & 2) != 0 ? ((x0 && y0) != ((ctrl & 1) != 0)) : logic;
	bool w1 = (ctrl & 8) != 0 ? ((x1 && y1) != ((ctrl & 4) != 0)) : logic;
	bool s = (ctrl & 32) != 0 ? (sw != ((ctrl & 16) != 0)) : logic;
	return logic ? (w0 && w1 && s) : (w0 || w1 || s);
}
void main() {
	int X = int(vPix.x), Y = int(vPix.y);
	int tvxo = int(p0.x), w = int(p0.y), bits = int(p0.w);
	int nx = X / u.scale + int(p6.x);
	if (nx < tvxo || nx >= tvxo + w) { o = vec4(vec3(rgb24(int(p5.w))) / 255.0, 1.0); return; }
	int i = nx - tvxo, row = int(p6.z);
	bool dual = (bits & 1) != 0;
	int special = (bits >> 1) & 7;
	// The line as mixed without sprites: the pixel as it is where there's no sprite to see.
	vec4 base = texelFetch(uMix, ivec2(i, row), 0);
	o = vec4(base.rgb, 1.0);
	if ((bits & 256) == 0) return;
	// The sprite pixel (T_DrawSpriteData).
	fl[5] = 0; col[5] = ivec3(0); used[5] = false;
	{
		int sx = ((X + (int(p6.x) - tvxo) * u.scale) >> ((bits >> 6) & 1));
		int sy = int(p0.z) * u.scale + (Y - int(p6.y));
		int src = int(texelFetch(uSpr, ivec2(sx, sy), 0).r);
		if (src == 0) return;
		bool winEn = (bits & 512) != 0, type8 = (bits & 2048) != 0, winTypes = (bits & 4096) != 0;
		int f = int(p1.y), pr = 0, cc = 0;
		bool tp = false, sw = false;
		ivec3 c;
		if ((bits & 1024) != 0 && (src & 0x8000) != 0) {
			c = ivec3((src << 3) & 0xF8, (src >> 2) & 0xF8, (src >> 7) & 0xF8);
			f |= 1;
			if ((bits & 8192) != 0) f |= 16;
			if (type8) tp = (src & 255) == 0; else if (winEn && winTypes) tp = (src & 0x7FFF) == 0;
		} else {
			if (type8) src &= 255;
			tp = src == 0;
			int fields = int(p1.z), dcMask = int(p1.w);
			int prMask = (fields >> 8) & 15, ccMask = (fields >> 16) & 15;
			pr = (src >> (fields & 255)) & prMask;
			cc = (src >> ((fields >> 12) & 15)) & ccMask;
			int dc = src & dcMask;
			bool nshad = dc == dcMask - 1;
			bool sd = winTypes && (src & 0x8000) != 0;
			vec4 pc = texelFetch(uPal, ivec2((int(p1.x) + dc) & 2047, int(p5.z)), 0);
			c = ivec3(pc.rgb * 255.0 + 0.5);
			if (pc.a > 0.5 && (bits & 8192) != 0) f |= 16;
			if (winEn) sw = sd;
			if (nshad) {
				f |= 64;
			} else if (winEn) {
				if (winTypes) tp = (src & 0x7FFF) == 0;
			} else if (sd) {
				if ((src & 0x7FFF) != 0) f |= 128; else if ((bits & 128) != 0) f |= 64; else tp = true;
			}
		}
		int prio = tp ? 0 : ((int(p2.x) >> (pr * 3)) & 7);
		int ratio = ((cc < 4 ? int(p2.y) : int(p2.z)) >> ((cc & 3) * 5)) & 31;
		f |= (prio << 11) | (ratio << 24) | (((int(p2.w) >> pr) & 1) << 4);
		// Its window (ApplyWin).
		int win = int(p7.w);
		bool x0 = i >= int(p6.w) && i <= int(p7.x), x1 = i >= int(p7.y) && i <= int(p7.z);
		bool y0 = (win & 1) != 0, y1 = (win & 2) != 0;
		if (cwv((win >> 8) & 255, x0, x1, y0, y1, sw)) f = 0;
		else if (cwv((win >> 16) & 255, x0, x1, y0, y1, sw)) f &= ~16;
		fl[5] = f; col[5] = c;
	}
	// Where the sprite pixel can't be seen, or is all that's seen, there's no more to mix.
	int spriteRank = ((fl[5] >> 8) & 255) + 5, top = int(base.a * 255.0 + 0.5);
	if (spriteRank < 8) return;
	int pix = fl[5]; ivec3 rgb = col[5];
	bool whole = false;
	if (spriteRank > (top & 63)) {
		// (A shadow sprite on top: what's under it as mixed, halved where shadows fall.)
		if ((pix & 64) != 0) { if (top >= 128) o = vec4(vec3(ivec3(base.rgb * 255.0 + 0.5) >> 1) / 255.0, 1.0); return; }
		whole = (pix & 16) != 0;
	} else {
		if ((top & 64) == 0) return;
		whole = true;
	}
	if (whole) {
	for (int k = 0; k < 5; k++) {
		vec4 a = texelFetch(uA, ivec2(i, k * 256 + row), 0);
		vec4 b = texelFetch(uB, ivec2(i, k * 256 + row), 0);
		col[k] = ivec3(a.rgb * 255.0 + 0.5);
		fl[k] = int(a.a * 255.0 + 0.5) | (int(b.r * 255.0 + 0.5) << 8) | (int(b.g * 255.0 + 0.5) << 16) | (int(b.b * 255.0 + 0.5) << 24);
		if (dual && k < 3) { fl[k] = 0; col[k] = ivec3(0); }
		used[k] = false;
	}
	fl[6] = 0; col[6] = ivec3(0); used[6] = false;
	fl[7] = int(p3.y) & 255; fl[7] |= ((int(p3.y) >> 8) & 31) << 24; col[7] = rgb24(int(p3.x)); used[7] = false;
	// T_MixIt.
	int st = take();
	pix = fl[st]; rgb = col[st];
	if ((pix & 64) != 0) { st = take(); pix = fl[st] | 64; rgb = col[st]; }
	if ((fl[5] & 64) != 0) used[5] = true;
	if ((pix & 16) != 0) {
		int s2 = take(), s3 = take();
		int pix2 = fl[s2], pix3 = fl[s3];
		ivec3 c2 = col[s2], c3 = col[s3];
		bool cram0 = special == 2 || special == 4, excc = special >= 2 && special <= 5;
		if ((pix & 2) != 0) {
			int pix4 = pix3; ivec3 c4 = c3;
			ivec3 lineRgb = rgb24(int(p3.z));
			pix3 = pix2; c3 = c2;
			int lf = int(p3.w);
			pix2 = ((lf & 1) << 4) | ((lf & 1) << 17) | (((lf >> 8) & 31) << 24);
			c2 = lineRgb;
			if (special == 4) {
				ivec3 third = c3;
				if ((pix3 & 0x20000) != 0) third = third >> 1;
				c2 = (lineRgb + third) >> 1;
			} else if (special == 5) {
				if ((pix3 & 1) != 0) {
					ivec3 third = c3;
					if ((pix3 & 0x20000) != 0 && (pix4 & 1) != 0) third = (third + c4) >> 1;
					c2 = (lineRgb + third) >> 1;
				}
			}
		} else if (excc && (pix2 & 0x20000) != 0 && (cram0 || (pix3 & 1) != 0)) {
			c2 = (c2 + c3) >> 1;
		}
		if (special == 6 && (pix2 & 1) == 0) c2 = rgb;
		if ((bits & 32) != 0) {
			rgb = min(rgb + c2, ivec3(255));
		} else {
			int fore = ((((bits & 16) != 0 ? pix2 : pix) >> 24) & 255) ^ 31;
			rgb = (rgb * fore + c2 * (32 - fore)) >> 5;
		}
	}
	}
	if ((pix & 4) != 0) {
		vec3 offs = (pix & 8) != 0 ? vec3(p4.w, p5.x, p5.y) : vec3(p4.x, p4.y, p4.z);
		rgb = clamp(rgb + ivec3(offs), 0, 255);
	}
	if ((pix & 255) >= 96) rgb = rgb >> 1;
	o = vec4(vec3(rgb) / 255.0, 1.0);
}
