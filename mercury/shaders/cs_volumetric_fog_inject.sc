#include "indirect.sh"
#include <bgfx_compute.sh>

// Froxel Volumetric Fog Injection (160 x 90 x 64)
SAMPLER2DSHADOW(s_texShadowAtlas, 0);
IMAGE3D_WO(s_froxelOut, rgba16f, 1);
SAMPLERCUBE(s_texIblPrefilter, 2);
SAMPLER2D(s_lightData, 3);
SAMPLER3D(s_texGiGrid, 4);
SAMPLER2DSHADOW(s_texLocalShadow, 5);
SAMPLER3D(s_froxelIn, 6);  // last frame's

// x = how much of last frame's fog to keep.
uniform vec4 u_gtaoParams;
uniform vec4 u_fogCamera;  // where the camera was last frame

NUM_THREADS(8, 8, 1)
void main() {
  ivec3 gid = ivec3(gl_GlobalInvocationID.xyz);
  ivec3 volSize = imageSize(s_froxelOut);
  if (gid.x >= volSize.x || gid.y >= volSize.y || gid.z >= volSize.z) return;

  // A different spot of every cell each frame, the same spot in all of them, and
  // the average of many frames: smooth fog from few samples.
  vec3 jitter = fract(u_taaParams.w * vec3(0.7548777, 0.5698403, 0.6180340) + 0.5);
  vec2 uv = (vec2(gid.xy) + jitter.xy) / vec2(volSize.xy);
  float sliceDist = FogDistance(float(gid.z) + jitter.z);

  vec3 farWorld = ReconstructWorldPos(uv, (u_clipParams.y > 0.5) ? 0.0 : 1.0, u_invViewProj);
  vec3 viewRay = normalize(farWorld - u_cameraPos.xyz);
  vec3 worldPos = u_cameraPos.xyz + viewRay * sliceDist;

  float startDist = max(u_fogParams0.y, 0.0);
  if (sliceDist < startDist) {
    imageStore(s_froxelOut, gid, vec4(0.0, 0.0, 0.0, 0.0));
    return;
  }

  float height = max(worldPos.y - u_fogParams0.w, -10.0);
  float density = u_fogParams0.z * exp(-height * max(u_fogParams1.x, 0.0));

  // Forward-scattering haze: shafts glow toward the light (Henyey-Greenstein).
  vec3 Lsun = normalize(-u_sunDir.xyz);
  float sunVis = SampleShadowCascade(s_texShadowAtlas, worldPos, Lsun, Lsun, sliceDist);
  float g = 0.45;
  float cosTheta = dot(viewRay, Lsun);
  float phase = (1.0 - g * g) /
                (4.0 * PI * pow(max(1.0 + g * g - 2.0 * g * cosTheta, 0.05), 1.5));
  // Around it, the fog scatters the sky, or inside a building what light there is.
  vec3 around = FogColor(viewRay, s_texIblPrefilter);
  GiSample up = SampleGiVolume(s_texGiGrid, worldPos, vec3(0.0, 1.0, 0.0));
  GiSample side = SampleGiVolume(s_texGiGrid, worldPos, viewRay);
  around = mix(around, (up.irradiance + side.irradiance) * (0.5 * u_giParams.x), up.weight);
  vec3 light = around + u_sunColor.rgb * (sunVis * phase);

  int lights = min(int(u_lightCounts.x + 0.5), 16);
  for (int i = 0; i < lights; ++i) {
    vec4 posRange = texelFetch(s_lightData, ivec2(i, 0), 0);
    vec3 toLight = posRange.xyz - worldPos;
    float distSq = dot(toLight, toLight);
    float f = distSq / max(posRange.w * posRange.w, 1e-4);
    float window = clamp(1.0 - f * f, 0.0, 1.0);
    vec4 colorTile = texelFetch(s_lightData, ivec2(i, 1), 0);
    if (window <= 0.0) continue;
    vec4 shadow = texelFetch(s_lightData, ivec2(i, 2), 0);
    shadow.z = 0.0;  // one tap will do
    float lit = SamplePointShadow(s_texLocalShadow, colorTile.w, worldPos,
                                  normalize(toLight), posRange, shadow);
    light += colorTile.rgb * (lit * window * window / (max(distSq, 0.04) * 4.0 * PI));
  }
  vec4 fog = vec4(light * density, density);

  if (u_gtaoParams.x > 0.0) {
    // Where the middle of this cell was last frame.
    vec2 mid = (vec2(gid.xy) + 0.5) / vec2(volSize.xy);
    vec3 midFar = ReconstructWorldPos(mid, (u_clipParams.y > 0.5) ? 0.0 : 1.0, u_invViewProj);
    vec3 center = u_cameraPos.xyz +
                  normalize(midFar - u_cameraPos.xyz) * FogDistance(float(gid.z) + 0.5);
    vec4 was = mul(u_prevViewProj, vec4(center, 1.0));
    vec3 wasUv = vec3(was.xy / max(was.w, 1e-4) * vec2(0.5, -0.5) + 0.5,
                      FogSlice(length(center - u_fogCamera.xyz)) / FOG_SLICES);
    if (was.w > 0.0 && all(greaterThan(wasUv, vec3_splat(0.0))) &&
        all(lessThan(wasUv, vec3_splat(1.0)))) {
      fog = mix(fog, texture3DLod(s_froxelIn, wasUv, 0.0), u_gtaoParams.x);
    }
  }
  imageStore(s_froxelOut, gid, fog);
}
