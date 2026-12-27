#version 450
layout(location=0) in vec2 uv;
layout(location=0) out vec4 mv;
layout(set=0, binding=0) uniform sampler2D dep;
layout(push_constant) uniform P { vec4 r0, r1, r2; vec4 tz; vec4 crop; vec4 hp, hd; } p;   /* rows of previous view * inverse current view; tan x, tan y, near, far; u0, v0, du, dv; hand: place and reach around it (0 = the world), pointing direction and length */
void main() {
    vec2 c = p.crop.xy + uv * p.crop.zw;
    float n = p.tz.z, f = p.tz.w, z = texelFetch(dep, ivec2(gl_FragCoord.xy), 0).r, zh = texelFetch(dep, ivec2(gl_FragCoord.xy), 0).g, d = f / (f - n) * (1.0 - n / z);   // wsz.frag's distance
    if (p.hp.w > 0.0) { if (zh <= 0.0) discard; z = zh; d = f / (f - n) * (1.0 - n / z); }   // hands: only what the hands' pass drew
    vec4 v = vec4((2.0 * c.x - 1.0) * p.tz.x * z, (1.0 - 2.0 * c.y) * p.tz.y * z, -z, 1.0);
    if (p.hp.w > 0.0) {
        vec3 a = v.xyz - p.hp.xyz; float t = clamp(dot(a, p.hd.xyz), -30.0, p.hd.w);
        if (distance(a, t * p.hd.xyz) > p.hp.w) discard;   // which hand it belongs to
    }
    vec3 q = vec3(dot(p.r0, v), dot(p.r1, v), dot(p.r2, v));
    float w = max(-q.z, 0.5);
    vec2 o = vec2(0.5 + 0.5 * q.x / (w * p.tz.x), 0.5 - 0.5 * q.y / (w * p.tz.y));
    float dp = f / (f - n) * (1.0 - n / w);
    mv = vec4(2.0 * (c - o) / p.crop.zw, d - dp, p.hp.w > 0.0 ? -n / z : n / z);   /* 4th value: near / distance (negative = a hand), for the steady loop and warpcheck.py */
    gl_FragDepth = d;
}