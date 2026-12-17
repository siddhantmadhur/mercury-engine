$input a_position, a_normal, a_tangent, a_texcoord0, a_color0, i_data0, i_data1, i_data2, i_data3
$output v_worldPos, v_normal, v_tangent, v_texcoord0, v_color0

#define INSTANCED 1
#include "vs_mesh_impl.sh"
