$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_color, 0);

void main() {
  vec2 uv = v_texcoord0;
  vec2 texel = u_screenParams.zw;
  float sharpness = clamp(u_aoParams.z, 0.0, 1.0);

  vec3 n = texture2DLod(s_color, uv + vec2( 0.0, -1.0) * texel, 0.0).rgb;
  vec3 w = texture2DLod(s_color, uv + vec2(-1.0,  0.0) * texel, 0.0).rgb;
  vec3 e = texture2DLod(s_color, uv + vec2( 1.0,  0.0) * texel, 0.0).rgb;
  vec3 s = texture2DLod(s_color, uv + vec2( 0.0,  1.0) * texel, 0.0).rgb;
  vec3 c = texture2DLod(s_color, uv, 0.0).rgb;

  float mn = min(min(n.g, w.g), min(e.g, min(s.g, c.g)));
  float mx = max(max(n.g, w.g), max(e.g, max(s.g, c.g)));
  float amp = clamp(min(mn, 2.0 - mx) / max(mx, 1e-4), 0.0, 1.0);
  float weight = -sqrt(amp) * mix(0.0, 0.18, sharpness);

  vec3 outC = (c + (n + w + e + s) * weight) / (1.0 + 4.0 * weight);
  gl_FragColor = vec4(max(outC, vec3_splat(0.0)), 1.0);
}
