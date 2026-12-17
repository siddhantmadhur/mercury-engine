#include "ibl_common.sh"
#include <bgfx_compute.sh>

SAMPLERCUBE(s_texIblPrefilter, 0);
IMAGE2D_ARRAY_WO(s_cubeOut, rgba16f, 1);

NUM_THREADS(8, 8, 1)
void main() {
  ivec3 gid = ivec3(gl_GlobalInvocationID.xyz);
  ivec3 outSize = imageSize(s_cubeOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y || gid.z >= 6) return;

  vec2 uv = (vec2(gid.xy) + 0.5) / vec2(outSize.xy);
  vec3 N = CubeFaceDir(gid.z, uv);
  vec3 R = N;
  vec3 V = R;
  float roughness = clamp(u_aoParams.y, 0.0, 1.0);

  if (roughness < 0.001) {
    imageStore(s_cubeOut, gid, vec4(textureCubeLod(s_texIblPrefilter, N, 0.0).rgb, 1.0));
    return;
  }

  vec3 prefiltered = vec3_splat(0.0);
  float totalWeight = 0.0;
  const uint SAMPLE_COUNT = 64u;
  for (uint i = 0u; i < SAMPLE_COUNT; ++i) {
    vec2 Xi = Hammersley(i, SAMPLE_COUNT);
    vec3 H = ImportanceSampleGGX(Xi, N, roughness);
    vec3 L = normalize(2.0 * dot(V, H) * H - V);
    float NdotL = max(dot(N, L), 0.0);
    if (NdotL > 0.0) {
      prefiltered += textureCubeLod(s_texIblPrefilter, L, clamp(GgxSampleLod(max(dot(N, H), 0.0), roughness, float(SAMPLE_COUNT), u_screenParams.x),
                                        0.0, u_aoParams.z)).rgb * NdotL;
      totalWeight += NdotL;
    }
  }
  imageStore(s_cubeOut, gid, vec4(prefiltered / max(totalWeight, 1e-4), 1.0));
}
