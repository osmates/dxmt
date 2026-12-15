// dxc -T vs_6_0 -E vs_main -Qstrip_debug -Qstrip_reflect -Fo vs_wave_sm60.cso ps_wave_sm60.hlsl
// dxc -T vs_6_0 -E vs_gaps -Qstrip_debug -Qstrip_reflect -Fo vs_wave_gaps_sm60.cso ps_wave_sm60.hlsl
// dxc -T ps_6_0 -E ps_main -Qstrip_debug -Qstrip_reflect -Fo ps_wave_sm60.cso ps_wave_sm60.hlsl
// A triangle over the pixels of an 8 by 8 target whose x + y is 7 or less: the quads on its long edge have pixels
// outside it, which run as helper lanes, and the pixels whose (3x + y) % 7 is 0 discard before the wave operations
// and become helper lanes too. Each pixel left writes 32 words at 32 * (8y + x) of u0. Helper lanes take no part in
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

// Vertices with gaps among the active lanes: every third one sits the wave operations out, and the others write 12
// words at 12 * id of u0. All of them sit on one point, which draws nothing.
float4 vs_gaps(uint id : SV_VertexID) : SV_Position {
  if (id % 3 != 1) {
    uint lane = WaveGetLaneIndex();
    uint4 ballot = WaveActiveBallot(true);
    uint at = id * 12 * 4;
    buf.Store(at, 1);
    buf.Store(at + 4, lane);
    buf.Store(at + 8, ballot.x);
    buf.Store(at + 12, ballot.y);
    buf.Store(at + 16, WavePrefixCountBits(true));
    buf.Store(at + 20, WaveActiveCountBits(true));
    buf.Store(at + 24, WaveReadLaneAt(id, lane));
    buf.Store(at + 28, WaveGetLaneCount());
    buf.Store(at + 32, WaveIsFirstLane() ? 1 : 0);
    buf.Store(at + 36, WaveReadLaneFirst(id));
    buf.Store(at + 40, WaveActiveSum(id));
    buf.Store(at + 44, WavePrefixSum(id));
  }
  return float4(0, 0, 0, 1);
}

void put(uint pixel, uint slot, uint value) {
  buf.Store((pixel * 32 + slot) * 4, value);
}

void put64(uint pixel, uint slot, uint64_t value) {
  put(pixel, slot, (uint)value);
  put(pixel, slot + 1, (uint)(value >> 32));
}

float4 ps_main(float4 pos : SV_Position) : SV_Target {
  uint x = (uint)pos.x, y = (uint)pos.y;
  uint id = y * 8 + x;
  // False for every helper lane: those outside the triangle and those that discard.
  bool inside = x + y <= 7 && (3 * x + y) % 7 != 0;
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
  put(id, 10, WaveActiveAllTrue(inside) ? 1 : 0);
  put(id, 11, QuadReadAcrossX(id));
  put(id, 12, QuadReadAcrossY(id));
  put(id, 13, QuadReadAcrossDiagonal(id));
  put(id, 14, QuadReadLaneAt(id, 0));
  put(id, 15, WavePrefixSum(id));
  put(id, 16, WaveActiveAnyTrue(!inside) ? 1 : 0);
  put(id, 17, WaveActiveAllEqual(inside ? 7 : id) ? 1 : 0);
  put(id, 18, WaveActiveAllEqual(inside ? 3.0f : float(id)) ? 1 : 0);
  put(id, 19, asuint(WaveActiveSum(float(id))));
  put(id, 20, asuint(WaveActiveMax(float(id))));
  put(id, 21, asuint(WavePrefixSum(float(id))));
  put(id, 22, WaveActiveProduct(1 + (id & 1)));
  put(id, 23, asuint(WaveActiveProduct((id & 1) != 0 ? 2.0f : 1.0f)));
  put(id, 24, WavePrefixProduct(1 + (id & 1)));
  put64(id, 25, WaveActiveSum(((uint64_t)id << 32) | id));
  put64(id, 27, WaveActiveMax((uint64_t)id << 40));
  put64(id, 29, WaveActiveProduct((uint64_t)(id & 3) + 1));
  put(id, 31, WaveActiveBitOr(1u << (id & 31)));
  return float4(id / 64.0, 0, 0, 1);
}
