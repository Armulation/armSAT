#version 450
// For a batch of commands that don't read the frame buffer (vdp1_gl.c), each pixel's word from the last of
// the batch's lines to draw it: vdp1lines.comp leaves, for each pixel, the batch's tag and the place in the
// list of the last word drawn there. A pixel the batch didn't draw keeps its word.
layout(set = 0, binding = 0) readonly buffer Pixels {
	uvec2 pixels[];
};
layout(set = 0, binding = 1) readonly buffer Winners {
	uint winners[];  // the frame buffer's 512 x 256: tag << 20 | place
};
layout(push_constant) uniform Batch {
	uint tag;  // already moved up 20 bits
} batch;
layout(location = 0) out uint o;

void main() {
	ivec2 at = ivec2(gl_FragCoord.xy);
	uint w = winners[at.y * 512 + at.x];
	if ((w & 0xFFF00000u) != batch.tag) {
		discard;
	}
	o = pixels[w & 0xFFFFFu].y & 0xFFFFu;
}
