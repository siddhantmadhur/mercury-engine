$input v_texcoord0

#include "ibl_common.sh"

SAMPLERCUBE(s_texIblPrefilter, 0);

// The source's light, no brighter than u_aoParams.w.
vec3 Radiance(vec3 dir, float lod) {
  return min(textureCubeLod(s_texIblPrefilter, dir, lod).rgb, vec3_splat(u_aoParams.w));
}

void main() {
  int face = int(u_aoParams.x + 0.5);
  float roughness = clamp(u_aoParams.y, 0.0, 1.0);
  vec3 N = CubeFaceDir(face, v_texcoord0);
  vec3 R = N;
  vec3 V = R;

  if (roughness < 0.001) {
    gl_FragColor = vec4(Radiance(N, 0.0), 1.0);
    return;
  }

  vec3 prefiltered = vec3_splat(0.0);
  float totalWeight = 0.0;
  const uint SAMPLE_COUNT = 32u;
  for (uint i = 0u; i < SAMPLE_COUNT; ++i) {
    vec2 Xi = Hammersley(i, SAMPLE_COUNT);
    vec3 H = ImportanceSampleGGX(Xi, N, roughness);
    vec3 L = normalize(2.0 * dot(V, H) * H - V);
    float NdotL = max(dot(N, L), 0.0);
    if (NdotL > 0.0) {
      prefiltered += Radiance(L, clamp(GgxSampleLod(max(dot(N, H), 0.0), roughness,
                                              float(SAMPLE_COUNT), u_screenParams.x),
                                 0.0, u_aoParams.z)) * NdotL;
      totalWeight += NdotL;
    }
  }
  gl_FragColor = vec4(prefiltered / max(totalWeight, 1e-4), 1.0);
}
