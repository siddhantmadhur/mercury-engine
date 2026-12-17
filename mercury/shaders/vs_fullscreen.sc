$input a_position, a_texcoord0
$output v_texcoord0

#include "common.sh"

void main() {
  gl_Position = vec4(a_position.xy, 0.0, 1.0);
  // a_texcoord0 is top-down [0, 1]. Flip Y when sampling GL FBO textures.
  v_texcoord0 = ScreenUvFromClip(a_texcoord0);
}
