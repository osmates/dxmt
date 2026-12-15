// dxc -T cs_6_0 -E <name>_main -Qstrip_debug -Qstrip_reflect -Fo cs_wave_<name>_sm60.cso cs_wave_sm60.hlsl
// Shader model 6.0's wave operations over 256 threads, each with its word of the first 256 as `a`. Word 256 picks
// which lanes are active: 0 all of them, 1 the odd `a` and the even `a` apart, the even ones on 7 * a + 3, and 2 all
// but those whose `a` is a multiple of 3, which return first. Each thread writes its results from word 512 on, 40
// words per thread, for the test to check against its own reckoning over the same lanes.
RWByteAddressBuffer buf : register(u0);

static const uint kMode = 256;
static const uint kOut = 512;
static const uint kSlots = 40;

void put(uint i, uint slot, uint value) {
  buf.Store((kOut + i * kSlots + slot) * 4, value);
}

void put64(uint i, uint slot, uint64_t value) {
  put(i, slot, (uint)value);
  put(i, slot + 1, (uint)(value >> 32));
}

uint64_t wide(uint a) {
  return ((uint64_t)a << 32) | (a * 2654435761u);
}

// Equal across even waves, the waves' own otherwise.
uint even_waves_equal(uint i, uint a) {
  return (i / 32) % 2 == 0 ? 5 : a & 1;
}

void vote(uint i, uint a) {
  put(i, 0, WaveGetLaneIndex());
  put(i, 1, WaveGetLaneCount());
  put(i, 2, WaveIsFirstLane() ? 1 : 0);
  put(i, 3, WaveActiveAnyTrue((a & 2) != 0) ? 1 : 0);
  put(i, 4, WaveActiveAllTrue((a & 4) != 0) ? 1 : 0);
  uint4 ballot = WaveActiveBallot((a & 8) != 0);
  put(i, 5, ballot.x);
  put(i, 6, ballot.y);
  put(i, 7, ballot.z);
  put(i, 8, ballot.w);
  put(i, 9, WaveActiveCountBits((a & 16) != 0));
  put(i, 10, WavePrefixCountBits((a & 32) != 0));
}

void read(uint i, uint a) {
  uint highest = firstbithigh(WaveActiveBallot(true).x);
  put(i, 0, WaveReadLaneFirst(a));
  put(i, 1, asuint(WaveReadLaneFirst(float(a & 0xffff))));
  put(i, 2, WaveReadLaneAt(a, highest));
  put(i, 3, asuint(WaveReadLaneAt(float(a >> 16), highest)));
  put(i, 4, WaveReadLaneFirst((a & 64) != 0) ? 1 : 0);
  put64(i, 5, WaveReadLaneFirst(wide(a)));
  put64(i, 7, WaveReadLaneAt(wide(a), highest));
  put(i, 9, WaveReadLaneAt((a & 128) != 0, highest) ? 1 : 0);
}

void reduce(uint i, uint a) {
  int s = (int)a;
  float f = float(s >> 8);
  put(i, 0, WaveActiveSum(a));
  put(i, 1, (uint)WaveActiveSum(s >> 8));
  put(i, 2, asuint(WaveActiveSum(float(a & 0xff))));
  put(i, 3, WaveActiveProduct(a | 1));
  // Powers of 2 only, whose products are exact in any order.
  put(i, 4, asuint(WaveActiveProduct((a & 3) == 0 ? 0.5f : (a & 3) == 2 ? 2.0f : 1.0f)));
  put(i, 5, (uint)WaveActiveMin(s));
  put(i, 6, WaveActiveMin(a));
  put(i, 7, (uint)WaveActiveMax(s));
  put(i, 8, WaveActiveMax(a));
  put(i, 9, asuint(WaveActiveMin(f)));
  put(i, 10, asuint(WaveActiveMax(f)));
  put(i, 11, WaveActiveBitAnd(a));
  put(i, 12, WaveActiveBitOr(a));
  put(i, 13, WaveActiveBitXor(a));
  put(i, 14, WaveActiveCountBits((a & 1) != 0));
  put(i, 15, WaveActiveAllEqual(even_waves_equal(i, a)) ? 1 : 0);
  put(i, 16, WaveActiveAllEqual(float(even_waves_equal(i, a))) ? 1 : 0);
  uint64_t w = wide(a);
  int64_t sw = (int64_t)w;
  put64(i, 17, WaveActiveSum(w));
  put64(i, 19, (uint64_t)WaveActiveMin(sw));
  put64(i, 21, WaveActiveMax(w));
  put64(i, 23, WaveActiveBitAnd(w));
  put64(i, 25, WaveActiveBitOr(w));
  put64(i, 27, WaveActiveBitXor(w));
  put64(i, 29, WaveActiveProduct(w | 1));
  put(i, 31, WaveActiveAllEqual(wide(even_waves_equal(i, a))) ? 1 : 0);
  put64(i, 32, WaveActiveMin(w));
  put64(i, 34, (uint64_t)WaveActiveMax(sw));
  put(i, 36, WaveActiveAllEqual((a & 0xff) == 0) ? 1 : 0);
}

