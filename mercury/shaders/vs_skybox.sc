$input a_position, a_texcoord0
$output v_worldPos, v_texcoord0

#include "common.sh"

void main() {
  // Position fullscreen triangle at the far depth plane (0.0 for Reverse-Z,
  // 1.0 for standard Z).
  float farNdcZ = (u_clipParams.y > 0.5) ? 0.0 : 1.0;
  vec4 clipPos = vec4(a_position.xy, farNdcZ, 1.0);
  gl_Position = clipPos;
  v_texcoord0 = ScreenUvFromClip(a_texcoord0);

  // Reconstruct view direction using rotation-only inverse view-projection.
  vec4 worldRay = mul(u_invViewProj, vec4(a_position.xy, 0.5, 1.0));
  v_worldPos = worldRay.xyz / max(abs(worldRay.w), 1e-6);
}
