layout(binding=0) uniform sampler2D depthMap;
layout(push_constant) uniform Camera {
    ivec2 size;
    ivec2 grid;
    float nearZ, farZ, tanHalfFov;
} pc;

// The FSR input uses standard (not reversed) depth, in the top left render rectangle.
vec3 positionAt(ivec2 pixel) {
    pixel = clamp(pixel, ivec2(0), pc.size - 1);
    float d = texelFetch(depthMap, pixel, 0).x;
    float z = pc.nearZ / mix(1.0, pc.nearZ / pc.farZ, d);
    vec2 xy = (2.0 * (vec2(pixel) + 0.5) - vec2(pc.size)) * pc.tanHalfFov / float(pc.size.y);
    return vec3(xy, 1.0) * z;
}
