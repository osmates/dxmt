// dxc -T cs_6_0 -E main cs_min_precision_sm60.hlsl -Fo cs_min_precision_sm60.cso
// Shader model 6.0 stores a minimum precision value as 16 bits, in the 32 bits
// it loads it from.
struct S {
  min16float a;
  float b;
  min16int c;
  min16uint d;
};
RWStructuredBuffer<S> s : register(u0);

[numthreads(1, 1, 1)]
void main() {
  S v = s[0];
  s[1].a = v.a * 2;
  s[1].b = v.b;
  s[1].c = v.c * 3;
  s[1].d = v.d * 5;
}
