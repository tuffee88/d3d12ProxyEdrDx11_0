/*
 * Hoist-patch POC: scalar R32 typed-load shader (see tests/caps_probe_hoist_design.md).
 *
 * Stands in for a DXBC/DXIL-lowered shader: each original multi-component vector
 * element i is read as NC scalar R32 loads at indices i*NC + c from a scalar R32
 * view whose NumElements is multiplied by NC, then written bit-exactly to the
 * R32_UINT destination at lanes tid.x*4 + c (same output layout as typed_load.hlsl).
 *
 * Compile with fxc (/T cs_5_0) and one of K_F2/K_U2/K_I2/K_F4/K_U4/K_I4.
 */

#if defined(K_F2)
typedef float Elem;
#define NC 2
#elif defined(K_F4)
typedef float Elem;
#define NC 4
#elif defined(K_U2)
typedef uint Elem;
#define NC 2
#elif defined(K_U4)
typedef uint Elem;
#define NC 4
#elif defined(K_I2)
typedef int Elem;
#define NC 2
#elif defined(K_I4)
typedef int Elem;
#define NC 4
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
    uint base = tid.x * 4u;
    uint si = tid.x * NC;
    dst[base + 0u] = BitsOf(src[si + 0u]);
#if NC >= 2
    dst[base + 1u] = BitsOf(src[si + 1u]);
#endif
#if NC >= 3
    dst[base + 2u] = BitsOf(src[si + 2u]);
#endif
#if NC >= 4
    dst[base + 3u] = BitsOf(src[si + 3u]);
#endif
}
