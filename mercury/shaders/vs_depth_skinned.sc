$input a_position, a_normal, a_tangent, a_texcoord0, a_color0, a_indices, a_weight
$output v_texcoord0, v_color0, v_clipPos, v_prevClipPos

#define DEPTH_ONLY 1
#define SKINNED 1
#include "vs_mesh_impl.sh"
