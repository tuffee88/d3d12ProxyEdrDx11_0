# caps_probe -- Functional Tiled Resources Tier 1 / Tier 2 probes (design)

Opt-in, self-contained functional probes for the remaining FL 12_0 mandatory gap:
Tiled Resources Tier 2 semantics on hardware that reports only Tier 1. They add
eleven new cases: the six original Tier 1/2 cases, four Step 2 BC/unmapped-mip
cases, and one dummy-mapped mitigation-equivalent BC case. They change nothing
in the proxy, the report-only `tiled_tier_check`
case, or any existing E1/E2/SFI0/hoist case. The default `run_caps_probe.bat`
schedule is unchanged.

## Scope

FL 12_0 requires `TiledResourcesTier >= 2`. E1 only recorded the reported tier
(K6000: Tier 1, Intel UHD 630: Tier 3); it did not exercise tiling behavior.
These probes exercise the baseline and each Tier 2 delta functionally, with plain
shader controls where possible so a Tier 1-only card is judged on what it can
actually run:

1. **Tier 1 baseline** (`tiled_t1_baseline`): reserved 256x256 R8G8B8A8_UNORM
   (2x2 standard tiles) fully mapped into a tile pool, initialized via copy
   footprints, sampled at the four tile centers; expected red / green / blue /
   yellow quadrants.
2. **Base mip level** (Tier 2, `tiled_t2_nonpacked_mip`): 384x384 R8G8B8A8_UNORM
   with 3 mips. Mip 1 (192x192) is at least one standard 128x128 tile, so Tier 2
   requires it to be non-packed (its subresource tiling must cover >= 1 tile in
   both width and height). Mip 2 (96x96) may legally be packed on Tier 2, so
   `NumPackedMips > 0` alone is not treated as a failure. Content check: mip 0
   (red) sampled through the plain sampler shader, and mip 1 (blue) read directly
   through an SRV `Load(96, 96, 1)` shader to isolate the tiled subresource from
   sampler LOD filtering.
3. **NULL tile read/write semantics** (Tier 2, `tiled_t2_null`): 128x128
   R32G32B32A32_FLOAT (64x64 tiles -> 2x2 tiles). All 4 tiles are initialized
   mapped, then 3 tiles are mapped and the bottom-right tile is left NULL. Four
   quadrant reads must return (0.25, 0.5, 0.75, 1) for mapped tiles and zero for
   the NULL tile. Then a UAV write to a mapped tile must persist (red), and a UAV
   write to the NULL tile must be discarded (readback stays zero).
4. **LOD clamp and status shader instructions** (Tier 2, `tiled_t2_clamp_status`):
   - clamp sub-test: 256x256 R8G8B8A8_UNORM, 2 mips (mip 0 red, mip 1 blue),
     static sampler `MaxLOD=1`; the pixel shader samples with explicit `clamp`
     0 and 1 plus a status feedback value and writes color (RT0) and
     `CheckAccessFullyMapped` (RT1). `clamp=0` must return red, `clamp=1` blue,
     both with status true.
   - status sub-test: 256x256 R8G8B8A8_UNORM 1 mip (2x2 tiles), initialized all
     mapped then 3 mapped + 1 NULL; a compute shader uses `SampleLevel` with
     status feedback. Mapped quadrants must be green with status true; the NULL
     quadrant must be zero with status false.
   - Both sub-tests run independently: a rejected clamp PSO is recorded and the
     status compute sub-test still runs (and vice versa).
5. **Min/Max sampler filters** (Tier 2, `tiled_t2_minmax`, also mandatory at FL
   12_0 through the Tier 2 gap): 128x128 R8G8B8A8_UNORM single tile with a 2x2
   distinct texel block at (0..1, 0..1) and uniform (0.5, 0.5, 128/255, 1)
   elsewhere. A plain pixel shader samples at (1/128, 1/128) (pixel 0,0, no
   texel stepping) with three static sampler filters: `MIN_MAG_MIP_LINEAR`
   control (expected r=g=96/255), `MINIMUM_MIN_MAG_MIP_LINEAR` (expected
   r=g=0), `MAXIMUM_MIN_MAG_MIP_LINEAR` (expected r=g=192/255); b=128/255, a=1.
   A failed linear control with no rejection is a harness error.
