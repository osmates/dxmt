// dxc -T vs_6_0 -E vs -Qstrip_debug -Qstrip_reflect -Fo vs_vertex_id.cso shaders_dxil.hlsl
float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4((id & 1) * 2.0 - 1.0, (id >> 1) * 2.0 - 1.0, 0, 1);
}
