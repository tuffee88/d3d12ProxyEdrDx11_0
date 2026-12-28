cbuffer Params : register(b0)
{
    float g_xMax;
    float g_pad0;
    float g_pad1;
    float g_pad2;
};

struct VSOut
{
    float4 pos : SV_Position;
};

VSOut main(uint vid : SV_VertexID)
{
    float2 p;
    if (g_xMax > 0.5)
    {
        // One oversized triangle covering the whole viewport: every sample of
        // every pixel is covered by the same primitive, so SV_Coverage is the
        // full forced-sample mask.
        if (vid == 0) p = float2(-1.0, 1.0);
        else if (vid == 1) p = float2(3.0, 1.0);
        else p = float2(-1.0, -3.0);
    }
    else
    {
        // Left strip quad: x in [-1, g_xMax], full height.
        static const float2 corners[6] =
        {
            float2(0.0, 0.0), float2(1.0, 0.0), float2(0.0, 1.0),
            float2(1.0, 0.0), float2(1.0, 1.0), float2(0.0, 1.0)
        };
        float2 c = corners[vid % 6];
        p = float2(-1.0 + c.x * (g_xMax + 1.0), -1.0 + c.y * 2.0);
    }
    VSOut o;
    o.pos = float4(p, 0.0, 1.0);
    return o;
}
