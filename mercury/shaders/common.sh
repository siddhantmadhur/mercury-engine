// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * common.sh
 *
 * Shared BGFX shader utilities: PBR Cook-Torrance GGX, Octahedral normals,
 * Reverse-Z / GL depth reconstruction, 4-cascade CSM shadows, point & area
 * lights, height fog, and tonemappers. Indirect light is in indirect.sh.
 */
#ifndef MERCURY_SHADERS_COMMON_SH
#define MERCURY_SHADERS_COMMON_SH

#include <bgfx_shader.sh>

#if BGFX_SHADER_LANGUAGE_GLSL
#define BgfxSampler2D sampler2D
#define BgfxSamplerCube samplerCube
#define BgfxSampler2DShadow sampler2DShadow
#define atan2(_y, _x) atan(_y, _x)
#if BGFX_SHADER_TYPE_COMPUTE
// shaderc's desktop GLSL has this for the other stages only.
#define shadow2D(_sampler, _coord) textureLod(_sampler, _coord, 0.0)
#endif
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
uniform mat4 u_localShadowViewProj[8];  // area lights
uniform vec4 u_localShadowParams[8];    // area lights: x = world texel size at 1 m, y = bias, z = soft (0/1)
uniform vec4 u_localShadowAtlas;        // x = tiles in a row, y = 1 / atlas size, z = tangent of half the view of a point light's face, w = size of a tile in the atlas (0 to 1)
uniform vec4 u_cameraPos;            // xyz = world pos, w = near_clip
uniform vec4 u_clipParams;           // x = homogeneousDepth (1 GL, 0 D3D/Mtl/Vk), y = reverseZ (1/0), z = originBottomLeft (1/0), w = far_clip
uniform vec4 u_sunDir;               // xyz = dir (light travel), w = shadow distance (0 = no shadows)
uniform vec4 u_sunShape;             // x = tangent of the sun's angular radius
uniform vec4 u_sunColor;             // rgb = linear color*intensity, w = env_hdr_scale
uniform vec4 u_ambientSky;           // rgb = linear sky ambient, w = skybox_rotation_rad
uniform vec4 u_ambientGround;        // rgb = linear ground ambient, w = unused
uniform vec4 u_fogParams0;           // x = enabled, y = distance, z = density, w = height
uniform vec4 u_fogParams1;           // x = height_falloff, y = in_scattering_start, z = in_scattering_size, w = color_from_ibl
uniform vec4 u_fogLimits;            // x = most the fog may hide (0 to 1)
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
uniform vec4 u_matLayer;             // x = LAYER_*, yzw = its values (layers.sh)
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
uniform vec4 u_pointLightShadow[MAX_UBO_POINT_LIGHTS];   // x = radius, y = shadow bias, z = soft (0/1)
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

// View position of a screen point from its distance along the view.
vec3 ViewPosFromDistance(vec2 topDownUv, float distance) {
  vec2 ndc = vec2(topDownUv.x * 2.0 - 1.0, 1.0 - topDownUv.y * 2.0);
  return vec3((ndc + vec2(u_proj[2][0], u_proj[2][1])) / vec2(u_proj[0][0], u_proj[1][1]) * distance,
              -distance);
}

// Noise that looks random but averages out over any small block of pixels
// (Jimenez 2014), and over frames when `frame` advances.
float InterleavedNoise(vec2 pixel, float frame) {
  // Golden ratio steps from frame to frame, so that a pixel's values spread
  // evenly over any few frames and average out.
  return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))) +
               0.6180340 * frame);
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

