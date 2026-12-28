# caps_probe -- FL 12_0 UAV-only forced sample count and target-independent rasterization probes (design)

Opt-in, self-contained probes for the two implicit FL 12_0 mandatory rows that
were not individually exercised by E1 or the tiled-resources matrix:

1. **Maximum forced sample count for UAV-only rendering**: 8 at FL 11_0, 16 at
   FL 12_0.
2. **Target-independent rasterization (TIR)**: mandatory at FL 11_1 and FL 12_0,
   not mandatory at FL 11_0.

Two new cases (`fl12_uav_forced_samples` and `fl12_tir`) are added and nothing in
the proxy, the report-only `tiled_tier_check`, or any existing E1/E2/SFI0/hoist/
tiled case changes. The default `run_caps_probe.bat` schedule is unchanged: the
new matrix is opt-in via `--fl12-raster`, and naming either case with `--case`
auto-enables that matrix.

## Scope and row semantics

- The probe exercises rasterizer `ForcedSampleCount` values `0, 1, 4, 8, 16`,
  covering the FL 11_0 maximum (8) and the FL 12_0 maximum (16). Exercising the
  two rows requires `SampleDesc.Count = 1` and no depth/stencil-bound
  multisampling; with no RTV/DSV bound, D3D12 requires `SampleDesc.Count` 0 or
  1, so 1 is used.
- UAV-only rendering: a graphics PSO with `NumRenderTargets = 0`, no DSV, and a
  PS that writes `SV_Coverage` into a UAV must accept and correctly report the
  forced sample mask up to the feature-level maximum. At FL 11_0 the maximum is
  8; at FL 12_0 (and above) it is 16.
- TIR: a graphics PSO with one single-sampled R32_UINT RTV, no DSV, depth
  disabled, and pixel-frequency shading. With forced sample count > 1 the
  rasterizer must shade at the forced sample positions and report the coverage
  mask through `SV_Coverage`, independent of the single-sampled render target.
- No proxy behavior is changed; the probes only observe behavior through the
  loaded D3D12 module (system `d3d12.dll` or a fixture-local proxy with E2
  overrides).

## Case 1: `fl12_uav_forced_samples`

Setup:

- Root signature: one 32-bit-constants root parameter (register `b0`, 4 values)
  plus a descriptor table with one UAV range at `u0`.
- Graphics PSO: VS `g_sh_fl12_raster_vs`, PS `g_sh_fl12_uav_samples_ps`,
  `NumRenderTargets = 0`, `DSVFormat = UNKNOWN`, depth disabled/stencil off,
  blend state valid but blending disabled, cull none, fill solid, topology
  triangle, `SampleDesc.Count = 1`, `Quality = 0`, `ForcedSampleCount = fsc`.
- PS writes `g_out[y * 4 + x] = coverage` for a 4x4 viewport/scissor.
- A 16-element structured UAV (stride 4, 64 bytes) is first initialized with a
  `0xDEADBEEF` sentinel via an upload copy, then transitioned to unordered
  access; after the draw a UAV barrier is issued and the buffer is copied to a
  readback buffer.

Test matrix: `ForcedSampleCount` in `{0, 1, 4, 8, 16}`. Each PSO is created
separately, then one 4x4 draw is executed (3-vertex full-screen triangle from
the VS when `g_xMax = 1.0`). Expected coverage for every one of the 16 pixels:

| ForcedSampleCount | Expected mask |
|---|---|
| 0 | `0x1` |
| 1 | `0x1` |
| 4 | `0xF` |
| 8 | `0xFF` |
| 16 | `0xFFFF` |

Classification and verdict:

- Root-signature creation failure is recorded as `REJECT_SIG` (or maps to
  `TDR` if the device was removed).
- PSO creation failure other than device removal is recorded per count and
  classified `REJECT_PSO` if nothing else is wrong.
- A device removal or fence timeout during PSO creation/draw/readback maps to
  `DEVICE_REMOVED` / `TIMEOUT` with the distinct `TDR` verdict.
- ForcedSampleCount 0 baseline wrong (when not rejected) or 0/1 PSO rejected is
  a `HARNESS_ERROR` (the probe itself failed).
- Classification precedence: any accepted-but-wrong count -> `OK_INCORRECT`;
  else any rejection -> `REJECT_PSO`; else `OK_CORRECT`.
- Reported max FL < 12_0: verdict comes from `VerdictFromExperiment`
  (observational; PASS for clean reject/wrong). Reported max FL >= 12_0
  (including an E2 overlay reporting 12_0): `VerdictFromExpectation(true, cls)`,
  so anything other than `OK_CORRECT` is `CONTRADICTS_REPORT`.

## Case 2: `fl12_tir`

Setup:

- Root signature: one 32-bit-constants root parameter (register `b0`, 4 values);
  `g_xMax` selects the VS geometry.
