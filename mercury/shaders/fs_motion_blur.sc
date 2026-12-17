$input v_texcoord0

#include "common.sh"

// Motion blur along each pixel's movement since the last frame. The fastest
// movement nearby counts, so fast things blur past their outline.
// u_lensParams0: x = share of the frame the shutter is open, y = longest blur (of
// the screen's height), w = frame.
uniform vec4 u_lensParams0;

SAMPLER2D(s_color,    0);
SAMPLER2D(s_velocity, 1);
SAMPLER2D(s_depth,    2);

vec2 VelocityAt(vec2 uv) {
  if (IsSkyDepth(texture2DLod(s_depth, uv, 0.0).r)) {
    vec2 topUv = (u_clipParams.z > 0.5) ? vec2(uv.x, 1.0 - uv.y) : uv;
    vec3 ray = normalize(ReconstructWorldPos(topUv, 0.5, u_invViewProj) - u_cameraPos.xyz);
    vec4 was = mul(u_prevViewProj, vec4(ray, 0.0));
    vec4 now = mul(u_viewProj, vec4(ray, 0.0));
    return (now.xy / max(now.w, 1e-4) - was.xy / max(was.w, 1e-4) - u_taaParams.xy) *
           vec2(0.5, -0.5);
  }
  return texture2DLod(s_velocity, uv, 0.0).rg;
}

void main() {
  vec2 uv = v_texcoord0;
  vec2 vel = VelocityAt(uv);
  float best = dot(vel, vel);
  LOOP for (int i = 0; i < 8; ++i) {
    float a = float(i) * PI * 0.25;
    vec2 v = VelocityAt(uv + vec2(cos(a), sin(a)) * 14.0 * u_screenParams.zw);
    float l = dot(v, v);
    if (l > best * 1.5) {
      best = l;
      vel = v;
    }
  }
  vel *= u_lensParams0.x;
  if (u_clipParams.z > 0.5) vel.y = -vel.y;
  float len = length(vel);
  vec3 here = texture2DLod(s_color, uv, 0.0).rgb;
  if (len * u_screenParams.y < 0.5) {
    gl_FragColor = vec4(here, 1.0);
    return;
  }
  vel *= min(1.0, u_lensParams0.y / len);
  float noise = InterleavedNoise(gl_FragCoord.xy, u_lensParams0.w);
  vec3 sum = here;
  LOOP for (int j = 0; j < 12; ++j) {
    float t = (float(j) + noise) / 12.0 - 0.5;
    sum += texture2DLod(s_color, clamp(uv + vel * t, 0.0, 1.0), 0.0).rgb;
  }
  gl_FragColor = vec4(sum / 13.0, 1.0);
}
