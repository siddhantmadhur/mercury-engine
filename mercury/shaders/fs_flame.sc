$input v_texcoord0

#include "common.sh"

// A flame with rising embers, drawn from noise that streams upward.
// u_flameParams: x = time, y = brightness, z = amount of embers, w = seed.
uniform vec4 u_flameParams;
uniform vec4 u_flameCore;
uniform vec4 u_flameEdge;

float Hash(vec2 p) {
  p = fract(p * vec2(123.34, 456.21));
  p += dot(p, p + 45.32);
  return fract(p.x * p.y);
}

float Noise(vec2 p) {
  vec2 i = floor(p);
  vec2 f = fract(p);
  vec2 u = f * f * (3.0 - 2.0 * f);
  return mix(mix(Hash(i), Hash(i + vec2(1.0, 0.0)), u.x),
             mix(Hash(i + vec2(0.0, 1.0)), Hash(i + vec2(1.0, 1.0)), u.x), u.y);
}

float Fbm(vec2 p) {
  float v = 0.0;
  float amp = 0.5;
  for (int i = 0; i < 4; ++i) {
    v += amp * Noise(p);
    p = p * 2.03 + vec2(17.1, 31.7);
    amp *= 0.5;
  }
  return v;
}

void main() {
  float t = u_flameParams.x;
  float seed = u_flameParams.w;
  float y = v_texcoord0.y;  // 0 at the base
  float x = (v_texcoord0.x - 0.5) * 2.0;

  // Turbulence bends the flame more the higher it gets, and tears its tip into
  // tongues.
  float n1 = Fbm(vec2(x * 1.8 + seed * 3.1, y * 2.4 - t * 2.6));
  float n2 = Fbm(vec2(x * 4.2 - seed * 1.7, y * 4.0 - t * 4.4));
  float wx = x + (n1 - 0.5) * 0.9 * smoothstep(0.05, 0.9, y);
  float width = mix(0.62, 0.05, pow(clamp(y, 0.0, 1.0), 0.8)) * smoothstep(-0.12, 0.2, y);
  float radial = abs(wx) / max(width, 0.02);
  float top = 1.0 - smoothstep(0.35, 0.95, y + (n1 - 0.5) * 0.7 + (n2 - 0.5) * 0.35);
  float body = clamp(1.0 - radial * radial, 0.0, 1.0) * smoothstep(0.0, 0.1, y) * top;
  body = smoothstep(0.05, 0.85, body + (n2 - 0.5) * 0.5 * body);

  float core = clamp(body * (1.0 - y * 0.8) * (1.0 - radial * 0.6), 0.0, 1.0);
  vec3 color = mix(u_flameEdge.rgb, u_flameCore.rgb, smoothstep(0.2, 0.85, core)) *
               body * (0.35 + 1.4 * core);

  if (u_flameParams.z > 0.01) {
    vec2 grid = vec2(v_texcoord0.x * 7.0 + seed, y * 6.0 - t * 1.8);
    vec2 cell = floor(grid);
    float pick = Hash(cell + vec2(seed * 13.7, 0.0));
    if (pick > 1.0 - u_flameParams.z * 0.25) {
      vec2 at = vec2(sin(t * 3.0 + pick * 25.0) * 0.25, (Hash(cell + 5.1) - 0.5) * 0.3);
      float spark = smoothstep(0.09, 0.01, length(fract(grid) - 0.5 - at)) *
                    smoothstep(0.2, 0.45, y) * (1.0 - smoothstep(0.7, 1.0, y)) *
                    (1.0 - smoothstep(0.5, 0.9, abs(x)));
      color += u_flameEdge.rgb * spark * 1.5;
    }
  }
  gl_FragColor = vec4(color * u_flameParams.y, 0.0);
}
