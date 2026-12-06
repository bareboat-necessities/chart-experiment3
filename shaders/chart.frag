#version 450

layout(early_fragment_tests) in;

layout(location = 0) in vec4 color;
layout(location = 1) in vec2 texturePosition;
layout(location = 2) flat in uint usesAtlas;
layout(location = 0) out vec4 outputColor;

layout(set = 0, binding = 0) uniform sampler2D symbolAtlas;
layout(constant_id = 0) const bool srgbTarget = false;
layout(constant_id = 1) const bool solidAreaFill = false;

vec3 toLinear(vec3 srgb) {
    return mix(pow((srgb + 0.055) / 1.055, vec3(2.4)), srgb / 12.92,
               lessThanEqual(srgb, vec3(0.04045)));
}

vec4 atlasTap(vec2 position) {
    vec4 ink = textureLod(symbolAtlas, position, 0.0);
    return vec4(ink.rgb * ink.a, ink.a);
}

vec4 sampleAtlas(vec2 position, vec2 dx, vec2 dy) {
    vec2 size = vec2(textureSize(symbolAtlas, 0));
    vec2 footprint = sqrt(dx * dx + dy * dy) * size;
    if (all(lessThanEqual(footprint, vec2(1.0)))) {
        return textureLod(symbolAtlas, position, 0.0);
    }

    // The physical symbol raster is denser than the display. Integrate its
    // coverage across the pixel instead of taking one bilinear point sample.
    // Limit the footprint to three texels to stay inside the atlas gutters.
    vec2 width = clamp(footprint, 1.0, 3.0);
    vec2 start = position * size - 0.5 * width;
    vec2 first = floor(start);
    vec2 w0 = 1.0 - fract(start);
    vec2 w1 = min(width - w0, 1.0);
    vec2 w2 = clamp(width - w0 - w1, 0.0, 1.0);
    vec2 w3 = max(width - w0 - w1 - w2, 0.0);

    // A bilinear fetch combines two texels on each axis. Reuse that
    // interpolation to integrate up to 4x4 texels with four fetches.
    vec2 near = (first + 0.5 + w1 / (w0 + w1)) / size;
    vec2 far = (first + 2.5 + w3 / max(w2 + w3, 0.00001)) / size;
    vec2 farWeight = (w2 + w3) / width;
    vec4 top = mix(atlasTap(near), atlasTap(vec2(far.x, near.y)), farWeight.x);
    vec4 bottom = mix(atlasTap(vec2(near.x, far.y)), atlasTap(far), farWeight.x);
    vec4 ink = mix(top, bottom, farWeight.y);
    return vec4(ink.rgb / max(ink.a, 0.00001), ink.a);
}

void main() {
    if (solidAreaFill) {
        outputColor = color;
        return;
    }
    vec2 dx = dFdx(texturePosition);
    vec2 dy = dFdy(texturePosition);
    outputColor = color;
    if (usesAtlas != 0u) {
        vec4 sampleColor = sampleAtlas(texturePosition, dx, dy);
        outputColor *= vec4(srgbTarget ? toLinear(sampleColor.rgb) : sampleColor.rgb, sampleColor.a);
    }
}
