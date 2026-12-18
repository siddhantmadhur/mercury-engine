#include "common.sh"
#include <bgfx_compute.sh>

// 3D Frustum Clustered Light Culling: 16 x 9 x 24 = 3456 clusters.
// Outputs:
//   s_clusterGrid:    16 x (9 * 24) RGBA16F (x = light count)
//   s_clusterIndices: 256 x 256 R16F, LIGHTS_PER_CLUSTER slots per cluster.
//                     Readers derive the slot offset from the cluster index: it
//                     is too large for a half float to hold exactly.
SAMPLER2D(s_lightData, 0);
IMAGE2D_WO(s_clusterGrid, rgba16f, 1);
IMAGE2D_WO(s_clusterIndices, r16f, 2);

SHARED vec4 s_lightPosRange[256];

NUM_THREADS(16, 9, 1)
void main() {
  int cx = int(gl_GlobalInvocationID.x);
  int cy = int(gl_GlobalInvocationID.y);
  int cz = int(gl_GlobalInvocationID.z);
  int tid = cy * 16 + cx;
  int totalLights = min(int(u_lightCounts.x + 0.5), 256);

  // Cooperatively load light positions & ranges once per Z-slice workgroup
  // (144 threads load up to 256 lights: ~1.8 fetches/thread vs 256/thread).
  for (int li = tid; li < totalLights; li += 144) {
    s_lightPosRange[li] = texelFetch(s_lightData, ivec2(li, 0), 0);
  }
  barrier();

  if (cx >= 16 || cy >= 9 || cz >= 24) return;

  if (totalLights <= 0) {
    imageStore(s_clusterGrid, ivec2(cx, cz * 9 + cy), vec4_splat(0.0));
    return;
  }

  float nearZ = max(u_cameraPos.w, 0.05);
  float farZ = max(u_lightCounts.w, nearZ + 1.0);
  float z0 = nearZ * pow(farZ / nearZ, float(cz) / 24.0);
  float z1 = nearZ * pow(farZ / nearZ, float(cz + 1) / 24.0);

  vec2 uvMin = vec2(float(cx) / 16.0, float(cy) / 9.0);
  vec2 uvMax = vec2(float(cx + 1) / 16.0, float(cy + 1) / 9.0);
  vec2 uvCenter = (uvMin + uvMax) * 0.5;

  // Approximate cluster bounding sphere in world space using center ray & cone
  float nearD = (u_clipParams.y > 0.5) ? 0.0 : 1.0;
  vec3 ray00 = normalize(ReconstructWorldPos(uvMin, nearD, u_invViewProj) - u_cameraPos.xyz);
  vec3 ray11 = normalize(ReconstructWorldPos(uvMax, nearD, u_invViewProj) - u_cameraPos.xyz);
  vec3 rayC  = normalize(ReconstructWorldPos(uvCenter, nearD, u_invViewProj) - u_cameraPos.xyz);

  float zMid = 0.5 * (z0 + z1);
  vec3 clusterCenter = u_cameraPos.xyz + rayC * zMid;
  vec3 pMin = u_cameraPos.xyz + ray00 * z0;
  vec3 pMax = u_cameraPos.xyz + ray11 * z1;
  float clusterRadius = max(length(pMin - clusterCenter), length(pMax - clusterCenter)) + (z1 - z0) * 0.5;

  int clusterFlat = (cz * 9 + cy) * 16 + cx;
  int baseOffset = clusterFlat * LIGHTS_PER_CLUSTER;
  int lightCount = 0;

  for (int i = 0; i < totalLights; ++i) {
    vec4 posRange = s_lightPosRange[i];
    vec3 delta = posRange.xyz - clusterCenter;
    float rSum = posRange.w + clusterRadius;
    if (dot(delta, delta) <= rSum * rSum) {
      int slot = baseOffset + lightCount;
      imageStore(s_clusterIndices, ivec2(slot & 255, slot >> 8),
                 vec4(float(i), 0.0, 0.0, 0.0));
      lightCount++;
      if (lightCount >= LIGHTS_PER_CLUSTER) break;
    }
  }

  imageStore(s_clusterGrid, ivec2(cx, cz * 9 + cy),
             vec4(float(lightCount), 0.0, 0.0, 0.0));
}