// A glowing ball. `radius` is its size: highlights take its shape, and near it
// the light levels off instead of growing without end.
vec3 EvaluatePointLight(vec3 worldPos, vec3 N, vec3 V, vec3 albedo,
                        float metallic, float roughness, float reflectance,
                        vec4 posRange, vec4 colorRadius, float radius) {
  vec3 toLight = posRange.xyz - worldPos;
  float distSq = dot(toLight, toLight);
  float range = max(posRange.w, 0.01);
  float rangeSq = range * range;
  if (distSq >= rangeSq) return vec3_splat(0.0);
  // Inverse-square falloff, windowed to reach zero at the light's range.
  float factor = distSq / rangeSq;
  float atten = clamp(1.0 - factor * factor, 0.0, 1.0);
  atten = (atten * atten) / max(distSq, max(radius * radius, 1e-4));

  float dist = sqrt(max(distSq, 1e-6));
  vec3 L = toLight / dist;
  float NdotL = dot(N, L);
  if (NdotL <= 0.0) return vec3_splat(0.0);
  float NdotV = max(dot(N, V), 1e-4);

  // For the highlight, the point of the ball nearest the mirror ray stands for
  // it, and the lobe is widened by its apparent size (Karis 2013).
  vec3 R = reflect(-V, N);
  vec3 toRay = R * dot(toLight, R) - toLight;
  vec3 spot = toLight + toRay * clamp(radius / max(length(toRay), 1e-4), 0.0, 1.0);
  vec3 Ls = normalize(spot);
  vec3 H = normalize(V + Ls);
  float a = roughness * roughness;
  float wide = clamp(a + radius / (2.0 * dist), 0.0, 1.0);
  float norm = (a / wide) * (a / wide);
  float specNdotL = max(dot(N, Ls), 0.0);
  vec3 F0 = mix(vec3_splat(0.16 * reflectance * reflectance), albedo, metallic);
  vec3 F = FresnelSchlick(max(dot(H, V), 0.0), F0);
  vec3 specular = F * (DistributionGGX(max(dot(N, H), 0.0), roughness) * norm *
                       VisibilitySmithGGX(NdotV, specNdotL, roughness) * specNdotL);
  vec3 diffuse = (vec3_splat(1.0) - F) * (1.0 - metallic) * albedo * INV_PI * NdotL;
  return min((diffuse + specular) * colorRadius.rgb * atten, vec3_splat(32000.0));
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
// Percentage-closer filtering inside one atlas tile. `uv` counts from the
// atlas's top-left corner, as do the tile's corner `lo` and its size. The
// sampler compares and blends four texels per fetch, so a soft edge, a box three
// texels wide that slides smoothly, takes four fetches for its sixteen texels.
float ShadowPcf(BgfxSampler2DShadow shadowAtlas, vec2 uv, vec2 lo, float tileSize,
                float invSize, float depth, bool soft) {
  if (u_clipParams.z > 0.5) {
    uv.y = 1.0 - uv.y;
    lo.y = 1.0 - tileSize - lo.y;
  }
  vec2 loUv = lo + 0.5 * invSize;
  vec2 hiUv = lo + tileSize - 0.5 * invSize;
  depth = clamp(depth, 0.0, 1.0);
  if (!soft) {
    return shadow2D(shadowAtlas, vec3(clamp(uv, loUv, hiUv), depth));
  }
  vec2 pos = uv / invSize - 0.5;
  vec2 base = floor(pos);
  vec2 f = pos - base;
  // Texel weights along an axis are 1-f, 1, 1, f: one fetch for each pair.
  vec2 w0 = 2.0 - f;
  vec2 w1 = 1.0 + f;
  vec2 p0 = clamp((base - 0.5 + 1.0 / w0) * invSize, loUv, hiUv);
  vec2 p1 = clamp((base + 1.5 + f / w1) * invSize, loUv, hiUv);
  float sum = shadow2D(shadowAtlas, vec3(p0, depth)) * w0.x * w0.y +
              shadow2D(shadowAtlas, vec3(p1.x, p0.y, depth)) * w1.x * w0.y +
              shadow2D(shadowAtlas, vec3(p0.x, p1.y, depth)) * w0.x * w1.y +
              shadow2D(shadowAtlas, vec3(p1, depth)) * w1.x * w1.y;
  return sum / 9.0;
}

float SampleShadowCascade(BgfxSampler2DShadow shadowAtlas, vec3 worldPos, vec3 N,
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
// Point & Area Light Shadows (a grid of perspective maps in one atlas)
// ---------------------------------------------------------------------------
#define LOCAL_SHADOW_NEAR 0.05

vec2 LocalTileCorner(float tile) {
  float row = floor(tile / u_localShadowAtlas.x);
  return vec2(tile - row * u_localShadowAtlas.x, row) * u_localShadowAtlas.w;
}

// Where a point light's maps show the direction `v` (from the light): xy = atlas
// position, z = depth to compare, w = distance along the face's axis. The light
// has six tiles from `tile` on, in cubemap order; `lo` gets the tile's corner.
vec4 PointShadowCoord(float tile, vec3 v, float range, out vec2 lo) {
  vec3 a = abs(v);
  float z;
  float face;
  vec2 st;
  if (a.x >= a.y && a.x >= a.z) {
    z = a.x;
    face = v.x > 0.0 ? 0.0 : 1.0;
    st = vec2(v.x > 0.0 ? v.z : -v.z, v.y);
  } else if (a.y >= a.z) {
    z = a.y;
    face = v.y > 0.0 ? 2.0 : 3.0;
    st = vec2(v.y > 0.0 ? v.x : -v.x, v.z);
  } else {
    z = a.z;
    face = v.z > 0.0 ? 4.0 : 5.0;
    st = vec2(v.z > 0.0 ? -v.x : v.x, v.y);
  }
  lo = LocalTileCorner(tile + face);
  z = max(z, LOCAL_SHADOW_NEAR);
  vec2 ndc = st / (z * u_localShadowAtlas.z);
  float f = max(range, 0.1);
  float depth = (f - f * LOCAL_SHADOW_NEAR / z) / (f - LOCAL_SHADOW_NEAR);
  if (u_clipParams.y > 0.5) depth = 1.0 - depth;
  return vec4(lo + vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * u_localShadowAtlas.w, depth, z);
}

// World size of a shadow map texel one meter from a point light.
float PointShadowTexel() {
  return 2.0 * u_localShadowAtlas.z * u_localShadowAtlas.y / u_localShadowAtlas.w;
}

// `tile` is the light's first tile, or negative when it casts no shadow.
// `shadow`: y = bias, z = soft edges.
float SamplePointShadow(BgfxSampler2DShadow localAtlas, float tile, vec3 worldPos, vec3 N,
                        vec4 posRange, vec4 shadow) {
  if (tile < -0.5) return 1.0;
  vec3 toLight = posRange.xyz - worldPos;
  float dist = length(toLight);
  vec3 L = toLight / max(dist, 1e-4);
  float texel = PointShadowTexel() * dist;
  // Step off the surface by about a filter width, so it does not shadow itself.
  vec3 p = worldPos + N * (texel * 2.0) + L * (shadow.y + texel);
  vec2 lo;
  vec4 c = PointShadowCoord(tile, p - posRange.xyz, posRange.w, lo);
  return ShadowPcf(localAtlas, c.xy, lo, u_localShadowAtlas.w, u_localShadowAtlas.y, c.z,
                   shadow.z > 0.5);
}

float SampleAreaShadow(BgfxSampler2DShadow localAtlas, float tile, vec3 worldPos, vec3 N,
                       vec3 lightPos) {
  if (tile < -0.5) return 1.0;
  int t = int(tile + 0.5);
  vec3 toLight = lightPos - worldPos;
  vec4 params = u_localShadowParams[t];
  float dist = length(toLight);
  float texel = params.x * dist;
  vec3 p = worldPos + N * (texel * 2.0) + toLight / max(dist, 1e-4) * (params.y + texel);
  vec4 sc = mul(u_localShadowViewProj[t], vec4(p, 1.0));
  if (sc.w <= 1e-4) return 1.0;
  vec3 ndc = sc.xyz / sc.w;
  if (max(abs(ndc.x), abs(ndc.y)) >= 1.0) return 1.0;
  float depth = (u_clipParams.x > 0.5) ? (ndc.z * 0.5 + 0.5) : ndc.z;
  vec2 lo = LocalTileCorner(tile);
  vec2 uv = lo + vec2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5) * u_localShadowAtlas.w;
  return ShadowPcf(localAtlas, uv, lo, u_localShadowAtlas.w, u_localShadowAtlas.y, depth,
                   params.z > 0.5);
}

// ---------------------------------------------------------------------------
// Helpers for environment maps (indirect.sh does the lighting)
// ---------------------------------------------------------------------------
vec3 RotateY(vec3 v, float angleRad) {
  float c = cos(angleRad);
  float s = sin(angleRad);
  return vec3(c * v.x + s * v.z, v.y, -s * v.x + c * v.z);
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

// The fog volume: 160 x 90 x 64 cells that reach this far, thin slices near the
// camera and thick ones far away.
#define FOG_SLICES 64.0
float FogNear() { return max(u_cameraPos.w, 0.05); }
float FogFar() { return clamp(u_clipParams.w, FogNear() + 1.0, 250.0); }
float FogDistance(float slice) {
  return FogNear() * pow(FogFar() / FogNear(), slice / FOG_SLICES);
}
float FogSlice(float dist) {
  return log(max(dist, FogNear()) / FogNear()) / log(FogFar() / FogNear()) * FOG_SLICES;
}
// Coordinate in the accumulated volume, whose cells hold the fog up to their far
// side.
vec3 FogVolumeUv(vec2 topDownUv, float dist) {
  return vec3(topDownUv, clamp((FogSlice(dist) - 0.5) / FOG_SLICES, 0.0, 1.0));
}

// Keeps fog (rgb = light it adds, a = what gets through) from hiding a view
// altogether.
vec4 LimitFog(vec4 fog) {
  float least = 1.0 - u_fogLimits.x;
  if (fog.a >= least) return fog;
  return vec4(fog.rgb * ((1.0 - least) / max(1.0 - fog.a, 1e-4)), least);
}

// The fog between the camera and a point: rgb = light it adds, a = share of the
// point's own light that gets through.
vec4 AnalyticalFog(vec3 worldPos, vec3 camPos, vec3 sunDir, BgfxSamplerCube envCube) {
  if (u_fogParams0.x < 0.5) return vec4(0.0, 0.0, 0.0, 1.0);
  vec3 toFrag = worldPos - camPos;
  float dist = length(toFrag);
  float startDist = max(u_fogParams0.y, 0.0);
  if (dist <= startDist) return vec4(0.0, 0.0, 0.0, 1.0);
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
  return LimitFog(vec4(fogCol * (1.0 - transmittance), transmittance));
}

vec3 ApplyAnalyticalFog(vec3 color, vec3 worldPos, vec3 camPos, vec3 sunDir,
                        BgfxSamplerCube envCube) {
  vec4 fog = AnalyticalFog(worldPos, camPos, sunDir, envCube);
  return color * fog.a + fog.rgb;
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
