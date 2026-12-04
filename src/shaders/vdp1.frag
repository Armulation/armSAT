#version 450
// PlotPixel() of vdp1.c for the 16-bit frame buffer, a word at a time. The frame buffer holds the VDP1's
// words as they are, so palette codes, priorities and the MSB survive.
layout(set = 0, binding = 0) uniform usampler2D atlas;  // R32UI: a sprite texel's word, 0x10000 where it's transparent
layout(set = 0, binding = 1) uniform usampler2D back;   // R16UI: the frame buffer under the command, for the modes that read it
layout(push_constant) uniform Draw {
	float scale;
} u;
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec3 vG;
layout(location = 2) flat in ivec4 vMode;
layout(location = 3) flat in ivec4 vClip;
layout(location = 0) out uint o;

int gouraud(int pix) {
	ivec3 g = ivec3(floor(vG + 0.5));
	ivec3 c = clamp(ivec3(pix & 31, (pix >> 5) & 31, (pix >> 10) & 31) + g - 16, 0, 31);
	return (pix & 0x8000) | c.r | (c.g << 5) | (c.b << 10);
}

void main() {
	int flags = vMode.x;
	ivec2 n = ivec2(floor(gl_FragCoord.xy / u.scale));
	if (n.x > vMode.z || n.y > vMode.w) {
		discard;
	}
	bool inside = n.x >= vClip.x && n.x <= vClip.z && n.y >= vClip.y && n.y <= vClip.w;
	if (((flags & 64) != 0 && !inside) || ((flags & 128) != 0 && inside)) {
		discard;
	}
	if ((flags & 2) != 0 && ((n.x ^ n.y) & 1) != 0) {
		discard;
	}
	int pix = vMode.y;
	if ((flags & 1) != 0) {
		uint t = texelFetch(atlas, ivec2(floor(vUv)), 0).r;
		if ((t & 0x10000u) != 0u) {
			discard;
		}
		pix = int(t & 0xFFFFu);
	}
	bool gour = (flags & 4) != 0, halfFg = (flags & 8) != 0;
	if ((flags & 48) != 0) {
		int bg = int(texelFetch(back, ivec2(gl_FragCoord.xy), 0).r);
		if ((flags & 32) != 0) {
			pix = bg | 0x8000;
		} else if ((bg & 0x8000) != 0) {
			if (halfFg) {
				if (gour) {
					pix = gouraud(pix);
				}
				pix = ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1;
			} else {
				pix = gour ? 0 : (((bg & 0x7BDE) >> 1) | (bg & 0x8000));
			}
		} else if (halfFg) {
			if (gour) {
				pix = gouraud(pix);
			}
		} else {
			pix = gour ? 0 : bg;
		}
	} else {
		if (gour) {
			pix = gouraud(pix);
		}
		if (halfFg) {
			pix = ((pix & 0x7BDE) >> 1) | (pix & 0x8000);
		}
	}
	o = uint(pix & 0xFFFF);
}
