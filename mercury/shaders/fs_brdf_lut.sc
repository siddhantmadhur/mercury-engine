$input v_texcoord0

#include "ibl_common.sh"

void main() {
  // v_texcoord0 counts in texture memory order, as lookups do.
  vec2 res = IntegrateBRDF(max(v_texcoord0.x, 1e-4), clamp(v_texcoord0.y, 0.01, 1.0));
  gl_FragColor = vec4(res, 0.0, 1.0);
}
