#version 450
layout(location=0) in vec2 uv;
layout(location=0) out vec4 o;
layout(set=0, binding=0) uniform sampler2D col;
layout(set=0, binding=3) uniform sampler2D sol;   /* sts.frag's answer, map sized */
layout(push_constant) uniform P { float k, r, ffn, pad; } p;
void main() {
    if (p.k <= 0.0) { o = textureLod(col, uv, 0.0); return; }
    vec2 m = textureLod(sol, uv, 0.0).xy;
    vec2 z = vec2(textureSize(sol, 0)), q = textureLod(sol, (floor(uv * z) + 0.5) / z, 0.0).xy, e = abs(m - q);
    if (max(e.x, e.y) > 0.0008) m = q;            /* an edge between two movements: take one, never a mix */
    vec2 c = uv + m, x = max(max(-c, c - 1.0), 0.0);                                      /* past the edge of the last picture: fade out */
    o = vec4(textureLod(col, c, 0.0).rgb * (1.0 - smoothstep(0.0, 0.08, max(x.x, x.y))), 1.0);
}
