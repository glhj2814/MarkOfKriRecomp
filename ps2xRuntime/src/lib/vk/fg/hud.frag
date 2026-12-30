#version 450
#extension GL_EXT_samplerless_texture_functions : require
// Over a 2D item: the newest real picture where the item stands still, the generated one where the world shows through.
layout(binding = 0) uniform texture2D newer;
layout(binding = 1) uniform texture2D older;
layout(location = 0) flat in float always;
layout(location = 0) out vec4 colour;
void main()
{
    ivec2 at = ivec2(gl_FragCoord.xy);
    vec3 n = texelFetch(newer, at, 0).rgb, d = abs(n - texelFetch(older, at, 0).rgb);
    colour = vec4(n, max(always, 1.0 - smoothstep(3.0 / 255.0, 14.0 / 255.0, max(d.r, max(d.g, d.b)))));
}
