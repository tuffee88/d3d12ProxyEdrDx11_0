/*
 * FL 12_0 mandatory sub-32-bit typed-load lowering stand-in
 * (see tests/caps_probe_hoist_fl12_design.md).
 *
 * Each original sub-32-bit typed buffer load is lowered to raw scalar R32_UINT
 * loads over the same byte span (source view remapped to R32_UINT), followed by
 * shader-side unpack/decode to the original component raw bits. Destination
 * layout matches typed_load.hlsl: dst[tid.x*4 + c] as R32_UINT.
 *
 * Compile with fxc (/T cs_5_0) and one of the 12 K_R* defines.
 */

RWBuffer<uint> src : register(u0);
RWBuffer<uint> dst : register(u1);

#if defined(K_R16G16B16A16_FLOAT) || defined(K_R16_FLOAT)
#define DECODE_F16 1
#elif defined(K_R16G16B16A16_UINT) || defined(K_R16_UINT)
#define DECODE_U16 1
#elif defined(K_R16G16B16A16_SINT) || defined(K_R16_SINT)
#define DECODE_S16 1
#elif defined(K_R8G8B8A8_UNORM) || defined(K_R8_UNORM)
#define DECODE_UNORM8 1
#elif defined(K_R8G8B8A8_UINT) || defined(K_R8_UINT)
#define DECODE_U8 1
#elif defined(K_R8G8B8A8_SINT) || defined(K_R8_SINT)
#define DECODE_S8 1
#else
#error "no K_R* format defined"
#endif

uint HalfToFloatBits(uint h)
{
    uint sign = (h & 0x8000u) << 16;
    uint exp = (h >> 10) & 0x1Fu;
    uint mant = h & 0x3FFu;
    if (exp == 0u)
    {
        if (mant == 0u)
        {
            return sign;
        }
        uint e = 113u;
        while ((mant & 0x400u) == 0u)
        {
            mant <<= 1;
            e -= 1u;
        }
        mant &= 0x3FFu;
        return sign | (e << 23) | (mant << 13);
    }
    if (exp == 31u)
    {
        return sign | 0x7F800000u | (mant << 13);
    }
    return sign | ((exp + 112u) << 23) | (mant << 13);
}

uint Decode16(uint h)
{
#if defined(DECODE_F16)
    return HalfToFloatBits(h);
#elif defined(DECODE_U16)
    return h;
#else
    int s = int(h);
    if (h >= 0x8000u) s -= 0x10000;
    return uint(s);
#endif
}

uint Decode8(uint b)
{
#if defined(DECODE_UNORM8)
    float f = float(b) / 255.0f;
    return asuint(f);
#elif defined(DECODE_U8)
    return b;
#else
    int s = int(b);
    if (b >= 0x80u) s -= 0x100;
    return uint(s);
#endif
}

[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    uint base = tid.x * 4u;
#if defined(K_R8G8B8A8_UNORM) || defined(K_R8G8B8A8_UINT) || defined(K_R8G8B8A8_SINT)
    uint w = src[tid.x];
    dst[base + 0u] = Decode8(w & 0xFFu);
    dst[base + 1u] = Decode8((w >> 8) & 0xFFu);
    dst[base + 2u] = Decode8((w >> 16) & 0xFFu);
    dst[base + 3u] = Decode8((w >> 24) & 0xFFu);
#elif defined(K_R16G16B16A16_FLOAT) || defined(K_R16G16B16A16_UINT) || defined(K_R16G16B16A16_SINT)
    uint w0 = src[tid.x * 2u];
    uint w1 = src[tid.x * 2u + 1u];
    dst[base + 0u] = Decode16(w0 & 0xFFFFu);
    dst[base + 1u] = Decode16(w0 >> 16);
    dst[base + 2u] = Decode16(w1 & 0xFFFFu);
    dst[base + 3u] = Decode16(w1 >> 16);
#elif defined(K_R16_FLOAT) || defined(K_R16_UINT) || defined(K_R16_SINT)
    uint w = src[tid.x >> 1u];
    uint h = (tid.x & 1u) ? (w >> 16) : (w & 0xFFFFu);
    dst[base + 0u] = Decode16(h);
#elif defined(K_R8_UNORM) || defined(K_R8_UINT) || defined(K_R8_SINT)
    uint w = src[tid.x >> 2u];
    uint b = (w >> ((tid.x & 3u) * 8u)) & 0xFFu;
    dst[base + 0u] = Decode8(b);
#endif
}
