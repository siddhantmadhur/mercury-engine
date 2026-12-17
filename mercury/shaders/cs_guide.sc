#include "common.sh"
#include <bgfx_compute.sh>

// What the half-resolution passes need to know of each surface, in one texture:
// xy = world normal (octahedral), z = distance along the view, 0 for the sky.
SAMPLER2D(s_depth,    0);
SAMPLER2D(s_gbuffer1, 1);
IMAGE2D_WO(s_ssgiOut, rgba16f, 2);

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
  ivec2 outSize = imageSize(s_ssgiOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y) return;
  vec2 uv = (vec2(gid) + 0.5) / vec2(outSize);
  float hw = texture2DLod(s_depth, ScreenUvFromClip(uv), 0.0).r;
  if (IsSkyDepth(hw)) {
    imageStore(s_ssgiOut, gid, vec4_splat(0.0));
    return;
  }
  vec2 n = texture2DLod(s_gbuffer1, ScreenUvFromClip(uv), 0.0).rg;
  imageStore(s_ssgiOut, gid, vec4(n, -ViewPosFromDepth(uv, hw).z, 1.0));
}
