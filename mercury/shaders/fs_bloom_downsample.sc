$input v_texcoord0

#include "common.sh"

// 13-tap downsample (Jimenez 2014). The first level also applies the threshold
// and weights its samples by brightness, so tiny highlights do not flicker.
// u_postParams1: z = threshold, w = brightest value let in; u_aoParams.x = 1 on
// the first level.
SAMPLER2D(s_color, 0);
SAMPLER2D(s_exposure, 1);  // auto exposure; white without it

vec3 Tap(vec2 uv, float exposure) {
  vec3 c = texture2DLod(s_color, uv, 0.0).rgb;
  if (u_aoParams.x > 0.5) {
    // The threshold is about what looks bright, so compare exposed colors.
    c = min(c * exposure, vec3_splat(u_postParams1.w));
    if (u_postParams1.z > 0.0) {
      // Soft knee: ease in around the threshold instead of switching on.
      float peak = max(c.r, max(c.g, c.b));
      float knee = 0.5 * u_postParams1.z;
      float soft = clamp(peak - u_postParams1.z + knee, 0.0, 2.0 * knee);
      soft = soft * soft / (4.0 * knee + 1e-4);
      c *= max(soft, peak - u_postParams1.z) / max(peak, 1e-4);
    }
    c /= exposure;
  }
  return c;
}

vec4 Group(vec3 a, vec3 b, vec3 c, vec3 d, float weight) {
  vec3 avg = (a + b + c + d) * 0.25;
  float w = weight;
  if (u_aoParams.x > 0.5) w /= 1.0 + dot(avg, vec3(0.2126, 0.7152, 0.0722));
  return vec4(avg * w, w);
}

void main() {
  vec2 uv = v_texcoord0;
  vec2 t = u_screenParams.zw;
  float ev = u_aoParams.x > 0.5 ? max(texture2DLod(s_exposure, vec2_splat(0.5), 0.0).r, 1e-4) : 1.0;
  vec3 a = Tap(uv + vec2(-2.0, -2.0) * t, ev);
  vec3 b = Tap(uv + vec2( 0.0, -2.0) * t, ev);
  vec3 c = Tap(uv + vec2( 2.0, -2.0) * t, ev);
  vec3 d = Tap(uv + vec2(-2.0,  0.0) * t, ev);
  vec3 e = Tap(uv, ev);
  vec3 f = Tap(uv + vec2( 2.0,  0.0) * t, ev);
  vec3 g = Tap(uv + vec2(-2.0,  2.0) * t, ev);
  vec3 h = Tap(uv + vec2( 0.0,  2.0) * t, ev);
  vec3 i = Tap(uv + vec2( 2.0,  2.0) * t, ev);
  vec3 j = Tap(uv + vec2(-1.0, -1.0) * t, ev);
  vec3 k = Tap(uv + vec2( 1.0, -1.0) * t, ev);
  vec3 l = Tap(uv + vec2(-1.0,  1.0) * t, ev);
  vec3 m = Tap(uv + vec2( 1.0,  1.0) * t, ev);

  vec4 sum = Group(j, k, l, m, 0.5) + Group(a, b, d, e, 0.125) +
             Group(b, c, e, f, 0.125) + Group(d, e, g, h, 0.125) +
             Group(e, f, h, i, 0.125);
  gl_FragColor = vec4(sum.rgb / max(sum.w, 1e-4), 1.0);
}
