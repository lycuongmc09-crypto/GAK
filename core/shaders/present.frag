#version 450

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

layout(set = 0, binding = 0) uniform sampler2D frameTex;

layout(constant_id = 0) const bool SWAP_RB = false;

void main() {
    vec4 c = texture(frameTex, vUv);
    if (SWAP_RB) c = vec4(c.b, c.g, c.r, c.a);
    outColor = vec4(c.rgb, 1.0);
}
