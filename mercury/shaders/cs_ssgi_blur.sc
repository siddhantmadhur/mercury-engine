#include "common.sh"
#include <bgfx_compute.sh>

// Edge-aware blur: averages the noise of a half-resolution pass over pixels on
// the same surface. u_gtaoParams.x = texels between taps.
uniform vec4 u_gtaoParams;

SAMPLER2D(s_ssgi,     0);
SAMPLER2D(s_guide,    1);
IMAGE2D_WO(s_ssgiOut, rgba16f, 2);

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
  ivec2 outSize = imageSize(s_ssgiOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y) return;
  vec2 texel = 1.0 / vec2(outSize);
  vec2 uv = (vec2(gid) + 0.5) * texel;
  vec4 guide = texelFetch(s_guide, gid, 0);
  if (guide.z <= 0.0) {
    imageStore(s_ssgiOut, gid, vec4(0.0, 0.0, 0.0, 1.0));
    return;
  }
  vec3 P = ViewPosFromDistance(uv, guide.z);
  vec3 N = DecodeOctNormal(guide.xy);
  vec3 viewN = mul(u_view, vec4(N, 0.0)).xyz;
  int stride = int(u_gtaoParams.x + 0.5);
  vec4 sum = vec4_splat(0.0);
  float total = 0.0;
  for (int y = -2; y <= 2; ++y) {
    for (int x = -2; x <= 2; ++x) {
      ivec2 p = clamp(gid + ivec2(x, y) * stride, ivec2(0, 0), outSize - 1);
      vec2 suv = (vec2(p) + 0.5) * texel;
      vec4 there = texelFetch(s_guide, p, 0);
      vec3 S = ViewPosFromDistance(suv, there.z);
      vec3 sn = DecodeOctNormal(there.xy);
      float plane = abs(dot(S - P, viewN));
      float w = exp(-plane / (-P.z * 0.006 + 1e-4)) * pow(max(dot(N, sn), 0.0), 16.0) *
                exp(-float(x * x + y * y) * 0.14);
      vec4 c = texelFetch(s_ssgi, p, 0);
      // Weighing bright pixels less keeps one lucky ray from spreading.
      w /= 1.0 + max(c.r, max(c.g, c.b));
      sum += c * w;
      total += w;
    }
  }
  imageStore(s_ssgiOut, gid, sum / max(total, 1e-5));
}
