/*
 * Shader model 6.0 64-bit integer probe. Compile with dxc (/T cs_6_0 /E main).
 *   a = tid * 0x100000003 + 0x123456789
 *   r = a * 3 + (a << 5) + (a >> 7)
 *   out[tid] = { low 32 bits of r, high 32 bits of r }
 */

RWByteAddressBuffer outb : register(u0);

[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint64_t a = uint64_t(tid.x) * 0x100000003ull + 0x123456789ull;
    uint64_t r = a * 3ull + (a << 5) + (a >> 7);
    uint lo = uint(r & 0xffffffffull);
    uint hi = uint(r >> 32);
    outb.Store2(tid.x * 8u, uint2(lo, hi));
}
