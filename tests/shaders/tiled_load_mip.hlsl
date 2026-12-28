cbuffer Params : register(b0)
{
    uint g_x;
    uint g_y;
    uint g_mip;
    uint g_index;
};

Texture2D<float4> g_tex : register(t0);
RWStructuredBuffer<float4> g_out : register(u0);

[numthreads(1, 1, 1)]
void main()
{
    float4 c = g_tex.Load(int3(g_x, g_y, g_mip));
    g_out[g_index * 2 + 0] = c;
}
