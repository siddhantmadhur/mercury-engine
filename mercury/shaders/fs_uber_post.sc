$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_color, 0);
SAMPLER2D(s_bloom, 1);
SAMPLER2D(s_exposure, 2);  // auto exposure; white without it

void main() {
  vec2 uv = v_texcoord0;
  vec3 hdr = texture2DLod(s_color, uv, 0.0).rgb;
  if (u_postParams1.y > 0.0) {
    vec3 bloom = texture2DLod(s_bloom, uv, 0.0).rgb;
    hdr += bloom * u_postParams1.y;
  }

  // Vignette, as light falling off toward the edges of a lens
  if (u_postParams2.x > 0.0) {
    vec2 topUv = (u_clipParams.z > 0.5) ? vec2(uv.x, 1.0 - uv.y) : uv;
    vec2 d = (topUv - u_postParams2.zw) * u_postParams2.x * 3.0;
    hdr *= pow(clamp(1.0 - dot(d, d), 0.0, 1.0), max(u_postParams2.y, 0.01) * 5.0);
  }

  // Grade in the order a colorist would: exposure, white balance, contrast,
  // saturation, then the tonemapper.
  vec3 graded = SrgbToRec2020(hdr * max(u_postParams0.x * texture2DLod(s_exposure, vec2_splat(0.5), 0.0).r, 1e-4));
  if (abs(u_postParams0.w) > 1e-4) graded = WhiteBalance(graded, u_postParams0.w);
  graded = max(graded, vec3_splat(0.0));
  if (abs(u_postParams0.y - 1.0) > 1e-4) graded = LogContrast(graded, u_postParams0.y);
  float luma = dot(graded, vec3(0.2627002, 0.6779981, 0.0593017));
  graded = max(mix(vec3_splat(luma), graded, u_postParams0.z), vec3_splat(0.0));
  vec3 ldr = ApplyTonemap(graded, int(u_postParams1.x + 0.5));

  vec3 srgb = LinearToSrgb(ldr);

  // Subtle 8-bit dither to prevent gradient banding
  float noise = fract(sin(dot(gl_FragCoord.xy, vec2(12.9898, 78.233))) * 43758.5453);
  srgb = clamp(srgb + (noise - 0.5) / 255.0, 0.0, 1.0);

  gl_FragColor = vec4(srgb, 1.0);
}
