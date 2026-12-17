$input v_texcoord0

#include "common.sh"

// Screen-space reflections: march the mirror ray across the depth buffer in
// even screen steps, refine the crossing, and read last frame's color there,
// blurred as much as the surface's roughness spreads the reflection.
SAMPLER2D(s_color,    0);
SAMPLER2D(s_depth,    1);
SAMPLER2D(s_gbuffer1, 2);

float SceneDepth(vec2 topUv) {
  return -ViewPosFromDepth(topUv, texture2DLod(s_depth, ScreenUvFromClip(topUv), 0.0).r).z;
}

void main() {
  gl_FragColor = vec4(0.0, 0.0, 0.0, 0.0);
  vec2 uv0 = (u_clipParams.z > 0.5) ? vec2(v_texcoord0.x, 1.0 - v_texcoord0.y) : v_texcoord0;
  float hwDepth = texture2DLod(s_depth, v_texcoord0, 0.0).r;
  vec4 gb1 = texture2DLod(s_gbuffer1, v_texcoord0, 0.0);
  float roughness = gb1.b;
  float roughFade = 1.0 - smoothstep(0.35, 0.7, roughness);
  if (IsSkyDepth(hwDepth) || roughFade <= 0.0) return;

  vec3 P = ViewPosFromDepth(uv0, hwDepth);
  vec3 N = normalize(mul(u_view, vec4(DecodeOctNormal(gb1.rg), 0.0)).xyz);
  vec3 V = normalize(-P);
  vec3 R = reflect(-V, N);
  P += N * (-P.z * 0.002);

  float maxDist = max(u_aoParams.w, 0.5);
  float nearZ = max(u_cameraPos.w, 0.05);
  if (P.z + R.z * maxDist > -nearZ) maxDist = (-nearZ - P.z) / R.z * 0.98;
  vec3 E = P + R * maxDist;

  vec4 c0 = mul(u_proj, vec4(P, 1.0));
  vec4 c1 = mul(u_proj, vec4(E, 1.0));
  vec2 s0 = c0.xy / c0.w * vec2(0.5, -0.5) + 0.5;
  vec2 s1 = c1.xy / c1.w * vec2(0.5, -0.5) + 0.5;
  // Stop at the screen's edge, so no steps are spent outside it.
  vec2 delta = s1 - s0;
  vec2 toEdge = (step(vec2_splat(0.0), delta) - s0) / (abs(delta) + 1e-7) * sign(delta + 1e-9);
  float tMax = clamp(min(toEdge.x, toEdge.y), 0.0, 1.0);
  float k0 = 1.0 / -P.z;
  float k1 = 1.0 / -E.z;

  float lengthPx = length(delta * tMax * u_screenParams.xy);
  float steps = clamp(lengthPx * 0.25, 8.0, 48.0);
  float dt = tMax / steps;
  float t = dt * (0.35 + 0.65 * InterleavedNoise(gl_FragCoord.xy, u_taaParams.w));
  float prevT = 0.0;
  float prevRay = -P.z;
  float thickness = max(u_ssrParams.x, 0.02);

  float hitT = -1.0;
  LOOP for (int i = 0; i < 48; ++i) {
    if (t > tMax) break;
    float ray = 1.0 / mix(k0, k1, t);
    float diff = ray - SceneDepth(s0 + delta * t);
    if (diff > 0.0 && diff < thickness + abs(ray - prevRay)) {
      hitT = t;
      break;
    }
    prevT = t;
    prevRay = ray;
    t += dt;
  }
  if (hitT < 0.0) return;

  float lo = prevT;
  float hi = hitT;
  LOOP for (int j = 0; j < 5; ++j) {
    float mid = (lo + hi) * 0.5;
    if (1.0 / mix(k0, k1, mid) > SceneDepth(s0 + delta * mid)) hi = mid;
    else lo = mid;
  }
  vec2 hitUv = s0 + delta * hi;
  float hitHw = texture2DLod(s_depth, ScreenUvFromClip(hitUv), 0.0).r;
  if (IsSkyDepth(hitHw)) return;
  vec3 hitN = DecodeOctNormal(texture2DLod(s_gbuffer1, ScreenUvFromClip(hitUv), 0.0).rg);
  hitN = mul(u_view, vec4(hitN, 0.0)).xyz;
  if (dot(hitN, R) > 0.05) return;  // the far side of something, not what R sees

  // Where that point was on screen last frame.
  vec3 hitWorld = ReconstructWorldPos(hitUv, hitHw, u_invViewProj);
  vec4 prev = mul(u_prevViewProj, vec4(hitWorld, 1.0));
  vec2 prevUv = prev.xy / max(prev.w, 1e-4) * vec2(0.5, -0.5) + 0.5;
  if (prevUv.x < 0.0 || prevUv.x > 1.0 || prevUv.y < 0.0 || prevUv.y > 1.0) return;

  float travelPx = length(delta * hi * u_screenParams.xy);
  float lod = log2(max(travelPx * roughness * roughness * 1.5, 1.0));
  vec3 color = texture2DLod(s_color, ScreenUvFromClip(prevUv), lod).rgb;

  vec2 edge = smoothstep(vec2_splat(0.0), vec2_splat(0.1), hitUv) *
              (vec2_splat(1.0) - smoothstep(vec2_splat(0.9), vec2_splat(1.0), hitUv));
  float fade = edge.x * edge.y * roughFade * (1.0 - smoothstep(0.7, 1.0, hi)) *
               (1.0 - smoothstep(0.5, 0.95, dot(R, V)));
  gl_FragColor = vec4(min(color, vec3_splat(32.0)), clamp(fade, 0.0, 1.0));
}
