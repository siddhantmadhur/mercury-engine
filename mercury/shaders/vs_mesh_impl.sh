// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

/*
 * vs_mesh_impl.sh
 *
 * Shared vertex transformation for static, skinned, and auto-instanced meshes
 * across Depth/Shadow, G-Buffer, and Forward passes.
 */
#if defined(SKINNED)
#if BGFX_SHADER_LANGUAGE_ESSL
#define BGFX_CONFIG_MAX_BONES 48
#else
#define BGFX_CONFIG_MAX_BONES 64
#endif
#endif

#include "common.sh"

uniform mat4 u_motion;  // this frame's world space to last frame's

// Normals transform by the cofactor matrix: correct under non-uniform scale,
// and it keeps them outward when the transform mirrors.
vec3 TransformNormal(mat4 m, vec3 n) {
  vec3 c0 = mul(m, vec4(1.0, 0.0, 0.0, 0.0)).xyz;
  vec3 c1 = mul(m, vec4(0.0, 1.0, 0.0, 0.0)).xyz;
  vec3 c2 = mul(m, vec4(0.0, 0.0, 1.0, 0.0)).xyz;
  vec3 r = cross(c1, c2) * n.x + cross(c2, c0) * n.y + cross(c0, c1) * n.z;
  r *= dot(cross(c0, c1), c2) < 0.0 ? -1.0 : 1.0;
  return r / max(length(r), 1e-12);
}

void main() {
  vec4 localPos = vec4(a_position, 1.0);
  vec3 localNormal = dot(a_normal.xyz, a_normal.xyz) > 1e-6
                         ? a_normal.xyz
                         : vec3(0.0, 1.0, 0.0);
  vec3 localTangent = dot(a_tangent.xyz, a_tangent.xyz) > 1e-6
                          ? a_tangent.xyz
                          : (abs(localNormal.y) < 0.99
                                 ? normalize(cross(vec3(0.0, 1.0, 0.0), localNormal))
                                 : normalize(cross(vec3(1.0, 0.0, 0.0), localNormal)));

#if defined(SKINNED)
  vec4 w = a_weight;
  float wSum = w.x + w.y + w.z + w.w;
  mat4 skinMtx = u_model[0];
  if (wSum > 1e-4) {
    int i0 = clamp(int(a_indices.x + 0.5), 0, BGFX_CONFIG_MAX_BONES - 1);
    int i1 = clamp(int(a_indices.y + 0.5), 0, BGFX_CONFIG_MAX_BONES - 1);
    int i2 = clamp(int(a_indices.z + 0.5), 0, BGFX_CONFIG_MAX_BONES - 1);
    int i3 = clamp(int(a_indices.w + 0.5), 0, BGFX_CONFIG_MAX_BONES - 1);
    skinMtx = u_model[i0] * w.x
            + u_model[i1] * w.y
            + u_model[i2] * w.z
            + u_model[i3] * w.w;
  }
  vec4 worldPos4 = mul(skinMtx, localPos);
  vec3 worldNormal = TransformNormal(skinMtx, localNormal);
  vec3 worldTangent = normalize(mul(skinMtx, vec4(localTangent, 0.0)).xyz);
#elif defined(INSTANCED)
  mat4 instMtx = mtxFromCols(i_data0, i_data1, i_data2, i_data3);
  vec4 worldPos4 = mul(instMtx, localPos);
  vec3 worldNormal = TransformNormal(instMtx, localNormal);
  vec3 worldTangent = normalize(mul(instMtx, vec4(localTangent, 0.0)).xyz);
#else
  vec4 worldPos4 = mul(u_model[0], localPos);
  vec3 worldNormal = TransformNormal(u_model[0], localNormal);
  vec3 worldTangent = normalize(mul(u_model[0], vec4(localTangent, 0.0)).xyz);
#endif

  vec4 clipPos = mul(u_viewProj, worldPos4);
  gl_Position = clipPos;

#if !defined(DEPTH_ONLY)
  v_worldPos = worldPos4.xyz;
  v_normal = worldNormal;
  v_tangent = vec4(worldTangent, a_tangent.w);
  v_texcoord0 = a_texcoord0;
  v_color0 = a_color0;
#else
  v_texcoord0 = a_texcoord0;
  v_color0 = a_color0;
  v_clipPos = clipPos;
  // Where this vertex was last frame. Skinned meshes follow their root.
#if defined(INSTANCED)
  v_prevClipPos = mul(u_prevViewProj, vec4(worldPos4.xyz - i_data4.xyz, 1.0));
#else
  v_prevClipPos = mul(u_prevViewProj, mul(u_motion, worldPos4));
#endif
#endif
}
