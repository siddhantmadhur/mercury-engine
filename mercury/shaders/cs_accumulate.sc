#include "common.sh"
#include <bgfx_compute.sh>

// Gathers a noisy half-resolution pass over time: follows each pixel back to
// where it was and blends what was there, clipped to what its neighbors show
// now. u_gtaoParams: x = how much to keep (0: no history yet), y = how many
// standard deviations history may stray.
uniform vec4 u_gtaoParams;

SAMPLER2D(s_ssgi,    0);
SAMPLER2D(s_history, 1);
SAMPLER2D(s_depth,   2);
IMAGE2D_WO(s_ssgiOut, rgba16f, 3);

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
  ivec2 outSize = imageSize(s_ssgiOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y) return;
  vec2 uv = (vec2(gid) + 0.5) / vec2(outSize);
  vec4 now = texelFetch(s_ssgi, gid, 0);
  float hw = texture2DLod(s_depth, ScreenUvFromClip(uv), 0.0).r;
  if (u_gtaoParams.x <= 0.0 || IsSkyDepth(hw)) {
    imageStore(s_ssgiOut, gid, now);
    return;
  }
  vec4 was = mul(u_prevViewProj, vec4(ReconstructWorldPos(uv, hw, u_invViewProj), 1.0));
  vec2 wasUv = was.xy / max(was.w, 1e-4) * vec2(0.5, -0.5) + 0.5;
  if (wasUv.x < 0.0 || wasUv.x > 1.0 || wasUv.y < 0.0 || wasUv.y > 1.0) {
    imageStore(s_ssgiOut, gid, now);
    return;
  }
  vec4 m1 = vec4_splat(0.0);
  vec4 m2 = vec4_splat(0.0);
  for (int y = -1; y <= 1; ++y) {
    for (int x = -1; x <= 1; ++x) {
      vec4 c = texelFetch(s_ssgi, clamp(gid + ivec2(x, y) * 2, ivec2(0, 0), outSize - 1), 0);
      m1 += c;
      m2 += c * c;
    }
  }
  m1 /= 9.0;
  vec4 sigma = sqrt(max(m2 / 9.0 - m1 * m1, vec4_splat(0.0))) * u_gtaoParams.y + 0.01;
  vec4 history = texture2DLod(s_history, wasUv, 0.0);
  history = clamp(history, m1 - sigma, m1 + sigma);
  imageStore(s_ssgiOut, gid, mix(now, history, u_gtaoParams.x));
}
