$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_depth,    0);
SAMPLER2D(s_gbuffer1, 1);

void main() {
  if (u_ssrParams.y < 0.5 || u_sunDir.w < 0.5) {
    gl_FragColor = vec4(1.0, 1.0, 1.0, 1.0);
    return;
  }

  vec2 sampleUv = v_texcoord0;
  vec2 topDownUv = (u_clipParams.z > 0.5) ? vec2(sampleUv.x, 1.0 - sampleUv.y) : sampleUv;
  float hwDepth = texture2DLod(s_depth, sampleUv, 0.0).r;
  if (IsSkyDepth(hwDepth)) {
    gl_FragColor = vec4(1.0, 1.0, 1.0, 1.0);
    return;
  }

  vec3 N = DecodeOctNormal(texture2DLod(s_gbuffer1, sampleUv, 0.0).rg);
  vec3 L = normalize(-u_sunDir.xyz);
  if (dot(N, L) <= 0.0) {
    gl_FragColor = vec4(0.0, 0.0, 0.0, 1.0);
    return;
  }

  // March toward the sun just above the surface, for the small gaps that shadow
  // maps are too coarse for. Rays get longer with distance, to span as many
  // pixels.
  vec3 P = ViewPosFromDepth(topDownUv, hwDepth);
  vec3 viewL = mul(u_view, vec4(L, 0.0)).xyz;
  vec3 viewN = mul(u_view, vec4(N, 0.0)).xyz;
  float depth = -P.z;
  float rayLength = clamp(depth * 0.05, 0.08, 0.6);
  float thickness = rayLength * 0.6;
  vec3 from = P + viewN * (depth * 0.002);
  float noise = InterleavedNoise(gl_FragCoord.xy, u_taaParams.w);
  float shade = 0.0;
  LOOP for (int i = 0; i < 12; ++i) {
    float t = (float(i) + noise) / 12.0;
    vec3 p = from + viewL * (rayLength * t);
    vec4 cp = mul(u_proj, vec4(p, 1.0));
    vec2 uv = cp.xy / max(cp.w, 1e-6) * vec2(0.5, -0.5) + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) break;
    float scene = -ViewPosFromDepth(uv, texture2DLod(s_depth, ScreenUvFromClip(uv), 0.0).r).z;
    float behind = -p.z - scene;
    if (behind > depth * 0.0015 && behind < thickness) {
      shade = 1.0 - t * t;
      break;
    }
  }
  float vis = 1.0 - shade * clamp(u_ssrParams.z, 0.0, 1.0);
  gl_FragColor = vec4(vis, vis, vis, 1.0);
}
