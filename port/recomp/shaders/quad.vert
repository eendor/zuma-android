#version 450
layout(location = 0) in vec2 position;
layout(location = 1) in vec2 texcoord;
layout(location = 2) in vec4 color;   // Little-endian ARGB bytes in an RGBA attribute
layout(push_constant) uniform Push { vec2 scale; } push;
layout(location = 0) out vec2 v_texcoord;
layout(location = 1) out vec4 v_color;

void main() {
    // Direct3D 7 puts pixel centres on integers, Vulkan half a pixel later.
    gl_Position = vec4((position + 0.5) * push.scale - 1.0, 0.0, 1.0);
    v_texcoord = texcoord;
    v_color = color.bgra;
}
