$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_color, 0);
SAMPLER2D(s_bloomPrev, 1);

void main() {
  vec2 uv = v_texcoord0;
  vec2 texel = u_screenParams.zw;

  // 9-tap tent filter (Dual-Filter Kawase / Jimenez upsample)
  vec3 s0 = texture2DLod(s_color, uv + vec2(-1.0, -1.0) * texel, 0.0).rgb;
  vec3 s1 = texture2DLod(s_color, uv + vec2( 0.0, -1.0) * texel, 0.0).rgb * 2.0;
  vec3 s2 = texture2DLod(s_color, uv + vec2( 1.0, -1.0) * texel, 0.0).rgb;
  vec3 s3 = texture2DLod(s_color, uv + vec2(-1.0,  0.0) * texel, 0.0).rgb * 2.0;
  vec3 s4 = texture2DLod(s_color, uv, 0.0).rgb * 4.0;
  vec3 s5 = texture2DLod(s_color, uv + vec2( 1.0,  0.0) * texel, 0.0).rgb * 2.0;
  vec3 s6 = texture2DLod(s_color, uv + vec2(-1.0,  1.0) * texel, 0.0).rgb;
  vec3 s7 = texture2DLod(s_color, uv + vec2( 0.0,  1.0) * texel, 0.0).rgb * 2.0;
  vec3 s8 = texture2DLod(s_color, uv + vec2( 1.0,  1.0) * texel, 0.0).rgb;

  vec3 up = (s0 + s1 + s2 + s3 + s4 + s5 + s6 + s7 + s8) * (1.0 / 16.0);
  vec3 prev = texture2DLod(s_bloomPrev, uv, 0.0).rgb;
  // Scatter sets how much of each level comes from the wider ones below it. The
  // weights sum to one, so bloom never adds energy.
  gl_FragColor = vec4(mix(prev, up, u_aoParams.x), 1.0);
}
