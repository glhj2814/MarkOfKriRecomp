#version 450
layout(location = 0) in vec3 beforeH;
layout(push_constant) uniform P { vec2 picture, target; } p;
layout(location = 0) out vec2 motion; // to the place in the picture before, in pixels of this target
layout(location = 1) out float depth;
void main()
{
    motion = beforeH.xy / max(beforeH.z, 1e-6) * p.target / p.picture - gl_FragCoord.xy;
    depth = gl_FragCoord.z;
}
