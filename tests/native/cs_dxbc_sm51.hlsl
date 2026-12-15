// fxc /T cs_5_1 /E <entry> /Fo cs_dxbc_<entry>_sm51.cso cs_dxbc_sm51.hlsl, or D3DCompile of d3dcompiler_47.dll
// Direct3D 12 compute programs as DXBC, which DXMT converts on its DXBC path rather than DXIL's.

// A table CBV shorter than its buffer: rows past its SizeInBytes read 0, at a dynamic index and at constant ones.
cbuffer Rows : register(b0) {
  uint4 rows[64];
};
RWByteAddressBuffer rows_out : register(u0);

[RootSignature("DescriptorTable(CBV(b0), UAV(u0))")] [numthreads(64, 1, 1)]
void cbv(uint id : SV_DispatchThreadID) {
  rows_out.Store4(id * 16, rows[id] + 1000);
  if (id == 0) {
    rows_out.Store4(64 * 16, rows[2] + 2000);
    rows_out.Store4(65 * 16, rows[40] + 2000);
  }
}

// A structured view's counter: each thread takes the next count.
RWStructuredBuffer<uint> counted : register(u0);

[RootSignature("DescriptorTable(SRV(t0), UAV(u0))")] [numthreads(64, 1, 1)]
void counter(uint id : SV_DispatchThreadID) {
  counted[id] = counted.IncrementCounter() + 1;
}
