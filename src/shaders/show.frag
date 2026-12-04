#version 450
// The picture the CPU finished (0xRRGGBB words), drawn into the frontend's picture pixel for pixel.
layout(set = 0, binding = 0) uniform sampler2D picture;  // BGRA8, the words' byte order
layout(location = 0) out vec4 o;

void main() {
	o = vec4(texelFetch(picture, ivec2(gl_FragCoord.xy), 0).rgb, 1.0);
}
