#version 450
/* eye copy with edge smoothing (FXAA, the short classic form). Linear sampler on an sRGB view; flat areas pass unchanged. */
layout(set = 0, binding = 0) uniform sampler2D t;
layout(push_constant) uniform P { ivec2 o; } p;
layout(location = 0) out vec4 c;
layout(constant_id = 0) const float SHARP = 0.0;   /* L4D2_SHARPEN / 100: fine detail (what the edge step leaves alone) made crisper */
float L(vec3 v) { return sqrt(dot(v, vec3(0.299, 0.587, 0.114))); }
void main() {
    vec2 px = 1.0 / vec2(textureSize(t, 0));
    vec2 uv = (gl_FragCoord.xy + vec2(p.o)) * px;
    vec4 m = textureLod(t, uv, 0.0);
    float lM = L(m.rgb);
    vec3 nw = textureLod(t, uv + vec2(-1.0, -1.0) * px, 0.0).rgb, ne = textureLod(t, uv + vec2(1.0, -1.0) * px, 0.0).rgb;
    vec3 sw = textureLod(t, uv + vec2(-1.0, 1.0) * px, 0.0).rgb, se = textureLod(t, uv + vec2(1.0, 1.0) * px, 0.0).rgb;
    float lNW = L(nw), lNE = L(ne), lSW = L(sw), lSE = L(se);
    float lo = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
    float hi = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
    if (hi - lo < max(0.05, hi * 0.125)) {
        /* brightness only, in the eye's own scale; the step is limited, so no bright rims */
        float s = lM + clamp(SHARP * (lM - 0.25 * (lNW + lNE + lSW + lSE)), -0.03, 0.03);
        s = clamp(s, lo - 0.004, hi + 0.004);   /* never past the neighbours: no lone bright or dark dots */
        float g = SHARP > 0.0 ? clamp(s / max(lM, 0.004), 0.5, 1.5) : 1.0;
        c = vec4(m.rgb * g * g, m.a); return;
    }
    vec2 d = vec2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
    float red = max((lNW + lNE + lSW + lSE) * 0.03125, 0.0078125);
    float r = 1.0 / (min(abs(d.x), abs(d.y)) + red);
    d = clamp(d * r, vec2(-8.0), vec2(8.0)) * px;
    vec3 a = 0.5 * (textureLod(t, uv + d * (1.0 / 3.0 - 0.5), 0.0).rgb + textureLod(t, uv + d * (2.0 / 3.0 - 0.5), 0.0).rgb);
    vec3 b = a * 0.5 + 0.25 * (textureLod(t, uv - d * 0.5, 0.0).rgb + textureLod(t, uv + d * 0.5, 0.0).rgb);
    float lB = L(b);
    c = vec4((lB < lo || lB > hi) ? a : b, m.a);
}
