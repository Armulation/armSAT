#version 450
// For a batch of commands that don't read the frame buffer (vdp1_gl.c), each pixel's word from the last of
// the batch's lines to draw it: vdp1lines.comp leaves, for each pixel, the batch's tag and the place in the
// list of the last word drawn there. A pixel the batch didn't draw keeps its word. Built with WIDE, the
// winners have the word beside them, and the list isn't read.
layout(set = 0, binding = 0) readonly buffer Pixels {
	uvec2 pixels[];
};
#ifdef WIDE
layout(set = 0, binding = 1) readonly buffer Winners {
	uvec2 winners[];  // the frame buffer's 512 x 256: the word, then tag << 20 | place
};
#else
layout(set = 0, binding = 1) readonly buffer Winners {
	uint winners[];  // the frame buffer's 512 x 256: tag << 20 | place
};
#endif
layout(push_constant) uniform Batch {
	uint tag;  // already moved up 20 bits
} batch;
layout(location = 0) out uint o;

void main() {
	ivec2 at = ivec2(gl_FragCoord.xy);
#ifdef WIDE
	uvec2 w = winners[at.y * 512 + at.x];
	if ((w.y & 0xFFF00000u) != batch.tag) {
		discard;
	}
	o = w.x & 0xFFFFu;
#else
	uint w = winners[at.y * 512 + at.x];
	if ((w & 0xFFF00000u) != batch.tag) {
		discard;
	}
	o = pixels[w & 0xFFFFFu].y & 0xFFFFu;
#endif
}
