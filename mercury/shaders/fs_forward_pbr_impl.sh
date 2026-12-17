// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * fs_forward_pbr_impl.sh
 *
 * Shared Forward+ / Transparent / Transmissive PBR fragment implementation.
 * Supports desktop 3D clustered light culling (up to 256 point lights) as
 * well as WebGL2 UBO light arrays (up to 16 point + 4 area lights).
 */
#include "common.sh"

SAMPLER2D(s_texBaseColor,      0);
SAMPLER2D(s_texNormal,         1);
SAMPLER2D(s_texOrm,            2);
SAMPLER2D(s_texEmissive,       3);
SAMPLER3D(s_texGiGrid,         4);
SAMPLER2D(s_texRefraction,     5);
SAMPLER2D(s_texShadowAtlas,    6);
SAMPLERCUBE(s_texIblIrradiance, 7);
SAMPLERCUBE(s_texIblPrefilter,  8);
SAMPLER2D(s_texBrdfLut,        9);
SAMPLERCUBE(s_texProbeCube,   10);
SAMPLER2D(s_texLocalShadow,   14);
#if !BGFX_SHADER_LANGUAGE_ESSL
SAMPLER2D(s_clusterGrid,      11);
SAMPLER2D(s_clusterIndices,   12);
SAMPLER2D(s_lightData,        13);
SAMPLER2D(s_gtao,             15);
#endif

