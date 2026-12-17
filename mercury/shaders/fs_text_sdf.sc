$input v_worldPos, v_normal, v_tangent, v_texcoord0, v_color0

#include "common.sh"

SAMPLER2D(s_texBaseColor, 0);

void main() {
  vec2 uv = v_texcoord0 * u_matUvTransform.xy + u_matUvTransform.zw;
  float dist = texture2D(s_texBaseColor, uv).a;
  float width = max(fwidth(dist) * 0.75, 1e-4);
  float fill = smoothstep(0.5 - width, 0.5 + width, dist);
  vec4 c = u_matBaseColor * v_color0;
  float a = c.a * fill;
  gl_FragColor = vec4(c.rgb * a, a);
}
