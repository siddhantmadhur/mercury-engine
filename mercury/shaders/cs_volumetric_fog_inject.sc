#include "common.sh"
#include <bgfx_compute.sh>

// Froxel Volumetric Fog Injection (160 x 90 x 64)
SAMPLER2DSHADOW(s_texShadowAtlas, 0);
IMAGE3D_WO(s_froxelOut, rgba16f, 1);
SAMPLERCUBE(s_texIblPrefilter, 2);
SAMPLER2D(s_lightData, 3);

NUM_THREADS(8, 8, 1)
void main() {
  ivec3 gid = ivec3(gl_GlobalInvocationID.xyz);
  ivec3 volSize = imageSize(s_froxelOut);
  if (gid.x >= volSize.x || gid.y >= volSize.y || gid.z >= volSize.z) return;

  vec2 uv = (vec2(gid.xy) + 0.5) / vec2(volSize.xy);
  float nearZ = max(u_cameraPos.w, 0.05);
  float farZ = max(u_clipParams.w, nearZ + 1.0);
  // Jitter along the ray hides the slices; TAA averages it out.
  float zNorm = (float(gid.z) + InterleavedNoise(vec2(gid.xy), u_taaParams.w)) / float(volSize.z);
  float sliceDist = nearZ * pow(farZ / nearZ, zNorm);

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
  float g = 0.55;
  float cosTheta = dot(viewRay, Lsun);
  float phase = (1.0 - g * g) /
                (4.0 * PI * pow(max(1.0 + g * g - 2.0 * g * cosTheta, 0.05), 1.5));
  vec3 light = FogColor(viewRay, s_texIblPrefilter) + u_sunColor.rgb * (sunVis * phase);

  int lights = min(int(u_lightCounts.x + 0.5), 16);
  for (int i = 0; i < lights; ++i) {
    vec4 posRange = texelFetch(s_lightData, ivec2(i, 0), 0);
    vec3 toLight = posRange.xyz - worldPos;
    float distSq = dot(toLight, toLight);
    float f = distSq / max(posRange.w * posRange.w, 1e-4);
    float window = clamp(1.0 - f * f, 0.0, 1.0);
    light += texelFetch(s_lightData, ivec2(i, 1), 0).rgb *
             (window * window / (max(distSq, 0.04) * 4.0 * PI));
  }
  imageStore(s_froxelOut, gid, vec4(light * density, density));
}
