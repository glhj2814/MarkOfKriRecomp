#version 450
layout(location = 0) in vec3 v; // x, y in picture pixels; 1: always the newest real picture
layout(push_constant) uniform P { vec2 picture, target; } p;
layout(location = 0) flat out float always;
void main()
{
    gl_Position = vec4(v.xy / p.picture * 2.0 - 1.0, 0.0, 1.0);
    always = v.z;
}
