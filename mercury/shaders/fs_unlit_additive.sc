$input v_worldPos, v_normal, v_tangent, v_texcoord0, v_color0

#include "common.sh"

SAMPLER2D(s_texBaseColor, 0);
SAMPLER2D(s_texEmissive,  3);

void main() {
  vec2 uv = v_texcoord0 * u_matUvTransform.xy + u_matUvTransform.zw;
  vec4 c = u_matBaseColor * v_color0 * texture2D(s_texBaseColor, uv);
  vec3 rgb = (c.rgb + u_matEmissive.rgb * texture2D(s_texEmissive, uv).rgb) * c.a;
  gl_FragColor = vec4(rgb, c.a);
}
