#version 450

layout(location = 0) out vec2 texturePosition;

layout(push_constant) uniform Transform {
    vec2 topLeft;
    vec2 bottomRight;
} transform;

void main() {
    texturePosition = vec2(float(gl_VertexIndex & 1), float(gl_VertexIndex >> 1));
    gl_Position = vec4(mix(transform.topLeft, transform.bottomRight, texturePosition), 0.0, 1.0);
}
