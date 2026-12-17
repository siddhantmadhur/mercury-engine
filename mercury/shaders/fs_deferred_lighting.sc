$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_gbuffer0,        0);
SAMPLER2D(s_gbuffer1,        1);
SAMPLER2D(s_gbuffer2,        2);
SAMPLER2D(s_depth,           3);
SAMPLER2D(s_gtao,            4);
SAMPLER2D(s_contactShadow,   5);
SAMPLER2D(s_texShadowAtlas,  6);
SAMPLERCUBE(s_texIblIrradiance, 7);
SAMPLERCUBE(s_texIblPrefilter,  8);
SAMPLER2D(s_texBrdfLut,      9);
SAMPLER2D(s_ssr,             10);
SAMPLER3D(s_volumetricFog,   11);
SAMPLER2D(s_clusterGrid,     12);
SAMPLER2D(s_clusterIndices,  13);
SAMPLER2D(s_lightData,       14);
SAMPLER2D(s_texLocalShadow,  15);

void main() {
  // v_texcoord0 is already adjusted for sampling FBO textures; convert to top-down UV
  // for NDC world position reconstruction.
  vec2 sampleUv = v_texcoord0;
  vec2 topDownUv = (u_clipParams.z > 0.5) ? vec2(sampleUv.x, 1.0 - sampleUv.y) : sampleUv;

  float hwDepth = texture2DLod(s_depth, sampleUv, 0.0).r;
  if (IsSkyDepth(hwDepth)) {
    discard;
  }

  vec4 gb0 = texture2DLod(s_gbuffer0, sampleUv, 0.0);
  vec4 gb1 = texture2DLod(s_gbuffer1, sampleUv, 0.0);
  vec4 gb2 = texture2DLod(s_gbuffer2, sampleUv, 0.0);

  vec3 albedo = gb0.rgb;
  float matAo = gb0.a;
  vec3 N = DecodeOctNormal(gb1.rg);
  float roughness = clamp(gb1.b, 0.045, 1.0);
  float metallic = clamp(gb1.a, 0.0, 1.0);
  vec3 emissive = gb2.rgb;
  float reflectance = gb2.a;

  vec3 worldPos = ReconstructWorldPos(topDownUv, hwDepth, u_invViewProj);
  vec3 toCam = u_cameraPos.xyz - worldPos;
  float viewDist = length(toCam);
  vec3 V = toCam / max(viewDist, 1e-5);

  // Screen-space GTAO + Contact Shadows
  float gtao = texture2DLod(s_gtao, sampleUv, 0.0).r;
  float ao = matAo * clamp(mix(1.0, gtao, u_aoParams.x), 0.0, 1.0);
  float contactVis = texture2DLod(s_contactShadow, sampleUv, 0.0).r;

  // Directional Sun + 4-cascade CSM + Contact Shadows
  vec3 Lsun = normalize(-u_sunDir.xyz);
  float sunShadow = SampleShadowCascade(s_texShadowAtlas, worldPos, N, Lsun, viewDist);
  sunShadow *= contactVis;
  vec3 color = EvaluatePbrDirect(N, V, Lsun, u_sunColor.rgb * sunShadow,
                                 albedo, metallic, roughness, reflectance);

  // Local Point Lights (Clustered up to 256 or UBO up to 64)
  if (u_lightCounts.z > 0.5) {
    int cx = clamp(int(topDownUv.x * 16.0), 0, 15);
    int cy = clamp(int(topDownUv.y * 9.0), 0, 8);
    float nearZ = max(u_cameraPos.w, 0.05);
    float farZ = max(u_lightCounts.w, nearZ + 1.0);
    float zNorm = clamp(log(max(viewDist, nearZ) / nearZ) / log(farZ / nearZ),
                        0.0, 0.9999);
    int cz = clamp(int(zNorm * 24.0), 0, 23);
    vec4 cluster = texelFetch(s_clusterGrid, ivec2(cx, cz * 9 + cy), 0);
    int offset = ((cz * 9 + cy) * 16 + cx) * LIGHTS_PER_CLUSTER;
    int count = min(int(cluster.x + 0.5), LIGHTS_PER_CLUSTER);
    LOOP for (int i = 0; i < LIGHTS_PER_CLUSTER; ++i) {
      if (i >= count) break;
      int idxFlat = offset + i;
      int lightIdx = int(texelFetch(s_clusterIndices,
                                    ivec2(idxFlat & 255, idxFlat >> 8), 0).r + 0.5);
      vec4 posRange = texelFetch(s_lightData, ivec2(lightIdx, 0), 0);
      vec4 colRad = texelFetch(s_lightData, ivec2(lightIdx, 1), 0);
      color += EvaluatePointLight(worldPos, N, V, albedo, metallic, roughness,
                                  reflectance, posRange, colRad) *
               SampleLocalShadow(s_texLocalShadow, colRad.w, true, worldPos, N,
                                 posRange.xyz);
    }
  } else {
    int pointCount = int(u_lightCounts.x + 0.5);
    LOOP for (int i = 0; i < MAX_UBO_POINT_LIGHTS; ++i) {
      if (i >= pointCount) break;
      color += EvaluatePointLight(worldPos, N, V, albedo, metallic, roughness,
                                  reflectance, u_pointLightPosRange[i],
                                  u_pointLightColor[i]) *
               SampleLocalShadow(s_texLocalShadow, u_pointLightColor[i].w, true,
                                 worldPos, N, u_pointLightPosRange[i].xyz);
    }
  }

  // Local Rectangular Area Lights
  int areaCount = int(u_lightCounts.y + 0.5);
  LOOP for (int j = 0; j < MAX_UBO_AREA_LIGHTS; ++j) {
    if (j >= areaCount) break;
    color += EvaluateAreaLight(worldPos, N, V, albedo, metallic, roughness,
                               reflectance, u_areaLightPosRange[j],
                               u_areaLightRight[j], u_areaLightUp[j],
                               u_areaLightColor[j]) *
             SampleLocalShadow(s_texLocalShadow, u_areaLightColor[j].w, false,
                               worldPos, N, u_areaLightPosRange[j].xyz);
  }

  // Split-sum IBL, with screen-space hits in place of the environment
  vec4 reflection = vec4_splat(0.0);
  if (u_aoParams.z > 0.5) {
    reflection = texture2DLod(s_ssr, sampleUv, 0.0);
    reflection.a *= 1.0 - roughness * 0.85;
  }
  vec3 ibl = EvaluateIbl(N, V, albedo, metallic, roughness, reflectance, ao,
                         reflection, s_texIblIrradiance, s_texIblPrefilter,
                         s_texBrdfLut);

  color += ibl + emissive;

  // Froxel Volumetric Fog (desktop) or Analytical Height Fog
  if (u_fogParams0.x > 0.5) {
    if (u_fogColor.a > 0.5) {
      float nearZ = max(u_cameraPos.w, 0.05);
      float farZ = max(u_clipParams.w, nearZ + 1.0);
      float zSlice = clamp(log(max(viewDist, nearZ) / nearZ) / log(farZ / nearZ),
                           0.0, 1.0);
      vec4 fogSample = texture3D(s_volumetricFog, vec3(topDownUv, zSlice));
      color = color * fogSample.a + fogSample.rgb;
    } else {
      color = ApplyAnalyticalFog(color, worldPos, u_cameraPos.xyz, u_sunDir.xyz,
                                 s_texIblPrefilter);
    }
  }

  gl_FragColor = vec4(color, 1.0);
}
