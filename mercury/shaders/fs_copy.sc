$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_color, 0);

void main() {
  gl_FragColor = texture2DLod(s_color, v_texcoord0, 0.0);
}
