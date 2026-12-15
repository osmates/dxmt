// dxc -T cs_6_2 -E main -Qstrip_debug -Qstrip_reflect -Fo cs_raw_sm62.cso cs_raw_sm62.hlsl
// Shader model 6.2 compiles byte address buffer access to DXIL's RawBufferLoad and RawBufferStore.
RWByteAddressBuffer buf : register(u0);

[numthreads(64, 1, 1)]
void main(uint id : SV_DispatchThreadID) {
  buf.Store(id * 4, buf.Load(id * 4) * 3 + 1);
}
