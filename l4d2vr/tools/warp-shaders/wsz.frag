#version 450
layout(location=0) in vec2 uv;
layout(location=0) out vec4 o;                    // distance of the nearest thing around here, so a wire fence and its gaps move as one
layout(set=0, binding=0) uniform sampler2D dep;
layout(set=0, binding=1) uniform sampler2D pre;   // the same depth just before the hands and gun were drawn
layout(push_constant) uniform P { vec4 r0, r1, r2; vec4 tz; vec4 crop; vec4 hp, hd; } p;   /* rows of previous view * inverse current view; tan x, tan y, near, far; u0, v0, du, dv; hand: place and reach around it (0 = the world), pointing direction and length */
void main() {
    vec2 c = p.crop.xy + uv * p.crop.zw, px = 1.0 / vec2(textureSize(dep, 0)); float d = 1.0, h = 1.0, n = p.tz.z, f = p.tz.w;
    for (int y = 0; y < 4; y++) for (int x = 0; x < 4; x++) {
        vec2 q = c + (vec2(x, y) * 2.0 - 3.0) * px; vec4 g = textureGather(dep, q, 0), w = mix(vec4(1.0), g, lessThan(g, textureGather(pre, q, 0) - 1e-6));   // nearer than before = hand or gun
        d = min(d, min(min(g.x, g.y), min(g.z, g.w))); h = min(h, min(min(w.x, w.y), min(w.z, w.w))); }
    o = vec4(n * f / max(f - d * (f - n), 1e-4), h < 1.0 ? n * f / max(f - h * (f - n), 1e-4) : 0.0, 0.0, 0.0);
}
