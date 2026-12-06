#version 450

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 2) in uint surfaceMaterial;
layout(location = 0) out vec3 reliefNormal;
layout(location = 1) out float elevation;
layout(location = 2) flat out uint shoreline;
layout(location = 3) flat out uint material;

layout(push_constant) uniform Transform {
    vec2 origin;
    vec2 right;
    vec2 forward;
    vec2 worldToClip;
    float cosine;
    float sine;
    float depthScale;
    float groundToMercator;
    float heightLimit;
    float landExaggeration;
    float depthExaggeration;
    float shorelineDepthBias;
} frame;

void main() {
    // Experiment 1 exaggerates seabed heights separately from land. Scale
    // heights into the horizontally stretched Mercator coordinates as well.
    float exaggeration = position.z < 0.0 ? frame.depthExaggeration : frame.landExaggeration;
    float heightScale = exaggeration * frame.groundToMercator;
    float rawHeight = position.z * heightScale;
    // Keep small features at their full height. Compress extreme displacement
    // near the viewport limit without flattening the relief lighting.
    float linearLimit = frame.heightLimit * 0.5;
    float excess = max(abs(rawHeight) - linearLimit, 0.0);
    float height = sign(rawHeight) * (min(abs(rawHeight), linearLimit) +
        linearLimit * (1.0 - exp(-excess / linearLimit)));
    vec2 relative = frame.origin + position.xy;
    float forward = dot(relative, frame.forward);
    vec2 projected = vec2(dot(relative, frame.right), forward * frame.cosine + height * frame.sine);
    float cameraDepth = forward * frame.sine - height * frame.cosine;
    float depth = 0.5 + cameraDepth * frame.depthScale;
    // Clip-space depth can reach the near plane after biasing a shoreline.
    gl_Position = vec4(projected * frame.worldToClip, max(0.0, depth - frame.shorelineDepthBias), 1.0);
    reliefNormal = vec3(normal.xy, normal.z / heightScale);
    elevation = position.z;
    shoreline = frame.shorelineDepthBias > 0.0 ? 1u : 0u;
    material = surfaceMaterial;
}
