cbuffer Params : register(b0)
{
    float3 g_uv;
    float g_lod;
    uint g_index;
    uint g_pad0;
    uint g_pad1;
    uint g_pad2;
};

Texture2DArray<float4> g_tex : register(t0);
SamplerState g_sampler : register(s0);
RWStructuredBuffer<float4> g_out : register(u0);

[numthreads(1, 1, 1)]
void main()
{
    float4 c = g_tex.SampleLevel(g_sampler, g_uv, g_lod, int2(0, 0));
    g_out[g_index * 2 + 0] = c;
}
