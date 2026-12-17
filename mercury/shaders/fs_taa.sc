$input v_texcoord0

#include "common.sh"

// Temporal anti-aliasing: follow each pixel back to where it was, keep what the
// history says there if it still fits the current neighborhood, and blend.
SAMPLER2D(s_color,    0);
SAMPLER2D(s_history,  1);
SAMPLER2D(s_velocity, 2);
SAMPLER2D(s_depth,    3);

vec3 RgbToYCoCg(vec3 c) {
  return vec3(
       0.25 * c.r + 0.5 * c.g + 0.25 * c.b,
       0.5  * c.r - 0.5 * c.b,
      -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}

vec3 YCoCgToRgb(vec3 ycc) {
  float tmp = ycc.x - ycc.z;
  return vec3(tmp + ycc.y, ycc.x + ycc.z, tmp - ycc.y);
}

// Blending in a compressed range keeps single bright samples from flickering.
vec3 Compress(vec3 c) { return c / (1.0 + max(c.r, max(c.g, c.b))); }
vec3 Expand(vec3 c) { return c / max(1.0 - max(c.r, max(c.g, c.b)), 1e-3); }

// Catmull-Rom filtered history in five bilinear taps: plain bilinear would blur
// a little more every frame.
vec3 SampleHistory(vec2 uv) {
  vec2 size = u_screenParams.xy;
  vec2 pos = uv * size;
  vec2 center = floor(pos - 0.5) + 0.5;
  vec2 f = pos - center;
  vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
  vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
  vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
  vec2 w3 = f * f * (-0.5 + 0.5 * f);
  vec2 w12 = w1 + w2;
  vec2 p0 = (center - 1.0) / size;
  vec2 p3 = (center + 2.0) / size;
  vec2 p12 = (center + w2 / w12) / size;
  vec4 sum = vec4(texture2DLod(s_history, vec2(p12.x, p0.y), 0.0).rgb, 1.0) * (w12.x * w0.y) +
             vec4(texture2DLod(s_history, vec2(p0.x, p12.y), 0.0).rgb, 1.0) * (w0.x * w12.y) +
             vec4(texture2DLod(s_history, p12, 0.0).rgb, 1.0) * (w12.x * w12.y) +
             vec4(texture2DLod(s_history, vec2(p3.x, p12.y), 0.0).rgb, 1.0) * (w3.x * w12.y) +
             vec4(texture2DLod(s_history, vec2(p12.x, p3.y), 0.0).rgb, 1.0) * (w12.x * w3.y);
  return max(sum.rgb / sum.w, vec3_splat(0.0));
}

void main() {
  vec2 uv = v_texcoord0;
  vec2 texel = u_screenParams.zw;

  // Neighborhood statistics, and the nearest surface: edges move with whatever
  // is in front.
  vec3 cur = vec3_splat(0.0);
  vec3 m1 = vec3_splat(0.0);
  vec3 m2 = vec3_splat(0.0);
  vec3 lo = vec3_splat(1e5);
  vec3 hi = vec3_splat(-1e5);
  float nearest = (u_clipParams.y > 0.5) ? 0.0 : 1.0;
  vec2 nearestUv = uv;
  for (int y = -1; y <= 1; ++y) {
    for (int x = -1; x <= 1; ++x) {
      vec2 suv = uv + vec2(ivec2(x, y)) * texel;
      vec3 c = RgbToYCoCg(Compress(texture2DLod(s_color, suv, 0.0).rgb));
      if (x == 0 && y == 0) cur = c;
      m1 += c;
      m2 += c * c;
      lo = min(lo, c);
      hi = max(hi, c);
      float d = texture2DLod(s_depth, suv, 0.0).r;
      if (u_clipParams.y > 0.5 ? d > nearest : d < nearest) {
        nearest = d;
        nearestUv = suv;
      }
    }
  }

  vec2 vel;  // top-down UV space
  if (IsSkyDepth(nearest)) {
    // Nothing drew here: the sky moves only with the camera's rotation.
    vec2 topUv = (u_clipParams.z > 0.5) ? vec2(uv.x, 1.0 - uv.y) : uv;
    vec3 ray = ReconstructWorldPos(topUv, 0.5, u_invViewProj) - u_cameraPos.xyz;
    vec4 was = mul(u_prevViewProj, vec4(normalize(ray), 0.0));
    vec4 now = mul(u_viewProj, vec4(normalize(ray), 0.0));
    vel = (now.xy / max(now.w, 1e-4) - was.xy / max(was.w, 1e-4) - u_taaParams.xy) *
          vec2(0.5, -0.5);
  } else {
    vel = texture2DLod(s_velocity, nearestUv, 0.0).rg;
  }
  if (u_clipParams.z > 0.5) vel.y = -vel.y;
  vec2 prevUv = uv - vel;

  if (u_taaParams.z <= 0.0 || prevUv.x < 0.0 || prevUv.x > 1.0 ||
      prevUv.y < 0.0 || prevUv.y > 1.0) {
    gl_FragColor = vec4(Expand(YCoCgToRgb(cur)), 1.0);
    return;
  }

  // Clip history toward the neighborhood's mean; clamping per channel would
  // shift its hue.
  vec3 mean = m1 / 9.0;
  vec3 sigma = sqrt(max(m2 / 9.0 - mean * mean, vec3_splat(0.0)));
  float motionPx = length(vel * u_screenParams.xy);
  float gamma = mix(1.5, 0.9, clamp(motionPx * 0.25, 0.0, 1.0));
  vec3 boxLo = max(lo, mean - sigma * gamma);
  vec3 boxHi = min(hi, mean + sigma * gamma);
  vec3 center = 0.5 * (boxLo + boxHi);
  vec3 extent = max(0.5 * (boxHi - boxLo), vec3_splat(1e-4));
  vec3 history = RgbToYCoCg(Compress(SampleHistory(prevUv)));
  vec3 off = (history - center) / extent;
  float over = max(abs(off.x), max(abs(off.y), abs(off.z)));
  if (over > 1.0) history = center + (history - center) / over;

  float keep = mix(u_taaParams.z, 0.85, clamp(motionPx * 0.05, 0.0, 1.0));
  vec3 result = YCoCgToRgb(mix(cur, history, keep));
  gl_FragColor = vec4(Expand(max(result, vec3_splat(0.0))), 1.0);
}
