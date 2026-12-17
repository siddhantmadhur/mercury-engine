$input v_texcoord0

#include "common.sh"

// Depth of field: every pixel gathers a disk as large as its blur circle, and a
// sample counts if its own circle reaches this pixel. What is in focus stays
// clean, since blurred things behind it do not spill onto it.
// u_lensParams0: x = blur in pixels of something infinitely far away, y = focus
// distance, z = largest blur radius in pixels, w = frame.
uniform vec4 u_lensParams0;

SAMPLER2D(s_color, 0);
SAMPLER2D(s_depth, 1);

float DistanceAt(vec2 uv) {
  float hw = texture2DLod(s_depth, uv, 0.0).r;
  if (IsSkyDepth(hw)) return 1e4;
  vec2 topUv = (u_clipParams.z > 0.5) ? vec2(uv.x, 1.0 - uv.y) : uv;
  return -ViewPosFromDepth(topUv, hw).z;
}

// Radius in pixels; negative in front of the focus.
float Blur(float dist) {
  float b = u_lensParams0.x * (dist - u_lensParams0.y) / max(dist, 0.05);
  return clamp(b, -u_lensParams0.z, u_lensParams0.z);
}

void main() {
  vec2 uv = v_texcoord0;
  float dist0 = DistanceAt(uv);
  float blur0 = abs(Blur(dist0));
  vec3 sum = texture2DLod(s_color, uv, 0.0).rgb;
  float total = 1.0;
  float turn = InterleavedNoise(gl_FragCoord.xy, u_lensParams0.w) * 2.0 * PI;
  LOOP for (int i = 0; i < 48; ++i) {
    float r = sqrt((float(i) + 0.5) / 48.0) * u_lensParams0.z;
    float a = float(i) * 2.39996323 + turn;
    vec2 suv = uv + vec2(cos(a), sin(a)) * r * u_screenParams.zw;
    float dist = DistanceAt(suv);
    float blur = abs(Blur(dist));
    if (dist > dist0) blur = min(blur, blur0 * 2.0);
    float w = smoothstep(r - 1.0, r + 1.0, blur);
    sum += mix(sum / total, texture2DLod(s_color, suv, 0.0).rgb, w);
    total += 1.0;
  }
  gl_FragColor = vec4(sum / total, 1.0);
}
