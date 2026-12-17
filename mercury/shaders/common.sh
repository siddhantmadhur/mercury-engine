// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * common.sh
 *
 * Shared BGFX shader utilities: PBR Cook-Torrance GGX, Octahedral normals,
 * Reverse-Z / GL depth reconstruction, 4-cascade CSM shadows, point & area
 * lights, GI 3D probe grid sampling, height fog, and tonemappers.
 */
#ifndef MERCURY_SHADERS_COMMON_SH
#define MERCURY_SHADERS_COMMON_SH

#include <bgfx_shader.sh>

#if BGFX_SHADER_LANGUAGE_GLSL
#define BgfxSampler2D sampler2D
#define BgfxSamplerCube samplerCube
#define atan2(_y, _x) atan(_y, _x)
#endif

#define PI 3.14159265359
#define INV_PI 0.31830988618
#define LUX_TO_HDR (1.0 / 38400.0)
// Index slots per light cluster: 3456 clusters fill the 256x256 index texture.
#define LIGHTS_PER_CLUSTER 18
#define IBL_MAX_LOD 5.0  // kIblPrefilterMips - 1

// ---------------------------------------------------------------------------
// Global Per-Frame / Per-View Uniforms
// ---------------------------------------------------------------------------
uniform mat4 u_prevViewProj;
uniform mat4 u_shadowViewProj[4];
uniform vec4 u_shadowCascades[4];    // x = clip depth per world unit, y = world size of a texel
uniform vec4 u_shadowParams;         // x = bias (world units), y = normal_bias (texels), z = soft_shadows (0/1), w = atlas_inv_size
uniform mat4 u_localShadowViewProj[16];
uniform vec4 u_localShadowParams[16]; // x = world texel size at 1 m, y = bias, z = soft (0/1)
uniform vec4 u_cameraPos;            // xyz = world pos, w = near_clip
uniform vec4 u_clipParams;           // x = homogeneousDepth (1 GL, 0 D3D/Mtl/Vk), y = reverseZ (1/0), z = originBottomLeft (1/0), w = far_clip
uniform vec4 u_sunDir;               // xyz = dir (light travel), w = shadow distance (0 = no shadows)
uniform vec4 u_sunColor;             // rgb = linear color*intensity, w = env_hdr_scale
uniform vec4 u_ambientSky;           // rgb = linear sky ambient, w = skybox_rotation_rad
uniform vec4 u_ambientGround;        // rgb = linear ground ambient, w = gi_intensity
uniform vec4 u_giBoundsMin;          // xyz = min, w = gi_sky_occlusion
uniform vec4 u_giBoundsInvSize;      // xyz = 1/size, w = gi_active (0/1)
uniform vec4 u_fogParams0;           // x = enabled, y = distance, z = density, w = height
uniform vec4 u_fogParams1;           // x = height_falloff, y = in_scattering_start, z = in_scattering_size, w = color_from_ibl
uniform vec4 u_fogColor;             // rgb = fog color, a = volumetric_active
uniform vec4 u_lightCounts;          // x = point_count, y = area_count, z = use_clustered (0/1), w = cluster_z_far
uniform vec4 u_screenParams;         // xy = width, height, zw = 1/width, 1/height
uniform vec4 u_taaParams;            // xy = jitter_ndc, z = feedback, w = frame_index
uniform vec4 u_postParams0;          // x = exposure, y = contrast, z = saturation, w = temperature
uniform vec4 u_postParams1;          // x = tonemap (0..4), y = bloom_intensity, z = bloom_threshold, w = bloom_highlight
uniform vec4 u_postParams2;          // x = vignette_intensity, y = vignette_smoothness, zw = vignette_center
uniform vec4 u_aoParams;             // x = ssao_intensity, y = ssao_radius, z = ssr_enabled, w = ssr_distance
uniform vec4 u_ssrParams;            // x = ssr_thickness, y = contact_shadows_enabled, z = ssct_intensity, w = sky_is_panorama

