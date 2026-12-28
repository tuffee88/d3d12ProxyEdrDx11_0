RWBuffer<uint> g_VFXInstanceArgsOutput : register(u0);
RWStructuredBuffer<uint2> g_VFXIndexPairsOutput : register(u2);
groupshared uint2 g_Shared[512];

[numthreads(256, 1, 1)]
void CSMain(uint3 groupId : SV_GroupID, uint3 tid3 : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    uint base = groupId.x * 512u + tid;
    int remaining = (int)(g_VFXInstanceArgsOutput[4] / 6u) - (int)(groupId.x * 512u);
    uint count = (uint)clamp(remaining, 0, 512);
    bool hasFirst = tid < count;
    bool hasSecond = (tid + 256u) < count;
    if (hasFirst)
    {
        g_Shared[tid] = g_VFXIndexPairsOutput[base];
    }
    if (hasSecond)
    {
        g_Shared[tid + 256u] = g_VFXIndexPairsOutput[base + 256u];
    }
    GroupMemoryBarrierWithGroupSync();
    for (uint k = 2u; k <= 512u; k <<= 1)
    {
        for (uint j = k >> 1; j > 0u; j >>= 1)
        {
            uint t = (j - 1u) & tid;
            uint u = (tid - t) << 1;
            uint p1 = t + u;
            uint p2 = (j == (k >> 1)) ? ((j << 1) + u - t - 1u) : (j + u + t);
            if (p2 < count)
            {
                uint2 a = g_Shared[p1];
                uint2 b = g_Shared[p2];
                if (b.y < a.y)
                {
                    g_Shared[p1] = b;
                    g_Shared[p2] = a;
                }
            }
            GroupMemoryBarrierWithGroupSync();
        }
    }
    if (hasFirst)
    {
        g_VFXIndexPairsOutput[base] = g_Shared[tid];
    }
    if (hasSecond)
    {
        g_VFXIndexPairsOutput[base + 256u] = g_Shared[tid + 256u];
    }
}
