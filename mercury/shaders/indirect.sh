// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * indirect.sh
 *
 * Light that reaches a surface indirectly: the baked GI volume (or the sky,
 * where there is none) for diffuse, and local reflection probes, the captured
 * room probe or the sky for specular. Shared by both pipelines.
 */
#ifndef MERCURY_SHADERS_INDIRECT_SH
#define MERCURY_SHADERS_INDIRECT_SH

#include "common.sh"

#if BGFX_SHADER_LANGUAGE_GLSL
#define BgfxSampler3D sampler3D
#define BgfxSamplerCubeArray samplerCubeArray
#endif

#define GI_MAX_REFLECTIONS 16

uniform vec4 u_giOrigin;   // xyz = corner of the volume, w = 1 / cell size (0: no volume)
uniform vec4 u_giCells;    // xyz = index cells along each axis, w = probe spacing
uniform vec4 u_giAtlas;    // xyz = 1 / texture size, w = texels from one face to the next (z)
uniform vec4 u_giParams;   // x = intensity, y = sky occlusion, z = first index slice, w = reflection probes
uniform vec4 u_ssgiParams;   // x = thickness, y = strength (0: off)
uniform vec4 u_probeBoxMin;  // xyz = the room probe's box, w = its image fits that box (0/1)
uniform vec4 u_probeBoxMax;  // xyz
uniform vec4 u_probeCenter;  // xyz = where it was captured
#if !BGFX_SHADER_LANGUAGE_ESSL
uniform vec4 u_reflCenter[GI_MAX_REFLECTIONS];
uniform vec4 u_reflBoxMin[GI_MAX_REFLECTIONS];
uniform vec4 u_reflBoxMax[GI_MAX_REFLECTIONS];
uniform vec4 u_reflLuma[GI_MAX_REFLECTIONS * 2];  // facing +x +y +z, then -x -y -z
#endif

struct GiSample {
  vec3 irradiance;  // over pi
  float sky;        // share of the sky that shows
  float weight;     // 0 outside the volume
};

// Looks the light up in the volume: one fetch finds the brick, then one
// trilinear fetch per axis reads the ambient cube (McTaggart 2004).
GiSample SampleGiVolume(BgfxSampler3D giTex, vec3 worldPos, vec3 N) {
  GiSample s;
  s.irradiance = vec3_splat(0.0);
  s.sky = 1.0;
  s.weight = 0.0;
  if (u_giOrigin.w <= 0.0) return s;

  // A little off the surface, toward the probes on its own side.
  vec3 cell = (worldPos + N * (u_giCells.w * 0.25) - u_giOrigin.xyz) * u_giOrigin.w;
  vec3 edge = min(cell, u_giCells.xyz - cell);
  float inside = min(edge.x, min(edge.y, edge.z));
  if (inside <= 0.0) return s;

  vec4 entry = texelFetch(giTex, ivec3(ivec2(cell.xy), int(cell.z) + int(u_giParams.z + 0.5)), 0);
  float level = floor(entry.x / 64.0);
  float size = exp2(level);
  vec3 brick = vec3(entry.x - level * 64.0, entry.yz);
  vec3 at = fract(cell / size);
  vec3 uvw = (brick * 4.0 + 0.5 + at * 3.0) * u_giAtlas.xyz;

  float face = u_giAtlas.w * u_giAtlas.z;
  vec3 w = N * N;
  vec4 light =
      texture3DLod(giTex, vec3(uvw.xy, uvw.z + (N.x < 0.0 ? 1.0 : 0.0) * face), 0.0) * w.x +
      texture3DLod(giTex, vec3(uvw.xy, uvw.z + (N.y < 0.0 ? 3.0 : 2.0) * face), 0.0) * w.y +
      texture3DLod(giTex, vec3(uvw.xy, uvw.z + (N.z < 0.0 ? 5.0 : 4.0) * face), 0.0) * w.z;
  s.irradiance = light.rgb;
  s.sky = light.a;
  s.weight = clamp(inside, 0.0, 1.0);
  return s;
}

