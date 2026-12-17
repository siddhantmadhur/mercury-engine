// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * shadows_soft.sh
 *
 * Shadows that are crisp where they meet what casts them and blur with distance
 * (percentage-closer soft shadows, Fernando 2005), for the deferred pipeline. A
 * few taps first look for what blocks the light and how far away it is; that and
 * the light's size give the width to filter over. The taps turn from pixel to
 * pixel and frame to frame, and TAA averages them.
 */
#ifndef MERCURY_SHADERS_SHADOWS_SOFT_SH
#define MERCURY_SHADERS_SHADOWS_SOFT_SH

#include "common.sh"

#define PCSS_SEARCH 8
#define PCSS_FILTER 12

// Evenly spread points in a unit disk (Vogel's spiral).
vec2 DiskPoint(int i, int count, float turn) {
  float r = sqrt((float(i) + 0.5) / float(count));
  float a = float(i) * 2.39996323 + turn;
  return vec2(cos(a), sin(a)) * r;
}

void LightBasis(vec3 L, out vec3 T, out vec3 B) {
  T = normalize(cross(abs(L.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), L));
  B = cross(L, T);
}

// Slides a point next to the receiver along the light until it lies in the
// receiver's own plane, so a slanted surface does not shadow itself.
vec3 OntoReceiver(vec3 off, vec3 N, vec3 L) {
  float slide = -dot(N, off) / max(dot(N, L), 0.12);
  float most = 3.0 * length(off);
  return off + L * clamp(slide, -most, most);
}

float FlipAtlasY(float y) { return u_clipParams.z > 0.5 ? 1.0 - y : y; }

float SoftPointShadow(BgfxSampler2DShadow compareAtlas, BgfxSampler2D depthAtlas, float tile,
                      vec3 worldPos, vec3 N, vec4 posRange, vec4 shadow, float noise) {
  if (tile < -0.5) return 1.0;
  if (shadow.z < 0.5) return SamplePointShadow(compareAtlas, tile, worldPos, N, posRange, shadow);
  vec3 toLight = posRange.xyz - worldPos;
  float dist = max(length(toLight), 1e-3);
  vec3 L = toLight / dist;
  float texel = PointShadowTexel() * dist;
  vec3 v = -toLight + N * (texel * 1.5) + L * (shadow.y + texel);
  vec3 T, B;
  LightBasis(L, T, B);
  float turn = noise * 2.0 * PI;
  float tileSize = u_localShadowAtlas.w;
  float halfTexel = 0.5 * u_localShadowAtlas.y;
  float f = max(posRange.w, 0.1);
  vec2 lo;

  float radius = max(shadow.x, 0.01);
  float search = clamp(radius * 3.0, texel * 2.0, dist * 0.35);
  float blockers = 0.0;
  float blockerDist = 0.0;
  LOOP for (int i = 0; i < PCSS_SEARCH; ++i) {
    vec2 d = DiskPoint(i, PCSS_SEARCH, turn) * search;
    vec3 q = v + OntoReceiver(T * d.x + B * d.y, N, L);
    vec4 c = PointShadowCoord(tile, q, posRange.w, lo);
    vec2 uv = clamp(c.xy, lo + halfTexel, lo + tileSize - halfTexel);
    float stored = texture2DLod(depthAtlas, vec2(uv.x, FlipAtlasY(uv.y)), 0.0).r;
    if (u_clipParams.y > 0.5) stored = 1.0 - stored;
    float z = f * LOCAL_SHADOW_NEAR / max(f - stored * (f - LOCAL_SHADOW_NEAR), 1e-5);
    if (z < c.w) {
      blockers += 1.0;
      blockerDist += z * length(q) / c.w;
    }
  }
  if (blockers < 0.5) return 1.0;
  blockerDist /= blockers;

  float penumbra = radius * max(dist - blockerDist, 0.0) / max(blockerDist, 0.05);
  penumbra = clamp(penumbra, texel * 1.25, search * 1.5);
  float lit = 0.0;
  LOOP for (int j = 0; j < PCSS_FILTER; ++j) {
    vec2 d = DiskPoint(j, PCSS_FILTER, turn) * penumbra;
    vec4 c = PointShadowCoord(tile, v + OntoReceiver(T * d.x + B * d.y, N, L), posRange.w, lo);
    vec2 uv = clamp(c.xy, lo + halfTexel, lo + tileSize - halfTexel);
    lit += shadow2D(compareAtlas, vec3(uv.x, FlipAtlasY(uv.y), clamp(c.z, 0.0, 1.0)));
  }
  return lit / float(PCSS_FILTER);
}

