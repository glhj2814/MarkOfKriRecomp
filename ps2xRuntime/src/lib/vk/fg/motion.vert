#version 450
// One corner now (picture pixels, w = distance) and one vblank ago, and its place in the depth order (larger = nearer).
layout(location = 0) in vec4 now;   // x, y, w, depth
layout(location = 1) in vec3 before; // x, y, w
layout(push_constant) uniform P { vec2 picture, target; } p;
layout(location = 0) out vec3 beforeH;
void main()
{
    gl_Position = vec4((now.xy / p.picture * 2.0 - 1.0) * now.z, clamp(now.w, 0.0, 1.0) * now.z, now.z);
    beforeH = vec3(before.xy * before.z, before.z); // interpolated with perspective: exact for flat triangles
}
