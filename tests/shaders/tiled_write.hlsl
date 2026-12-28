cbuffer Params : register(b0)
{
    float4 g_value;
    uint g_x;
    uint g_y;
    uint g_pad0;
    uint g_pad1;
};

RWTexture2D<float4> g_dst : register(u0);

[numthreads(1, 1, 1)]
void main()
{
    g_dst[uint2(g_x, g_y)] = g_value;
}