// Per-Material / Per-Draw Uniforms
uniform vec4 u_matBaseColor;         // linear RGBA
uniform vec4 u_matUvTransform;       // xy = tiling, zw = offset
uniform vec4 u_matPbrParams;         // x = metallic, y = roughness, z = reflectance (F0 scale), w = normal_scale
uniform vec4 u_matEmissive;          // rgb = linear emissive, w = ao_strength
uniform vec4 u_matTransmission;      // x = transmission, y = ior, z = thickness, w = has_probe_refraction
uniform vec4 u_matTransmissionColor; // rgb = linear tint, w = alpha_cutoff
uniform vec4 u_outlineColor;         // rgba = outline color, or sky background

// Light Uniform Arrays (max 16 point + 4 area on WebGL2, 64 point + 8 area fallback,
// or 256 point lights via clustered texture on desktop).
#if BGFX_SHADER_LANGUAGE_ESSL
#define MAX_UBO_POINT_LIGHTS 16
#define MAX_UBO_AREA_LIGHTS  4
#else
#define MAX_UBO_POINT_LIGHTS 64
#define MAX_UBO_AREA_LIGHTS  8
#endif
uniform vec4 u_pointLightPosRange[MAX_UBO_POINT_LIGHTS]; // xyz = pos, w = range
uniform vec4 u_pointLightColor[MAX_UBO_POINT_LIGHTS];    // rgb = linear color, w = first shadow tile (-1 = none)
uniform vec4 u_areaLightPosRange[MAX_UBO_AREA_LIGHTS];   // xyz = pos, w = range
uniform vec4 u_areaLightRight[MAX_UBO_AREA_LIGHTS];      // xyz = right half-vec, w = two_sided (0/1)
uniform vec4 u_areaLightUp[MAX_UBO_AREA_LIGHTS];         // xyz = up half-vec, w = unused
uniform vec4 u_areaLightColor[MAX_UBO_AREA_LIGHTS];      // rgb = radiance, w = first shadow tile (-1 = none)

// ---------------------------------------------------------------------------
// Octahedral Normal Encoding (Compact 2-component unit normal)
// ---------------------------------------------------------------------------
vec2 OctWrap(vec2 v) {
  vec2 s = vec2(v.x >= 0.0 ? 1.0 : -1.0, v.y >= 0.0 ? 1.0 : -1.0);
  return (1.0 - abs(v.yx)) * s;
}

vec2 EncodeOctNormal(vec3 n) {
  n /= (abs(n.x) + abs(n.y) + abs(n.z) + 1e-6);
  vec2 enc = n.z >= 0.0 ? n.xy : OctWrap(n.xy);
  return enc * 0.5 + 0.5;
}

vec3 DecodeOctNormal(vec2 f) {
  f = f * 2.0 - 1.0;
  vec3 n = vec3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
  float t = clamp(-n.z, 0.0, 1.0);
  n.x += n.x >= 0.0 ? -t : t;
  n.y += n.y >= 0.0 ? -t : t;
  return normalize(n);
}

// ---------------------------------------------------------------------------
// Clip/UV Helpers Across Backends
// ---------------------------------------------------------------------------
vec2 ScreenUvFromClip(vec2 uv) {
  if (u_clipParams.z > 0.5) {
    return vec2(uv.x, 1.0 - uv.y);
  }
  return uv;
}

vec3 ReconstructWorldPos(vec2 uv, float hwDepth, mat4 invViewProj) {
  // uv is top-down [0,1]. Convert to NDC [-1, 1]:
  float ndcX = uv.x * 2.0 - 1.0;
  float ndcY = (1.0 - uv.y) * 2.0 - 1.0;
  float ndcZ = (u_clipParams.x > 0.5) ? (hwDepth * 2.0 - 1.0) : hwDepth;
  vec4 wp = mul(invViewProj, vec4(ndcX, ndcY, ndcZ, 1.0));
  return wp.xyz / max(abs(wp.w), 1e-6) * (wp.w >= 0.0 ? 1.0 : -1.0);
}

vec3 ViewPosFromDepth(vec2 topDownUv, float hwDepth) {
  float ndcZ = (u_clipParams.x > 0.5) ? (hwDepth * 2.0 - 1.0) : hwDepth;
  vec4 p = mul(u_invProj, vec4(topDownUv.x * 2.0 - 1.0, 1.0 - topDownUv.y * 2.0, ndcZ, 1.0));
  return p.xyz / p.w;
}

