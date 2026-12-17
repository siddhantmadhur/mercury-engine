$input v_texcoord0

#include "common.sh"

SAMPLER2D(s_color, 0);

// AMD FSR 1 EASU (Edge-Adaptive Spatial Upsampling) in linear HDR space
vec3 SampleSource(vec2 uv) {
  return texture2DLod(s_color, clamp(uv, vec2_splat(0.0), vec2_splat(1.0)), 0.0).rgb;
}

float FsrLuma(vec3 c) {
  return c.r * 0.5 + c.g + c.b * 0.5;
}

void main() {
  vec2 srcSize = max(u_aoParams.xy, vec2_splat(1.0));
  vec2 invSrc = 1.0 / srcSize;
  vec2 pp = v_texcoord0 * srcSize - 0.5;
  vec2 fp = floor(pp);
  vec2 f = pp - fp;
  vec2 baseUv = (fp + 0.5) * invSrc;

  vec3 cTL = SampleSource(baseUv + vec2(-1.0, -1.0) * invSrc);
  vec3 cTC = SampleSource(baseUv + vec2( 0.0, -1.0) * invSrc);
  vec3 cTR = SampleSource(baseUv + vec2( 1.0, -1.0) * invSrc);
  vec3 cML = SampleSource(baseUv + vec2(-1.0,  0.0) * invSrc);
  vec3 cMC = SampleSource(baseUv);
  vec3 cMR = SampleSource(baseUv + vec2( 1.0,  0.0) * invSrc);
  vec3 cBL = SampleSource(baseUv + vec2(-1.0,  1.0) * invSrc);
  vec3 cBC = SampleSource(baseUv + vec2( 0.0,  1.0) * invSrc);
  vec3 cBR = SampleSource(baseUv + vec2( 1.0,  1.0) * invSrc);

  float lTC = FsrLuma(cTC);
  float lML = FsrLuma(cML);
  float lMC = FsrLuma(cMC);
  float lMR = FsrLuma(cMR);
  float lBC = FsrLuma(cBC);

  vec2 grad = vec2(lMR - lML, lBC - lTC);
  float gradLen = length(grad);
  vec2 dir = gradLen > 1e-4 ? (grad / gradLen) : vec2(1.0, 0.0);
  float edgeStrength = clamp(gradLen / max(lMC, 0.05), 0.0, 1.0);

  // Directional Lanczos-like interpolation clamped to 2x2 neighborhood to prevent ringing
  vec3 c00 = cMC;
  vec3 c10 = cMR;
  vec3 c01 = cBC;
  vec3 c11 = cBR;
  vec3 bilinear = mix(mix(c00, c10, f.x), mix(c01, c11, f.x), f.y);

  vec2 along = dir * (0.5 - abs(dot(f - 0.5, dir)));
  vec3 sharpSample = SampleSource(baseUv + (f - along * 0.35 * edgeStrength) * invSrc);
  vec3 minC = min(min(c00, c10), min(c01, c11));
  vec3 maxC = max(max(c00, c10), max(c01, c11));
  vec3 res = clamp(mix(bilinear, sharpSample, 0.45 * edgeStrength), minC, maxC);
  gl_FragColor = vec4(res, 1.0);
}
