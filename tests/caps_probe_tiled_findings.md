# caps_probe -- Functional Tiled Resources Tier 1 / Tier 2 probe findings

Probe-only functional probe described in `tests/caps_probe_tiled_design.md`;
proxy code and existing E1/E2/SFI0/hoist/`tiled_tier_check` cases are unchanged.

## Setup

- Run date: 2026-12-28. Host: Windows 10 19045.
- K6000: vendor `0x10DE`, device `0x103A`, driver R475.14, max FL `11_0`,
  `TiledResourcesTier=1`, UMD `30.0.14.7514`.
- Intel UHD Graphics 630 positive control: vendor `0x8086`, device `0x3E98`,
  driver `27.20.100.8935`, max FL `12_1`, `TiledResourcesTier=3`.
- E2 overlay fixture: `build/caps_overlay_fixtures/real/fl12_typed_set`
  (`OverrideFeatureLevel=12_0`, `OverrideTypedUavLoad=1`,
  `OverrideTypedUavLoadFormats=set`, `OverrideTiledResourcesTier=2`,
  `OverrideMinPrecision=16bit`), loaded via `--d3d12 proxy --proxy-dir`; on the
  K6000 it advertises max FL `12_0`, `typed_uav_add=1`, `binding_tier=2`,
  `tiled_tier=2`.
- Results roots (gitignored): `build/caps_tiled_results_k6000`,
  `build/caps_tiled_results_intel`,
  `build/caps_tiled_overlay_results_k6000_fl12_typed_set`; Step 2 BC probe
  results `build/caps_tiled_bc_results_k6000`,
  `build/caps_tiled_bc_smoke_intel`,
  `build/caps_tiled_bc_overlay_results_k6000_fl12_typed_set`; dummy-mapped
  follow-up results `build/caps_tiled_bc_dummy_mapped_intel`,
  `build/caps_tiled_bc_dummy_mapped_k6000`,
  `build/caps_tiled_bc_dummy_mapped_overlay_k6000_fl12_typed_set` (the BC
  overlay fixture is `build/caps_tiled_bc_overlay_fixture_k6000_fl12_typed_set`,
  same capability overrides as the E2 fixture); console logs
  `build/caps_tiled_results_k6000_console.txt`,
  `build/caps_tiled_results_intel_console.txt`,
  `build/caps_tiled_overlay_results_k6000_fl12_typed_set_console.txt`;
  regression log `build/caps_tiled_regression_console.txt`.

Commands:

```bat
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --tiled-functional ^
  --results build\caps_tiled_results_k6000
tests\run_caps_probe.bat --vendor 0x8086 --device 0x3E98 --tiled-functional ^
  --results build\caps_tiled_results_intel
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set ^
  --tiled-functional --results build\caps_tiled_overlay_results_k6000_fl12_typed_set
rem Step 2 BC probes (run below with --case <case> for both debug modes):
tests\run_caps_probe.bat --vendor 0x8086 --device 0x3E98 ^
  --case tiled_t2_bc_mapall --results build\caps_tiled_bc_smoke_intel
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A ^
  --case tiled_t2_bc_mapall --results build\caps_tiled_bc_results_k6000
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_tiled_bc_overlay_fixture_k6000_fl12_typed_set ^
  --case tiled_t2_bc_mapall --results build\caps_tiled_bc_overlay_results_k6000_fl12_typed_set
tests\run_tests.bat build\bin\Release
```

The original six-case matrix schedules every case with `--debug off` and
`--debug on`; for all three runs, debug off and debug on produced the same
classification and detail for every case. The four Step 2 BC cases and the
follow-up `tiled_t2_bc_dummy_mapped_mip` case were also run in both debug modes
on K6000 system, Intel UHD 630, and the K6000+E2 overlay; debug off and debug on
were identical everywhere (full `--tiled-functional` now schedules all eleven
cases).

## Results summary