6. **Representative formats, arrays, and edge sampling** (Tier 2,
   `tiled_t2_formats_arrays`):
   - 3 formats, each sized as 2x2 standard tiles: R8G8B8A8_UNORM (128x128 tile,
     4 tiles), R16G16B16A16_FLOAT (128x64 tile, 4 tiles), R32G32B32A32_FLOAT
     (64x64 tile, 4 tiles). Tile shapes come from `GetResourceTiling` (logged,
     not assumed). Contents: uniform (0.25, 0.5, 0.75, 1) with corner texels
     red (0,0), green (w-1,0), blue (0,h-1), yellow (w-1,h-1). Probes sample the
     four corner texel centers and the image center with the plain compute
     shader.
   - texture array: 256x256x2 R8G8B8A8_UNORM, both slices (8 tiles) mapped;
     slice 0 is red in the top-left quadrant, slice 1 is green in the top-left
     quadrant and blue elsewhere. The plain array compute shader checks slice 0
     red, slice 1 green, and slice 1 blue at the far corner.
   - Tier 2 status pass on the same array: the array shader with status
     feedback samples slice 1 top-left and requires green + status true.
   - Rejection sources are separated into setup (`formats_ok`, `array_ok`,
     `setup_rejected`) and status (`array_status_ok`, `status_rejected`).
7. **BC format tiled mapping** (`tiled_t2_bc_mapall`): seven 256x256 single-mip
   BC formats (BC1_UNORM, BC1_UNORM_SRGB, BC4_UNORM, BC5_UNORM, BC5_SNORM,
   BC7_UNORM, BC7_UNORM_SRGB), each fully mapped and initialized with constant
   4x4 BC blocks in four quadrants; a plain compute shader samples the quadrant
   centers and compares against the quantized block colors (sRGB-decoded for
   sRGB views). BC5_SNORM covers format 84 from the DeathLoop trace; BC5_UNORM
   is kept as its sibling control.
8. **BC packed-tail mapping** (`tiled_t2_bc_packed_tail`): 1024x1024 BC4_UNORM,
   9 mips. A full-map baseline checks mip 0; a second reserved resource maps
   only the packed-mip tail reported by `GetResourceTiling` (one packed tile at
   start tile 10 on K6000/Intel), uploads only the packed tail subresources, and
   loads the coarsest packed mip expecting the tail content. Records whether the
   tail is `packed` or the fallback `coarsest_mip` case.
9. **Never-mapped high-resolution BC mip** (`tiled_t2_bc_nevermapped_mip`):
   1024x1024 BC4_UNORM, 9 mips; maps and initializes only the packed tail,
   verifies the packed-tail read works, then samples mip 0 (never mapped) and
   loads mip 0 via SRV. Tier 2+ semantics expect zero RGB with alpha 1; on Tier 1
   hardware the outcome is recorded as an experiment (`OK_CORRECT`, wrong
   content, or TDR).
10. **Explicit-NULL high-resolution BC mip** (`tiled_t2_bc_null_mip`): same
    resource and tail setup, but first maps every tile with NULL ranges and then
    maps the packed tail with NONE. Samples/loads high-resolution mip 0 to
    compare explicit-NULL behavior with the never-mapped case.
11. **Dummy-mapped high-resolution BC mip** (`tiled_t2_bc_dummy_mapped_mip`):
    same BC4 resource and packed-tail setup, but maps every non-tail tile to a
    shared zero-filled dummy heap tile (zeroed through a scratch reserved
    resource) and maps the packed tail to dedicated data tile(s); no hardware
    NULL range is used. Mirrors a proxy mapping-substitution mitigation: samples
    and loads high-resolution mip 0 expecting zero RGB with alpha 1 without TDR,
    and verifies the packed-tail load still returns its real content.

