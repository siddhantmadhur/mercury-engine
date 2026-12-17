$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_color, 0);
SAMPLER2D(s_bloom, 1);
SAMPLER2D(s_exposure, 2);  // auto exposure; white without it

SAMPLER3D(s_lut, 3);

// x = chromatic aberration, y = film grain, z = lens flare, w = frame.
uniform vec4 u_lensParams1;
// x = strength of the look-up table, y = its size.
uniform vec4 u_lutParams;
// Tints of dark, middle and bright tones; a = how much brighter.
uniform vec4 u_gradeShadows;
uniform vec4 u_gradeMidtones;
uniform vec4 u_gradeHighlights;

// Reflections between the lenses: mirrored, scaled copies of what glows, and a
// ring around the middle.
vec3 LensFlare(vec2 uv) {
  vec2 flipped = 1.0 - uv;
  vec2 toMiddle = 0.5 - flipped;
  vec3 sum = vec3_splat(0.0);
  for (int i = 0; i < 5; ++i) {
    vec2 at = flipped + toMiddle * (0.35 + 0.42 * float(i));
    float edge = 1.0 - smoothstep(0.2, 0.6, length(at - 0.5));
    float f = float(i) / 4.0;
    vec3 tint = mix(vec3(1.0, 0.75, 0.5), vec3(0.5, 0.75, 1.0), f);
    sum += texture2DLod(s_bloom, at, 0.0).rgb * tint * (edge * edge * 0.22);
  }
  vec2 dir = normalize(toMiddle + 1e-5) * 0.42;
  float ring = 1.0 - smoothstep(0.0, 0.25, abs(length(uv - 0.5) - 0.42));
  sum += vec3(texture2DLod(s_bloom, flipped + dir * 0.97, 0.0).r,
              texture2DLod(s_bloom, flipped + dir, 0.0).g,
              texture2DLod(s_bloom, flipped + dir * 1.03, 0.0).b) * (ring * 0.25);
  return sum;
}

void main() {
  vec2 uv = v_texcoord0;
  vec3 hdr = texture2DLod(s_color, uv, 0.0).rgb;
  if (u_lensParams1.x > 0.0) {
    // A lens bends red and blue light a little differently, more to the sides.
    vec2 out2 = uv - 0.5;
    vec2 shift = out2 * dot(out2, out2) * u_lensParams1.x * 0.06;
    hdr.r = texture2DLod(s_color, uv - shift, 0.0).r;
    hdr.b = texture2DLod(s_color, uv + shift, 0.0).b;
  }
  if (u_postParams1.y > 0.0) {
    vec3 bloom = texture2DLod(s_bloom, uv, 0.0).rgb;
    hdr += bloom * u_postParams1.y;
    if (u_lensParams1.z > 0.0) hdr += LensFlare(uv) * u_lensParams1.z;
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
  float dark = 1.0 - smoothstep(0.0, 0.33, luma);
  float bright = smoothstep(0.55, 1.0, luma);
  graded *= u_gradeShadows.rgb * (dark * (1.0 + u_gradeShadows.a)) +
            u_gradeMidtones.rgb * ((1.0 - dark - bright) * (1.0 + u_gradeMidtones.a)) +
            u_gradeHighlights.rgb * (bright * (1.0 + u_gradeHighlights.a));
  vec3 ldr = ApplyTonemap(graded, int(u_postParams1.x + 0.5));

  vec3 srgb = LinearToSrgb(ldr);
  if (u_lutParams.x > 0.0) {
    vec3 at = (clamp(srgb, 0.0, 1.0) * (u_lutParams.y - 1.0) + 0.5) / u_lutParams.y;
    srgb = mix(srgb, texture3DLod(s_lut, at, 0.0).rgb, u_lutParams.x);
  }
  if (u_lensParams1.y > 0.0) {
    // Film grain shows most in the middle tones.
    vec2 seed = gl_FragCoord.xy + u_lensParams1.w * vec2(17.13, 41.71);
    float n = fract(sin(dot(seed, vec2(12.9898, 78.233))) * 43758.5453) +
              fract(sin(dot(seed, vec2(39.3468, 11.135))) * 24634.6345) - 1.0;
    float l = dot(srgb, vec3(0.2126, 0.7152, 0.0722));
    srgb += n * u_lensParams1.y * 0.08 * (4.0 * l * (1.0 - l) * 0.8 + 0.2);
  }

  // Subtle 8-bit dither to prevent gradient banding
  float noise = fract(sin(dot(gl_FragCoord.xy, vec2(12.9898, 78.233))) * 43758.5453);
  srgb = clamp(srgb + (noise - 0.5) / 255.0, 0.0, 1.0);

  gl_FragColor = vec4(srgb, 1.0);
}