| Case (debug off = on) | K6000 (system, Tier 1 report) | Intel UHD 630 (Tier 3) | K6000 + E2 overlay (claims 12_0 / Tier 2) |
|---|---|---|---|
| `tiled_t1_baseline` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` |
| `tiled_t2_nonpacked_mip` | `PASS` / `OK_INCORRECT` | `PASS` / `OK_CORRECT` | `CONTRADICTS_REPORT` / `OK_INCORRECT` |
| `tiled_t2_null` | `TDR` / `DEVICE_REMOVED` (`0x887A0006`) | `PASS` / `OK_CORRECT` | `TDR` / `DEVICE_REMOVED` (`0x887A0006`) |
| `tiled_t2_clamp_status` | `PASS` / `REJECT_PSO` | `PASS` / `OK_CORRECT` | `CONTRADICTS_REPORT` / `REJECT_PSO` |
| `tiled_t2_minmax` | `PASS` / `OK_INCORRECT` | `PASS` / `OK_CORRECT` | `CONTRADICTS_REPORT` / `OK_INCORRECT` |
| `tiled_t2_formats_arrays` | `PASS` / `REJECT_PSO` | `PASS` / `OK_CORRECT` | `CONTRADICTS_REPORT` / `REJECT_PSO` |

Run totals:

- K6000: 17 scheduled, 15 PASS, 0 CONTRADICTS_REPORT, 2 TDR (`tiled_t2_null`
  debug off/on), 0 skipped, 0 harness, 0 crashed.
- Intel: 17 scheduled, 17 PASS, 0 TDR, 0 skipped, 0 harness, 0 crashed.
- K6000 + E2 overlay: 17 scheduled, 7 PASS (controls + baseline), 8
  CONTRADICTS_REPORT (4 Tier 2 cases x debug off/on), 2 TDR (`tiled_t2_null`),
  0 skipped, 0 harness, 0 crashed.
- Regression `tests\run_tests.bat build\bin\Release`: 10 PASS, 0 FAIL.

## K6000 detail (system D3D12, Tier 1 report)

### `tiled_t1_baseline` -- OK_CORRECT

256x256 R8G8B8A8_UNORM reserved resource, 2x2 standard tiles (128x128, 4
tiles), all mapped and initialized. Sampling at the four tile centers returns
red / green / blue / yellow (all `*_ok=1`). Debug on/off identical, no debug
messages. Tier 1 tiling works on this card.

### `tiled_t2_nonpacked_mip` -- OK_INCORRECT (Tier 1 observation)

384x384 R8G8B8A8_UNORM, 3 mips, standard tile shape 128x128:

- `tiling_num_tiles=13`, mip 0 covers 3x3 = 9 tiles (start 0).
- `tiling_packed_num_packed_mips=2`, `tiling_packed_tiles=4`,
  `tiling_packed_start_tile=9`.
- Subresource 1 (mip 1, 192x192, larger than one standard 128x128 tile) reports
  `WidthInTiles=0`, `HeightInTiles=0`, `StartTileIndexInOverallResource=0xFFFFFFFF`
  -- i.e. the driver packs mip 1 together with mip 2 into a 4-tile packed chunk
  instead of giving mip 1 non-packed tiles. `nonpacked=0`.
- Even though the tiling is not Tier 2 conformant, the content is readable:
  mip 0 sampled at (0.5, 0.5) returns red, and mip 1 read with SRV
  `Load(96, 96, 1)` returns blue (`mip0_ok=1 mip1_ok=1`). `packedMips=2
  packedTiles=4 tiles=13`.
- Debug on/off identical, no debug messages.

This is the packing behavior Tier 2 forbids for mips at least one standard tile
in size; it is allowed at Tier 1 and is recorded as an observation there.

### `tiled_t2_null` -- DEVICE_REMOVED / TDR (0x887A0006)

128x128 R32G32B32A32_FLOAT (standard tile shape 64x64, 4 tiles). All 4 tiles were
mapped and initialized to (0.25, 0.5, 0.75, 1), then mapped as a prefix of 3
tiles with the bottom-right tile left NULL. Reading the quadrants in order:

- `read_tl`, `read_tr`, `read_bl` return (0.25, 0.5, 0.75, 1), mapped checks
  pass.
- `read_br` (the NULL tile) triggers device removal `0x887A0006`
  (`DXGI_ERROR_DEVICE_HUNG` / TDR): `read_br_exec_status=DeviceRemoved`,
  `read_br_removed_reason=0x887A0006`. The later mapped/NULL write sub-tests are
  not reached. Both debug off and debug on; debug on adds the expected debug-layer
  removal message (id 232).

K6000 reports Tier 1, where NULL-tile access semantics are undefined; the TDR
is recorded as a genuine observation. The mapped-tile reads work.

### `tiled_t2_clamp_status` -- REJECT_PSO

Both Tier 2 shader paths are rejected at PSO creation while reserved-resource
setup and initialization succeed (`clamp_init_exec_status=Ok`,
`status_init_exec_status=Ok`; clamp resource has 5 tiles, status resource has 4
tiles with 3 mapped / 1 NULL):

- Clamp graphics PSO: `hr_clamp_pso=0x80070057` (`E_INVALIDARG`). Debug on:
  id 93 on `CreatePixelShader` -- "Shader uses tiled resources shader ops, but
  the device does not support this."
- Status compute PSO: `hr_status_pso=0x80070057` (`E_INVALIDARG`). Debug on:
  id 322 on `CreateComputeShader` -- same message.
- Both root signatures are accepted (`hr_clamp_root_signature=0`,
  `hr_status_root_signature=0`); `clamp_pso_status=rejected`,
  `status_pso_status=rejected`. Detail:
  `clamp_rejected=1 status_rejected=1 clamp0=0 clamp1=0 mapped=0 null=0`.

Neither the LOD-clamp graphics sample nor the `CheckAccessFullyMapped` compute
sample can be exercised on this card.

### `tiled_t2_minmax` -- OK_INCORRECT (accepted, silently wrong)

All three static-sampler PSOs are accepted (`rejected=0`). The graphics pass
samples the 2x2 texel block at pixel (0,0) with the plain PS:

- Linear control returns r=0.3765 g=0.3765 b=0.5020 a=1.0000 (96/255 = expected
  bilinear result), `filter_linear_ok=1`.
- `MINIMUM_MIN_MAG_MIP_LINEAR` returns the identical linear value
  (`filter_min_ok=0`); expected r=g=0.
- `MAXIMUM_MIN_MAG_MIP_LINEAR` returns the identical linear value
  (`filter_max_ok=0`); expected r=g=0.7529 (192/255).
- Status target is true for all three. Detail: `linear=1 min=0 max=0
  rejected=0`. Debug on/off identical, no debug messages.

Min/Max sampler filtering is silently treated as ordinary linear filtering: no
PSO rejection, wrong pixel data.

### `tiled_t2_formats_arrays` -- REJECT_PSO (mapped content OK, status PSO rejected)

- Formats: all three representative formats pass (`fmt_*_all_ok=1`,
  `formats_ok=1`), with tile shapes confirmed from `GetResourceTiling`:
  R8G8B8A8_UNORM 128x128 (4 tiles), R16G16B16A16_FLOAT 128x64 (4 tiles),
  R32G32B32A32_FLOAT 64x64 (4 tiles). Corner texel centers and center match the
  expected red / green / blue / yellow / (0.25, 0.5, 0.75, 1) values.
- Array (mapped): 256x256x2 R8G8B8A8_UNORM, both slices mapped (8 tiles),
  initialized; plain array shader returns red on slice 0, green on slice 1
  top-left and blue on slice 1 far corner (`array_all_ok=1`, `array_ok=1`).
- Array status pass: `array_status_hr_pso=0x80070057` (debug on: id 322 on
  `CreateComputeShader`), `array_status_pso_status=rejected`,
  `array_status_rejected=1`, `array_status_ok=0`. Detail: `formats_ok=1
  array_ok=1 array_status_ok=0 setup_rejected=0 status_rejected=1`.
- Debug on/off identical; the only debug message is the expected id 322 for the
  rejected status PSO.

## Intel UHD 630 positive control

All six cases are `OK_CORRECT` with debug off and debug on, with no debug
messages above 0 in any case file:

- `tiled_t1_baseline`: 4 tiles, sampled quadrants correct.
- `tiled_t2_nonpacked_mip`: 14 tiles, `tiling_packed_num_packed_mips=0`,
  `tiling_nonpacked=1`, mip 1 covers 2x2 tiles (start 9), mip 2 covers 1x1 tile
  (start 13, not packed); mip 0 sampler red and mip 1 Load blue both correct.
- `tiled_t2_null`: 3 mapped quadrants return (0.25, 0.5, 0.75, 1); NULL quadrant
  reads zero (`read_br_color=r=0 g=0 b=0 a=0`); write to mapped tile persists
  red; write to NULL tile is discarded (read remains zero). Detail:
  `readNull=1 writeMapped=1 writeNullDiscard=1 mappedQuadrants=3 nullQuadrants=1`.
- `tiled_t2_clamp_status`: clamp=0 red, clamp=1 blue, both status true; status
  compute returns green + status true for the 3 mapped quadrants and
  zero + status false for the NULL quadrant. Detail: `clamp_rejected=0
  status_rejected=0 clamp0=1 clamp1=1 mapped=3 null=1`.
- `tiled_t2_minmax`: linear control (0.3765, 0.3765, 0.5020), min
  (0, 0, 0.5020), max (0.7529, 0.7529, 0.5020), all status true. Detail:
  `linear=1 min=1 max=1 rejected=0`.
- `tiled_t2_formats_arrays`: all 3 formats pass, mapped array slices pass, and
  the status array PSO is accepted with green + status true (`formats_ok=1
  array_ok=1 array_status_ok=1 setup_rejected=0 status_rejected=0`).

The positive control validates the shader blobs, root signatures, tiling
queries, copy-footprint initialization, readback, and comparisons.

## K6000 + E2 overlay fixture (claims FL 12_0 / Tier 2)

The overlay fixture reports `max_feature_level=12_0`, `typed_uav_add=1`,
`binding_tier=2`, `tiled_tier=2`. `tiled_t1_baseline` still passes, but every
Tier 2 check contradicts the hoisted report, identically with debug off and on:

- `tiled_t2_nonpacked_mip`: `CONTRADICTS_REPORT` / `OK_INCORRECT`
  (`nonpacked=0 mip0_ok=1 mip1_ok=1 packedMips=2 packedTiles=4 tiles=13`).
- `tiled_t2_null`: `TDR` / `DEVICE_REMOVED` at `read_br`, `0x887A0006`. (The
  harness keeps device removal as the `TDR` verdict; the case file records
  `classification=DEVICE_REMOVED`. On an adapter claiming Tier 2 this is also a
  functional failure of the reported tier.)
- `tiled_t2_clamp_status`: `CONTRADICTS_REPORT` / `REJECT_PSO`
  (`clamp_rejected=1 status_rejected=1 ...`), same debug-layer ids 93 and 322.
- `tiled_t2_minmax`: `CONTRADICTS_REPORT` / `OK_INCORRECT`
  (`linear=1 min=0 max=0 rejected=0`).
- `tiled_t2_formats_arrays`: `CONTRADICTS_REPORT` / `REJECT_PSO`
  (`formats_ok=1 array_ok=1 array_status_ok=0 setup_rejected=0
  status_rejected=1`), same debug-layer id 322.

Hoisting only the capability value does not change the driver's behavior: the
K6000 still packs mips at Tier 1 sizes, still hangs on NULL reads, still rejects
Tier 2 status/clamp shader ops, and still treats min/max as linear.

## Step 2 BC / unmapped-mip targeted probes

The four Step 2 probes target the DeathLoop K6000 TDR evidence: the title's
reserved resources are BC formats with packed mip tails, and it maps only
packed-tail tiles; reading a never-mapped/NULL high-resolution mip is the
suspected trigger. The fifth row is the mitigation-equivalent follow-up, which
maps the high-resolution standard mip tiles to a shared zero-filled dummy tile
instead of leaving them unmapped/NULL. All five cases were run debug off/on on
K6000 system, Intel UHD 630, and the K6000+E2 overlay (claims FL 12_0 / Tier 2);
debug off and debug on were identical in every cell.

| Case (debug off = on) | K6000 system (Tier 1 report) | Intel UHD 630 (Tier 3) | K6000 + E2 overlay (claims Tier 2) |
|---|---|---|---|
| `tiled_t2_bc_mapall` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` |
| `tiled_t2_bc_packed_tail` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` |
| `tiled_t2_bc_nevermapped_mip` | `TDR` / `DEVICE_REMOVED` (`0x887A0006`) | `PASS` / `OK_CORRECT` | `TDR` / `DEVICE_REMOVED` (`0x887A0006`) |
| `tiled_t2_bc_null_mip` | `TDR` / `DEVICE_REMOVED` (`0x887A0006`) | `PASS` / `OK_CORRECT` | `TDR` / `DEVICE_REMOVED` (`0x887A0006`) |
| `tiled_t2_bc_dummy_mapped_mip` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` | `PASS` / `OK_CORRECT` |

