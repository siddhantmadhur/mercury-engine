$input v_texcoord0

#include "ibl_common.sh"

SAMPLERCUBE(s_texIblPrefilter, 0);

// The source's light, no brighter than u_aoParams.w.
vec3 Radiance(vec3 dir, float lod) {
  return min(textureCubeLod(s_texIblPrefilter, dir, lod).rgb, vec3_splat(u_aoParams.w));
}

void main() {
  int face = int(u_aoParams.x + 0.5);
  vec3 N = CubeFaceDir(face, v_texcoord0);
  vec3 up = abs(N.y) < 0.999 ? vec3(0.0, 1.0, 0.0) : vec3(0.0, 0.0, 1.0);
  vec3 right = normalize(cross(up, N));
  up = cross(N, right);

  vec3 irradiance = vec3_splat(0.0);
  float nrSamples = 0.0;
  const float stepPhi = 0.314159265;
  const float stepTheta = 0.157079632;
  for (float phi = 0.0; phi < 2.0 * PI; phi += stepPhi) {
    for (float theta = 0.0; theta < 0.5 * PI; theta += stepTheta) {
      vec3 tangentSample = vec3(sin(theta) * cos(phi), sin(theta) * sin(phi), cos(theta));
      vec3 sampleVec = tangentSample.x * right + tangentSample.y * up + tangentSample.z * N;
      irradiance += Radiance(sampleVec, u_aoParams.z) * cos(theta) * sin(theta);
      nrSamples += 1.0;
    }
  }
  irradiance = PI * irradiance / max(nrSamples, 1.0);
  gl_FragColor = vec4(irradiance, 1.0);
}
