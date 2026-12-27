#version 450
layout(location=0) in vec2 uv;
layout(location=0) out vec4 o;
layout(set=0, binding=2) uniform sampler2D mov;
layout(push_constant) uniform P { float k, r, ffn, pad; } p;
void main() {
    vec2 c = uv;
    if (p.k > 0.0) for (int i = 0; i < 3; i++) c = uv - p.k * 0.5 * textureLod(mov, c, 0.0).xy;
    vec4 m = textureLod(mov, c, 0.0);
    o = vec4(m.xyz * p.r, 0.0);
    gl_FragDepth = clamp(p.ffn * (1.0 - abs(m.w)), 0.0, 1.0);
}
