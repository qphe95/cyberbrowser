#version 450
// A filter op's pass (gpu_vk.c vk_texture_fx): one triangle over the whole
// target, each of its pixels one fragment of fx.frag.

void main() {
    vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