// `sunSize` is the tangent of the sun's angular radius.
float SoftSunShadow(BgfxSampler2DShadow compareAtlas, BgfxSampler2D depthAtlas, vec3 worldPos,
                    vec3 N, vec3 L, float viewDepth, float sunSize, float noise) {
  float farDist = u_sunDir.w;
  if (farDist <= 0.0 || viewDepth >= farDist) return 1.0;
  if (u_shadowParams.z < 0.5 || sunSize <= 0.0) {
    return SampleShadowCascade(compareAtlas, worldPos, N, L, viewDepth);
  }
  float sinT = sqrt(max(1.0 - dot(N, L) * dot(N, L), 0.0));
  float turn = noise * 2.0 * PI;
  vec3 T, B;
  LightBasis(L, T, B);
  LOOP for (int c = 0; c < 4; ++c) {
    float texel = u_shadowCascades[c].y;
    vec4 sc = mul(u_shadowViewProj[c], vec4(worldPos + N * (u_shadowParams.y * texel * sinT), 1.0));
    vec3 ndc = sc.xyz / max(sc.w, 1e-6);
    if (max(abs(ndc.x), abs(ndc.y)) > 0.97) continue;

    float zScale = (u_clipParams.x > 0.5) ? 0.5 : 1.0;
    float depth = (u_clipParams.x > 0.5) ? (ndc.z * 0.5 + 0.5) : ndc.z;
    float unitsToDepth = u_shadowCascades[c].x * zScale;
    float toward = (u_clipParams.y > 0.5) ? 1.0 : -1.0;  // which way depth grows toward the sun
    depth += toward * (u_shadowParams.x + texel) * unitsToDepth;

    vec2 quad = vec2(float(c - 2 * (c / 2)) * 0.5, float(c / 2) * 0.5);
    vec2 uv0 = quad + vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * 0.5;
    vec2 loUv = quad + u_shadowParams.w * 0.5;
    vec2 hiUv = quad + 0.5 - u_shadowParams.w * 0.5;
    // One meter along T and B, in the atlas.
    vec4 dT = mul(u_shadowViewProj[c], vec4(T, 0.0));
    vec4 dB = mul(u_shadowViewProj[c], vec4(B, 0.0));
    vec2 uT = vec2(dT.x, -dT.y) * 0.25;
    vec2 uB = vec2(dB.x, -dB.y) * 0.25;

    // Look as far as a roof 25 m up could blur.
    float search = clamp(sunSize * 25.0, texel * 2.0, texel * 24.0);
    float blockers = 0.0;
    float gap = 0.0;
    LOOP for (int i = 0; i < PCSS_SEARCH; ++i) {
      vec2 d = DiskPoint(i, PCSS_SEARCH, turn) * search;
      float slide = dot(OntoReceiver(T * d.x + B * d.y, N, L), L);
      vec2 uv = clamp(uv0 + uT * d.x + uB * d.y, loUv, hiUv);
      float stored = texture2DLod(depthAtlas, vec2(uv.x, FlipAtlasY(uv.y)), 0.0).r;
      float above = (stored - (depth + toward * slide * unitsToDepth)) * toward / unitsToDepth;
      if (above > 0.0) {
        blockers += 1.0;
        gap += above;
      }
    }
    if (blockers < 0.5) return 1.0;
    float penumbra = clamp(sunSize * gap / blockers, texel * 1.25, search);
    float lit = 0.0;
    LOOP for (int j = 0; j < PCSS_FILTER; ++j) {
      vec2 d = DiskPoint(j, PCSS_FILTER, turn) * penumbra;
      float slide = dot(OntoReceiver(T * d.x + B * d.y, N, L), L);
      vec2 uv = clamp(uv0 + uT * d.x + uB * d.y, loUv, hiUv);
      lit += shadow2D(compareAtlas, vec3(uv.x, FlipAtlasY(uv.y),
                                         clamp(depth + toward * slide * unitsToDepth, 0.0, 1.0)));
    }
    float shadow = lit / float(PCSS_FILTER);
    return mix(shadow, 1.0, clamp((viewDepth / farDist - 0.9) * 10.0, 0.0, 1.0));
  }
  return 1.0;
}

#endif // MERCURY_SHADERS_SHADOWS_SOFT_SH
