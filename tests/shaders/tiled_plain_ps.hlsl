cbuffer Params : register(b0)
{
    float2 g_uv;
    float2 g_uvStep;
    float g_clamp;
    float g_pad0;
    float2 g_pad1;
};

Texture2D<float4> g_tex : register(t0);
SamplerState g_sampler : register(s0);

struct PSOut
{
    float4 color : SV_Target0;
    float4 status : SV_Target1;
};

PSOut main(float4 pos : SV_Position)
{
    float2 uv = g_uv + pos.xy * g_uvStep;
    PSOut o;
    o.color = g_tex.Sample(g_sampler, uv);
    o.status = float4(1.0, 0.0, 0.0, 1.0);
    return o;
}
