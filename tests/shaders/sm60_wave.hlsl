/*
 * Shader model 6.0 wave ops probe. Compile with dxc (/T cs_6_0 /E main).
 * One group of 32 threads:
 *   out[tid].x = WaveActiveSum(lane + 1)                     == 528
 *   out[tid].y = WaveReadLaneAt(lane * 3 + 1, 31 - lane)     == (31 - lane) * 3 + 1
 */

RWByteAddressBuffer outb : register(u0);

[numthreads(32, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint lane = WaveGetLaneIndex();
    uint sum = WaveActiveSum(lane + 1u);
    uint read = WaveReadLaneAt(lane * 3u + 1u, 31u - lane);
    outb.Store2(tid.x * 8u, uint2(sum, read));
}
