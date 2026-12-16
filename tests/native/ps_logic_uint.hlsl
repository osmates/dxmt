// a and b into an R8G8B8A8_UINT target, for logic ops between them.
uint4 a() : SV_Target { return uint4(0xF0, 0x0F, 0xAA, 0xFF); }
uint4 b() : SV_Target { return uint4(0x3C, 0x3C, 0x0F, 0x55); }
