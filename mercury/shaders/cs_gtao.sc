#include "common.sh"
#include <bgfx_compute.sh>

// Ground-truth ambient occlusion: on a few slices through the hemisphere, find
// how high the surroundings rise on either side of the view ray and integrate
// the cosine-weighted light that still gets through (Jimenez et al. 2016).
// u_gtaoParams: x = slices, y = steps per side, z = G-buffer normals bound,
// w = frame index for temporal noise (0 without TAA).
uniform vec4 u_gtaoParams;

SAMPLER2D(s_depth,    0);
SAMPLER2D(s_gbuffer1, 1);
IMAGE2D_WO(s_gtaoOut, r16f, 2);

vec3 ViewPosAt(vec2 topUv) {
  float d = texture2DLod(s_depth, ScreenUvFromClip(topUv), 0.0).r;
  return ViewPosFromDepth(topUv, d);
}

// The normal from depth alone: differences toward the nearer neighbor on each
// axis, so edges keep their own side's slope.
vec3 NormalFromDepth(vec2 uv, vec3 P, vec2 texel) {
  vec3 l = P - ViewPosAt(uv - vec2(texel.x, 0.0));
  vec3 r = ViewPosAt(uv + vec2(texel.x, 0.0)) - P;
  vec3 t = P - ViewPosAt(uv - vec2(0.0, texel.y));
  vec3 b = ViewPosAt(uv + vec2(0.0, texel.y)) - P;
  vec3 dx = abs(l.z) < abs(r.z) ? l : r;
  vec3 dy = abs(t.z) < abs(b.z) ? t : b;
  return normalize(cross(dy, dx));
}

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
  ivec2 outSize = imageSize(s_gtaoOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y) return;

  vec2 uv = (vec2(gid) + 0.5) / vec2(outSize);
  float hwDepth = texture2DLod(s_depth, ScreenUvFromClip(uv), 0.0).r;
  if (IsSkyDepth(hwDepth)) {
    imageStore(s_gtaoOut, gid, vec4(1.0, 0.0, 0.0, 0.0));
    return;
  }

  vec3 P = ViewPosFromDepth(uv, hwDepth);
  vec3 V = normalize(-P);
  vec3 N;
  if (u_gtaoParams.z > 0.5) {
    vec3 worldN = DecodeOctNormal(texture2DLod(s_gbuffer1, ScreenUvFromClip(uv), 0.0).rg);
    N = normalize(mul(u_view, vec4(worldN, 0.0)).xyz);
  } else {
    N = NormalFromDepth(uv, P, u_screenParams.zw);
  }
  // Lift off the surface so that depth precision does not read as occlusion.
  P += N * (-P.z * 0.0015);

  float radius = max(u_aoParams.y, 0.05);
  vec2 projScale = vec2(u_proj[0][0], u_proj[1][1]) * (0.5 / max(-P.z, 1e-3));
  float screenRadius = radius * projScale.y;
  float pixelRadius = screenRadius * float(outSize.y);
  if (pixelRadius < 1.0) {
    imageStore(s_gtaoOut, gid, vec4(1.0, 0.0, 0.0, 0.0));
    return;
  }
  // Keep the cache happy when a surface fills the screen.
  float reach = radius * min(1.0, 0.25 / screenRadius);

  int slices = int(u_gtaoParams.x + 0.5);
  int steps = int(u_gtaoParams.y + 0.5);
  float noiseSlice = InterleavedNoise(vec2(gid), u_gtaoParams.w);
  float noiseStep = InterleavedNoise(vec2(gid) + vec2(37.0, 17.0), u_gtaoParams.w);

  float visibility = 0.0;
  LOOP for (int s = 0; s < slices; ++s) {
    float phi = (float(s) + noiseSlice) * PI / float(slices);
    vec2 omega = vec2(cos(phi), sin(phi));
    vec3 dir = vec3(omega, 0.0);
    vec3 orthoDir = dir - V * dot(dir, V);
    vec3 axis = normalize(cross(orthoDir, V));
    vec3 projN = N - axis * dot(N, axis);
    float projLen = max(length(projN), 1e-5);
    float cosN = clamp(dot(projN, V) / projLen, 0.0, 1.0);
    float n = (dot(orthoDir, projN) < 0.0 ? -1.0 : 1.0) * acos(cosN);

    float low0 = cos(n + 0.5 * PI);
    float low1 = cos(n - 0.5 * PI);
    float h0 = low0;
    float h1 = low1;
    vec2 uvDir = vec2(omega.x, -omega.y) * projScale * reach;
    LOOP for (int i = 0; i < steps; ++i) {
      float t = (float(i) + noiseStep) / float(steps);
      vec2 offset = uvDir * (t * t) + sign(uvDir) / vec2(outSize);
      vec3 d0 = ViewPosAt(uv + offset) - P;
      vec3 d1 = ViewPosAt(uv - offset) - P;
      float l0 = length(d0);
      float l1 = length(d1);
      // Occluders fade out toward the radius rather than popping.
      float w0 = clamp((radius - l0) / (0.6 * radius), 0.0, 1.0);
      float w1 = clamp((radius - l1) / (0.6 * radius), 0.0, 1.0);
      h0 = max(h0, mix(low0, dot(d0, V) / max(l0, 1e-5), w0));
      h1 = max(h1, mix(low1, dot(d1, V) / max(l1, 1e-5), w1));
    }
    float a0 = -acos(clamp(h1, -1.0, 1.0));
    float a1 = acos(clamp(h0, -1.0, 1.0));
    float sinN = sin(n);
    float arc0 = (cosN + 2.0 * a0 * sinN - cos(2.0 * a0 - n)) * 0.25;
    float arc1 = (cosN + 2.0 * a1 * sinN - cos(2.0 * a1 - n)) * 0.25;
    visibility += projLen * (arc0 + arc1);
  }
  visibility = clamp(visibility / float(slices), 0.0, 1.0);
  imageStore(s_gtaoOut, gid, vec4(visibility, 0.0, 0.0, 0.0));
}
