$input v_texcoord0

#include "common.sh"

// Auto exposure, as one pixel: meters the frame's average brightness and eases
// last frame's exposure toward what suits it.
// u_exposureParams0: x = how fully to adapt (0 to 1), y = lowest and z = highest
// exposure in stops, w = 1 to jump there at once.
// u_exposureParams1: x = stops to brighten by at most this frame, y = to darken.
uniform vec4 u_exposureParams0;
uniform vec4 u_exposureParams1;

SAMPLER2D(s_color,   0);
SAMPLER2D(s_history, 1);

#define METER_X 40
#define METER_Y 24

float MeterTap(int x, int y, out float weight) {
  vec2 uv = (vec2(float(x), float(y)) + 0.5) / vec2(float(METER_X), float(METER_Y));
  vec2 d = uv - 0.5;
  weight = exp(-3.0 * dot(d, d));  // what is in the middle matters most
  vec3 c = texture2DLod(s_color, uv, 0.0).rgb;
  return log2(clamp(dot(c, vec3(0.2126, 0.7152, 0.0722)), 1e-4, 1e4));
}

void main() {
  float sum = 0.0;
  float total = 0.0;
  float w;
  LOOP for (int y = 0; y < METER_Y; ++y) {
    LOOP for (int x = 0; x < METER_X; ++x) {
      float l = MeterTap(x, y, w);
      sum += l * w;
      total += w;
    }
  }
  float mean = sum / total;
  // Again with the extremes pulled in, so that a small bright window or a black
  // corner does not decide for everything else.
  sum = 0.0;
  LOOP for (int y = 0; y < METER_Y; ++y) {
    LOOP for (int x = 0; x < METER_X; ++x) {
      float l = MeterTap(x, y, w);
      sum += clamp(l, mean - 2.5, mean + 2.0) * w;
    }
  }
  mean = sum / total;

  // Middle gray is 0.18. A room that is dark should still look dark, so go only
  // part of the way.
  float goal = clamp((log2(0.18) - mean) * u_exposureParams0.x, u_exposureParams0.y,
                     u_exposureParams0.z);
  float last = log2(max(texture2DLod(s_history, vec2_splat(0.5), 0.0).r, 1e-4));
  float stops = u_exposureParams0.w > 0.5
                    ? goal
                    : last + clamp(goal - last, -u_exposureParams1.y, u_exposureParams1.x);
  gl_FragColor = vec4(exp2(stops), mean, 0.0, 1.0);
}
