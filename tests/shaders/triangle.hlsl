/*
 * Canonical VS/PS typed-UAV-load triangle (see tests/triangle_demo.cpp).
 *
 * The triangle geometry comes from an ordinary POSITION vertex buffer, while
 * the per-vertex colors are fetched with a typed UAV load from `src`:
 *
 *   K_VECTOR (vs_5_0): RWBuffer<float4> src view, format R32G32B32A32_FLOAT[3].
 *       This is the "original" shader from the typed-load investigations. fxc
 *       stamps SFI0 (0x800 = TYPED_UAV_LOAD_ADDITIONAL_FORMATS). K6000 rejects
 *       it at PSO creation with E_INVALIDARG (+ debug message 622); Intel UHD
 *       630 accepts it and draws the expected RGB triangle.
 *
 *   K_HOIST (vs_5_0): scalar-R32 lowering stand-in. Four raw scalar loads per
 *       vertex color from RWBuffer<float> src (patched view R32_FLOAT[12] over
 *       the same 48-byte span). No 0x800 SFI0 bit. Accepted by K6000 with no
 *       debug errors and reproduces the original color bits.
 *
 *   K_PS (ps_5_0): trivial pass-through pixel shader shared by all modes.
 *
 * Compile (via tests\shaders\build_shaders.bat):
 *   fxc /T vs_5_0 /E main /D K_VECTOR=1 triangle.hlsl -> g_sh_tri_orig_vs
 *   fxc /T vs_5_0 /E main /D K_HOIST=1  triangle.hlsl -> g_sh_tri_hoist_vs
 *   fxc /T ps_5_0 /E main /D K_PS=1     triangle.hlsl -> g_sh_tri_ps
 *
 * Mode 2 of the demo (the authentic "wrong lowering" finding) compiles a
 * second copy of the K_VECTOR blob at runtime: the SFI0 0x800 flag is cleared
 * and the DXBC container checksum is recomputed (dxbc_strip.h). On K6000 the
 * PSO is accepted and the UMD executes the load on its degraded scalar
 * raw-dword path, returning (raw dword 0, 0, 0, 1) per element. With vertex
 * colors (R, G, B) that keeps only the red channel, so the triangle turns
 * red-to-black instead of the expected RGB gradient. On Intel the stripped
 * blob still executes the full vector load correctly (positive control).
 */

struct VSOut
{
    float4 pos   : SV_Position;
    float4 color : COLOR0;
};

#if defined(K_PS)

float4 main(VSOut i) : SV_Target0
{
    return i.color;
}

#else

#if defined(K_VECTOR)
// Original typed vector load: one float4 element per vertex.
RWBuffer<float4> src : register(u0);
#elif defined(K_HOIST)
// Lowered scalar-R32 load: four R32_FLOAT elements per original float4.
RWBuffer<float> src : register(u0);
#else
#error "define K_VECTOR, K_HOIST or K_PS"
#endif

VSOut main(uint vid : SV_VertexID, float3 pos : POSITION)
{
    VSOut o;
    o.pos = float4(pos, 1.0f);

#if defined(K_VECTOR)
    o.color = src[vid];
#else
    // Component layout matches the view remap: R32G32B32A32_FLOAT[3] ->
    // R32_FLOAT[12]; element vid's components live at src[vid*4 + 0..3].
    const uint base = vid * 4u;
    o.color = float4(
        src[base + 0u],
        src[base + 1u],
        src[base + 2u],
        src[base + 3u]);
#endif

    return o;
}

#endif
