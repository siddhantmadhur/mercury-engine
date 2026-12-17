#include "common.sh"
#include <bgfx_compute.sh>

// Front-to-back froxel ray-march integration along each XY ray (160 x 90)
SAMPLER3D(s_froxelIn, 0);
IMAGE3D_WO(s_froxelAccum, rgba16f, 1);

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 xy = ivec2(gl_GlobalInvocationID.xy);
  ivec3 volSize = imageSize(s_froxelAccum);
  if (xy.x >= volSize.x || xy.y >= volSize.y) return;

  float nearZ = max(u_cameraPos.w, 0.05);
  float farZ = max(u_clipParams.w, nearZ + 1.0);
  vec3 accumScatter = vec3_splat(0.0);
  float accumTrans = 1.0;

  float prevDist = nearZ;
  for (int z = 0; z < 64; ++z) {
    if (z >= volSize.z) break;
    float zNorm = float(z + 1) / float(volSize.z);
    float curDist = nearZ * pow(farZ / nearZ, zNorm);
    float stepLen = max(curDist - prevDist, 0.0);
    prevDist = curDist;

    vec4 voxel = texelFetch(s_froxelIn, ivec3(xy, z), 0);
    float sliceTrans = exp(-voxel.a * stepLen);
    // Light scattered within the slice, already dimmed by the slice itself.
    vec3 sliceScatter = voxel.rgb * ((1.0 - sliceTrans) / max(voxel.a, 1e-6));
    accumScatter += accumTrans * sliceScatter;
    accumTrans *= sliceTrans;
    imageStore(s_froxelAccum, ivec3(xy, z), vec4(accumScatter, accumTrans));
  }
}
