// dxc -T vs_6_0 -E vs_main -Qstrip_debug -Qstrip_reflect -Fo vs_wave_sm60.cso ps_wave_sm60.hlsl
// dxc -T ps_6_0 -E ps_main -Qstrip_debug -Qstrip_reflect -Fo ps_wave_sm60.cso ps_wave_sm60.hlsl
// A triangle over the pixels of an 8 by 8 target whose x + y is 7 or less: the quads on its long edge have pixels
// outside it, which run as helper lanes, and the pixels whose (3x + y) % 7 is 0 discard before the wave operations
// and become helper lanes too. Each pixel left writes 16 words at 16 * (8y + x) of u0. Helper lanes take no part in
// the wave operations and take part in the quad ones. The vertex shader checks a few wave operations of its own.
RWByteAddressBuffer buf : register(u0);

float4 vs_main(uint id : SV_VertexID) : SV_Position {
  float2 p = id == 0 ? float2(0, 0) : id == 1 ? float2(9, 0) : float2(0, 9);
  // Wave operations in a vertex shader: a wrong answer moves the vertex and the triangle with it.
  bool right = WaveActiveMax(id) >= id && WaveReadLaneAt(id, WaveGetLaneIndex()) == id &&
               (WaveActiveBitOr(1u << id) & (1u << id)) != 0 && WaveActiveCountBits(true) >= 1;
  if (!right)
    p = float2(0, 0);
  return float4(p.x / 4 - 1, 1 - p.y / 4, 0, 1);
}

void put(uint pixel, uint slot, uint value) {
  buf.Store((pixel * 16 + slot) * 4, value);
}

float4 ps_main(float4 pos : SV_Position) : SV_Target {
  uint x = (uint)pos.x, y = (uint)pos.y;
  uint id = y * 8 + x;
  if ((3 * x + y) % 7 == 0)
    discard;
  uint4 ballot = WaveActiveBallot(true);
  put(id, 0, 1);
  put(id, 1, WaveGetLaneIndex());
  put(id, 2, WaveActiveCountBits(true));
  put(id, 3, ballot.x);
  put(id, 4, ballot.y);
  put(id, 5, WaveActiveSum(id));
  put(id, 6, WavePrefixCountBits(true));
  put(id, 7, WaveIsFirstLane() ? 1 : 0);
  put(id, 8, WaveReadLaneFirst(id));
  put(id, 9, WaveActiveMin(id));
  put(id, 10, WaveActiveAllTrue(id < 64) ? 1 : 0);
  put(id, 11, QuadReadAcrossX(id));
  put(id, 12, QuadReadAcrossY(id));
  put(id, 13, QuadReadAcrossDiagonal(id));
  put(id, 14, QuadReadLaneAt(id, 0));
  put(id, 15, WavePrefixSum(id));
  return float4(id / 64.0, 0, 0, 1);
}
