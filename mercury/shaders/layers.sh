// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * layers.sh
 *
 * What some materials have beyond the standard surface: a clear coat, brushed
 * metal, cloth fuzz or thin leaves that let light through. A pixel has at most
 * one. The G-buffer holds which in alpha and its values in rgb.
 */
#ifndef MERCURY_SHADERS_LAYERS_SH
#define MERCURY_SHADERS_LAYERS_SH

#include "common.sh"

#define LAYER_NONE        0
#define LAYER_COAT        1  // r = strength, g = roughness
#define LAYER_BRUSHED     2  // r = strength, gb = direction of the brushing
#define LAYER_CLOTH       3  // rgb = color of the fuzz
#define LAYER_TRANSLUCENT 4  // r = strength

int LayerKind(vec4 layer) { return int(layer.a * 5.1 + 0.5); }
float LayerCode(float kind) { return kind / 5.1; }

// Axes on a surface that follow from its normal alone (Duff et al. 2017).
void SurfaceAxes(vec3 N, out vec3 T, out vec3 B) {
  float s = N.z >= 0.0 ? 1.0 : -1.0;
  float a = -1.0 / (s + N.z);
  float b = N.x * N.y * a;
  T = vec3(1.0 + s * N.x * N.x * a, s * b, -s * N.x);
  B = vec3(b, s + N.y * N.y * a, -N.y);
}

// A direction along the surface in two numbers of 0 to 1. Brushing looks the
// same from both ends, so the angle is doubled.
vec2 EncodeBrushing(vec3 N, vec3 dir) {
  vec3 T, B;
  SurfaceAxes(N, T, B);
  vec2 d = normalize(vec2(dot(dir, T), dot(dir, B)) + vec2(1e-6, 0.0));
  return vec2(d.x * d.x - d.y * d.y, 2.0 * d.x * d.y) * 0.5 + 0.5;
}

vec3 DecodeBrushing(vec3 N, vec2 e) {
  vec3 T, B;
  SurfaceAxes(N, T, B);
  e = e * 2.0 - 1.0;
  float angle = 0.5 * atan2(e.y, e.x + 1e-6);
  return T * cos(angle) + B * sin(angle);
}

// How much of the surface underneath still shows.
float LayerBase(int kind, vec3 layer, float NdotV) {
  if (kind == LAYER_COAT) {
    return 1.0 - layer.x * FresnelSchlick(NdotV, vec3_splat(0.04)).x;
  }
  if (kind == LAYER_CLOTH) {
    return 1.0 - 0.4 * max(layer.r, max(layer.g, layer.b));
  }
  return 1.0;
}

// What a layer adds in light from L, times N.L. The coat is not here: it is the
// plain highlight of a smooth clear surface.
vec3 LayerLight(int kind, vec3 layer, vec3 N, vec3 V, vec3 L, vec3 albedo, float metallic,
                float roughness, float reflectance) {
  float NdotL = dot(N, L);
  if (kind == LAYER_TRANSLUCENT) {
    return albedo * (layer.x * INV_PI * max(-NdotL, 0.0) * (1.0 - metallic));
  }
  if (NdotL <= 0.0) return vec3_splat(0.0);
  float NdotV = max(dot(N, V), 1e-4);
  vec3 H = normalize(V + L);
  float NdotH = max(dot(N, H), 0.0);

  if (kind == LAYER_CLOTH) {
    // Upright fibers catch light from the side (Estevez & Kulla 2017).
    float inv = 1.0 / max(roughness * roughness, 0.1);
    float sinH = sqrt(max(1.0 - NdotH * NdotH, 1e-4));
    float D = (2.0 + inv) * pow(sinH, inv) * (0.5 * INV_PI);
    return layer * (D * NdotL / (4.0 * (NdotL + NdotV - NdotL * NdotV)));
  }
  if (kind == LAYER_BRUSHED) {
    // The highlight stretched across the brushing, in place of the round one
    // (Burley 2012; Heitz 2014).
    vec3 T = DecodeBrushing(N, layer.yz);
    vec3 B = cross(N, T);
    float a = roughness * roughness;
    float at = max(a * (1.0 + layer.x), 2e-3);
    float ab = max(a * (1.0 - layer.x), 2e-3);
    vec3 d = vec3(dot(H, T) / at, dot(H, B) / ab, NdotH);
    float dd = dot(d, d);
    float D = INV_PI / (at * ab * dd * dd);
    float gv = NdotL * length(vec3(at * dot(V, T), ab * dot(V, B), NdotV));
    float gl = NdotV * length(vec3(at * dot(L, T), ab * dot(L, B), NdotL));
    float Vis = 0.5 / max(gv + gl, 1e-5);
    vec3 F = FresnelSchlick(max(dot(H, V), 0.0),
                            mix(vec3_splat(0.16 * reflectance * reflectance), albedo, metallic));
    float round = DistributionGGX(NdotH, roughness) * VisibilitySmithGGX(NdotV, NdotL, roughness);
    return F * ((D * Vis - round) * NdotL);
  }
  return vec3_splat(0.0);
}

vec3 LayerPointLight(int kind, vec3 layer, vec3 worldPos, vec3 N, vec3 V, vec3 albedo,
                     float metallic, float roughness, float reflectance, vec4 posRange,
                     vec4 colorRadius, float radius) {
  if (kind == LAYER_COAT) {
    return layer.x * EvaluatePointLight(worldPos, N, V, vec3_splat(0.04), 1.0,
                                        max(layer.y, 0.045), 0.5, posRange, colorRadius, radius);
  }
  vec3 toLight = posRange.xyz - worldPos;
  float distSq = dot(toLight, toLight);
  float factor = distSq / (posRange.w * posRange.w);
  float atten = clamp(1.0 - factor * factor, 0.0, 1.0);
  atten = atten * atten / max(distSq, max(radius * radius, 1e-4));
  return LayerLight(kind, layer, N, V, toLight / sqrt(max(distSq, 1e-6)), albedo, metallic,
                    roughness, reflectance) * colorRadius.rgb * atten;
}

// The normal that reflections use: brushed metal smears them along one axis.
vec3 LayerReflectionNormal(int kind, vec3 layer, vec3 N, vec3 V, float roughness) {
  if (kind != LAYER_BRUSHED) return N;
  vec3 B = cross(N, DecodeBrushing(N, layer.yz));
  vec3 across = cross(cross(B, V), B);
  float bend = layer.x * clamp(roughness * 4.0, 0.0, 1.0) * 0.7;
  return normalize(mix(N, across, bend));
}

#endif // MERCURY_SHADERS_LAYERS_SH
