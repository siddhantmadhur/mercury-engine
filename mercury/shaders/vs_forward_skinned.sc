$input a_position, a_normal, a_tangent, a_texcoord0, a_color0, a_indices, a_weight
$output v_worldPos, v_normal, v_tangent, v_texcoord0, v_color0

#define SKINNED 1
#include "vs_mesh_impl.sh"
