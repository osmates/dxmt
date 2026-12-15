// dxc -T cs_6_0 -E <entry> -Qstrip_debug -Qstrip_reflect -Fo views_<entry>_sm60.cso views.hlsl
// fxc /T cs_5_1 /E <entry> /Fo views_<entry>_sm51.cso views.hlsl, or D3DCompile of d3dcompiler_47.dll
// vs and ps compile as vs_6_0, vs_5_1, ps_6_0 and ps_5_1.
// Each program reads or writes one texture as the dimension it declares, whatever dimension its view has: Direct3D
// 12 has no view of one layer but an array's, which programs for a plain texture read too.
#define RS "DescriptorTable(SRV(t0), UAV(u0, numDescriptors=2)), DescriptorTable(Sampler(s0, numDescriptors=2))"

RWByteAddressBuffer result : register(u0);
SamplerState smp : register(s0);
SamplerComparisonState less : register(s1);

void put(inout uint at, float4 v) { result.Store4(at, asuint(v)); at += 16; }
void put(inout uint at, uint4 v) { result.Store4(at, v); at += 16; }

Texture1D<float4> t1d : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex1d() {
  uint at = 0, w, levels;
  t1d.GetDimensions(0, w, levels);
  put(at, uint4(w, levels, 0, 0));
  put(at, t1d.Load(int2(2, 0)));
  put(at, t1d.Load(int2(1, 0), 1));
  put(at, t1d.SampleLevel(smp, 1.5f / w, 0));
  put(at, t1d.SampleLevel(smp, 1.5f / w, 0, 1));
  put(at, t1d.SampleGrad(smp, 1.5f / w, 0, 0));
}

Texture1DArray<float4> t1darray : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex1darray() {
  uint at = 0, w, layers, levels;
  t1darray.GetDimensions(0, w, layers, levels);
  put(at, uint4(w, levels, layers, 0));
  uint l = layers - 1;
  put(at, t1darray.Load(int3(2, l, 0)));
  put(at, t1darray.Load(int3(1, l, 0), 1));
  put(at, t1darray.SampleLevel(smp, float2(1.5f / w, l), 0));
  put(at, t1darray.SampleLevel(smp, float2(1.5f / w, l), 0, 1));
  put(at, t1darray.SampleGrad(smp, float2(1.5f / w, l), 0, 0));
}

Texture2D<float4> t2d : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex2d() {
  uint at = 0, w, h, levels;
  t2d.GetDimensions(0, w, h, levels);
  put(at, uint4(w, h, levels, 0));
  float2 uv = float2(1.5f / w, 2.5f / h);
  put(at, t2d.Load(int3(1, 2, 0)));
  put(at, t2d.Load(int3(0, 1, 0), int2(2, 1)));
  put(at, t2d.Load(int3(1, 0, levels - 1)));
  put(at, t2d.SampleLevel(smp, uv, 0));
  put(at, t2d.SampleLevel(smp, uv, levels - 1));
  put(at, t2d.SampleLevel(smp, uv, 0, int2(1, -2)));
  put(at, t2d.SampleGrad(smp, uv, 0, 0));
  put(at, t2d.SampleGrad(smp, uv, 0, 0, int2(-1, 1)));
  put(at, t2d.GatherGreen(smp, float2(1.0f / w, 2.0f / h)));
  put(at, t2d.GatherRed(smp, float2(1.0f / w, 2.0f / h), int2(1, 1)));
}

Texture2DArray<float4> t2darray : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex2darray() {
  uint at = 0, w, h, layers, levels;
  t2darray.GetDimensions(0, w, h, layers, levels);
  put(at, uint4(w, h, levels, layers));
  uint l = layers - 1;
  float3 uv = float3(1.5f / w, 2.5f / h, l);
  put(at, t2darray.Load(int4(1, 2, l, 0)));
  put(at, t2darray.Load(int4(0, 1, l, 0), int2(2, 1)));
  put(at, t2darray.Load(int4(1, 0, l, levels - 1)));
  put(at, t2darray.SampleLevel(smp, uv, 0));
  put(at, t2darray.SampleLevel(smp, uv, levels - 1));
  put(at, t2darray.SampleLevel(smp, uv, 0, int2(1, -2)));
  put(at, t2darray.SampleGrad(smp, uv, 0, 0));
  put(at, t2darray.SampleGrad(smp, uv, 0, 0, int2(-1, 1)));
  put(at, t2darray.GatherGreen(smp, float3(1.0f / w, 2.0f / h, l)));
  put(at, t2darray.GatherRed(smp, float3(1.0f / w, 2.0f / h, l), int2(1, 1)));
}

Texture2D<float> d2d : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void depth2d() {
  uint at = 0, w, h, levels;
  d2d.GetDimensions(0, w, h, levels);
  put(at, uint4(w, h, levels, 0));
  float2 uv = float2(1.5f / w, 2.5f / h);
  float texel = d2d.Load(int3(1, 2, 0));
  put(at, float4(texel, d2d.SampleLevel(smp, uv, 0), d2d.SampleLevel(smp, uv, 0, int2(1, -2)),
                 d2d.SampleLevel(smp, uv, levels - 1)));
  put(at, float4(d2d.SampleCmpLevelZero(less, uv, texel - 0.0001f), d2d.SampleCmpLevelZero(less, uv, texel + 0.0001f),
                 d2d.SampleCmpLevelZero(less, uv, texel + 0.0001f, int2(1, 0)),
                 d2d.SampleCmpLevelZero(less, uv, texel + 0.0001f, int2(-1, 0))));
  put(at, d2d.GatherCmp(less, float2(1.0f / w, 2.0f / h), texel - 0.0001f));
  put(at, d2d.GatherRed(smp, float2(1.0f / w, 2.0f / h)));
}

