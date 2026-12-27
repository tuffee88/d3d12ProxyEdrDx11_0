/*
 * Typed UAV load probe. Compile with fxc (/T cs_5_0) and one of the K_* defines
 * (same set as typed_store.hlsl).
 *
 * Reads element tid.x from the typed UAV at u0 and writes the raw 32-bit lane bits
 * of each component into element (tid.x * 4 + c) of the R32_UINT typed UAV at u1.
 */

#if defined(K_F1)
typedef float Elem;
#define NC 1
#define GET(e, c) (e)
#elif defined(K_F2)
typedef float2 Elem;
#define NC 2
#define GET(e, c) (e)[c]
#elif defined(K_F3)
typedef float3 Elem;
#define NC 3
#define GET(e, c) (e)[c]
#elif defined(K_F4)
typedef float4 Elem;
#define NC 4
#define GET(e, c) (e)[c]
#elif defined(K_U1)
typedef uint Elem;
#define NC 1
#define GET(e, c) (e)
#elif defined(K_U2)
typedef uint2 Elem;
#define NC 2
#define GET(e, c) (e)[c]
#elif defined(K_U4)
typedef uint4 Elem;
#define NC 4
#define GET(e, c) (e)[c]
#elif defined(K_I1)
typedef int Elem;
#define NC 1
#define GET(e, c) (e)
#elif defined(K_I2)
typedef int2 Elem;
#define NC 2
#define GET(e, c) (e)[c]
#elif defined(K_I4)
typedef int4 Elem;
#define NC 4
#define GET(e, c) (e)[c]
#else
#error "no K_* element type defined"
#endif

uint BitsOf(float v) { return asuint(v); }
uint BitsOf(uint v) { return v; }
uint BitsOf(int v) { return (uint)v; }

RWBuffer<Elem> src : register(u0);
RWBuffer<uint> dst : register(u1);

[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    Elem e = src[tid.x];
    uint base = tid.x * 4u;
    dst[base + 0u] = BitsOf(GET(e, 0u));
#if NC >= 2
    dst[base + 1u] = BitsOf(GET(e, 1u));
#endif
#if NC >= 3
    dst[base + 2u] = BitsOf(GET(e, 2u));
#endif
#if NC >= 4
    dst[base + 3u] = BitsOf(GET(e, 3u));
#endif
}
