/*
 * Typed UAV store probe. Compile with fxc (/T cs_5_0) and one of:
 *   K_F1 K_F2 K_F3 K_F4  (float / float2 / float3 / float4 element)
 *   K_U1 K_U2 K_U4       (uint ...)
 *   K_I1 K_I2 K_I4       (int ...)
 *
 * Element i, component c:
 *   float family: 0.25 * ((i + c) % 5)      -> 0, 0.25, 0.5, 0.75, 1 (exact in every format)
 *   uint family:  i * 3 + c * 7 + 1
 *   int family:   i * 3 - 20 + c * 5
 */

#if defined(K_F1)
typedef float Elem;
#define MAKE_ELEM(i) float(0.25f * float(((i) + 0u) % 5u))
#elif defined(K_F2)
typedef float2 Elem;
#define MAKE_ELEM(i) float2(0.25f * float(((i) + 0u) % 5u), 0.25f * float(((i) + 1u) % 5u))
#elif defined(K_F3)
typedef float3 Elem;
#define MAKE_ELEM(i) float3(0.25f * float(((i) + 0u) % 5u), 0.25f * float(((i) + 1u) % 5u), 0.25f * float(((i) + 2u) % 5u))
#elif defined(K_F4)
typedef float4 Elem;
#define MAKE_ELEM(i) float4(0.25f * float(((i) + 0u) % 5u), 0.25f * float(((i) + 1u) % 5u), 0.25f * float(((i) + 2u) % 5u), 0.25f * float(((i) + 3u) % 5u))
#elif defined(K_U1)
typedef uint Elem;
#define MAKE_ELEM(i) ((i) * 3u + 1u)
#elif defined(K_U2)
typedef uint2 Elem;
#define MAKE_ELEM(i) uint2((i) * 3u + 1u, (i) * 3u + 8u)
#elif defined(K_U4)
typedef uint4 Elem;
#define MAKE_ELEM(i) uint4((i) * 3u + 1u, (i) * 3u + 8u, (i) * 3u + 15u, (i) * 3u + 22u)
#elif defined(K_I1)
typedef int Elem;
#define MAKE_ELEM(i) (int(i) * 3 - 20)
#elif defined(K_I2)
typedef int2 Elem;
#define MAKE_ELEM(i) int2(int(i) * 3 - 20, int(i) * 3 - 15)
#elif defined(K_I4)
typedef int4 Elem;
#define MAKE_ELEM(i) int4(int(i) * 3 - 20, int(i) * 3 - 15, int(i) * 3 - 10, int(i) * 3 - 5)
#else
#error "no K_* element type defined"
#endif

RWBuffer<Elem> dst : register(u0);

[numthreads(16, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID)
{
    dst[tid.x] = MAKE_ELEM(tid.x);
}
