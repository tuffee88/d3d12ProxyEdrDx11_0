cbuffer TriSortBitonicCBuffer : register(b5)
{
    int4 g_JobParams;
};
RWStructuredBuffer<uint2> g_PreSortOutput : register(u0);

[numthreads(256, 1, 1)]
void CSMain(uint3 groupId : SV_GroupID, uint3 tid3 : SV_GroupThreadID, uint tid : SV_GroupIndex)
{
    uint idx = groupId.x * 256u + tid;
    uint mask = ((uint)g_JobParams.x - 1u) & idx;
    uint p1 = (idx - mask) << 1;
    uint p2 = p1 + (uint)g_JobParams.y + (uint)(g_JobParams.z * (int)mask);
    if (p2 < (uint)g_JobParams.w)
    {
        uint i1 = p1 + mask;
        uint2 a = g_PreSortOutput[i1];
        uint2 b = g_PreSortOutput[p2];
        if (b.y < a.y)
        {
            g_PreSortOutput[i1] = b;
            g_PreSortOutput[p2] = a;
        }
    }
}
