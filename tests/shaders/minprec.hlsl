/*
 * Min-precision (min16float) shader probe. Compile with fxc (/T cs_5_0 /E main).
 *   a = tid * 0.5 + 1, out = a * a   (exact in both fp16 and fp32 for tid 0..15)
 * The spec allows min precision types to be promoted to full fp32 precision, so this
 * is expected to run on cards that report MinPrecisionSupport = NONE.
 */

RWByteAddressBuffer outb : register(u0);

[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    min16float a = min16float(tid.x) * min16float(0.5f) + min16float(1.0f);
    min16float b = a * a;
    outb.Store(tid.x * 4u, asuint(float(b)));
}
