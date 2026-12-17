#include "common.sh"
#include <bgfx_compute.sh>

// Screen-space indirect light and ambient occlusion in one, with a visibility
// bitmask (Therrien et al. 2023). Slices through the hemisphere are cut into 32
// sectors that count the same. Each sample on screen hides the sectors from its
// front to its back, as if it were `thickness` deep, and lights the point with
// its own color through the sectors nothing nearer had hidden.
// u_gtaoParams: x = slices, y = steps per side, z = radius (m), w = frame.
// u_ssgiParams: x = thickness (m), y = strength.
uniform vec4 u_gtaoParams;
uniform vec4 u_ssgiParams;

SAMPLER2D(s_guide,    0);
SAMPLER2D(s_color,    2);  // last frame, with mips
IMAGE2D_WO(s_ssgiOut, rgba16f, 3);

uint CountBits(uint v) {
  v = v - ((v >> 1u) & 0x55555555u);
  v = (v & 0x33333333u) + ((v >> 2u) & 0x33333333u);
  return (((v + (v >> 4u)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24u;
}

uint SectorMask(float lo, float hi) {
  uint first = uint(clamp(lo * 32.0, 0.0, 31.0));
  uint count = uint(clamp(ceil((hi - lo) * 32.0), 0.0, 32.0 - float(first)));
  if (count == 0u) return 0u;
  return (0xFFFFFFFFu >> (32u - count)) << first;
}

NUM_THREADS(8, 8, 1)
void main() {
  ivec2 gid = ivec2(gl_GlobalInvocationID.xy);
  ivec2 outSize = imageSize(s_ssgiOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y) return;
  vec2 uv = (vec2(gid) + 0.5) / vec2(outSize);
  vec4 guide = texelFetch(s_guide, gid, 0);
  if (guide.z <= 0.0) {
    imageStore(s_ssgiOut, gid, vec4(0.0, 0.0, 0.0, 1.0));
    return;
  }
  vec3 P = ViewPosFromDistance(uv, guide.z);
  vec3 V = normalize(-P);
  vec3 worldN = DecodeOctNormal(guide.xy);
  vec3 N = normalize(mul(u_view, vec4(worldN, 0.0)).xyz);
  P += N * (-P.z * 0.0015);

  float radius = max(u_gtaoParams.z, 0.05);
  float thickness = u_ssgiParams.x;
  vec2 projScale = vec2(u_proj[0][0], u_proj[1][1]) * (0.5 / max(-P.z, 1e-3));
  float reach = radius * min(1.0, 0.35 / (radius * projScale.y));

  int slices = int(u_gtaoParams.x + 0.5);
  int steps = int(u_gtaoParams.y + 0.5);
  float noiseSlice = InterleavedNoise(vec2(gid), u_gtaoParams.w);
  float noiseStep = InterleavedNoise(vec2(gid) + vec2(37.0, 17.0), u_gtaoParams.w);

  vec3 light = vec3_splat(0.0);
  float open = 0.0;
  LOOP for (int s = 0; s < slices; ++s) {
    float phi = (float(s) + noiseSlice) * PI / float(slices);
    vec2 omega = vec2(cos(phi), sin(phi));
    vec3 dir = vec3(omega, 0.0);
    vec3 orthoDir = dir - V * dot(dir, V);
    vec3 axis = normalize(cross(orthoDir, V));
    vec3 projN = N - axis * dot(N, axis);
    float cosN = clamp(dot(projN, V) / max(length(projN), 1e-5), 0.0, 1.0);
    float n = (dot(orthoDir, projN) < 0.0 ? -1.0 : 1.0) * acos(cosN);
    vec2 uvDir = vec2(omega.x, -omega.y) * projScale * reach;

    uint hidden = 0u;
    LOOP for (int i = 0; i < steps * 2; ++i) {
      float side = i < steps ? 1.0 : -1.0;
      float t = (float(i < steps ? i : i - steps) + noiseStep) / float(steps);
      vec2 offset = (uvDir * (t * t) + sign(uvDir) / vec2(outSize)) * side;
      vec2 suv = uv + offset;
      if (suv.x < 0.0 || suv.x > 1.0 || suv.y < 0.0 || suv.y > 1.0) break;
      vec4 there = texelFetch(s_guide, ivec2(suv * vec2(outSize)), 0);
      if (there.z <= 0.0) continue;
      vec3 S = ViewPosFromDistance(suv, there.z);
      vec3 delta = S - P;
      float dist = length(delta);
      if (dist > radius) continue;
      vec3 toward = delta / max(dist, 1e-5);
      vec3 toBack = normalize(delta - V * thickness);
      // Angles from the view direction, then from the normal. Equal steps of the
      // sine are equal amounts of cosine-weighted light.
      float a0 = side * acos(clamp(dot(toward, V), -1.0, 1.0)) - n;
      float a1 = side * acos(clamp(dot(toBack, V), -1.0, 1.0)) - n;
      float s0 = sin(clamp(a0, -0.5 * PI, 0.5 * PI)) * 0.5 + 0.5;
      float s1 = sin(clamp(a1, -0.5 * PI, 0.5 * PI)) * 0.5 + 0.5;
      uint mask = SectorMask(min(s0, s1), max(s0, s1));
      uint fresh = mask & ~hidden;
      hidden |= mask;
      if (fresh == 0u) continue;

      vec3 sn = DecodeOctNormal(there.xy);
      sn = mul(u_view, vec4(sn, 0.0)).xyz;
      float facing = smoothstep(-0.05, 0.25, -dot(sn, toward));
      if (facing <= 0.0) continue;
      vec4 was = mul(u_prevViewProj, vec4(mul(u_invView, vec4(S, 1.0)).xyz, 1.0));
      vec2 wasUv = was.xy / max(was.w, 1e-4) * vec2(0.5, -0.5) + 0.5;
      if (wasUv.x < 0.0 || wasUv.x > 1.0 || wasUv.y < 0.0 || wasUv.y > 1.0) continue;
      float lod = clamp(log2(length(offset * vec2(outSize)) / float(steps)) + 1.0, 1.0, 5.0);
      vec3 c = texture2DLod(s_color, ScreenUvFromClip(wasUv), lod).rgb;
      // A lamp's hot spot is a few pixels; let in, it would flicker.
      c *= min(1.0, 8.0 / max(max(c.r, max(c.g, c.b)), 1e-3));
      light += c * (facing * float(CountBits(fresh)) / 32.0);
    }
    open += 1.0 - float(CountBits(hidden)) / 32.0;
  }
  float inv = 1.0 / float(slices);
  imageStore(s_ssgiOut, gid, vec4(light * (inv * u_ssgiParams.y), open * inv));
}
