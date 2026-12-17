$input v_worldPos, v_texcoord0

#include "common.sh"

SAMPLERCUBE(s_texIblPrefilter, 8);

void main() {
  if (u_ssrParams.w > 0.5) {
    // u_outlineColor = (rotation in radians, HDR scale, -, -) for a panorama,
    // or the linear background color otherwise.
    vec3 dir = RotateY(normalize(v_worldPos), u_outlineColor.x);
    vec3 col = textureCubeLod(s_texIblPrefilter, dir, 0.0).rgb * u_outlineColor.y;
    gl_FragColor = vec4(col, 1.0);
  } else {
    gl_FragColor = vec4(u_outlineColor.rgb, 1.0);
  }
}
