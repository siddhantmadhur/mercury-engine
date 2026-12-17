$input v_worldPos, v_texcoord0

#include "common.sh"

// The fog in front of the sky: result = rgb + sky * alpha.
SAMPLER3D(s_volumetricFog, 0);

void main() {
  vec2 topDownUv = (u_clipParams.z > 0.5) ? vec2(v_texcoord0.x, 1.0 - v_texcoord0.y) : v_texcoord0;
  gl_FragColor = LimitFog(texture3DLod(s_volumetricFog, vec3(topDownUv, 1.0), 0.0));
}
