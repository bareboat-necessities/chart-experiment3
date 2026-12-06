#version 450

layout(location = 0) in vec3 position;
layout(location = 1) in vec3 normal;
layout(location = 0) out vec3 reliefNormal;
layout(location = 1) out float elevation;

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
} frame;

void main() {
    // Experiment 1 exaggerates seabed heights separately from land. Scale
    // heights into the horizontally stretched Mercator coordinates as well.
    float depth = max(0.0, -position.z);
    float tail = exp(-max(0.0, depth - 40.0) / 100.0);
    float exaggeration = position.z < 0.0 ? 1.0 + 11.0 * tail : 1.0;
    float boost = 11.0 * (min(40.0, depth) + 100.0 * (1.0 - tail));
    float rawHeight = (position.z - boost) * frame.groundToMercator;
    // Compress large displacements continuously so the sea floor remains in
    // view at close zoom, even when well below the camera's sea-level anchor.
    float compression = frame.heightLimit / (frame.heightLimit + abs(rawHeight));
    float height = rawHeight * compression;
    vec2 relative = frame.origin + position.xy;
    float forward = dot(relative, frame.forward);
    vec2 projected = vec2(dot(relative, frame.right), forward * frame.cosine + height * frame.sine);
    float cameraDepth = forward * frame.sine - height * frame.cosine;
    gl_Position = vec4(projected * frame.worldToClip, 0.5 + cameraDepth * frame.depthScale, 1.0);
    float heightSlope = exaggeration * frame.groundToMercator * compression * compression;
    reliefNormal = vec3(normal.xy, normal.z / max(0.0001, heightSlope));
    elevation = position.z;
}