void main() {
  vec2 uv = v_texcoord0 * u_matUvTransform.xy + u_matUvTransform.zw;
  vec4 baseColor = u_matBaseColor * v_color0 * texture2D(s_texBaseColor, uv);

#if defined(ALPHA_MASKED)
  if (baseColor.a < u_matTransmissionColor.w) {
    discard;
  }
#endif

  vec3 N = normalize(v_normal);
  vec3 rawT = v_tangent.xyz - N * dot(N, v_tangent.xyz);
  float rawTLenSq = dot(rawT, rawT);
  if (rawTLenSq < 1e-6) {
    vec3 upAxis = abs(N.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    rawT = cross(upAxis, N);
    rawTLenSq = dot(rawT, rawT);
  }
  vec3 T = rawT * inversesqrt(max(rawTLenSq, 1e-8));
  vec3 B = cross(N, T) * (v_tangent.w < 0.0 ? -1.0 : 1.0);
  vec3 mapN = texture2D(s_texNormal, uv).xyz * 2.0 - 1.0;
  mapN.xy *= u_matPbrParams.w;
  N = normalize(T * mapN.x + B * mapN.y + N * max(mapN.z, 1e-4));
  if (!gl_FrontFacing) {
    N = -N;
  }

  vec3 orm = texture2D(s_texOrm, uv).rgb;
  float ao = mix(1.0, orm.r, u_matEmissive.w);
  float roughness = clamp(u_matPbrParams.y * orm.g, 0.045, 1.0);
  float metallic = clamp(u_matPbrParams.x * orm.b, 0.0, 1.0);
  float reflectance = u_matPbrParams.z;
  vec3 emissive = u_matEmissive.rgb * texture2D(s_texEmissive, uv).rgb;

  if (u_giBoundsInvSize.w > 0.5 &&
      (u_ambientGround.w > 0.0 || u_giBoundsMin.w > 0.0)) {
    vec3 giPos = v_worldPos + N * 0.65;
    vec3 uvw = clamp((giPos - u_giBoundsMin.xyz) * u_giBoundsInvSize.xyz,
                     vec3_splat(0.01), vec3_splat(0.99));
    vec4 gi = texture3D(s_texGiGrid, uvw);
    float skyVis = mix(1.0, clamp(gi.a, 0.06, 1.0), u_giBoundsMin.w);
    ao *= skyVis;
    vec3 diffuseAlbedo = baseColor.rgb * (1.0 - metallic);
    emissive += (diffuseAlbedo * INV_PI) * max(gi.rgb, vec3_splat(0.0)) *
                LUX_TO_HDR * u_ambientGround.w;
  }

#if defined(TRANSMISSIVE)
  // Light that passes through does not scatter back as diffuse.
  float transmission = clamp(u_matTransmission.x, 0.0, 1.0);
  vec3 litAlbedo = baseColor.rgb * mix(1.0 - transmission, 1.0, metallic);
#else
  vec3 litAlbedo = baseColor.rgb;
#endif

  vec3 toCam = u_cameraPos.xyz - v_worldPos;
  float viewDist = length(toCam);
  vec3 V = toCam / max(viewDist, 1e-5);

  vec3 Lsun = normalize(-u_sunDir.xyz);
  float sunShadow = SampleShadowCascade(s_texShadowAtlas, v_worldPos, N, Lsun, viewDist);
  vec3 color = EvaluatePbrDirect(N, V, Lsun, u_sunColor.rgb * sunShadow,
                                 litAlbedo, metallic, roughness, reflectance);

#if !BGFX_SHADER_LANGUAGE_ESSL
  if (u_lightCounts.z > 0.5) {
    vec2 screenUv = gl_FragCoord.xy * u_screenParams.zw;
    if (u_clipParams.z > 0.5) screenUv.y = 1.0 - screenUv.y;
    int cx = clamp(int(screenUv.x * 16.0), 0, 15);
    int cy = clamp(int(screenUv.y * 9.0), 0, 8);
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
      color += EvaluatePointLight(v_worldPos, N, V, litAlbedo, metallic,
                                  roughness, reflectance, posRange, colRad) *
               SampleLocalShadow(s_texLocalShadow, colRad.w, true, v_worldPos, N,
                                 posRange.xyz);
    }
  } else
#endif
  {
    int pointCount = int(u_lightCounts.x + 0.5);
    LOOP for (int i = 0; i < MAX_UBO_POINT_LIGHTS; ++i) {
      if (i >= pointCount) break;
      color += EvaluatePointLight(v_worldPos, N, V, litAlbedo, metallic,
                                  roughness, reflectance,
                                  u_pointLightPosRange[i],
                                  u_pointLightColor[i]) *
               SampleLocalShadow(s_texLocalShadow, u_pointLightColor[i].w, true,
                                 v_worldPos, N, u_pointLightPosRange[i].xyz);
    }
  }

  int areaCount = int(u_lightCounts.y + 0.5);
  LOOP for (int j = 0; j < MAX_UBO_AREA_LIGHTS; ++j) {
    if (j >= areaCount) break;
    color += EvaluateAreaLight(v_worldPos, N, V, litAlbedo, metallic,
                               roughness, reflectance, u_areaLightPosRange[j],
                               u_areaLightRight[j], u_areaLightUp[j],
                               u_areaLightColor[j]) *
             SampleLocalShadow(s_texLocalShadow, u_areaLightColor[j].w, false,
                               v_worldPos, N, u_areaLightPosRange[j].xyz);
  }

#if !BGFX_SHADER_LANGUAGE_ESSL && !defined(TRANSPARENT) && !defined(TRANSMISSIVE)
  // u_aoParams.x is zero when this view has no occlusion pass.
  if (u_aoParams.x > 0.0) {
    float gtao = texture2DLod(s_gtao, gl_FragCoord.xy * u_screenParams.zw, 0.0).r;
    ao *= clamp(mix(1.0, gtao, u_aoParams.x), 0.0, 1.0);
  }
#endif
  color += EvaluateIbl(N, V, litAlbedo, metallic, roughness, reflectance, ao,
                       vec4_splat(0.0), s_texIblIrradiance,
                       s_texIblPrefilter, s_texBrdfLut);
  color += emissive;

#if defined(TRANSMISSIVE)
  if (transmission > 0.001) {
    // Bend the view ray in and out of a solid of the material's thickness.
    float ior = max(u_matTransmission.y, 1.0);
    vec3 inside = refract(-V, N, 1.0 / ior);
    float NoR = dot(N, inside);
    vec3 exitPos = v_worldPos + inside * (max(u_matTransmission.z, 0.0) * -NoR);
    vec3 outside = refract(inside, normalize(inside * NoR - N * 0.5), ior);
    if (dot(outside, outside) < 1e-4) outside = inside;

    vec3 transBg = vec3_splat(0.0);
    if (u_matTransmission.w > 0.5) {
      transBg = textureCubeLod(s_texProbeCube, outside, roughness * IBL_MAX_LOD).rgb *
                u_sunColor.w;
    } else {
      vec4 exitClip = mul(u_viewProj, vec4(exitPos, 1.0));
      vec2 exitUv = exitClip.xy / max(exitClip.w, 1e-4) * 0.5 + 0.5;
      if (u_clipParams.z < 0.5) exitUv.y = 1.0 - exitUv.y;
      transBg = texture2DLod(s_texRefraction, clamp(exitUv, 0.001, 0.999),
                             roughness * 5.0).rgb;
    }
    float dielectricF0 = 0.16 * reflectance * reflectance;
    vec3 F0 = mix(vec3_splat(dielectricF0), baseColor.rgb, metallic);
    vec3 F = FresnelSchlickRoughness(max(dot(N, V), 1e-4), F0, roughness);
    // The tint is the color light has left after crossing the thickness.
    color += transBg * baseColor.rgb * u_matTransmissionColor.rgb *
             (vec3_splat(1.0) - F) * ((1.0 - metallic) * transmission);
  }
#endif

  color = ApplyAnalyticalFog(color, v_worldPos, u_cameraPos.xyz, u_sunDir.xyz,
                             s_texIblPrefilter);

#if defined(TRANSPARENT)
  gl_FragColor = vec4(color * baseColor.a, baseColor.a);
#else
  gl_FragColor = vec4(color, 1.0);
#endif
}