## Out of scope / not individually probed

This is a targeted functional gap probe, not a complete tiled-resources
conformance suite. In particular:

- FL 12_0 mandatory rows that were implicit and not individually probed in E1
  are not covered here: **max forced sample count for UAV-only rendering** and
  **target-independent rasterization** are covered separately by the opt-in
  `--fl12-raster` cases (`tests/caps_probe_fl12_raster_design.md`).
- Min/Max filtering was previously an implicit FL 12_0 row tied to the Tiled
  Resources Tier 2 gap; it is now covered by `tiled_t2_minmax`.
- Array NULL slices are not tested in `tiled_t2_formats_arrays` (mapped slices
  only); NULL semantics are covered on 2D textures by `tiled_t2_null`.
- Only 3 representative uncompressed formats, 7 BC formats in map-all, one BC4
  mip chain for packed-tail/unmapped/NULL/dummy-mapped, 1 array layout, and 2D
  textures are exercised. Sparse volume textures, Tier 3 features, buffer tiled resources,
  large tile pools, packed-mip streaming, and performance are not covered.
- No probe-specific proxy changes: the probes only observe behavior through the
  loaded D3D12 module (system `d3d12.dll` or a fixture-local proxy with E2
  overrides).

## Tier gating and verdicts

- All eleven cases skip with `SKIPPED_TILED_NOT_SUPPORTED` when reported
  `TiledResourcesTier < 1`.
- Tier 1 hardware (`TiledResourcesTier < 2`): `tiled_t1_baseline` uses
  `VerdictFromExpectation(true, cls)` because the Tier 1 baseline is mandatory
  at Tier 1. The ten Tier 2/BC cases use `VerdictFromExperiment(cls)`:
  clean rejection/incorrect/TDR results are recorded as observations (`PASS`
  verdict) rather than contradictions of the card's Tier 1 report. Device
  removal still maps to the `TDR` verdict.
- Tier 2+ hardware, or an E2 overlay reporting Tier 2+: the Tier 2 cases use
  `VerdictFromExpectation(true, cls)`: `OK_CORRECT` -> `PASS`,
  `OK_INCORRECT` / `REJECT_*` -> `CONTRADICTS_REPORT`. Device removal is kept
  as the distinct `TDR` verdict (`classification=DEVICE_REMOVED`) rather than
  folded into `CONTRADICTS_REPORT`.
- Plain vs status-capable shaders: `tiled_sample_plain`,
  `tiled_sample_array_plain`, `tiled_plain_ps` contain no tiled-resources shader
  ops and are used for Tier 1 controls and Tier 1-valid mapped-content checks.
  Status/clamp-capable variants (`tiled_sample`, `tiled_sample_array`,
  `tiled_clamp_status_ps`) are used only in Tier 2 status/LOD-clamp sub-tests,
  so PSO rejection of those shaders is observed separately from plain content
  sampling.

## Implementation files

- `tests/caps_probe.cpp`: tiled helpers (including BC constant-block
  encode/decode and zero-alpha-one checks), 11 cases, `RunMain` dispatch entries.
- `tests/shaders/tiled_*.hlsl` and generated `g_sh_tiled_*` blobs in
  `tests/generated/shaders_generated.h`.
- `tests/shaders/build_shaders.bat`: fxc rules for the tiled blobs.
- `tests/run_caps_probe.bat`: `--tiled-functional` opt-in matrix; naming any of
  the eleven cases with `--case` auto-enables the matrix.