#if !BGFX_SHADER_LANGUAGE_ESSL
// The two reflection probes that see this place best. The choice is made per
// brick; looking it up around the point at random hides where it changes.
vec2 PickReflectionProbes(BgfxSampler3D giTex, vec3 worldPos, vec2 pixel) {
  float noise = InterleavedNoise(pixel, u_taaParams.w);
  vec3 jitter = fract(noise * vec3(1.0, 7.31, 13.97)) - 0.5;
  vec3 cell = clamp((worldPos - u_giOrigin.xyz) * u_giOrigin.w + jitter * 1.5,
                    vec3_splat(0.0), u_giCells.xyz - 0.5);
  float entry = texelFetch(giTex, ivec3(ivec2(cell.xy), int(cell.z) + int(u_giParams.z + 0.5)), 0).w;
  float second = floor(entry / 32.0);
  return vec2(entry - second * 32.0, second);
}
#endif

float IndirectLuma(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }

// Where a reflection leaves the box a cubemap was captured in, seen from the
// cubemap's center (Lagarde & Zanuttini 2012). Rough reflections blur over more
// than one point, so they lean back toward the plain direction.
vec3 BoxProject(vec3 worldPos, vec3 R, vec3 center, vec3 boxMin, vec3 boxMax, float roughness) {
  vec3 dir = vec3(abs(R.x) < 1e-4 ? 1e-4 : R.x, abs(R.y) < 1e-4 ? 1e-4 : R.y,
                  abs(R.z) < 1e-4 ? 1e-4 : R.z);
  vec3 p = clamp(worldPos, boxMin, boxMax);
  vec3 t = max((boxMin - p) / dir, (boxMax - p) / dir);
  vec3 hit = p + R * min(t.x, min(t.y, t.z)) - center;
  float len = max(length(hit), 1e-3);
  return normalize(mix(hit / len, R, roughness * roughness));
}

#if !BGFX_SHADER_LANGUAGE_ESSL
// One local reflection cubemap, brightened or darkened by how this spot's light
// compares with the light where it was captured (Lazarov 2013). `weight` falls
// with distance.
vec3 SampleReflectionProbe(BgfxSamplerCubeArray reflTex, int i, vec3 worldPos, vec3 N, vec3 R,
                           float roughness, float luma, out float weight) {
  vec3 center = u_reflCenter[i].xyz;
  vec3 dir = BoxProject(worldPos, R, center, u_reflBoxMin[i].xyz, u_reflBoxMax[i].xyz, roughness);
  vec3 c = textureCubeArrayLod(reflTex, vec4(dir, float(i)), roughness * IBL_MAX_LOD).rgb;

  vec3 w = N * N;
  vec3 pos = u_reflLuma[i * 2].xyz;
  vec3 neg = u_reflLuma[i * 2 + 1].xyz;
  float there = dot(w, vec3(N.x < 0.0 ? neg.x : pos.x, N.y < 0.0 ? neg.y : pos.y,
                            N.z < 0.0 ? neg.z : pos.z));
  float ratio = clamp((luma + 1e-3) / (there + 1e-3), 0.0, 3.0);
  // A mirror shows the room itself, whatever light falls on the mirror.
  ratio = mix(1.0, ratio, smoothstep(0.05, 0.5, roughness));

  vec3 off = worldPos - center;
  weight = 1.0 / (dot(off, off) + 0.5);
  return c * ratio;
}
#endif

