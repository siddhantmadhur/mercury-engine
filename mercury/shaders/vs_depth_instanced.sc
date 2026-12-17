$input a_position, a_normal, a_tangent, a_texcoord0, a_color0, i_data0, i_data1, i_data2, i_data3, i_data4
$output v_texcoord0, v_color0, v_clipPos, v_prevClipPos

#define DEPTH_ONLY 1
#define INSTANCED 1
#include "vs_mesh_impl.sh"
