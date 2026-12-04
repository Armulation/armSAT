#version 450
// The rest of PlotPixel() of vdp1.c for a pixel of vdp1lines.comp's list: its word has had gouraud (and
// half-luminance), and here the color calculation reads the frame buffer where it needs to (READS). With
// FETCH that's the pixel as the points before it left it; without, a copy of the frame buffer made before
// the command.
layout(constant_id = 0) const bool READS = false;
#ifdef FETCH
layout(input_attachment_index = 0, set = 0, binding = 0) uniform usubpassInput target;
#else
layout(set = 0, binding = 0) uniform usampler2D back;
#endif
layout(location = 0) flat in uint word;
layout(location = 1) flat in uint modes;  // 1 half the foreground, 2 half the background, 4 MSB on, 8 gouraud
layout(location = 0) out uint o;

void main() {
	int pix = int(word);
	bool halfFg = (modes & 1u) != 0u;
	if (READS) {
#ifdef FETCH
		int bg = int(subpassLoad(target).r);
#else
		int bg = int(texelFetch(back, ivec2(gl_FragCoord.xy), 0).r);
#endif
		bool gour = (modes & 8u) != 0u;
		if ((modes & 4u) != 0u) {
			pix = bg | 0x8000;
		} else if ((bg & 0x8000) != 0) {
			pix = halfFg ? ((pix + bg) - ((pix ^ bg) & 0x8421)) >> 1 : (gour ? 0 : (((bg & 0x7BDE) >> 1) | (bg & 0x8000)));
		} else if (!halfFg) {
			pix = gour ? 0 : bg;
		}
	}
	o = uint(pix & 0xFFFF);
}
