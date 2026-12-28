# caps_probe -- probe-only Tier 2 NULL-range dummy-tile POC findings

Probe-only POC described in `tests/caps_probe_tiled_dummy_poc_design.md`; proxy
code, default probe matrices, existing tiled cases, and `TiledTrace` are
unchanged.

## Setup

- Run date: 2026-12-28. Host: Windows 10 19045.
- K6000: vendor `0x10DE`, device `0x103A`, driver R475.14, max FL `11_0`,
  `TiledResourcesTier=1`.
- Intel UHD Graphics 630 positive control: vendor `0x8086`, device `0x3E98`,
  driver `27.20.100.8935`, max FL `12_1`, `TiledResourcesTier=3`.
- E2 overlay fixture: `build/caps_overlay_fixtures/real/fl12_typed_set`
  (`OverrideFeatureLevel=12_0`, `OverrideTypedUavLoad=1`,
  `OverrideTypedUavLoadFormats=set`, `OverrideTiledResourcesTier=2`,
  `OverrideMinPrecision=16bit`), loaded via `--d3d12 proxy --proxy-dir`; reports
  `tiled_resources_tier=2` on the K6000.
- Results roots (gitignored):
  `build/caps_tiled_dummy_poc_results_k6000`,
  `build/caps_tiled_dummy_poc_results_intel`,
  `build/caps_tiled_dummy_poc_overlay_results_k6000_fl12_typed_set`; console logs
  `build/caps_tiled_dummy_poc_results_k6000_console.txt`,
  `build/caps_tiled_dummy_poc_results_intel_console.txt`,
  `build/caps_tiled_dummy_poc_overlay_results_k6000_fl12_typed_set_console.txt`;
  regression log `build/caps_tiled_dummy_poc_regression_console.txt`.

Commands:

```bat
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --tiled-dummy-poc ^
  --results build\caps_tiled_dummy_poc_results_k6000
tests\run_caps_probe.bat --vendor 0x8086 --device 0x3E98 --tiled-dummy-poc ^
  --results build\caps_tiled_dummy_poc_results_intel
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set ^
  --tiled-dummy-poc --results build\caps_tiled_dummy_poc_overlay_results_k6000_fl12_typed_set
tests\run_tests.bat build\bin\Release
```

## Results summary

| Run | Case (debug off = on) | Classification | Verdict |
|---|---|---|---|
| K6000 system (Tier 1) | `tiled_t2_dummy_poc` | `OK_CORRECT` | `PASS` |
| Intel UHD 630 (Tier 3) | `tiled_t2_dummy_poc` | `OK_CORRECT` | `PASS` |
| K6000 + E2 overlay (claims Tier 2) | `tiled_t2_dummy_poc` | `OK_CORRECT` | `PASS` |

All three runs: 7 scheduled, 7 PASS, 0 contradictions, 0 TDR, 0 skipped, 0
harness errors, 0 crashed. Debug off and debug on agree on classification and
detail for every run, with no debug-layer errors or warnings.

## Core sub-test (128x128 R32G32B32A32_FLOAT, 4 tiles)

Identical results on all three adapters/runs:

- 4 tiles; pool of 9 tiles (data `0..3`, zero dummy `4..7`, fresh `8`).
- All 4 baseline quadrant reads correct (`core_baseline_ok=1`).
- Substituting the bottom-right tile with dummy tile 4 (`core_substituted_null_tiles=1`,
  `core_hardware_null_ranges=0`) keeps the 3 mapped quadrants unchanged and
  makes the substituted quadrant read `(0,0,0,0)` (`core_substitute_dummy_zero_ok=1`).
- Remap to fresh tile 8 reads yellow (`core_remap_fresh_ok=1`); remapping back
  to original data tile 3 preserves its blue content
  (`core_remap_old_data_preserved_ok=1`).
- Sharing dummy tile 4 between tiles 1 and 3 makes both read zero
  (`core_shared_dummy_reads_ok=1`); remapping tile 1 to its data tile restores
  red while tile 3 still reads zero (`core_shared_dummy_remap_ok=1`).