Details:

- **`tiled_t2_bc_mapall`**: seven 256x256 single-mip formats -- BC1_UNORM,
  BC1_UNORM_SRGB, BC4_UNORM, BC5_UNORM, BC5_SNORM, BC7_UNORM, BC7_UNORM_SRGB --
  all accepted and read back correct on all three runs
  (`bc_formats_ok=1 setup_rejected=0`). This covers all six BC format numbers
  seen in the DeathLoop trace (71/72/80/84/98/99; 84 is BC5_SNORM) plus
  BC5_UNORM.
- **`tiled_t2_bc_packed_tail`**: 1024x1024 BC4_UNORM, 9 mips. `GetResourceTiling`
  reports 11 tiles: 2 standard mips (subresource 0: 2x4=8 tiles; subresource 1:
  1x2=2 tiles) and 7 packed mips in 1 packed tile at start tile 10
  (`packed_mips=7 packed_tiles=1 packed_start_tile=10`). Full mapping passes
  (`full_map_ok=1`). Mapping only the packed tail tile, uploading only the
  packed-tail subresources 2..8 and loading subresource 2 returns red
  0.251 (`tail_mapped_ok=1 tail_mode=packed tail_tiles=1`). Identical on K6000,
  Intel, and the overlay.
- **`tiled_t2_bc_nevermapped_mip`**: maps/initializes only the packed tail,
  verifies the packed-tail load works, then samples high-resolution mip 0 at
  (0.5, 0.5). On K6000 the first high-res sample is `DEVICE_REMOVED`
  `0x887A0006` at `highres_mip0_sample` (both debug modes, native and overlay).
  On Intel the tail load works and both high-res mip 0 sample and
  `Load(10, 10, mip0)` return zero RGB with alpha 1
  (`explicit_null=0 tail_mapped_ok=1 sample_zero_ok=1 load_zero_ok=1
  tail_mode=packed`).
