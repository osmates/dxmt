// dxc -T <stage>_6_0 -E <entry> -Qstrip_debug -Qstrip_reflect -Fo <entry>_sm60.cso signatures.hlsl
// Signature elements of several rows, elements packed into one register, and a signature of all 32 registers.
float4 corner(uint id) { return float4((id & 1) * 2.0f - 1.0f, (id >> 1) * 2.0f - 1.0f, 0, 1); }

struct Position { float4 position : SV_Position; };
struct Rows {
  float4 position : SV_Position;
  float4 rows[3] : ROWS;
};
Rows rows_at(float4 position) {
  Rows o = {position, {float4(0.2f, 0, 0, 1), float4(0, 0.6f, 0, 0), float4(0, 0, 0.4f, 0)}};
  return o;
}

[maxvertexcount(3)]
void gs_rows(triangle Position i[3], inout TriangleStream<Rows> stream) {
  for (uint v = 0; v < 3; v++)
    stream.Append(rows_at(i[v].position));
}

struct Factors {
  float edge[3] : SV_TessFactor;
  float inside : SV_InsideTessFactor;
};
Factors factors() {
  Factors f = {{1, 1, 1}, 1};
  return f;
}
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)]
[patchconstantfunc("factors")]
Position hs_rows(InputPatch<Position, 3> patch, uint i : SV_OutputControlPointID) { return patch[i]; }

[domain("tri")]
Rows ds_rows(Factors f, float3 at : SV_DomainLocation, const OutputPatch<Position, 3> patch) {
  return rows_at(float4(at.x * 4 - 1, at.y * 4 - 1, 0, 1)); // over the whole target
}

float4 ps_rows(Rows i) : SV_Target { return i.rows[0] + i.rows[1] + i.rows[2]; }

// 31 registers and the position's.
struct Full {
  float4 all[31] : ALL;
  float4 position : SV_Position;
};
Full vs_full(uint id : SV_VertexID) {
  Full o;
  for (uint i = 0; i < 31; i++)
    o.all[i] = float4(i == 0 ? 0.2f : 0, i == 15 ? 0.6f : 0, i == 30 ? 0.4f : 0, i == 30);
  o.position = corner(id);
  return o;
}
float4 ps_full(Full i) : SV_Target { return i.all[0] + i.all[15] + i.all[30]; }

// DXC packs `a` and `b` into one register.
struct Packed {
  float4 position : SV_Position;
  float2 a : A;
  float2 b : B;
  float2 c[2] : C;
};
Packed vs_packed(uint id : SV_VertexID) {
  Packed o = {corner(id), float2(0.2f, 0.6f), float2(0.4f, 1), {float2(0.1f, 0.3f), float2(0.5f, 0.7f)}};
  return o;
}
float4 ps_eval_sample(Packed i) : SV_Target {
  return float4(EvaluateAttributeAtSample(i.a, 0), EvaluateAttributeAtSample(i.b, 0));
}
float4 ps_eval_centroid(Packed i) : SV_Target {
  return float4(EvaluateAttributeCentroid(i.a), EvaluateAttributeCentroid(i.b));
}
float4 ps_eval_snapped(Packed i) : SV_Target {
  return float4(EvaluateAttributeSnapped(i.a, int2(1, 1)), EvaluateAttributeSnapped(i.b, int2(-1, 1)));
}
// The second row of an element, and an input evaluated beside one that is read.
float4 ps_eval_row(Packed i) : SV_Target {
  return float4(i.a.x, EvaluateAttributeCentroid(i.c[1]).x + 0.1f, EvaluateAttributeCentroid(i.c[0]).y + 0.1f, i.b.y);
}
