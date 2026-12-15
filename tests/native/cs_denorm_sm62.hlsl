// dxc -T cs_6_2 -E main -Qstrip_debug -Qstrip_reflect [-denorm preserve|ftz] -Fo cs_denorm_<mode>_sm62.cso cs_denorm_sm62.hlsl
// Halves the smallest normal 32-bit float, which gives a denormal where the mode keeps them and 0 where it flushes.
RWByteAddressBuffer buf : register(u0);

[numthreads(1, 1, 1)]
void main() {
  buf.Store(4, asuint(asfloat(buf.Load(0)) * 0.5f));
}
