#version 450
// The VDP2's mixing on the GPU (vdp1_gl.c's vdp2GlCompose): a quad for each output line it left, the line's
// registers (struct Vdp2Compose's params, 32 a line) read once here from the params texture.
layout(location = 0) in vec2 aPos;   // the picture's pixels
layout(location = 1) in float aLine; // the line's row in params
layout(set = 0, binding = 5) uniform sampler2D params;  // R32F, a line's 32 values a row
layout(push_constant) uniform Compose {
	vec2 size;
	int scale;
} u;
layout(location = 0) out vec2 vPix;
layout(location = 1) flat out vec4 p0;
layout(location = 2) flat out vec4 p1;
layout(location = 3) flat out vec4 p2;
layout(location = 4) flat out vec4 p3;
layout(location = 5) flat out vec4 p4;
layout(location = 6) flat out vec4 p5;
layout(location = 7) flat out vec4 p6;
layout(location = 8) flat out vec4 p7;

vec4 four(int at, int line) {
	return vec4(texelFetch(params, ivec2(at, line), 0).r, texelFetch(params, ivec2(at + 1, line), 0).r, texelFetch(params, ivec2(at + 2, line), 0).r,
	            texelFetch(params, ivec2(at + 3, line), 0).r);
}

void main() {
	int line = int(aLine);
	vPix = aPos;
	p0 = four(0, line);
	p1 = four(4, line);
	p2 = four(8, line);
	p3 = four(12, line);
	p4 = four(16, line);
	p5 = four(20, line);
	p6 = four(24, line);
	p7 = four(28, line);
	vec2 n = aPos / u.size * 2.0 - 1.0;
	gl_Position = vec4(n, 0.0, 1.0);
}
