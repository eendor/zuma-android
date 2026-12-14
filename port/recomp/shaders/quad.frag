#version 450
layout(location = 0) in vec2 v_texcoord;
layout(location = 1) in vec4 v_color;
layout(set = 0, binding = 0) uniform sampler2D image;
layout(location = 0) out vec4 color;

void main() {
    color = texture(image, v_texcoord) * v_color;
}
