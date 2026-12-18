$input v_texcoord0

#include "shadows_soft.sh"
#include "layers.sh"

// Light straight from the sun, lamps and glowing surfaces. Indirect light comes
// on top in fs_deferred_indirect.sc.
SAMPLER2D(s_gbuffer0,        0);
SAMPLER2D(s_gbuffer1,        1);
SAMPLER2D(s_gbuffer2,        2);
SAMPLER2D(s_depth,           3);
SAMPLER2D(s_localShadowDepth, 4);  // the shadow maps again, to read depths
SAMPLER2D(s_contactShadow,   5);
SAMPLER2DSHADOW(s_texShadowAtlas,  6);
SAMPLER2D(s_sunShadowDepth,  7);
SAMPLER2D(s_gbuffer3,        8);
SAMPLER2D(s_clusterGrid,     12);
SAMPLER2D(s_clusterIndices,  13);
SAMPLER2D(s_lightData,       14);
SAMPLER2DSHADOW(s_texLocalShadow,  15);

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
  vec3 N = DecodeOctNormal(gb1.rg);
  float roughness = clamp(gb1.b, 0.045, 1.0);
  float metallic = clamp(gb1.a, 0.0, 1.0);
  vec3 emissive = gb2.rgb;
  float reflectance = gb2.a;

  vec3 worldPos = ReconstructWorldPos(topDownUv, hwDepth, u_invViewProj);
  vec3 toCam = u_cameraPos.xyz - worldPos;
  float viewDist = length(toCam);
  vec3 V = toCam / max(viewDist, 1e-5);

  float matAo = gb0.a;
  vec4 layer = texture2DLod(s_gbuffer3, sampleUv, 0.0);
  int kind = LayerKind(layer);
  bool leaf = kind == LAYER_TRANSLUCENT;
  float under = LayerBase(kind, layer.rgb, max(dot(N, V), 1e-4));
  float noise = InterleavedNoise(gl_FragCoord.xy, u_taaParams.w);
  float contactVis = texture2DLod(s_contactShadow, sampleUv, 0.0).r;

  // Directional Sun + 4-cascade CSM + Contact Shadows
  vec3 Lsun = normalize(-u_sunDir.xyz);
  float sunShadow = contactVis;
  // Light that shines through a leaf arrives on its other side.
  vec3 sunN = leaf && dot(N, Lsun) < 0.0 ? -N : N;
  if (dot(sunN, Lsun) > 0.0) {
    sunShadow *= SoftSunShadow(s_texShadowAtlas, s_sunShadowDepth, worldPos, sunN, Lsun, viewDist,
                               u_sunShape.x, noise);
    // Cracks the maps of a material know about shade each other too: light at a
    // grazing angle does not get in (Chan 2018).
    sunShadow *= clamp(dot(sunN, Lsun) + 2.0 * matAo * matAo - 1.0, 0.0, 1.0);
  }
  vec3 color = EvaluatePbrDirect(N, V, Lsun, u_sunColor.rgb * sunShadow,
                                 albedo, metallic, roughness, reflectance) * under;
  if (kind == LAYER_COAT) {
    color += layer.x * EvaluatePbrDirect(N, V, Lsun, u_sunColor.rgb * sunShadow, vec3_splat(0.04),
                                         1.0, max(layer.y, 0.045), 0.5);
  } else if (kind != LAYER_NONE) {
    color += LayerLight(kind, layer.rgb, N, V, Lsun, albedo, metallic, roughness, reflectance) *
             u_sunColor.rgb * sunShadow;
  }

  // Local Point Lights (Clustered up to 256 or UBO up to 64)
  if (u_lightCounts.x > 0.5 && u_lightCounts.z > 0.5) {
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
      vec4 shadow = texelFetch(s_lightData, ivec2(lightIdx, 2), 0);
      vec3 light = EvaluatePointLight(worldPos, N, V, albedo, metallic, roughness,
                                  reflectance, posRange, colRad, shadow.x) * under;
      if (kind != LAYER_NONE) {
        light += LayerPointLight(kind, layer.rgb, worldPos, N, V, albedo, metallic, roughness,
                                 reflectance, posRange, colRad, shadow.x);
      }
      if (max(light.r, max(light.g, light.b)) > 4e-4) {
        color += light * SoftPointShadow(s_texLocalShadow, s_localShadowDepth, colRad.w, worldPos,
                               leaf && dot(N, posRange.xyz - worldPos) < 0.0 ? -N : N,
                               posRange, shadow, noise);
      }
    }
  } else {
    int pointCount = int(u_lightCounts.x + 0.5);
    LOOP for (int i = 0; i < MAX_UBO_POINT_LIGHTS; ++i) {
      if (i >= pointCount) break;
      vec3 light = EvaluatePointLight(worldPos, N, V, albedo, metallic, roughness,
                                  reflectance, u_pointLightPosRange[i],
                                  u_pointLightColor[i], u_pointLightShadow[i].x) * under;
      if (kind != LAYER_NONE) {
        light += LayerPointLight(kind, layer.rgb, worldPos, N, V, albedo, metallic, roughness,
                                 reflectance, u_pointLightPosRange[i], u_pointLightColor[i],
                                 u_pointLightShadow[i].x);
      }
      if (max(light.r, max(light.g, light.b)) > 4e-4) {
        color += light * SoftPointShadow(s_texLocalShadow, s_localShadowDepth, u_pointLightColor[i].w,
                               worldPos, leaf && dot(N, u_pointLightPosRange[i].xyz - worldPos) < 0.0 ? -N : N,
                               u_pointLightPosRange[i], u_pointLightShadow[i], noise);
      }
    }
  }

  // Local Rectangular Area Lights
  int areaCount = int(u_lightCounts.y + 0.5);
  LOOP for (int j = 0; j < MAX_UBO_AREA_LIGHTS; ++j) {
    if (j >= areaCount) break;
    vec3 light = EvaluateAreaLight(worldPos, N, V, albedo, metallic, roughness,
                                   reflectance, u_areaLightPosRange[j],
                                   u_areaLightRight[j], u_areaLightUp[j],
                                   u_areaLightColor[j]) * under;
    if (kind == LAYER_COAT) {
      light += layer.x * EvaluateAreaLight(worldPos, N, V, vec3_splat(0.04), 1.0,
                                           max(layer.y, 0.045), 0.5, u_areaLightPosRange[j],
                                           u_areaLightRight[j], u_areaLightUp[j],
                                           u_areaLightColor[j]);
    }
    color += light *
             SampleAreaShadow(s_texLocalShadow, u_areaLightColor[j].w, worldPos, N,
                              u_areaLightPosRange[j].xyz);
  }

  color += emissive;

  gl_FragColor = vec4(color, 1.0);
}
