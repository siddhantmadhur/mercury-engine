$input v_texcoord0, v_color0, v_clipPos, v_prevClipPos

#include "common.sh"

void main() {
  vec2 curNdc = v_clipPos.xy / max(abs(v_clipPos.w), 1e-6);
  vec2 prevNdc = v_prevClipPos.xy / max(abs(v_prevClipPos.w), 1e-6);
  // Velocity in top-down UV space [0, 1], without the sub-pixel jitter
  vec2 vel = (curNdc - u_taaParams.xy - prevNdc) * vec2(0.5, -0.5);
  gl_FragColor = vec4(vel, 0.0, 1.0);
}
