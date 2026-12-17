#include "common.sh"
#include <bgfx_compute.sh>

SAMPLER2D(s_srcDepth, 0);
IMAGE2D_WO(s_dstHiZ, r32f, 1);

float FartherDepth(float a, float b) {
  return (u_clipParams.y > 0.5) ? min(a, b) : max(a, b);
}

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 dstCoord = ivec2(gl_GlobalInvocationID.xy);
  ivec2 dstSize = imageSize(s_dstHiZ);
  if (dstCoord.x >= dstSize.x || dstCoord.y >= dstSize.y) return;

  ivec2 srcCoord = dstCoord * 2;
  float d0 = texelFetch(s_srcDepth, srcCoord + ivec2(0, 0), 0).r;
  float d1 = texelFetch(s_srcDepth, srcCoord + ivec2(1, 0), 0).r;
  float d2 = texelFetch(s_srcDepth, srcCoord + ivec2(0, 1), 0).r;
  float d3 = texelFetch(s_srcDepth, srcCoord + ivec2(1, 1), 0).r;

  // An odd source size leaves a row or column over: the last texel takes it, so
  // no depth goes unseen.
  ivec2 srcSize = textureSize(s_srcDepth, 0);
  bool extraX = dstCoord.x == dstSize.x - 1 && srcSize.x > dstSize.x * 2;
  bool extraY = dstCoord.y == dstSize.y - 1 && srcSize.y > dstSize.y * 2;
  float far = (u_clipParams.y > 0.5) ? 1.0 : 0.0;
  if (extraX) {
    far = FartherDepth(far, texelFetch(s_srcDepth, srcCoord + ivec2(2, 0), 0).r);
    far = FartherDepth(far, texelFetch(s_srcDepth, srcCoord + ivec2(2, 1), 0).r);
  }
  if (extraY) {
    far = FartherDepth(far, texelFetch(s_srcDepth, srcCoord + ivec2(0, 2), 0).r);
    far = FartherDepth(far, texelFetch(s_srcDepth, srcCoord + ivec2(1, 2), 0).r);
  }
  if (extraX && extraY) {
    far = FartherDepth(far, texelFetch(s_srcDepth, srcCoord + ivec2(2, 2), 0).r);
  }

  // Conservative occlusion: Reverse-Z keeps min depth (farthest occluder),
  // standard Z keeps max depth.
  float conservative = (u_clipParams.y > 0.5)
      ? min(min(d0, d1), min(d2, d3))
      : max(max(d0, d1), max(d2, d3));
  conservative = FartherDepth(conservative, far);
  imageStore(s_dstHiZ, dstCoord, vec4(conservative, 0.0, 0.0, 0.0));
}
