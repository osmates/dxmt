// dxc -T cs_6_0 -E <entry> -Qstrip_debug -Qstrip_reflect -Fo layers_<entry>_sm60.cso layers.hlsl
// Each program samples an array at layer coordinates before its first layer, within it and past its last, every way
// a compute program can, and stores what it read.
#define RS "DescriptorTable(SRV(t0), UAV(u0, numDescriptors=2)), DescriptorTable(Sampler(s0, numDescriptors=2))"

RWByteAddressBuffer result : register(u0);
SamplerState smp : register(s0);
SamplerComparisonState less : register(s1);
static const float kLayers[6] = {-1, -0.4, 1, 2, 3, 1000};

Texture1DArray<float4> t1darray : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex1darray() {
  for (uint i = 0; i < 6; i++) {
    result.Store(8 * i, asuint(t1darray.SampleLevel(smp, float2(0.01f, kLayers[i]), 0).x));
    result.Store(8 * i + 4, asuint(t1darray.SampleGrad(smp, float2(0.01f, kLayers[i]), 0, 0).x));
  }
}

Texture2DArray<float4> t2darray : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void tex2darray() {
  for (uint i = 0; i < 6; i++) {
    float3 at = float3(0.01f, 0.01f, kLayers[i]);
    result.Store(12 * i, asuint(t2darray.SampleLevel(smp, at, 0).x));
    result.Store(12 * i + 4, asuint(t2darray.SampleGrad(smp, at, 0, 0).x));
    result.Store(12 * i + 8, asuint(t2darray.GatherRed(smp, at).w));
  }
}

TextureCubeArray<float4> tcubearray : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void texcubearray() {
  for (uint i = 0; i < 6; i++) {
    float4 at = float4(1, 0.99f, 0.99f, kLayers[i]);
    result.Store(12 * i, asuint(tcubearray.SampleLevel(smp, at, 0).x));
    result.Store(12 * i + 4, asuint(tcubearray.SampleGrad(smp, at, 0, 0).x));
    result.Store(12 * i + 8, asuint(tcubearray.GatherRed(smp, at).w));
  }
}

// Depth is (1000 * layer + texel) / 4096, so the count of the references below it is the layer.
Texture2DArray<float> d2darray : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void depth2darray() {
  for (uint i = 0; i < 6; i++) {
    float3 at = float3(0.01f, 0.01f, kLayers[i]);
    float sampled = 0, gathered = 0;
    for (uint layer = 0; layer < 3; layer++) {
      float reference = (1000 * layer + 600) / 4096.0f;
      sampled += d2darray.SampleCmpLevelZero(less, at, reference);
      gathered += d2darray.GatherCmpRed(less, at, reference).w;
    }
    result.Store(8 * i, asuint(sampled));
    result.Store(8 * i + 4, asuint(gathered));
  }
}

// Along a 1D texture's row: SampleGrad's level from a derivative that has no second component, beside SampleLevel's.
Texture1D<float4> t1d : register(t0);
[RootSignature(RS)] [numthreads(1, 1, 1)]
void grad1d() {
  result.Store(0, asuint(t1d.SampleGrad(smp, 0.5f, 0.15f, 0).x));
  result.Store(4, asuint(t1d.SampleLevel(smp, 0.5f, log2(8 * 0.15f)).x));
}
