$input v_texcoord0, v_color0, v_color1, v_params

#include "common.sh"

SAMPLER2D(s_texBaseColor, 0);

void main() {
  int mode = int(v_params.x + 0.5);
  vec4 color = v_color0;

  if (mode == 1) {
    color *= texture2D(s_texBaseColor, v_texcoord0);
    gl_FragColor = vec4(color.rgb * color.a, color.a);
    return;
  }
  if (mode != 2) {
    gl_FragColor = vec4(color.rgb * color.a, color.a);
    return;
  }

  // Signed-distance-field glyph
  float distance = texture2D(s_texBaseColor, v_texcoord0).a;
  float width = max(fwidth(distance) * 0.7, 1e-4) + v_params.w;
  float edge = v_params.y;
  float fill = smoothstep(edge - width, edge + width, distance);
  if (v_params.z <= 0.0) {
    float a = color.a * fill;
    gl_FragColor = vec4(color.rgb * a, a);
    return;
  }
  float outer = edge - v_params.z;
  float coverage = smoothstep(outer - width, outer + width, distance);
  vec4 mixed = mix(v_color1, color, fill);
  float a = mixed.a * coverage;
  gl_FragColor = vec4(mixed.rgb * a, a);
}
