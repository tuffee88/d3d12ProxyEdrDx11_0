cbuffer VisualEffectSortCBuffer : register(b5)
{
    int4 g_JobParams;
};
RWBuffer<uint> g_VFXInstanceArgsOutput : register(u0);
RWStructuredBuffer<uint2> g_VFXIndexPairsOutput : register(u2);

[numthreads(256, 1, 1)]
void CSMain(uint3 groupId : SV_GroupID, uint3 tid3 : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    uint count = g_VFXInstanceArgsOutput[4] / 6u;
    uint idx = groupId.x * 256u + tid;
    uint mask = ((uint)g_JobParams.x - 1u) & idx;
    uint p1 = (idx - mask) << 1;
    uint p2 = p1 + (uint)g_JobParams.y + (uint)(g_JobParams.z * (int)mask);
    if (p2 < count)
    {
        uint i1 = p1 + mask;
        uint2 a = g_VFXIndexPairsOutput[i1];
        uint2 b = g_VFXIndexPairsOutput[p2];
        if (b.y < a.y)
        {
            g_VFXIndexPairsOutput[i1] = b;
            g_VFXIndexPairsOutput[p2] = a;
        }
    }
}
