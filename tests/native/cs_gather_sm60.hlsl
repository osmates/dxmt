// dxc -T cs_6_0 -E main -Qstrip_debug -Qstrip_reflect -Fo cs_gather_sm60.cso cs_gather_sm60.hlsl
// Gathers from a 4x4 texture and a sampler in tables, with no offset, a constant one and one from root constants,
// some of them under a branch. DXIL gives the offset a gather leaves out as undef.
#define RS "DescriptorTable(SRV(t0), UAV(u0)), DescriptorTable(Sampler(s0)), RootConstants(num32BitConstants=2, b0)"

Texture2D<float4> tex : register(t0);
RWByteAddressBuffer result : register(u0);
SamplerState smp : register(s0);
cbuffer Shift : register(b0) { int2 shift; };

[RootSignature(RS)] [numthreads(16, 1, 1)]
void main(uint id : SV_DispatchThreadID) {
  uint x = id & 3, y = id >> 2;
  // The corner between texels (x, y) and (x + 1, y + 1).
  float2 uv = float2(x + 1, y + 1) / 4.0f;
  float4 none = tex.GatherRed(smp, uv);
  float4 fixed = tex.GatherGreen(smp, uv, int2(-1, 0));
  float4 runtime = tex.GatherBlue(smp, uv, shift);
  float4 branch;
  if (y & 1)
    branch = tex.GatherAlpha(smp, uv);
  else
    branch = tex.Gather(smp, uv);
  result.Store4(id * 64, asuint(none));
  result.Store4(id * 64 + 16, asuint(fixed));
  result.Store4(id * 64 + 32, asuint(runtime));
  result.Store4(id * 64 + 48, asuint(branch));
}
