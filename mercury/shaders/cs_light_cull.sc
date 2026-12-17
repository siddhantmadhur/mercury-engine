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

NUM_THREADS(16, 9, 1)
void main() {
  int cx = int(gl_GlobalInvocationID.x);
  int cy = int(gl_GlobalInvocationID.y);
  int cz = int(gl_GlobalInvocationID.z);
  if (cx >= 16 || cy >= 9 || cz >= 24) return;

  float nearZ = max(u_cameraPos.w, 0.05);
  float farZ = max(u_lightCounts.w, nearZ + 1.0);
  float z0 = nearZ * pow(farZ / nearZ, float(cz) / 24.0);
  float z1 = nearZ * pow(farZ / nearZ, float(cz + 1) / 24.0);

  vec2 uvMin = vec2(float(cx) / 16.0, float(cy) / 9.0);
  vec2 uvMax = vec2(float(cx + 1) / 16.0, float(cy + 1) / 9.0);
  vec2 uvCenter = (uvMin + uvMax) * 0.5;

  // Approximate cluster bounding sphere in world space using center ray & cone
  vec3 ray00 = ReconstructWorldPos(uvMin, (u_clipParams.y > 0.5) ? 0.0 : 1.0, u_invViewProj) - u_cameraPos.xyz;
  vec3 ray11 = ReconstructWorldPos(uvMax, (u_clipParams.y > 0.5) ? 0.0 : 1.0, u_invViewProj) - u_cameraPos.xyz;
  vec3 rayC  = ReconstructWorldPos(uvCenter, (u_clipParams.y > 0.5) ? 0.0 : 1.0, u_invViewProj) - u_cameraPos.xyz;
  ray00 = normalize(ray00);
  ray11 = normalize(ray11);
  rayC  = normalize(rayC);

  float zMid = 0.5 * (z0 + z1);
  vec3 clusterCenter = u_cameraPos.xyz + rayC * zMid;
  vec3 pMin = u_cameraPos.xyz + ray00 * z0;
  vec3 pMax = u_cameraPos.xyz + ray11 * z1;
  float clusterRadius = max(length(pMin - clusterCenter), length(pMax - clusterCenter)) + (z1 - z0) * 0.5;

  int clusterFlat = (cz * 9 + cy) * 16 + cx;
  int baseOffset = clusterFlat * LIGHTS_PER_CLUSTER;
  int lightCount = 0;
  int totalLights = min(int(u_lightCounts.x + 0.5), 256);

  for (int i = 0; i < 256; ++i) {
    if (i >= totalLights || lightCount >= LIGHTS_PER_CLUSTER) break;
    vec4 posRange = texelFetch(s_lightData, ivec2(i, 0), 0);
    float dist = length(posRange.xyz - clusterCenter);
    if (dist <= posRange.w + clusterRadius) {
      int slot = baseOffset + lightCount;
      imageStore(s_clusterIndices, ivec2(slot & 255, slot >> 8),
                 vec4(float(i), 0.0, 0.0, 0.0));
      lightCount++;
    }
  }

  imageStore(s_clusterGrid, ivec2(cx, cz * 9 + cy),
             vec4(float(lightCount), 0.0, 0.0, 0.0));
}