| Shader source | Blob | Stage | Purpose |
|---|---|---|---|
| `tiled_sample_plain.hlsl` | `g_sh_tiled_sample_plain` | `cs_5_0` | Tier 1/basic 2D sample (`SampleLevel`, no status) |
| `tiled_sample.hlsl` | `g_sh_tiled_sample` | `cs_5_0` | 2D sample with status feedback + `CheckAccessFullyMapped` |
| `tiled_load_mip.hlsl` | `g_sh_tiled_load_mip` | `cs_5_0` | SRV `Load(x, y, mip)` for the mip 1 content check |
| `tiled_sample_array_plain.hlsl` | `g_sh_tiled_sample_array_plain` | `cs_5_0` | plain `Texture2DArray` sample |
| `tiled_sample_array.hlsl` | `g_sh_tiled_sample_array` | `cs_5_0` | array sample with status feedback |
| `tiled_write.hlsl` | `g_sh_tiled_write` | `cs_5_0` | single-texel UAV write for NULL/mapped write test |
| `tiled_fullscreen_vs.hlsl` | `g_sh_tiled_fullscreen_vs` | `vs_5_0` | fullscreen triangle for graphics passes |
| `tiled_plain_ps.hlsl` | `g_sh_tiled_plain_ps` | `ps_5_0` | plain texture sample + constant-true status (`Min/Max` and controls) |
| `tiled_clamp_status_ps.hlsl` | `g_sh_tiled_clamp_status_ps` | `ps_5_0` | `Sample` with explicit clamp + status feedback |

Helpers in `tests/caps_probe.cpp`:

- Reserved resources use `D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE`; tile pools
  are 64 KiB-aligned default heaps with buffers and RT/DS textures denied.
- `MapTiledPrefix` maps a linear prefix of resource tiles to heap tiles
  `[0, mappedTiles)` and leaves the remainder NULL-mapped.
- `QueryTiledTiling` logs `GetResourceTiling` output: tile count, packed-mip
  info, standard tile shape, and per-subresource start/width/height/depth.
- `UploadAndCopyTiledTexture` computes copy footprints with
  `GetCopyableFootprints` (logged) and initializes reserved contents via an
  upload buffer + `CopyTextureRegion`; `InitTiledReservedTexture` executes it.
- Compute passes read/write `float4` structured buffers; graphics passes render
  a fullscreen triangle to two 4x4 R8G8B8A8_UNORM render targets (color, status)
  with readback. For `statusCapable` compute passes the shader writes color at
  output slot `index*2` and status at `index*2+1`.
- BC helpers encode/decode constant 4x4 blocks for BC1/BC4/BC5 (UNORM and
  SNORM)/BC7 (UNORM and sRGB), including sRGB-to-linear expectation and
  `TiledColorZeroAlphaOne` (formats without alpha decode alpha as 1 even for
  NULL/unmapped tiles).
- Per-step `MarkStep` progress markers, debug-message drain, fence timeout, and
  `GetDeviceRemovedReason` checks are shared with the existing probe harness.

## Matrix and usage

Matrix: 11 cases x debug off/on = 22 runs per adapter (plus the standard controls
and baseline cases scheduled by the driver).

```bat
rem K6000 (system D3D12)
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --tiled-functional ^
  --results build\caps_tiled_results_k6000

rem Intel UHD 630 positive control
tests\run_caps_probe.bat --vendor 0x8086 --device 0x3E98 --tiled-functional ^
  --results build\caps_tiled_results_intel

rem K6000 through the E2 overlay fixture claiming FL 12_0 / Tier 2
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set ^
  --tiled-functional --results build\caps_tiled_overlay_results_k6000_fl12_typed_set

rem single case (--case auto-enables the tiled matrix filter)
tests\run_caps_probe.bat --case tiled_t2_null --vendor 0x10DE --device 0x103A
```

Durable results: `<results>\ledger.txt`, `<results>\cases\<key>.txt`,
`<results>\console\<key>.out`; one key per case and debug mode
(`<case>_debug_off` / `<case>_debug_on`).

## Safety envelope

Probe-only, opt-in, one process per case; write-ahead `RUN` markers; durable
ledger/case files; `[CRASHED]` detection and `--retry-crashed`; `--timeout-ms`
default 5000; device-removed reason logged; debug off/on run separately. The
NULL-tile read, never-mapped high-resolution BC mip read, and explicit-NULL BC
mip read on K6000 (and the overlay fixture) trigger a real TDR; the batch driver
waits for recovery before continuing and records those cases as `TDR`.
Batch files remain CRLF.