// All indirect light a surface sends to the viewer. `reflection` replaces the
// reflected light by its alpha (a screen-space hit); pass zero for none. `reflectN` is
// the normal it reflects about. `pixel`
// is gl_FragCoord.xy. `nearLight` is what surfaces on screen add (over pi); where
// it is known, occluded light need not be guessed at.
vec3 EvaluateIndirect(vec3 worldPos, vec3 N, vec3 V, vec3 albedo, float metallic, float roughness,
                      float reflectance, float ao, vec3 nearLight, vec4 reflection, vec3 reflectN, vec2 pixel,
                      BgfxSampler3D giTex,
#if !BGFX_SHADER_LANGUAGE_ESSL
                      BgfxSamplerCubeArray reflTex,
#endif
                      BgfxSamplerCube irrCube, BgfxSamplerCube prefCube, BgfxSampler2D brdfLut) {
  float NdotV = max(dot(N, V), 1e-4);
  vec3 R = reflect(-V, reflectN);
  // A rough lobe leans from the mirror direction toward the normal.
  R = normalize(mix(R, N, roughness * roughness * roughness));
  float dielectricF0 = 0.16 * reflectance * reflectance;
  vec3 F0 = mix(vec3_splat(dielectricF0), albedo, metallic);
  vec3 F = FresnelSchlickRoughness(NdotV, F0, roughness);
  vec3 kD = (vec3_splat(1.0) - F) * (1.0 - metallic);

  // Diffuse: the sky, or what is left of it plus every bounce inside the volume.
  vec3 sky = textureCube(irrCube, RotateY(N, u_ambientSky.w)).rgb * u_sunColor.w;
  // The hemisphere ambient is zero while an environment map is active.
  sky = max(sky, mix(u_ambientGround.rgb, u_ambientSky.rgb, N.y * 0.5 + 0.5));
  GiSample gi = SampleGiVolume(giTex, worldPos, N);
  vec3 baked = gi.irradiance * u_giParams.x + sky * ((1.0 - u_giParams.y) * (1.0 - gi.sky));
  vec3 irradiance = mix(sky, baked, gi.weight);

  // Specular, from the least to the most local source.
  float lod = roughness * IBL_MAX_LOD;
  vec3 env;
  if (u_probeBoxMin.w > 0.5) {
    vec3 dir = BoxProject(worldPos, R, u_probeCenter.xyz, u_probeBoxMin.xyz, u_probeBoxMax.xyz,
                          roughness);
    env = textureCubeLod(prefCube, dir, lod).rgb * u_sunColor.w;
  } else {
    env = textureCubeLod(prefCube, RotateY(R, u_ambientSky.w), lod).rgb * u_sunColor.w;
    // Where walls hide the sky, reflections show the room: roughly the light
    // that falls here.
    float open = mix(1.0, mix(1.0, smoothstep(0.0, 0.9, gi.sky), u_giParams.y), gi.weight);
    env = mix(irradiance, env, open);
#if !BGFX_SHADER_LANGUAGE_ESSL
    if (gi.weight > 0.0 && u_giParams.w > 0.5) {
      float luma = IndirectLuma(irradiance);
      vec2 probes = PickReflectionProbes(giTex, worldPos, pixel);
      int first = int(probes.x + 0.5);
      int second = int(probes.y + 0.5);
      vec4 sum = vec4_splat(0.0);
      float w;
      if (first < GI_MAX_REFLECTIONS) {
        vec3 c = SampleReflectionProbe(reflTex, first, worldPos, N, R, roughness, luma, w);
        sum += vec4(c, 1.0) * w;
      }
      if (second < GI_MAX_REFLECTIONS) {
        vec3 c = SampleReflectionProbe(reflTex, second, worldPos, N, R, roughness, luma, w);
        sum += vec4(c, 1.0) * w;
      }
      if (sum.a > 0.0) env = mix(env, sum.rgb / sum.a, gi.weight);
    }
#endif
  }
  env = mix(env, reflection.rgb, reflection.a);

  vec2 brdf = texture2DLod(brdfLut, vec2(NdotV, roughness), 0.0).rg;
  // Light that bounces more than once inside rough microfacets comes out too;
  // without it rough metals turn dark.
  vec3 single = F * brdf.x + brdf.y;
  vec3 multi = vec3_splat(1.0) + F0 * (1.0 / max(brdf.x + brdf.y, 0.05) - 1.0);

  // Occluded light still bounces between bright surfaces, and reflections are
  // only hidden as far as their lobe reaches into the occluder.
  vec3 diffuseAo = max(vec3_splat(ao),
                       ((ao * (2.0404 * albedo - 0.3324) + (-4.7951 * albedo + 0.6417)) * ao +
                        (2.7552 * albedo + 0.6903)) * ao);
  float specularAo = clamp(pow(NdotV + ao, exp2(-16.0 * roughness - 1.0)) - 1.0 + ao, 0.0, 1.0);
  if (u_ssgiParams.y > 0.0) diffuseAo = vec3_splat(ao);
  return kD * albedo * (irradiance * diffuseAo + nearLight) + env * single * multi * specularAo;
}

#endif // MERCURY_SHADERS_INDIRECT_SH