// Noise that looks random but averages out over any small block of pixels
// (Jimenez 2014), and over frames when `frame` advances.
float InterleavedNoise(vec2 pixel, float frame) {
  pixel += 5.588238 * frame;
  return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

bool IsSkyDepth(float hwDepth) {
  if (u_clipParams.y > 0.5) {
    return hwDepth <= 1e-6;
  }
  return hwDepth >= 0.999999;
}

// ---------------------------------------------------------------------------
// PBR BRDF (Cook-Torrance GGX + Lambert/Burley)
// ---------------------------------------------------------------------------
float DistributionGGX(float NdotH, float roughness) {
  float a = roughness * roughness;
  float a2 = a * a;
  float denom = (NdotH * NdotH) * (a2 - 1.0) + 1.0;
  return a2 / max(PI * denom * denom, 1e-12);
}

// Height-correlated Smith visibility: G / (4 NdotV NdotL).
float VisibilitySmithGGX(float NdotV, float NdotL, float roughness) {
  float a = roughness * roughness;
  float a2 = a * a;
  float v = NdotL * sqrt(NdotV * NdotV * (1.0 - a2) + a2);
  float l = NdotV * sqrt(NdotL * NdotL * (1.0 - a2) + a2);
  return 0.5 / max(v + l, 1e-5);
}

vec3 FresnelSchlick(float cosTheta, vec3 F0) {
  return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 FresnelSchlickRoughness(float cosTheta, vec3 F0, float roughness) {
  return F0 + (max(vec3_splat(1.0 - roughness), F0) - F0) *
                  pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

vec3 EvaluatePbrDirect(vec3 N, vec3 V, vec3 L, vec3 radiance, vec3 albedo,
                       float metallic, float roughness, float reflectance) {
  float NdotL = max(dot(N, L), 0.0);
  if (NdotL <= 0.0) return vec3_splat(0.0);

  float NdotV = max(dot(N, V), 1e-4);
  vec3 H = normalize(V + L);
  float NdotH = max(dot(N, H), 0.0);
  float HdotV = max(dot(H, V), 0.0);

  float dielectricF0 = 0.16 * reflectance * reflectance;
  vec3 F0 = mix(vec3_splat(dielectricF0), albedo, metallic);

  float D = DistributionGGX(NdotH, roughness);
  float Vis = VisibilitySmithGGX(NdotV, NdotL, roughness);
  vec3 F = FresnelSchlick(HdotV, F0);

  vec3 specular = (D * Vis) * F;
  vec3 kD = (vec3_splat(1.0) - F) * (1.0 - metallic);
  vec3 diffuse = kD * albedo * INV_PI;
  // Keep a mirror-like highlight inside what a half float can hold.
  return min((diffuse + specular) * radiance * NdotL, vec3_splat(32000.0));
}

vec3 EvaluatePointLight(vec3 worldPos, vec3 N, vec3 V, vec3 albedo,
                        float metallic, float roughness, float reflectance,
                        vec4 posRange, vec4 colorRadius) {
  vec3 toLight = posRange.xyz - worldPos;
  float distSq = dot(toLight, toLight);
  float range = max(posRange.w, 0.01);
  float rangeSq = range * range;
  if (distSq >= rangeSq) return vec3_splat(0.0);

  float dist = sqrt(max(distSq, 1e-6));
  vec3 L = toLight / dist;
  // Inverse-square falloff, windowed to reach zero at the light's range.
  float factor = distSq / rangeSq;
  float smoothAtten = clamp(1.0 - factor * factor, 0.0, 1.0);
  smoothAtten = (smoothAtten * smoothAtten) / max(distSq, 1e-4);
  return EvaluatePbrDirect(N, V, L, colorRadius.rgb * smoothAtten, albedo,
                           metallic, roughness, reflectance);
}

// Nearest point of a rectangle to `p`.
vec3 ClosestOnRect(vec3 p, vec3 center, vec3 rightDir, vec3 upDir, float halfW,
                   float halfH) {
  vec3 rel = p - center;
  return center + rightDir * clamp(dot(rel, rightDir), -halfW, halfW) +
         upDir * clamp(dot(rel, upDir), -halfH, halfH);
}

vec3 EvaluateAreaLight(vec3 worldPos, vec3 N, vec3 V, vec3 albedo,
                       float metallic, float roughness, float reflectance,
                       vec4 posRange, vec4 rightTwoSided, vec4 upVec,
                       vec4 colorVec) {
  float halfW = max(length(rightTwoSided.xyz), 1e-4);
  float halfH = max(length(upVec.xyz), 1e-4);
  vec3 rightDir = rightTwoSided.xyz / halfW;
  vec3 upDir = upVec.xyz / halfH;
  vec3 rectNormal = normalize(cross(rightDir, upDir));
  bool twoSided = rightTwoSided.w > 0.5;
  if (!twoSided && dot(worldPos - posRange.xyz, rectNormal) <= 0.0) {
    return vec3_splat(0.0);
  }

  // Diffuse: the panel's irradiance as seen from its nearest point. It goes as
  // area * cos / d^2 far away and levels off at pi once the panel fills the sky.
  vec3 toLight = ClosestOnRect(worldPos, posRange.xyz, rightDir, upDir, halfW, halfH) - worldPos;
  float distSq = max(dot(toLight, toLight), 1e-6);
  float range = max(posRange.w, 0.01);
  if (distSq >= range * range) return vec3_splat(0.0);
  vec3 L = toLight * inversesqrt(distSq);
  float falloff = distSq / (range * range);
  float window = clamp(1.0 - falloff * falloff, 0.0, 1.0);
  window *= window;
  float area = 4.0 * halfW * halfH;
  float facing = twoSided ? abs(dot(L, rectNormal)) : max(dot(-L, rectNormal), 0.0);
  float irradiance = window * facing * PI * area / (PI * distSq + area);
  float NdotL = max(dot(N, L), 0.0);

  float dielectricF0 = 0.16 * reflectance * reflectance;
  vec3 F0 = mix(vec3_splat(dielectricF0), albedo, metallic);
  float NdotV = max(dot(N, V), 1e-4);
  vec3 color = albedo * ((1.0 - metallic) * INV_PI * irradiance * NdotL);

  // Specular: light from the point of the panel nearest the mirror ray, so the
  // highlight takes the panel's shape. Widening the lobe by the panel's apparent
  // size and renormalizing keeps the energy right.
  vec3 R = reflect(-V, N);
  float denom = dot(R, rectNormal);
  float hit = dot(posRange.xyz - worldPos, rectNormal) / (abs(denom) < 1e-4 ? 1e-4 : denom);
  vec3 onRay = hit > 0.0 ? worldPos + R * hit : worldPos + R * range;
  vec3 toSpec = ClosestOnRect(onRay, posRange.xyz, rightDir, upDir, halfW, halfH) - worldPos;
  float specDistSq = max(dot(toSpec, toSpec), 1e-6);
  vec3 Ls = toSpec * inversesqrt(specDistSq);
  float specNdotL = max(dot(N, Ls), 0.0);
  if (specNdotL > 0.0) {
    vec3 H = normalize(V + Ls);
    float NdotH = max(dot(N, H), 0.0);
    float a = roughness * roughness;
    float apparent = sqrt(area) * 0.5 / sqrt(specDistSq);
    float widened = clamp(a + apparent * 0.5, 0.0, 1.0);
    float norm = (a / widened) * (a / widened);
    float solidAngle = PI * area / (PI * specDistSq + area);
    vec3 F = FresnelSchlick(max(dot(H, V), 0.0), F0);
    // A lobe much narrower than the panel sees its plain radiance.
    float lobe = DistributionGGX(NdotH, roughness) *
                 VisibilitySmithGGX(NdotV, specNdotL, roughness) * norm * specNdotL *
                 solidAngle;
    color += F * min(lobe, 1.0) * window;
  }
  return color * colorVec.rgb;
}

// ---------------------------------------------------------------------------
// 4-Cascade CSM Shadow Atlas Sampling (2x2 quadrants)
// ---------------------------------------------------------------------------
// 1 when `depth` at `texelPos` (in atlas texels) is lit.
float ShadowTap(BgfxSampler2D shadowAtlas, vec2 texelPos, vec2 lo, vec2 hi,
                float invSize, float depth) {
  vec2 uv = clamp(texelPos, lo, hi) * invSize;
  float stored = texture2DLod(shadowAtlas, uv, 0.0).r;
  return (u_clipParams.y > 0.5 ? depth >= stored : depth <= stored) ? 1.0 : 0.0;
}

// Percentage-closer filtering inside one atlas tile, with bilinear weights: the
// box slides smoothly instead of stepping from texel to texel. `uv` counts from
// the atlas's top-left corner, as do the tile's corner `lo` and its size.
float ShadowPcf(BgfxSampler2D shadowAtlas, vec2 uv, vec2 lo, float tileSize,
                float invSize, float depth, bool soft) {
  if (u_clipParams.z > 0.5) {
    uv.y = 1.0 - uv.y;
    lo.y = 1.0 - tileSize - lo.y;
  }
  float size = 1.0 / invSize;
  vec2 loTexel = lo * size + 0.5;
  vec2 hiTexel = (lo + tileSize) * size - 0.5;
  vec2 pos = uv * size - 0.5;
  vec2 base = floor(pos);
  vec2 f = pos - base;

  if (!soft) {
    float a = mix(ShadowTap(shadowAtlas, base + vec2(0.5, 0.5), loTexel, hiTexel, invSize, depth),
                  ShadowTap(shadowAtlas, base + vec2(1.5, 0.5), loTexel, hiTexel, invSize, depth), f.x);
    float b = mix(ShadowTap(shadowAtlas, base + vec2(0.5, 1.5), loTexel, hiTexel, invSize, depth),
                  ShadowTap(shadowAtlas, base + vec2(1.5, 1.5), loTexel, hiTexel, invSize, depth), f.x);
    return mix(a, b, f.y);
  }
  float sum = 0.0;
  LOOP for (int y = -1; y <= 2; ++y) {
    LOOP for (int x = -1; x <= 2; ++x) {
      vec2 w = vec2(x == -1 ? 1.0 - f.x : (x == 2 ? f.x : 1.0),
                    y == -1 ? 1.0 - f.y : (y == 2 ? f.y : 1.0));
      sum += w.x * w.y *
             ShadowTap(shadowAtlas, base + vec2(ivec2(x, y)) + 0.5, loTexel,
                       hiTexel, invSize, depth);
    }
  }
  return sum / 9.0;
}

float SampleShadowCascade(BgfxSampler2D shadowAtlas, vec3 worldPos, vec3 N,
                          vec3 L, float viewDepth) {
  float farDist = u_sunDir.w;
  if (farDist <= 0.0 || viewDepth >= farDist) return 1.0;

  float NdotL = clamp(dot(N, L), 0.0, 1.0);
  float sinT = sqrt(1.0 - NdotL * NdotL);
  float tanT = min(sinT / max(NdotL, 0.05), 3.0);
  bool soft = u_shadowParams.z > 0.5;

  // The first cascade that holds the point with room for the filter.
  LOOP for (int c = 0; c < 4; ++c) {
    float texel = u_shadowCascades[c].y;
    vec3 offsetPos = worldPos + N * (u_shadowParams.y * texel * sinT);
    vec4 sc = mul(u_shadowViewProj[c], vec4(offsetPos, 1.0));
    vec3 ndc = sc.xyz / max(sc.w, 1e-6);
    if (max(abs(ndc.x), abs(ndc.y)) > 0.985) continue;

    float depth = (u_clipParams.x > 0.5) ? (ndc.z * 0.5 + 0.5) : ndc.z;
    float unitsToDepth = u_shadowCascades[c].x * ((u_clipParams.x > 0.5) ? 0.5 : 1.0);
    float bias = (u_shadowParams.x + texel * tanT * (soft ? 1.5 : 0.75)) * unitsToDepth;
    depth += (u_clipParams.y > 0.5) ? bias : -bias;

    // Quadrants count from the top-left corner of the atlas.
    vec2 quad = vec2(float(c - 2 * (c / 2)) * 0.5, float(c / 2) * 0.5);
    vec2 uv = quad + vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * 0.5;
    float shadow = ShadowPcf(shadowAtlas, uv, quad, 0.5, u_shadowParams.w, depth, soft);
    // Fade out rather than end on a line where shadows stop.
    return mix(shadow, 1.0, clamp((viewDepth / farDist - 0.9) * 10.0, 0.0, 1.0));
  }
  return 1.0;
}

// ---------------------------------------------------------------------------
// Point & Area Light Shadows (4x4 tiles of perspective maps in one atlas)
// ---------------------------------------------------------------------------
// `tile` is the light's first tile, or negative when it casts no shadow. A
// point light has six, one per cube face.
float SampleLocalShadow(BgfxSampler2D localAtlas, float tile, bool isPoint,
                        vec3 worldPos, vec3 N, vec3 lightPos) {
  if (tile < -0.5) return 1.0;
  vec3 toLight = lightPos - worldPos;
  int t = int(tile + 0.5);
  if (isPoint) {
    vec3 a = abs(toLight);
    if (a.x >= a.y && a.x >= a.z) t += toLight.x < 0.0 ? 0 : 1;
    else if (a.y >= a.z) t += toLight.y < 0.0 ? 2 : 3;
    else t += toLight.z < 0.0 ? 4 : 5;
  }
  vec4 params = u_localShadowParams[t];  // texel size at 1 m, bias, soft
  float dist = length(toLight);
  vec3 L = toLight / max(dist, 1e-4);
  float texel = params.x * dist;
  // Step off the surface by about a filter width, so it does not shadow itself.
  vec3 p = worldPos + N * (texel * 2.0) + L * (params.y + texel);
  vec4 sc = mul(u_localShadowViewProj[t], vec4(p, 1.0));
  if (sc.w <= 1e-4) return 1.0;
  vec3 ndc = sc.xyz / sc.w;
  if (max(abs(ndc.x), abs(ndc.y)) >= 1.0) return 1.0;
  float depth = (u_clipParams.x > 0.5) ? (ndc.z * 0.5 + 0.5) : ndc.z;
  vec2 lo = vec2(float(t - 4 * (t / 4)), float(t / 4)) * 0.25;
  vec2 uv = lo + vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * 0.25;
  return ShadowPcf(localAtlas, uv, lo, 0.25, 1.0 / 2048.0, depth, params.z > 0.5);
}

// ---------------------------------------------------------------------------
// Split-Sum IBL + Hemisphere Fallback + 3D GI Probe Grid
// ---------------------------------------------------------------------------
vec3 RotateY(vec3 v, float angleRad) {
  float c = cos(angleRad);
  float s = sin(angleRad);
  return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
}

// `reflection` replaces the environment's reflected radiance by its alpha (a
// screen-space hit); pass zero to use the environment alone.
vec3 EvaluateIbl(vec3 N, vec3 V, vec3 albedo, float metallic, float roughness,
                 float reflectance, float ao, vec4 reflection,
                 BgfxSamplerCube irrCube, BgfxSamplerCube prefCube,
                 BgfxSampler2D brdfLut) {
  float NdotV = max(dot(N, V), 1e-4);
  vec3 R = reflect(-V, N);
  float dielectricF0 = 0.16 * reflectance * reflectance;
  vec3 F0 = mix(vec3_splat(dielectricF0), albedo, metallic);
  vec3 F = FresnelSchlickRoughness(NdotV, F0, roughness);
  vec3 kD = (vec3_splat(1.0) - F) * (1.0 - metallic);

  vec3 rotN = RotateY(N, u_ambientSky.w);
  vec3 rotR = RotateY(R, u_ambientSky.w);

  vec3 irr = textureCube(irrCube, rotN).rgb * u_sunColor.w;
  // The hemisphere ambient is zero while an environment map is active.
  vec3 hemi = mix(u_ambientGround.rgb, u_ambientSky.rgb, N.y * 0.5 + 0.5);
  irr = max(irr, hemi);

  vec3 prefiltered = textureCubeLod(prefCube, rotR, roughness * IBL_MAX_LOD).rgb * u_sunColor.w;
  prefiltered = mix(prefiltered, reflection.rgb, reflection.a);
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
  return kD * albedo * irr * diffuseAo + prefiltered * single * multi * specularAo;
}

// ---------------------------------------------------------------------------
// Analytical Exponential Height Fog
// ---------------------------------------------------------------------------
// The color fog glows with along `viewDir`: the environment's own light, so it
// melts into the horizon, or the authored color.
vec3 FogColor(vec3 viewDir, BgfxSamplerCube envCube) {
  if (u_fogParams1.w < 0.5) return u_fogColor.rgb;
  return textureCubeLod(envCube, RotateY(viewDir, u_ambientSky.w), 0.8 * IBL_MAX_LOD).rgb *
         u_sunColor.w;
}

vec3 ApplyAnalyticalFog(vec3 color, vec3 worldPos, vec3 camPos, vec3 sunDir,
                        BgfxSamplerCube envCube) {
  if (u_fogParams0.x < 0.5) return color;
  vec3 toFrag = worldPos - camPos;
  float dist = length(toFrag);
  float startDist = max(u_fogParams0.y, 0.0);
  if (dist <= startDist) return color;
  vec3 viewDir = toFrag / max(dist, 1e-4);

  // Density falls off with height; integrate it over the ray past the start.
  float falloff = max(u_fogParams1.x, 0.0);
  float y0 = camPos.y + viewDir.y * startDist - u_fogParams0.w;
  float rise = falloff * viewDir.y * (dist - startDist);
  float along = abs(rise) > 1e-3 ? (1.0 - exp(-rise)) / rise : 1.0;
  float opticalDepth = u_fogParams0.z * (dist - startDist) *
                       exp(-falloff * max(y0, -10.0)) * along;
  float transmittance = exp(-max(opticalDepth, 0.0));

  float sunAlign = max(dot(viewDir, -normalize(sunDir)), 0.0);
  float inScatter = smoothstep(u_fogParams1.y, u_fogParams1.y + max(u_fogParams1.z, 1.0), dist);
  vec3 fogCol = FogColor(viewDir, envCube) +
                u_sunColor.rgb * (0.1 * pow(sunAlign, 8.0) * inScatter);
  return mix(fogCol, color, transmittance);
}

// ---------------------------------------------------------------------------
// Tonemappers & sRGB
// ---------------------------------------------------------------------------
vec3 LinearToSrgb(vec3 c) {
  vec3 lo = c * 12.92;
  vec3 hi = 1.055 * pow(max(c, vec3_splat(0.0)), vec3_splat(1.0 / 2.4)) - 0.055;
  return vec3(
      c.r <= 0.0031308 ? lo.r : hi.r,
      c.g <= 0.0031308 ? lo.g : hi.g,
      c.b <= 0.0031308 ? lo.b : hi.b);
}

// Color grading runs on linear Rec.2020, as the tonemappers expect: wide
// primaries keep bright saturated colors from clipping to the sRGB edge.
vec3 SrgbToRec2020(vec3 v) {
  return vec3(dot(vec3(0.627404, 0.329283, 0.043313), v),
              dot(vec3(0.069097, 0.919540, 0.011362), v),
              dot(vec3(0.016391, 0.088013, 0.895595), v));
}
vec3 Rec2020ToSrgb(vec3 v) {
  return vec3(dot(vec3(1.660490, -0.587641, -0.072850), v),
              dot(vec3(-0.124550, 1.132900, -0.008349), v),
              dot(vec3(-0.018150, -0.100579, 1.118730), v));
}
vec3 Rec2020ToLms(vec3 v) {
  return vec3(dot(vec3(0.426404, 0.497404, 0.051727), v),
              dot(vec3(0.156989, 0.781685, 0.077809), v),
              dot(vec3(0.011535, 0.059646, 1.013805), v));
}
vec3 LmsToRec2020(vec3 v) {
  return vec3(dot(vec3(3.062703, -1.948357, -0.006732), v),
              dot(vec3(-0.615231, 1.678207, -0.097411), v),
              dot(vec3(0.001348, -0.076566, 0.992190), v));
}

// Adapts white toward a warmer (positive) or cooler daylight illuminant.
vec3 WhiteBalance(vec3 c, float temperature) {
  float x = 0.31271 - temperature * (temperature < 0.0 ? 0.0214 : 0.066);
  float y = 2.87 * x - 3.0 * x * x - 0.275;
  vec3 xyz = vec3(x / y, 1.0, (1.0 - x - y) / y);
  vec3 lms = vec3(dot(vec3(0.401288, 0.650173, -0.051461), xyz),
                  dot(vec3(-0.250268, 1.204414, 0.045854), xyz),
                  dot(vec3(-0.002079, 0.048952, 0.953127), xyz));
  return LmsToRec2020(Rec2020ToLms(c) * (vec3(0.975533, 1.016483, 1.084837) / lms));
}

// Contrast about middle gray in log space (Alexa LogC EI 1000).
vec3 LogContrast(vec3 c, float contrast) {
  vec3 v = 0.244161 * log2(5.555556 * max(c, vec3_splat(0.0)) + 0.047996) / log2(10.0) + 0.386036;
  v = v * contrast + 0.4135884 * (1.0 - contrast);
  return (pow(vec3_splat(10.0), (v - 0.386036) / 0.244161) - 0.047996) / 5.555556;
}

vec3 TonemapNeutral(vec3 x) {
  float startCompression = 0.8 - 0.04;
  float desaturation = 0.15;
  float m = min(x.r, min(x.g, x.b));
  float offset = m < 0.08 ? m - 6.25 * m * m : 0.04;
  x -= offset;
  float peak = max(x.r, max(x.g, x.b));
  if (peak < startCompression) return x;
  float d = 1.0 - startCompression;
  float newPeak = 1.0 - d * d / (peak + d - startCompression);
  x *= newPeak / max(peak, 1e-6);
  float g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
  return mix(x, vec3_splat(newPeak), g);
}

// Stephen Hill's fit of the ACES reference rendering and sRGB display
// transforms. Takes and returns linear sRGB.
vec3 TonemapACES(vec3 c) {
  vec3 v = vec3(dot(vec3(0.59719, 0.35458, 0.04823), c),
                dot(vec3(0.07600, 0.90834, 0.01566), c),
                dot(vec3(0.02840, 0.13383, 0.83777), c));
  v = (v * (v + 0.0245786) - 0.000090537) /
      (v * (0.983729 * v + 0.4329510) + 0.238081);
  return vec3(dot(vec3(1.60475, -0.53108, -0.07367), v),
              dot(vec3(-0.10208, 1.10813, -0.00605), v),
              dot(vec3(-0.00327, -0.07276, 1.07602), v));
}

vec3 AgxInset(vec3 v) {
  return vec3(dot(vec3(0.856627, 0.095121, 0.048252), v),
              dot(vec3(0.137319, 0.761242, 0.101439), v),
              dot(vec3(0.111898, 0.076799, 0.811302), v));
}
vec3 AgxOutset(vec3 v) {
  return vec3(dot(vec3(1.127101, -0.110607, -0.016494), v),
              dot(vec3(-0.141330, 1.157824, -0.016494), v),
              dot(vec3(-0.141330, -0.110607, 1.251936), v));
}

// AgX (a polynomial fit of its contrast curve). Takes and returns linear
// Rec.2020.
vec3 TonemapAgX(vec3 val, bool punchy) {
  val = max(AgxInset(max(val, vec3_splat(0.0))), vec3_splat(1e-10));
  vec3 x = clamp((log2(val) + 12.47393) / (4.026069 + 12.47393), 0.0, 1.0);
  vec3 x2 = x * x;
  vec3 x4 = x2 * x2;
  vec3 x6 = x4 * x2;
  x = -17.86 * x6 * x + 78.01 * x6 - 126.7 * x4 * x + 92.06 * x4 -
      28.72 * x2 * x + 4.361 * x2 - 0.1718 * x + 0.002857;
  if (punchy) {
    float luma = dot(x, vec3(0.2126, 0.7152, 0.0722));
    x = pow(max(x, vec3_splat(0.0)), vec3_splat(1.35));
    x = vec3_splat(luma) + 1.4 * (x - luma);
  }
  return pow(max(AgxOutset(x), vec3_splat(0.0)), vec3_splat(2.2));
}

// Maps graded linear Rec.2020 to linear sRGB in [0, 1].
// 0 = none, 1 = neutral, 2 = ACES, 3 = AgX, 4 = AgX punchy, 5 = the ACES with a
// brighter exposure used when post-processing is off.
vec3 ApplyTonemap(vec3 c, int mode) {
  vec3 ldr;
  if (mode == 0) ldr = Rec2020ToSrgb(c);
  else if (mode == 2) ldr = TonemapACES(Rec2020ToSrgb(c));
  else if (mode == 3) ldr = Rec2020ToSrgb(TonemapAgX(c, false));
  else if (mode == 4) ldr = Rec2020ToSrgb(TonemapAgX(c, true));
  else if (mode == 5) ldr = TonemapACES(Rec2020ToSrgb(c) / 0.6);
  else ldr = Rec2020ToSrgb(TonemapNeutral(c));
  return clamp(ldr, 0.0, 1.0);
}

#endif // MERCURY_SHADERS_COMMON_SH