- Graphics PSO: VS `g_sh_fl12_raster_vs`, PS `g_sh_fl12_tir_ps`,
  `NumRenderTargets = 1`, `RTVFormats[0] = R32_UINT`, `DSVFormat = UNKNOWN`,
  depth disabled/stencil off, `SampleDesc.Count = 1`, `Quality = 0`,
  `ForcedSampleCount = fsc`.
- Each pass creates a fresh 1x1 R32_UINT RTV (with a clear value), transitions
  it to `RENDER_TARGET`, clears to 0, draws, transitions to `COPY_SOURCE`, and
  copies the 1x1 texel to a readback buffer with `RowPitch = 256`. PS writes
  `SV_Coverage` to `SV_Target0`.

For each PSO two draws are executed:

1. **Full coverage**: `g_xMax = 1.0`, oversized triangle (3 vertices) covering
   the whole viewport. Expected `SV_Coverage` equals the full mask `1 << fsc`
   (`0x1`, `0x1`, `0xF`, `0xFF`, `0xFFFF` for `0, 1, 4, 8, 16`).
2. **Sub-pixel strip**: `g_xMax = -0.1`, left strip quad (6 vertices) covering
   x in `[-1, -0.1]`, i.e. 45% of the 1x1 target. At `ForcedSampleCount` 0/1
   no sample center is covered, so coverage must be 0. At forced sample counts
   4/8/16 some (but not all) forced samples must be covered: coverage must be
   nonzero, must not equal the full mask, and must be a subset of the full mask
   (the exact partial bit pattern is implementation-defined and observed on the
   Intel positive control as e.g. `0x8416` at 16).

Test matrix: `ForcedSampleCount` in `{0, 1, 4, 8, 16}`.

Classification and verdict:

- Root-signature creation failure is recorded as `REJECT_SIG` (or maps to
  `TDR` if the device was removed).
- PSO rejection is recorded per count; accepted-but-wrong full or strip
  coverage marks the count wrong. Classification precedence is the same as the
  UAV case (`OK_INCORRECT` over `REJECT_PSO` over `OK_CORRECT`).
- ForcedSampleCount 0 baseline mismatch is a `HARNESS_ERROR`.
- Device removal/timeout maps to `DEVICE_REMOVED`/`TIMEOUT` with the distinct
  `TDR` verdict.
- TIR is mandatory at FL 11_1 and above: reported max FL >= 11_1 (including
  Intel 12_1 and an E2 overlay reporting 12_0) uses
  `VerdictFromExpectation(true, cls)`; reported FL 11_0 uses
  `VerdictFromExperiment` (observational PASS).

## Shaders and implementation files

- `tests/shaders/fl12_raster_vs.hlsl`: single VS selecting the oversized
  full-screen triangle or the left strip quad from `g_xMax`; compiled to SM 5_0
  blob `g_sh_fl12_raster_vs`.
- `tests/shaders/fl12_uav_samples_ps.hlsl`: PS 5_0 writing `SV_Coverage` into
  `RWStructuredBuffer<uint> g_out` at `u0`; blob `g_sh_fl12_uav_samples_ps`.
- `tests/shaders/fl12_tir_ps.hlsl`: PS 5_0 writing `SV_Coverage` to
  `SV_Target0`; blob `g_sh_fl12_tir_ps`.
- `tests/generated/shaders_generated.h`: regenerated precompiled blobs.
- `tests/shaders/build_shaders.bat`: fxc rules for the three blobs (CRLF kept).
- `tests/caps_probe.cpp`: root-signature/PSO/pass helpers and the two cases,
  registered in `RunMain`; no `d3d12.lib` import (exports resolved dynamically).
- `tests/run_caps_probe.bat`: `--fl12-raster` opt-in matrix,
  `:fl12_raster_matrix`, and `--case` auto-enable for both case names (CRLF
  kept).
- `tests/caps_probe_fl12_raster_findings.md`: results on K6000, Intel UHD 630
  positive control, and the E2 overlay fixture.

## Matrix and usage

Matrix: 2 cases x debug off/on = 4 runs per adapter (plus the standard controls
and baseline cases scheduled by the driver).

```bat
rem K6000 (system D3D12)
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --fl12-raster ^
  --results build\caps_fl12_results_k6000

rem Intel UHD 630 positive control
tests\run_caps_probe.bat --vendor 0x8086 --device 0x3E98 --fl12-raster ^
  --results build\caps_fl12_results_intel

rem K6000 through the E2 overlay fixture claiming FL 12_0
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set ^
  --fl12-raster --results build\caps_fl12_overlay_results_k6000_fl12_typed_set

rem single case (--case auto-enables the FL 12_0 raster matrix filter)
tests\run_caps_probe.bat --case fl12_tir --vendor 0x10DE --device 0x103A
```

Durable results: `<results>\ledger.txt`, `<results>\cases\<key>.txt`,
`<results>\console\<key>.out`; one key per case and debug mode
(`<case>_debug_off` / `<case>_debug_on`).
