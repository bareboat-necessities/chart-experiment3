#version 450

layout(location = 0) in vec3 reliefNormal;
layout(location = 1) in float elevation;
layout(location = 2) flat in uint shoreline;
layout(location = 3) flat in uint material;
layout(location = 0) out vec4 color;

layout(constant_id = 0) const bool srgbTarget = false;

// Directional sunlight and land/sea-floor albedos from Experiment 1,
// with normals using east, north and up axes.
const vec3 sunDirection = normalize(vec3(-0.86, -0.38, 0.34));
const vec3 landAlbedo = vec3(0.79, 0.66, 0.20);
const uint inferredMaterial = 0u;
const uint landMaterial = 1u;

vec3 linearToSrgb(vec3 value) {
    return mix(12.92 * value, 1.055 * pow(value, vec3(1.0 / 2.4)) - 0.055,
               greaterThan(value, vec3(0.0031308)));
}

void main() {
    if (shoreline != 0u) {
        const vec3 ink = vec3(0.035, 0.10, 0.115);
        color = vec4(srgbTarget ? ink : linearToSrgb(ink), 0.78);
        return;
    }
    float depth = sqrt(clamp(-elevation / 40.0, 0.0, 1.0));
    vec3 seabed = mix(vec3(0.38, 0.58, 0.51), vec3(0.23, 0.36, 0.46), depth);
    bool land = material == landMaterial || (material == inferredMaterial && elevation > 0.0);
    vec3 albedo = land ? landAlbedo : seabed;
    float direct = max(0.0, dot(normalize(reliefNormal), sunDirection));
    vec3 shaded = clamp(albedo * (0.14 + 1.45 * direct), 0.0, 1.0);
    color = vec4(srgbTarget ? shaded : linearToSrgb(shaded), 1.0);
}