- **`tiled_t2_bc_null_mip`**: first maps all 11 tiles with NULL ranges, then
  remaps the packed tail with NONE. Tail mapping/load still works. Reading the
  explicit-NULL high-resolution mip 0 produces the same K6000 TDR
  (`0x887A0006` at `highres_mip0_sample`) and the same Intel zero RGB / alpha 1
  result (`explicit_null=1 tail_mapped_ok=1 sample_zero_ok=1 load_zero_ok=1
  tail_mode=packed`).
- **`tiled_t2_bc_dummy_mapped_mip`**: same 11-tile BC4 layout. A 5-tile pool
  holds 4 zero-filled dummy tiles (zeroed through a scratch reserved resource)
  and 1 tail data tile at heap offset 4; all 10 non-tail tiles are mapped
  individually to shared dummy tile 0 and the packed tail is mapped to the data
  tile, with zero hardware NULL ranges. On all three runs the real tail loads
  red 0.251 (`tail_mapped_load_ok=1`) while high-resolution mip 0 sample and
  `Load(10, 10, mip0)` both return zero RGB / alpha 1 without TDR
  (`dummy_mapped=1 tail_mapped_ok=1 sample_zero_ok=1 load_zero_ok=1
  tail_mode=packed standard_dummy_tiles=10`). Debug off/on identical.

