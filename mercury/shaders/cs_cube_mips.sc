#include "ibl_common.sh"
#include <bgfx_compute.sh>

// Box-filters one mip of an IBL source cubemap straight from mip 0 of the
// input, so no pass reads and writes the same texture.
// u_aoParams.x = bilinear taps per axis (source texels per output texel / 2),
// u_aoParams.y = the most radiance to take from one tap.
SAMPLERCUBE(s_texIblPrefilter, 0);
IMAGE2D_ARRAY_WO(s_cubeOut, rgba16f, 1);

NUM_THREADS(8, 8, 1)
void main() {
  ivec3 gid = ivec3(gl_GlobalInvocationID.xyz);
  ivec3 outSize = imageSize(s_cubeOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y || gid.z >= 6) return;

  int taps = clamp(int(u_aoParams.x + 0.5), 1, 16);
  vec3 sum = vec3_splat(0.0);
  for (int y = 0; y < taps; ++y) {
    for (int x = 0; x < taps; ++x) {
      vec2 sub = (vec2(ivec2(x, y)) + 0.5) / float(taps);
      vec2 uv = (vec2(gid.xy) + sub) / vec2(outSize.xy);
      vec3 c = textureCubeLod(s_texIblPrefilter, CubeFaceDir(gid.z, uv), 0.0).rgb;
      sum += min(c, vec3_splat(u_aoParams.y));
    }
  }
  imageStore(s_cubeOut, gid, vec4(sum / float(taps * taps), 1.0));
}
