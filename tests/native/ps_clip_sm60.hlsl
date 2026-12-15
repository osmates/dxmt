// dxc -T vs_6_0 -E vs_main -Qstrip_debug -Qstrip_reflect -Fo vs_clip_sm60.cso ps_clip_sm60.hlsl
// dxc -T ps_6_0 -E <entry> -Qstrip_debug -Qstrip_reflect -Fo ps_<entry>_sm60.cso ps_clip_sm60.hlsl
// A clip that keeps the pixel at (1, 1) and one that drops it, with the rest of the program after each, over 16-bit
// integer inputs.
struct Varyings {
  float4 pos : SV_Position;
  nointerpolation min16int i : A;
  nointerpolation min16uint u : B;
};

Varyings vs_main(uint id : SV_VertexID) {
  Varyings v;
  v.pos = float4(id & 1 ? 1 : -1, id & 2 ? -1 : 1, 0, 1);
  v.i = -3;
  v.u = 14;
  return v;
}

float4 shade(Varyings v) {
  return float4(ddx(v.pos.x * 0.2), ddy(v.pos.y * 0.6), ((min16int)v.u - v.i * 2) / 50.0, 1);
}

float4 clip_kept(Varyings v) : SV_Target {
  clip(v.pos.x - 1);
  return shade(v);
}

float4 clip_cut(Varyings v) : SV_Target {
  clip(1 - v.pos.x);
  return shade(v);
}
