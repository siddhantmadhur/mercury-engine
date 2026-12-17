#include "common.sh"
#include <bgfx_compute.sh>

// GPU Frustum + Hi-Z Occlusion Culling compute shader.
// Input buffer (vec4 per item, 4 vec4s = 64 bytes per cull entry):
//   [i*4 + 0]: aabbMin.xyz, indexCount (as float)
//   [i*4 + 1]: aabbMax.xyz, startIndex (as float)
//   [i*4 + 2]: drawCountAndFlags (x = item count, y = startVertex, z = startInstance, w = hizMipCount)
//   [i*4 + 3]: frustum planes packed? Passed via u_cullPlanes[6].
uniform vec4 u_cullPlanes[6];
uniform vec4 u_cullConfig; // x = itemCount, y = hizWidth, z = hizHeight, w = hizEnabled

BUFFER_RO(b_cullItems, vec4, 0);
SAMPLER2D(s_hizPyramid, 1);
BUFFER_RW(b_indirectDraws, uvec4, 2);

bool TestFrustum(vec3 bmin, vec3 bmax) {
  UNROLL for (int p = 0; p < 6; ++p) {
    vec4 plane = u_cullPlanes[p];
    vec3 pv = vec3(
        plane.x >= 0.0 ? bmax.x : bmin.x,
        plane.y >= 0.0 ? bmax.y : bmin.y,
        plane.z >= 0.0 ? bmax.z : bmin.z);
    if (dot(plane.xyz, pv) + plane.w < 0.0) {
      return false;
    }
  }
  return true;
}

NUM_THREADS(64, 1, 1)
void main() {
  uint idx = gl_GlobalInvocationID.x;
  uint count = uint(u_cullConfig.x + 0.5);
  if (idx >= count) return;

  vec4 r0 = b_cullItems[idx * 4u + 0u];
  vec4 r1 = b_cullItems[idx * 4u + 1u];
  vec4 r2 = b_cullItems[idx * 4u + 2u];

  vec3 bmin = r0.xyz;
  vec3 bmax = r1.xyz;
  uint numIndices = uint(r0.w + 0.5);
  uint startIndex = uint(r1.w + 0.5);
  uint numInstances = uint(r2.x + 0.5);
  uint startVertex = uint(r2.y + 0.5);
  uint startInstance = uint(r2.z + 0.5);

  bool visible = TestFrustum(bmin, bmax);

  if (visible && u_cullConfig.w > 0.5) {
    // Project 8 AABB corners to NDC and test conservative depth against Hi-Z mip.
    vec2 minUv = vec2(1.0, 1.0);
    vec2 maxUv = vec2(0.0, 0.0);
    float nearestDepth = (u_clipParams.y > 0.5) ? 0.0 : 1.0;
    bool behindCamera = false;

    for (int c = 0; c < 8; ++c) {
      vec3 corner = vec3(
          (c & 1) != 0 ? bmax.x : bmin.x,
          (c & 2) != 0 ? bmax.y : bmin.y,
          (c & 4) != 0 ? bmax.z : bmin.z);
      vec4 cp = mul(u_viewProj, vec4(corner, 1.0));
      if (cp.w <= 0.05) {
        behindCamera = true;
        break;
      }
      vec3 ndc = cp.xyz / cp.w;
      vec2 uv = ndc.xy * 0.5 + 0.5;
      if (u_clipParams.z < 0.5) uv.y = 1.0 - uv.y;
      minUv = min(minUv, uv);
      maxUv = max(maxUv, uv);
      float d = (u_clipParams.x > 0.5) ? (ndc.z * 0.5 + 0.5) : ndc.z;
      nearestDepth = (u_clipParams.y > 0.5) ? max(nearestDepth, d)
                                            : min(nearestDepth, d);
    }

    if (!behindCamera) {
      minUv = clamp(minUv, vec2_splat(0.0), vec2_splat(1.0));
      maxUv = clamp(maxUv, vec2_splat(0.0), vec2_splat(1.0));
      // Hidden only if every Hi-Z texel the box can touch is nearer than it.
      // Boxes too big for the coarsest mip to cover cheaply are just drawn.
      vec2 lo = minUv * u_screenParams.xy;
      vec2 hi = maxUv * u_screenParams.xy;
      int mip = int(r2.w + 0.5) - 1;
      float texel = exp2(float(mip + 1));
      ivec2 mipSize = max(ivec2(u_cullConfig.yz / exp2(float(mip))), ivec2(1, 1));
      ivec2 t0 = min(ivec2(lo / texel), mipSize - 1);
      ivec2 t1 = min(ivec2(hi / texel), mipSize - 1);
      if (max(t1.x - t0.x, t1.y - t0.y) < 12) {
        // The box of a flat wall lies on the wall's own depth, where rounding
        // alone could hide it: a thing has to be clearly behind to be hidden.
        float clearDepth = (u_clipParams.y > 0.5) ? nearestDepth * 1.001
                                                  : nearestDepth - 0.0001;
        bool covered = true;
        for (int y = t0.y; y <= t1.y && covered; ++y) {
          for (int x = t0.x; x <= t1.x && covered; ++x) {
            float hizD = texelFetch(s_hizPyramid, ivec2(x, y), mip).r;
            covered = (u_clipParams.y > 0.5) ? (clearDepth < hizD)
                                             : (clearDepth > hizD);
          }
        }
        if (covered) visible = false;
      }
    }
  }

  uint outInstances = visible ? numInstances : 0u;
  drawIndexedIndirect(b_indirectDraws, idx, numIndices, outInstances,
                      startIndex, startVertex, startInstance);
}
