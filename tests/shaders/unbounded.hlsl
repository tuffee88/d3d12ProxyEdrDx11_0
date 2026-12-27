/*
 * Unbounded UAV descriptor range probe (binding tier 3 feature).
 * Compile with fxc (/T cs_5_1 /E main /enable_unbounded_descriptor_tables).
 *
 * outb at u0 (root UAV); unbounded input array at u1 (descriptor table, binding tier 3
 * feature). Reads uavs[0] and uavs[1], sums them and writes to outb[i]. Input k,
 * thread i holds (k * 1000 + i).
 */

RWBuffer<uint> outb : register(u0);
RWBuffer<uint> uavs[] : register(u1);

[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    outb[tid.x] = uavs[0][tid.x] + uavs[1][tid.x];
}