void prefix(uint i, uint a) {
  put(i, 0, WavePrefixSum(a));
  put(i, 1, asuint(WavePrefixSum(float(a & 0xff))));
  put(i, 2, WavePrefixProduct(a | 1));
  put(i, 3, asuint(WavePrefixProduct((a & 3) == 0 ? 0.5f : (a & 3) == 2 ? 2.0f : 1.0f)));
  put(i, 4, WavePrefixCountBits((a & 1) != 0));
  put64(i, 5, WavePrefixSum(wide(a)));
  put64(i, 7, WavePrefixProduct(wide(a) | 1));
  put(i, 9, (uint)WavePrefixSum((int)a >> 4));
}

void quad(uint i, uint a) {
  put(i, 0, QuadReadAcrossX(a));
  put(i, 1, QuadReadAcrossY(a));
  put(i, 2, QuadReadAcrossDiagonal(a));
  put(i, 3, QuadReadLaneAt(a, 0));
  put(i, 4, QuadReadLaneAt(a, 3));
  put64(i, 5, QuadReadAcrossX(wide(a)));
  put(i, 7, asuint(QuadReadAcrossY(float(a & 0xffff))));
  put(i, 8, QuadReadLaneAt((a & 1) != 0, 2) ? 1 : 0);
}

// Minimum precision, which DXIL gives as 16-bit types.
void small(uint i, uint a) {
  min16uint u = (min16uint)(a & 0xff);
  min16int s = (min16int)(int)(a & 0xff) - 128;
  min16float h = (min16float)(a & 0xff);
  put(i, 0, (uint)WaveActiveSum(u));
  put(i, 1, (uint)(int)WaveActiveMax(s));
  put(i, 2, (uint)(int)WaveActiveMin(s));
  put(i, 3, (uint)WaveReadLaneFirst(h));
  put(i, 4, (uint)WavePrefixSum((min16uint)(a & 7)));
  put(i, 5, (uint)QuadReadAcrossX(u));
  put(i, 6, WaveActiveAllEqual((min16uint)even_waves_equal(i, a)) ? 1 : 0);
  put(i, 7, (uint)WaveActiveMax(h));
  put(i, 8, (uint)WaveReadLaneAt(s, 1) + 128);
}

// Lane indices past the wave and the quad, which wrap.
void range(uint i, uint a) {
  uint lane = WaveGetLaneIndex();
  put(i, 0, WaveReadLaneAt(a, lane + 2));
  put(i, 1, WaveReadLaneAt(a, lane + 61));
  put(i, 2, QuadReadLaneAt(a, 5));
  put(i, 3, QuadReadLaneAt(a, 6 + buf.Load(kMode * 4) * 4));
}

// A waterfall: each pass, the lanes whose key the first lane holds take their wave operations and leave the loop.
// DXIL keeps that break inside the loop, so the operations run over those lanes alone.
void loop(uint i, uint a) {
  uint key = a & 3, pass = 0;
  for (;;) {
    pass++;
    if (WaveReadLaneFirst(key) == key) {
      put(i, 0, WaveActiveCountBits(true));
      put(i, 1, pass);
      put(i, 2, WaveActiveSum(a));
      put(i, 3, WavePrefixCountBits(true));
      break;
    }
  }
}

#define ENTRY(name)                                                                                                    \
  [numthreads(64, 1, 1)] void name##_main(uint i : SV_DispatchThreadID) {                                             \
    uint a = buf.Load(i * 4);                                                                                          \
    uint mode = buf.Load(kMode * 4);                                                                                   \
    if (mode == 1) {                                                                                                   \
      if (a & 1)                                                                                                       \
        name(i, a);                                                                                                    \
      else                                                                                                             \
        name(i, a * 7 + 3);                                                                                            \
    } else if (mode == 2) {                                                                                            \
      if (a % 3 == 0)                                                                                                  \
        return;                                                                                                        \
      name(i, a);                                                                                                      \
    } else {                                                                                                           \
      name(i, a);                                                                                                      \
    }                                                                                                                  \
  }

ENTRY(vote)
ENTRY(read)
ENTRY(reduce)
ENTRY(prefix)
ENTRY(quad)
ENTRY(small)
ENTRY(range)
ENTRY(loop)
