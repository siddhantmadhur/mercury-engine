#include "ibl_common.sh"
#include <bgfx_compute.sh>

SAMPLERCUBE(s_texIblPrefilter, 0);
IMAGE2D_ARRAY_WO(s_cubeOut, rgba16f, 1);

NUM_THREADS(8, 8, 1)
void main() {
  ivec3 gid = ivec3(gl_GlobalInvocationID.xyz);
  ivec3 outSize = imageSize(s_cubeOut);
  if (gid.x >= outSize.x || gid.y >= outSize.y || gid.z >= 6) return;

  vec2 uv = (vec2(gid.xy) + 0.5) / vec2(outSize.xy);
  vec3 N = CubeFaceDir(gid.z, uv);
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
      irradiance += textureCubeLod(s_texIblPrefilter, sampleVec, u_aoParams.z).rgb * cos(theta) * sin(theta);
      nrSamples += 1.0;
    }
  }
  irradiance = PI * irradiance / max(nrSamples, 1.0);
  imageStore(s_cubeOut, gid, vec4(irradiance, 1.0));
}