TextureCube<float4> cube : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void texcube() {
  uint at = 0, w, h, levels;
  cube.GetDimensions(0, w, h, levels);
  put(at, uint4(w, h, levels, 0));
  put(at, cube.SampleLevel(smp, float3(1, 0.1f, 0.1f), 0));
  put(at, cube.SampleLevel(smp, float3(0.1f, -1, 0.1f), 0));
  put(at, cube.SampleGrad(smp, float3(0.1f, 0.1f, -1), 0, 0));
  put(at, cube.GatherGreen(smp, float3(0.1f, 1, 0.1f)));
}

TextureCubeArray<float4> cubes : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void texcubearray() {
  uint at = 0, w, h, count, levels;
  cubes.GetDimensions(0, w, h, count, levels);
  put(at, uint4(w, h, levels, count));
  uint l = count - 1;
  put(at, cubes.SampleLevel(smp, float4(1, 0.1f, 0.1f, l), 0));
  put(at, cubes.SampleLevel(smp, float4(0.1f, -1, 0.1f, l), 0));
  put(at, cubes.SampleGrad(smp, float4(0.1f, 0.1f, -1, l), 0, 0));
  put(at, cubes.GatherGreen(smp, float4(0.1f, 1, 0.1f, l)));
}

Texture2DMS<float4, 4> t2dms : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex2dms() {
  uint at = 0, w, h, samples;
  t2dms.GetDimensions(w, h, samples);
  put(at, uint4(w, h, samples, 0));
  put(at, t2dms.Load(int2(1, 2), 0));
  put(at, t2dms.Load(int2(3, 3), 3));
  put(at, t2dms.Load(int2(2, 1), 1, int2(1, 1)));
}

Texture2DMSArray<float4, 4> t2dmsarray : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex2dmsarray() {
  uint at = 0, w, h, layers, samples;
  t2dmsarray.GetDimensions(w, h, layers, samples);
  put(at, uint4(w, h, samples, layers));
  uint l = layers - 1;
  put(at, t2dmsarray.Load(int3(1, 2, l), 0));
  put(at, t2dmsarray.Load(int3(3, 3, l), 3));
  put(at, t2dmsarray.Load(int3(2, 1, l), 1, int2(1, 1)));
}

RWTexture1D<uint> u1d : register(u1);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void uav1d() {
  uint at = 0, w, before, swapped;
  u1d.GetDimensions(w);
  put(at, uint4(w, 0, 0, 0));
  InterlockedAdd(u1d[1], 5, before);
  InterlockedCompareExchange(u1d[2], u1d[2], 77, swapped);
  put(at, uint4(u1d[0], before, swapped, 0));
  u1d[3] = 99;
}

RWTexture2D<uint> u2d : register(u1);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void uav2d() {
  uint at = 0, w, h, before, swapped;
  u2d.GetDimensions(w, h);
  put(at, uint4(w, h, 0, 0));
  InterlockedAdd(u2d[uint2(1, 0)], 5, before);
  InterlockedCompareExchange(u2d[uint2(2, 0)], u2d[uint2(2, 0)], 77, swapped);
  put(at, uint4(u2d[uint2(0, 0)], before, swapped, u2d[uint2(1, 1)]));
  u2d[uint2(3, 0)] = 99;
}

RWTexture2DArray<uint> u2darray : register(u1);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void uav2darray() {
  uint at = 0, w, h, layers, before, swapped;
  u2darray.GetDimensions(w, h, layers);
  put(at, uint4(w, h, layers, 0));
  uint l = layers - 1;
  InterlockedAdd(u2darray[uint3(1, 0, l)], 5, before);
  InterlockedCompareExchange(u2darray[uint3(2, 0, l)], u2darray[uint3(2, 0, l)], 77, swapped);
  put(at, uint4(u2darray[uint3(0, 0, l)], before, swapped, u2darray[uint3(1, 1, l)]));
  u2darray[uint3(3, 0, l)] = 99;
}

float4 vs(uint id : SV_VertexID) : SV_Position {
  return float4(id == 1 ? 3 : -1, id == 2 ? -3 : 1, 0, 1);
}

// Over a 2 by 2 target, 16 words a pixel: texture coordinates that move one, two and four texels a pixel take levels 0,
// 1 and 2. Nothing here is under a branch, where DXC would move a level whose derivatives need all four pixels.
[RootSignature(RS)]
float4 ps(float4 position : SV_Position) : SV_Target {
  uint at = 64 * (uint(position.x) + 2 * uint(position.y)), w, h, levels;
  t2d.GetDimensions(0, w, h, levels);
  float2 uv = (position.xy + float2(1, 2)) / w;
  put(at, t2d.Sample(smp, uv));
  put(at, t2d.Sample(smp, uv, int2(1, -1)));
  put(at, t2d.SampleBias(smp, uv, 1));
  put(at, float4(t2d.CalculateLevelOfDetail(smp, uv), t2d.CalculateLevelOfDetail(smp, 2 * uv),
                 t2d.CalculateLevelOfDetailUnclamped(smp, 4 * uv), levels));
  return 1;
}
