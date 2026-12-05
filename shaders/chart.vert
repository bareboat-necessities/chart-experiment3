#version 450

layout(location = 0) in vec2 position;
layout(location = 1) in vec2 pixelOffset;
layout(location = 2) in vec4 rgba;
layout(location = 3) in vec2 uv;
layout(location = 4) in float offsetScale;
layout(location = 0) out vec4 color;
layout(location = 1) out vec2 texturePosition;
layout(location = 2) flat out uint usesAtlas;

layout(constant_id = 0) const bool srgbTarget = false;

layout(push_constant) uniform Transform {
    vec2 tileCenter;
    vec2 worldToClip;
    vec2 pixelToClip;
    float pixelsPerMeter;
} transform;

vec3 toLinear(vec3 srgb) {
    return mix(pow((srgb + 0.055) / 1.055, vec3(2.4)), srgb / 12.92,
               lessThanEqual(srgb, vec3(0.04045)));
}

void main() {
    float scale = 1.0;
    if (offsetScale != 0.0) {
        float worldScale = abs(offsetScale) * transform.pixelsPerMeter;
        scale = offsetScale < 0.0 ? min(worldScale, 1.0) : worldScale;
    }
    gl_Position = vec4(transform.tileCenter + position * transform.worldToClip +
                       pixelOffset * scale * transform.pixelToClip, 0.0, 1.0);
    color = vec4(srgbTarget ? toLinear(rgba.rgb) : rgba.rgb, rgba.a);
    texturePosition = uv;
    usesAtlas = uv.x >= 0.0 ? 1u : 0u;
}
