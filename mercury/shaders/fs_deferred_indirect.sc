$input v_texcoord0

#include "indirect.sh"
#include "layers.sh"

// Adds indirect light and fog to the directly lit scene:
// result = rgb + scene * alpha.
SAMPLER2D(s_gbuffer0,        0);
SAMPLER2D(s_gbuffer1,        1);
SAMPLER2D(s_gbuffer2,        2);
SAMPLER2D(s_depth,           3);
SAMPLER2D(s_gtao,            4);
SAMPLER3D(s_texGiGrid,       5);
SAMPLERCUBEARRAY(s_texReflections, 6);
SAMPLERCUBE(s_texIblIrradiance, 7);
SAMPLERCUBE(s_texIblPrefilter,  8);
SAMPLER2D(s_texBrdfLut,      9);
SAMPLER2D(s_ssr,             10);
SAMPLER3D(s_volumetricFog,   11);
SAMPLER2D(s_gbuffer3,        12);

void main() {
  vec2 sampleUv = v_texcoord0;
  vec2 topDownUv = (u_clipParams.z > 0.5) ? vec2(sampleUv.x, 1.0 - sampleUv.y) : sampleUv;

  float hwDepth = texture2DLod(s_depth, sampleUv, 0.0).r;
  if (IsSkyDepth(hwDepth)) {
    discard;
  }

  vec4 gb0 = texture2DLod(s_gbuffer0, sampleUv, 0.0);
  vec4 gb1 = texture2DLod(s_gbuffer1, sampleUv, 0.0);
  float reflectance = texture2DLod(s_gbuffer2, sampleUv, 0.0).a;
  vec3 N = DecodeOctNormal(gb1.rg);
  float roughness = clamp(gb1.b, 0.045, 1.0);
  float metallic = clamp(gb1.a, 0.0, 1.0);

  vec3 worldPos = ReconstructWorldPos(topDownUv, hwDepth, u_invViewProj);
  vec3 toCam = u_cameraPos.xyz - worldPos;
  float viewDist = length(toCam);
  vec3 V = toCam / max(viewDist, 1e-5);

  // The occlusion (and light) of a smaller buffer, from those of its texels that
  // lie on this pixel's surface.
  vec2 aoSize = vec2(textureSize(s_gtao, 0));
  vec2 pos = sampleUv * aoSize - 0.5;
  vec2 base = floor(pos);
  vec2 f = pos - base;
  float depth0 = -ViewPosFromDepth(topDownUv, hwDepth).z;
  vec4 near = vec4_splat(0.0);
  float total = 1e-4;
  LOOP for (int i = 0; i < 4; ++i) {
    vec2 o = vec2(float(i & 1), float(i >> 1));
    vec2 uv = (base + o + 0.5) / aoSize;
    vec2 topUv = vec2(uv.x, u_clipParams.z > 0.5 ? 1.0 - uv.y : uv.y);
    float d = -ViewPosFromDepth(topUv, texture2DLod(s_depth, uv, 0.0).r).z;
    vec2 b = mix(1.0 - f, f, o);
    float w = b.x * b.y * exp(-abs(d - depth0) / (0.015 * depth0 + 1e-3)) + 1e-5;
    near += texture2DLod(s_gtao, uv, 0.0) * w;
    total += w;
  }
  near /= total;
  bool lit = u_ssgiParams.y > 0.0;  // the buffer holds light, with occlusion in a
  float ao = gb0.a * clamp(mix(1.0, lit ? near.a : near.r, min(u_aoParams.x, 1.0)), 0.0, 1.0);

  vec4 reflection = vec4_splat(0.0);
  if (u_aoParams.z > 0.5) {
    reflection = texture2DLod(s_ssr, sampleUv, 0.0);
    reflection.a *= 1.0 - roughness * 0.85;
  }
  vec4 layer = texture2DLod(s_gbuffer3, sampleUv, 0.0);
  int kind = LayerKind(layer);
  vec3 reflectN = LayerReflectionNormal(kind, layer.rgb, N, V, roughness);
  vec3 color = EvaluateIndirect(worldPos, N, V, gb0.rgb, metallic, roughness, reflectance, ao,
                                lit ? near.rgb : vec3_splat(0.0), reflection, reflectN, gl_FragCoord.xy, s_texGiGrid,
                                s_texReflections, s_texIblIrradiance, s_texIblPrefilter,
                                s_texBrdfLut);
  if (kind != LAYER_NONE) {
    float NdotV = max(dot(N, V), 1e-4);
    color *= LayerBase(kind, layer.rgb, NdotV);
    // Each layer is a surface of its own to the light around: a coat mirrors it,
    // fuzz gathers it at grazing angles, and a leaf takes it from behind.
    vec3 N2 = N;
    vec3 V2 = V;
    vec3 albedo2 = vec3_splat(0.04);
    vec3 gain = vec3_splat(layer.x);
    float metallic2 = 1.0;
    float roughness2 = max(layer.y, 0.045);
    vec4 reflection2 = reflection;
    if (kind == LAYER_CLOTH || kind == LAYER_TRANSLUCENT) {
      metallic2 = 0.0;
      roughness2 = 1.0;
      reflection2 = vec4_splat(0.0);
      albedo2 = vec3_splat(1.0);
      float rim = 1.0 - NdotV;
      gain = layer.rgb * (0.04 + 0.5 * rim * rim * rim);
    }
    if (kind == LAYER_TRANSLUCENT) {
      N2 = -N;
      V2 = -N;
      albedo2 = gb0.rgb;
      gain = vec3_splat(layer.x * (1.0 - metallic));
    }
    if (kind != LAYER_BRUSHED) {
      color += gain * EvaluateIndirect(worldPos, N2, V2, albedo2, metallic2, roughness2, 0.0, ao,
                                       vec3_splat(0.0), reflection2, N2, gl_FragCoord.xy,
                                       s_texGiGrid, s_texReflections, s_texIblIrradiance,
                                       s_texIblPrefilter, s_texBrdfLut);
    }
  }
  float transmittance = 1.0;

  // Froxel volumetric fog, or the analytical height fog.
  if (u_fogParams0.x > 0.5) {
    if (u_fogColor.a > 0.5) {
      vec4 fog = LimitFog(texture3DLod(s_volumetricFog, FogVolumeUv(topDownUv, viewDist), 0.0));
      color = color * fog.a + fog.rgb;
      transmittance = fog.a;
    } else {
      vec4 fog = AnalyticalFog(worldPos, u_cameraPos.xyz, u_sunDir.xyz, s_texIblPrefilter);
      color = color * fog.a + fog.rgb;
      transmittance = fog.a;
    }
  }
  gl_FragColor = vec4(color, transmittance);
}
