$input v_texcoord0

#include "indirect.sh"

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

  float gtao = texture2DLod(s_gtao, sampleUv, 0.0).r;
  float ao = gb0.a * clamp(mix(1.0, gtao, u_aoParams.x), 0.0, 1.0);

  vec4 reflection = vec4_splat(0.0);
  if (u_aoParams.z > 0.5) {
    reflection = texture2DLod(s_ssr, sampleUv, 0.0);
    reflection.a *= 1.0 - roughness * 0.85;
  }
  vec3 color = EvaluateIndirect(worldPos, N, V, gb0.rgb, metallic, roughness, reflectance, ao,
                                reflection, gl_FragCoord.xy, s_texGiGrid, s_texReflections, s_texIblIrradiance,
                                s_texIblPrefilter, s_texBrdfLut);
  float transmittance = 1.0;

  // Froxel volumetric fog, or the analytical height fog.
  if (u_fogParams0.x > 0.5) {
    if (u_fogColor.a > 0.5) {
      float nearZ = max(u_cameraPos.w, 0.05);
      float farZ = max(u_clipParams.w, nearZ + 1.0);
      float zSlice = clamp(log(max(viewDist, nearZ) / nearZ) / log(farZ / nearZ), 0.0, 1.0);
      vec4 fog = texture3DLod(s_volumetricFog, vec3(topDownUv, zSlice), 0.0);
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
