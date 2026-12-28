RWStructuredBuffer<uint> g_out : register(u0);

void main(float4 pos : SV_Position, uint coverage : SV_Coverage)
{
    uint x = (uint)pos.x;
    uint y = (uint)pos.y;
    g_out[y * 4 + x] = coverage;
}
