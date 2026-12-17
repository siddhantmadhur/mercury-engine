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

  vec3 worldPos = ReconstructWorldPos(topDownUv, hwDepth, u_invViewProj);
  float rayDist = 0.45;
  float stepLen = rayDist / 6.0;
  float vis = 1.0;

  UNROLL for (int i = 1; i <= 6; ++i) {
    vec3 p = worldPos + L * (float(i) * stepLen) + N * 0.015;
    vec4 cp = mul(u_viewProj, vec4(p, 1.0));
    vec3 ndc = cp.xyz / max(cp.w, 1e-6);
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (u_clipParams.z < 0.5) uv.y = 1.0 - uv.y;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) break;

    float sampleD = texture2DLod(s_depth, uv, 0.0).r;
    float rayD = (u_clipParams.x > 0.5) ? (ndc.z * 0.5 + 0.5) : ndc.z;
    if (u_clipParams.y > 0.5) {
      float diff = sampleD - rayD;
      if (diff > 0.0001 && diff < 0.015) {
        vis = min(vis, 1.0 - clamp(u_ssrParams.z, 0.0, 1.0));
      }
    } else {
      float diff = rayD - sampleD;
      if (diff > 0.0001 && diff < 0.015) {
        vis = min(vis, 1.0 - clamp(u_ssrParams.z, 0.0, 1.0));
      }
    }
  }
  gl_FragColor = vec4(vis, vis, vis, 1.0);
}
