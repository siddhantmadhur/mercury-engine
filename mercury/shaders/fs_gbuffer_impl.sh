// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * fs_gbuffer_impl.sh
 *
 * Writes the compact 3-RT Deferred G-Buffer:
 *   RT0 (RGBA8):   RGB = baseColor (sRGB/linear), A = combined AO * GI skyVis
 *   RT1 (RGBA16F): RG = Octahedral world normal, B = roughness, A = metallic
 *   RT2 (RGBA16F): RGB = emissive + baked GI indirect bounce, A = reflectance
 */
#include "common.sh"

SAMPLER2D(s_texBaseColor, 0);
SAMPLER2D(s_texNormal,    1);
SAMPLER2D(s_texOrm,       2);
SAMPLER2D(s_texEmissive,  3);
SAMPLER3D(s_texGiGrid,    4);

void main() {
  vec2 uv = v_texcoord0 * u_matUvTransform.xy + u_matUvTransform.zw;
  vec4 baseSample = texture2D(s_texBaseColor, uv);
  vec4 baseColor = u_matBaseColor * v_color0 * baseSample;

#if defined(ALPHA_MASKED)
  if (baseColor.a < u_matTransmissionColor.w) {
    discard;
  }
#endif

  // Tangent-space normal mapping (safe against zero or collinear tangents)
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

  vec3 emissive = u_matEmissive.rgb * texture2D(s_texEmissive, uv).rgb;

  // Baked 3D GI probe grid + sky visibility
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

  gl_FragData[0] = vec4(baseColor.rgb, clamp(ao, 0.0, 1.0));
  gl_FragData[1] = vec4(EncodeOctNormal(N), roughness, metallic);
  gl_FragData[2] = vec4(emissive, clamp(u_matPbrParams.z, 0.0, 1.0));
}
