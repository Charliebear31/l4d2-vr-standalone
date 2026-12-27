#version 450
layout(location=0) in vec2 uv;
layout(location=0) out vec4 o;                    /* where this part of the new picture comes from, minus where it is */
layout(set=0, binding=1) uniform sampler2D mov;   /* movement per map step (xy, -1..1 units), w = near / distance, negative = a hand */
layout(push_constant) uniform P { float k, r, ffn, pad; } p;
vec4 M(vec2 c) { return textureLod(mov, clamp(c, 0.0, 1.0), 0.0); }
float s, bw = -1.0; vec2 b;
void take(vec2 v) {                               /* does something moving like v end up here? the nearest such thing wins */
    vec2 c = uv - s * v; c = uv - s * M(c).xy; c = uv - s * M(c).xy;
    vec4 t = M(c); vec2 e = c + s * t.xy - uv; float w = t.w < 0.0 ? 9.0 : t.w;
    if (dot(e, e) <= 1.6e-5 && w > bw) { bw = w; b = c; }
}
void main() {
    s = p.k * 0.5; b = uv;
    vec4 me = M(uv); vec2 most = vec2(0.0);
    vec3 nr = vec3(0, 0, -1), hd = nr, fr = vec3(0, 0, 9);   /* nearest thing, hand and furthest thing around here */
    for (int i = 0; i < 12; i++) {
        float q = i < 4 ? 0.04 : i < 8 ? 0.1 : 0.2; int a = i & 3;
        vec4 t = M(uv + q * (a == 0 ? vec2(1, 0) : a == 1 ? vec2(-1, 0) : a == 2 ? vec2(0, 1) : vec2(0, -1)));
        most = max(most, abs(t.xy - me.xy));
        if (t.w < 0.0) { if (-t.w > hd.z) hd = vec3(t.xy, -t.w); }
        else { if (t.w > nr.z) nr = t.xyw; if (t.w < fr.z) fr = t.xyw; }
    }
    if (s * max(most.x, most.y) < 0.0015) { o = vec4(-s * M(uv - s * me.xy).xy, 0.0, 0.0); return; }   /* all of it moves alike */
    take(me.xy); if (nr.z >= 0.0) take(nr.xy); if (hd.z >= 0.0) take(hd.xy); if (fr.z < 9.0) take(fr.xy);
    if (bw < 0.0) {                               /* nothing: it was hidden. The background's movement, then step off what hid it */
        b = uv - s * fr.xy; vec4 t = M(b); float w0 = t.w < 0.0 ? 9.0 : t.w; vec2 d = t.xy - fr.xy, c = b; d *= -0.012 / (length(d) + 1e-5);
        if (t.w < 0.0 || t.w > fr.z * 1.4 + 0.004) for (int i = 1; i < 17; i++) {
            float w = M(c + float(i) * d).w; if (w >= 0.0 && w < w0 * 0.6) { b = c + float(i + 1) * d; break; }
            w = M(c - float(i) * d).w; if (w >= 0.0 && w < w0 * 0.6) { b = c - float(i + 1) * d; break; }
        }
    }
    o = vec4(b - uv, 0.0, 0.0);
}
