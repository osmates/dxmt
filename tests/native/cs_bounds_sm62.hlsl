// dxc -T cs_6_2 -E <entry> -Qstrip_debug -Qstrip_reflect -Fo cs_bounds_<entry>_sm62.cso cs_bounds_sm62.hlsl
// Raw, structured and atomic buffer access past a table view's end, which is shorter than its buffer: a load gives 0
// and a store or an atomic changes nothing.
#define RS "DescriptorTable(SRV(t0), UAV(u0))"

ByteAddressBuffer raw_in : register(t0);
RWByteAddressBuffer raw_out : register(u0);

[RootSignature(RS)] [numthreads(64, 1, 1)]
void raw(uint id : SV_DispatchThreadID) {
  raw_out.Store(id * 4, raw_in.Load(id * 4) + 1000);
}

StructuredBuffer<float3> structured_in : register(t0);
RWStructuredBuffer<float3> structured_out : register(u0);

[RootSignature(RS)] [numthreads(64, 1, 1)]
void structured(uint id : SV_DispatchThreadID) {
  structured_out[id] = structured_in[id] + float3(1000, 2000, 3000);
}

[RootSignature(RS)] [numthreads(64, 1, 1)]
void atomic(uint id : SV_DispatchThreadID) {
  uint before;
  raw_out.InterlockedAdd(id * 4, 1000, before);
  uint previous;
  raw_out.InterlockedCompareExchange(id * 4, before + 1000, before + 2000, previous);
}

// Four words at a time: a load or a store that runs over a view's end keeps the words inside it.
[RootSignature(RS)] [numthreads(64, 1, 1)]
void raw4(uint id : SV_DispatchThreadID) {
  raw_out.Store4(id * 16, raw_in.Load4(id * 16) + 1000);
}

// A typed view: Buffer and RWBuffer of R32_UINT.
Buffer<uint> typed_in : register(t0);
RWBuffer<uint> typed_out : register(u0);

[RootSignature(RS)] [numthreads(64, 1, 1)]
void typed(uint id : SV_DispatchThreadID) {
  typed_out[id] = typed_in[id] + 1000;
}

// A structured view's counter: each thread takes the next count.
RWStructuredBuffer<uint> counted : register(u0);

[RootSignature(RS)] [numthreads(64, 1, 1)]
void counter(uint id : SV_DispatchThreadID) {
  counted[id] = counted.IncrementCounter() + 1;
}

// A table CBV shorter than its buffer: a row past its SizeInBytes reads 0.
cbuffer Rows : register(b0) {
  uint4 rows[64];
};

[RootSignature("DescriptorTable(CBV(b0), UAV(u0))")] [numthreads(64, 1, 1)]
void cbv(uint id : SV_DispatchThreadID) {
  raw_out.Store4(id * 16, rows[id] + 1000);
}
