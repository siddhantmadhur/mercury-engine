$input v_texcoord0

#include "ibl_common.sh"

SAMPLER2D(s_color, 0);

void main() {
  int face = int(u_aoParams.x + 0.5);
  vec3 dir = CubeFaceDir(face, v_texcoord0);
  vec2 eqUv = EquirectUvFromDir(dir, u_aoParams.y);
  vec3 hdr = texture2DLod(s_color, eqUv, 0.0).rgb;
  gl_FragColor = vec4(hdr, 1.0);
}