Interpretation: BC format mapping and packed-tail-only mapping work on the
K6000, so merely using BC reserved resources or partial packed-tail mappings is
not itself the failure. The TDR occurs specifically when a high-resolution mip
tile that was never mapped (or was explicitly NULL-mapped) is sampled/loaded on
this Tier 1 report. Intel Tier 3 returns zero for the same accesses, matching
Tier 2+ NULL/unmapped semantics. The overlay claiming Tier 2 still TDRs on that
path, so hoisting only the tier label does not make the access safe. The
dummy-mapped follow-up shows that replacing those never-mapped high-resolution
tiles with shared zero-filled dummy tiles makes the same sample/load safe on
K6000 (and the E2 overlay) without affecting packed-tail content. That validates
the data path a proxy mapping-substitution mitigation would use; it does not
prove DeathLoop becomes playable or that writes/copies/status semantics work.

## Conclusions and implications for E2

- **Tiled Resources Tier 2 is not functional on the K6000**, across all tested
  dimensions: mip non-packing, NULL read/write semantics, LOD clamp and
  `CheckAccessFullyMapped` shader ops, min/max sampler filters, and
  status-enabled array sampling. Tier 1 mapped-tile content (2D, arrays, 3
  representative formats) works.
- **E2 should not blindly override `TiledResourcesTier` to 2** on this card.
  A game that trusts the hoisted cap and uses Tier 2 tiling patterns, NULL
  tiles, status/clamp shader ops, or min/max filters will either fail PSO
  creation, get silently wrong pixels (min/max), or trigger a TDR on NULL reads.
  This matches the earlier typed-UAV warning: capability-only hoisting is unsafe
  without a functional lowering/emulation story or instrumentation showing the
  game never exercises the Tier 2 paths.
