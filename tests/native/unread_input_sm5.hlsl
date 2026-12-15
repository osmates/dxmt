// dxbc2dxil unread_input_sm5.hlsl vs vs_5_0 vs_unread_input.cso, then ps ps_5_0 ps_unread_input.cso: fxc declares no
// interpolation for an input the pixel shader leaves unread, and Windows' dxilconv.dll, which Direct3D 12 converts
// DXBC with for a driver that takes DXIL alone, gives that input no mode, as D3D9On12's texture coordinates get.
struct V {
  float4 pos : SV_Position;
  float2 tc : TEXCOORD0;
  float4 color : COLOR0;
};
V vs(uint id : SV_VertexID) {
  V o;
  o.tc = float2((id << 1) & 2, id & 2);
  o.pos = float4(o.tc * float2(2, -2) + float2(-1, 1), 0, 1);
  o.color = float4(0.2, 0.6, 0.4, 1);
  return o;
}
float4 ps(V i) : SV_Target {
  return i.color;
}
