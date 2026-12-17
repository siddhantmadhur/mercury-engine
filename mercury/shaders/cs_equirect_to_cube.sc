#include "ibl_common.sh"
#include <bgfx_compute.sh>

SAMPLER2D(s_color, 0);
IMAGE2D_ARRAY_WO(s_cubeOut, rgba16f, 1);

NUM_THREADS(8, 8, 1)
void main() {
  ivec3 gid = ivec3(gl_GlobalInvocationID.xyz);
  ivec3 outSize = imageSize(s_cubeOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y || gid.z >= 6) return;

  vec2 uv = (vec2(gid.xy) + 0.5) / vec2(outSize.xy);
  vec3 dir = CubeFaceDir(gid.z, uv);
  vec2 eqUv = EquirectUvFromDir(dir, u_aoParams.y);
  vec3 hdr = texture2DLod(s_color, eqUv, 0.0).rgb;
  imageStore(s_cubeOut, gid, vec4(hdr, 1.0));
}
