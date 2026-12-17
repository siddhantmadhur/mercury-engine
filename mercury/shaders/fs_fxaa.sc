$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_color, 0);

float Luma(vec3 c) {
  return dot(c, vec3(0.299, 0.587, 0.114));
}

void main() {
  vec2 uv = v_texcoord0;
  vec2 texel = u_screenParams.zw;

  vec3 rgbM  = texture2DLod(s_color, uv, 0.0).rgb;
  vec3 rgbNW = texture2DLod(s_color, uv + vec2(-1.0, -1.0) * texel, 0.0).rgb;
  vec3 rgbNE = texture2DLod(s_color, uv + vec2( 1.0, -1.0) * texel, 0.0).rgb;
  vec3 rgbSW = texture2DLod(s_color, uv + vec2(-1.0,  1.0) * texel, 0.0).rgb;
  vec3 rgbSE = texture2DLod(s_color, uv + vec2( 1.0,  1.0) * texel, 0.0).rgb;

  float lumaNW = Luma(rgbNW);
  float lumaNE = Luma(rgbNE);
  float lumaSW = Luma(rgbSW);
  float lumaSE = Luma(rgbSE);
  float lumaM  = Luma(rgbM);

  float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
  float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));

  vec2 dir;
  dir.x = -((lumaNW + lumaNE) - (lumaSW + lumaSE));
  dir.y =  ((lumaNW + lumaSW) - (lumaNE + lumaSE));

  float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * (0.25 * (1.0 / 8.0)),
                        1.0 / 128.0);
  float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
  dir = clamp(dir * rcpDirMin, vec2_splat(-8.0), vec2_splat(8.0)) * texel;

  vec3 rgbA = 0.5 * (
      texture2DLod(s_color, uv + dir * (1.0 / 3.0 - 0.5), 0.0).rgb +
      texture2DLod(s_color, uv + dir * (2.0 / 3.0 - 0.5), 0.0).rgb);
  vec3 rgbB = rgbA * 0.5 + 0.25 * (
      texture2DLod(s_color, uv + dir * -0.5, 0.0).rgb +
      texture2DLod(s_color, uv + dir *  0.5, 0.0).rgb);

  float lumaB = Luma(rgbB);
  vec3 result = (lumaB < lumaMin || lumaB > lumaMax) ? rgbA : rgbB;
  gl_FragColor = vec4(result, 1.0);
}