- The E2 overlay fixture `OverrideTiledResourcesTier=2` is useful for
  validating that the overlay reports the requested value, but the functional
  result is a contradiction on K6000; treat the Tier 2 override as label-only,
  like the 11_1 label test.
- **Step 2 evidence supports the leading DeathLoop hypothesis:** on the K6000,
  BC tiled mapping and packed-tail-only mapping work, while sampling/loading a
  never-mapped or explicit-NULL high-resolution BC mip produces the same
  `0x887A0006` TDR; Intel Tier 3 returns zero RGB / alpha 1 for the same path.
  This is consistent with the real trace where only packed tails are mapped, but
  does not by itself prove every DeathLoop TDR instance. Mapping the high-res
  standard mip tiles to a shared zero-filled dummy tile avoids the TDR and
  preserves the packed tail on K6000 and the E2 overlay, validating the
  mitigation data path without yet proving title-level playability.
- **Scope caveat:** this does not constitute a complete FL 12_0 audit. The
  implicit FL 12_0 rows not individually probed in E1 -- max forced sample
  count for UAV-only rendering and target-independent rasterization -- are
  covered separately by the opt-in `--fl12-raster` cases
  (`tests/caps_probe_fl12_raster_design.md` / `_findings.md`). Min/Max
  filtering, previously part of the Tier 2 gap, is now
  covered by `tiled_t2_minmax`. These probes are a targeted functional matrix
  (2D tiling, 3 uncompressed formats, representative BC formats, one array
  case), not a full tiled-resources conformance suite; the BC
  packed-tail/unmapped/NULL/dummy-mapped cases use BC4_UNORM only.
