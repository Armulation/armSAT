#version 450
// A pixel of vdp1lines.comp's list as a point a pixel big in the 512x256 frame buffer: its first word is
// x | y << 9 | its color calculation << 24 (all ones: none drawn, so it's put outside), its second the word.
layout(location = 0) in uvec2 pixel;
layout(location = 0) flat out uint word;
layout(location = 1) flat out uint modes;

void main() {
	gl_PointSize = 1.0;
	word = pixel.y;
	modes = pixel.x >> 24;
	if (pixel.x == 0xFFFFFFFFu) {
		gl_Position = vec4(-2.0, -2.0, 0.0, 1.0);
		return;
	}
	float x = float(pixel.x & 0x1FFu), y = float((pixel.x >> 9) & 0xFFu);
	gl_Position = vec4((x + 0.5) / 256.0 - 1.0, (y + 0.5) / 128.0 - 1.0, 0.0, 1.0);
}
