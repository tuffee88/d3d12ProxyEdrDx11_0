/*
 * UAV slot count probe. Compile with fxc (/T cs_5_0) and /D UINPUTS=<slots - 1>.
 *
 * Uses <slots> UAV registers in total: outb at u0 (1 UAV) plus the input array
 * at u1 (UINPUTS UAVs). Input k, thread i holds (k * 1000 + i); the shader sums
 * all inputs and writes the sum to outb[i].
 */

RWBuffer<uint> outb : register(u0);
RWBuffer<uint> uavs[UINPUTS] : register(u1);

[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint sum = 0u;
    for (uint k = 0u; k < (uint)UINPUTS; k++)
    {
        sum += uavs[k][tid.x];
    }
    outb[tid.x] = sum;
}
