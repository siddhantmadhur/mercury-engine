#include "ibl_common.sh"
#include <bgfx_compute.sh>

IMAGE2D_WO(s_lutOut, rg16f, 0);

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
  ivec2 outSize = imageSize(s_lutOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y) return;

  vec2 uv = (vec2(gid) + 0.5) / vec2(outSize);
  vec2 res = IntegrateBRDF(max(uv.x, 1e-4), clamp(uv.y, 0.01, 1.0));
  imageStore(s_lutOut, gid, vec4(res, 0.0, 1.0));
}
