$input a_position, a_texcoord0, a_color0, a_color1, a_texcoord1
$output v_texcoord0, v_color0, v_color1, v_params

#include "common.sh"

void main() {
  // a_position.xy arrives in top-left pixel coordinates; u_screenParams.xy = viewport size.
  vec2 ndc = (a_position.xy * u_screenParams.zw) * 2.0 - 1.0;
  ndc.y = -ndc.y;
  gl_Position = vec4(ndc, 0.0, 1.0);
  v_texcoord0 = a_texcoord0;
  v_color0 = a_color0;
  v_color1 = a_color1;
  v_params = a_texcoord1;
}
