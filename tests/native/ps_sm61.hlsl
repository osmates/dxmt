// dxc -T ps_6_1 -E <entry> -Qstrip_debug -Qstrip_reflect -Fo ps_<entry>_sm61.cso ps_sm61.hlsl
// Shader model 6.1's pixel shader inputs: SV_ViewID, which is 0 without view instancing, and SV_Barycentrics and
// GetAttributeAtVertex, which the device does not offer and the converter refuses.
float4 viewid(float4 pos : SV_Position, uint view : SV_ViewID) : SV_Target {
  return view == 0 ? float4(0.2, 0.6, 0.4, 1) : float4(1, 0, 0, 1);
}

float4 barycentrics(float4 pos : SV_Position, float3 b : SV_Barycentrics) : SV_Target {
  return float4(b, 1);
}

float4 attribute(float4 pos : SV_Position, nointerpolation float4 c : COLOR0) : SV_Target {
  return GetAttributeAtVertex(c, 1);
}
