$input v_texcoord0, v_color0, v_clipPos, v_prevClipPos

#include "common.sh"

SAMPLER2D(s_texBaseColor, 0);

void main() {
  vec2 uv = v_texcoord0 * u_matUvTransform.xy + u_matUvTransform.zw;
  vec4 albedo = u_matBaseColor * v_color0 * texture2D(s_texBaseColor, uv);
  if (albedo.a < u_matTransmissionColor.w) {
    discard;
  }
  vec2 curNdc = v_clipPos.xy / max(abs(v_clipPos.w), 1e-6);
  vec2 prevNdc = v_prevClipPos.xy / max(abs(v_prevClipPos.w), 1e-6);
  vec2 vel = (curNdc - u_taaParams.xy - prevNdc) * vec2(0.5, -0.5);
  gl_FragColor = vec4(vel, 0.0, 1.0);
}
