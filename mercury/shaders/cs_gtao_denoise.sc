#include "common.sh"
#include <bgfx_compute.sh>

// Edge-aware 5x5 blur: averages the per-pixel noise of the GTAO pass over
// neighbors that lie on the same surface.
SAMPLER2D(s_gtaoRaw, 0);
SAMPLER2D(s_depth,   1);
IMAGE2D_WO(s_gtaoOut, r16f, 2);

float LinearDepthAt(vec2 topUv) {
  return -ViewPosFromDepth(topUv, texture2DLod(s_depth, ScreenUvFromClip(topUv), 0.0).r).z;
}

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
  ivec2 outSize = imageSize(s_gtaoOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y) return;

  vec2 texel = 1.0 / vec2(outSize);
  vec2 uv = (vec2(gid) + 0.5) * texel;
  float center = LinearDepthAt(uv);
  // A slanted surface changes depth from pixel to pixel; allow for that much.
  float slopeX = LinearDepthAt(uv + vec2(texel.x, 0.0)) - center;
  float slopeXn = center - LinearDepthAt(uv - vec2(texel.x, 0.0));
  float slopeY = LinearDepthAt(uv + vec2(0.0, texel.y)) - center;
  float slopeYn = center - LinearDepthAt(uv - vec2(0.0, texel.y));
  vec2 slope = vec2(abs(slopeX) < abs(slopeXn) ? slopeX : slopeXn,
                    abs(slopeY) < abs(slopeYn) ? slopeY : slopeYn);

  float sum = 0.0;
  float weightSum = 0.0;
  for (int y = -2; y <= 2; ++y) {
    for (int x = -2; x <= 2; ++x) {
      ivec2 p = clamp(gid + ivec2(x, y), ivec2(0, 0), outSize - 1);
      vec2 off = vec2(ivec2(x, y));
      float z = LinearDepthAt((vec2(p) + 0.5) * texel);
      float expected = center + dot(slope, off);
      float w = exp(-abs(z - expected) / (0.01 * center + 1e-4)) *
                exp(-dot(off, off) * 0.12);
      sum += texelFetch(s_gtaoRaw, p, 0).r * w;
      weightSum += w;
    }
  }
  imageStore(s_gtaoOut, gid, vec4(sum / max(weightSum, 1e-4), 0.0, 0.0, 0.0));
}