## Mip/tiling sub-test (384x384 R8G8B8A8_UNORM, 3 mips)

Baseline on all runs: mip 0 red, mip 1 blue, mip 2 green (`mip_baseline_ok=1`).

- **K6000 system (Tier 1):** 13 tiles, 1 standard mip + 2 packed mips in 4
  packed tiles starting at tile 9. Separate-mip branch not applicable
  (`mip1_separate_applicable=0`, `mip2_separate_applicable=0`,
  `mip_separate_ok=1`). Mapping the packed range `[9,13)` to the dummy region
  (`mip_packed_start_tile=9`, `mip_packed_tile_count=4`) makes both packed mips
  read zero while mip 0 stays red (`packed_dummy_mip0_ok=1`,
  `packed_dummy_mip1_ok=1`, `packed_dummy_mip2_ok=1`); remapping `[9,13)` back
  restores mip 1 blue and mip 2 green (`packed_remap_mip1_ok=1`,
  `packed_remap_mip2_ok=1`, `packed_ok=1`).
- **Intel UHD 630 (Tier 3):** 14 tiles, all 3 mips standard/non-packed (mip 1
  starts at tile 9 with 4 tiles, mip 2 at tile 13 with 1 tile). Packed branch
  not applicable (`packed_applicable=0`, `packed_ok=1`). Mapping mip 1's 4-tile
  range to the dummy region makes mip 1 read zero while mip 0 stays red and
  mip 2 stays green (`mip1_dummy_zero_ok=1`, `mip1_dummy_mip0_ok=1`,
  `mip1_dummy_mip2_ok=1`); remapping mip 1 back restores blue
  (`mip1_remap_ok=1`, `mip_separate_ok=1`).
- **K6000 + E2 overlay (claims Tier 2):** tiling is still the K6000 packed
  layout (13 tiles, packed tail at tile 9 with 4 tiles; separate mips absent),
  and the packed substitution/remap checks pass identically to the native
  K6000 run. The POC succeeds because no NULL range reaches the hardware, not
  because the overlay changed the driver's tiling behavior.

## Implementation note

An initial Intel debug-off run TDR'd at the first core sample while debug-on
passed. The root signature's static sampler had `MaxLOD=2` on a 1-mip reserved
resource; setting `MaxLOD=0` (the POC only samples LOD 0; mip reads use `Load`)
made debug-off and debug-on both pass consistently. This was a probe harness
issue, not a dummy-tile substitution failure.

## Conclusions

- The probe-only POC demonstrates the narrow venue: replacing NULL ranges with
  NONE ranges to zero-filled dummy tile(s) in the harness supports sampled
  reads, remap-after-unmap, read-only shared dummy-tile aliasing, and both
  packed-tail (K6000) and separate-mip (Intel) tiling without sending any NULL
  range to D3D12 and without proxy hooks or resource tracking.
- It works on the K6000 both natively (Tier 1 report) and through the E2 overlay
  claiming Tier 2, and on the Intel UHD 630 native Tier 3 positive control.
- This validates the mapping-substitution concept as a possible building block
  for a future proxy mapping rewrite. It does not implement that rewrite, does
  not cover BC formats, dummy-tile writes, `CopyTiles`/`CopyTileMappings`,
  status/clamp, or Min/Max, and does not prove DeathLoop becomes playable or
  avoids its second-loading-screen TDR.
- Scope decision: keep this POC RGBA8/RGBA32F-only. The Step 2 targeted BC
  probes (`tiled_t2_bc_mapall`, `tiled_t2_bc_packed_tail`,
  `tiled_t2_bc_nevermapped_mip`, `tiled_t2_bc_null_mip`; see
  `tests/caps_probe_tiled_findings.md`) separately cover BC mapping, packed-tail
  mapping, and never-mapped/NULL high-resolution mip behavior on K6000 and
  Intel. A future proxy mapping rewrite would still have to handle BC formats,
  but extending this probe-only dummy POC is not part of the current slice.
- Regression `tests\run_tests.bat build\bin\Release`: 10 PASS, 0 FAIL.
