// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * ibl_common.sh
 *
 * Shared Split-Sum IBL sampling, Hammersley sequence, GGX importance sampling,
 * and cubemap face direction mapping for both compute (desktop) and fragment
 * (WebGL2) prefilter passes.
 */

#ifndef MERCURY_SHADERS_IBL_COMMON_SH
#define MERCURY_SHADERS_IBL_COMMON_SH

#include "common.sh"

// Direction through a cubemap texel under the cube sampling rules every API
// shares. `uv` is the texel's position in memory (row 0 first), so a value
// written there is read back by sampling along the returned direction.
vec3 CubeFaceDir(int face, vec2 uv) {
  vec2 st = uv * 2.0 - 1.0;
  float u = st.x;
  float v = -st.y;
  if (face == 0) return normalize(vec3( 1.0,    v,   -u)); // +X
  if (face == 1) return normalize(vec3(-1.0,    v,    u)); // -X
  if (face == 2) return normalize(vec3(   u,  1.0,  st.y)); // +Y
  if (face == 3) return normalize(vec3(   u, -1.0, -st.y)); // -Y
  if (face == 4) return normalize(vec3(   u,    v,  1.0)); // +Z
  return                normalize(vec3(  -u,    v, -1.0)); // -Z
}

// `uOffset` turns the panorama about the up axis, in fractions of a turn.
vec2 EquirectUvFromDir(vec3 dir, float uOffset) {
  vec3 d = normalize(dir);
  float u = atan2(d.z, d.x) * (0.5 * INV_PI) + 0.5 + uOffset;
  float v = acos(clamp(d.y, -1.0, 1.0)) * INV_PI;
  return vec2(u, v);
}

float RadicalInverse_VdC(uint bits) {
  bits = (bits << 16u) | (bits >> 16u);
  bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
  bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
  bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
  bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
  return float(bits) * 2.3283064365386963e-10;
}

vec2 Hammersley(uint i, uint N) {
  return vec2(float(i) / float(N), RadicalInverse_VdC(i));
}

vec3 ImportanceSampleGGX(vec2 Xi, vec3 N, float roughness) {
  float a = roughness * roughness;
  float phi = 2.0 * PI * Xi.x;
  float cosTheta = sqrt((1.0 - Xi.y) / (1.0 + (a * a - 1.0) * Xi.y));
  float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));

  vec3 H = vec3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
  vec3 up = abs(N.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
  vec3 tangent = normalize(cross(up, N));
  vec3 bitangent = cross(N, tangent);
  return normalize(tangent * H.x + bitangent * H.y + N * H.z);
}

// The source mip whose texels cover as much of the sphere as one GGX sample
// stands for, so sparse samples do not miss or repeat small bright features
// (Krivanek & Colbert 2008). `size` is the source's edge at mip 0.
float GgxSampleLod(float NdotH, float roughness, float samples, float size) {
  float a = roughness * roughness;
  float a2 = a * a;
  float d = NdotH * NdotH * (a2 - 1.0) + 1.0;
  float pdf = a2 / (PI * d * d) * 0.25;  // the view is along the normal
  float sampleAngle = 1.0 / (samples * max(pdf, 1e-5));
  float texelAngle = 4.0 * PI / (6.0 * size * size);
  return 0.5 * log2(sampleAngle / texelAngle) + 1.0;
}

vec2 IntegrateBRDF(float NdotV, float roughness) {
  vec3 V = vec3(sqrt(max(1.0 - NdotV * NdotV, 0.0)), 0.0, NdotV);
  float A = 0.0;
  float B = 0.0;
  vec3 N = vec3(0.0, 0.0, 1.0);
  const uint SAMPLE_COUNT = 64u;
  for (uint i = 0u; i < SAMPLE_COUNT; ++i) {
    vec2 Xi = Hammersley(i, SAMPLE_COUNT);
    vec3 H = ImportanceSampleGGX(Xi, N, roughness);
    vec3 L = normalize(2.0 * dot(V, H) * H - V);
    float NdotL = max(L.z, 0.0);
    float NdotH = max(H.z, 0.0);
    float VdotH = max(dot(V, H), 0.0);
    if (NdotL > 0.0) {
      float a = roughness * roughness;
      float k = (a * a) * 0.5;
      float G_V = NdotV / (NdotV * (1.0 - k) + k);
      float G_L = NdotL / (NdotL * (1.0 - k) + k);
      float G = G_V * G_L;
      float G_Vis = (G * VdotH) / max(NdotH * NdotV, 1e-5);
      float Fc = pow(1.0 - VdotH, 5.0);
      A += (1.0 - Fc) * G_Vis;
      B += Fc * G_Vis;
    }
  }
  return vec2(A, B) / float(SAMPLE_COUNT);
}

#endif // MERCURY_SHADERS_IBL_COMMON_SH
