#version 450
// vdp1_gl.c's commands: a vertex's place in frame buffer pixels, its texel in the sprite atlas, its gouraud
// shading, and what its command draws with (flags, an untextured command's word, the system clip's far
// corner; the user clip).
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec3 aG;
layout(location = 3) in vec4 aMode;
layout(location = 4) in vec4 aClip;
layout(location = 0) out vec2 vUv;
layout(location = 1) out vec3 vG;
layout(location = 2) flat out ivec4 vMode;
layout(location = 3) flat out ivec4 vClip;

void main() {
	vUv = aUv;
	vG = aG;
	vMode = ivec4(aMode);
	vClip = ivec4(aClip);
	gl_Position = vec4(aPos.x / 256.0 - 1.0, aPos.y / 128.0 - 1.0, 0.0, 1.0);
}
