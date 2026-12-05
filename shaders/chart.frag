#version 450

layout(location = 0) in vec4 color;
layout(location = 1) in vec2 texturePosition;
layout(location = 2) flat in uint usesAtlas;
layout(location = 0) out vec4 outputColor;

layout(set = 0, binding = 0) uniform sampler2D symbolAtlas;
layout(constant_id = 0) const bool srgbTarget = false;

vec3 toLinear(vec3 srgb) {
    return mix(pow((srgb + 0.055) / 1.055, vec3(2.4)), srgb / 12.92,
               lessThanEqual(srgb, vec3(0.04045)));
}

void main() {
    outputColor = color;
    if (usesAtlas != 0u) {
        vec4 sampleColor = textureLod(symbolAtlas, texturePosition, 0.0);
        outputColor *= vec4(srgbTarget ? toLinear(sampleColor.rgb) : sampleColor.rgb, sampleColor.a);
    }
}
