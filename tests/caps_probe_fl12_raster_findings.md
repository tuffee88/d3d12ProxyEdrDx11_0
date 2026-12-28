# caps_probe -- FL 12_0 UAV-only forced sample count and TIR probe findings

Probe-only functional probe described in `tests/caps_probe_fl12_raster_design.md`;
proxy code and existing E1/E2/SFI0/hoist/tiled/`tiled_tier_check` cases are
unchanged.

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
- Results roots (gitignored): `build/caps_fl12_results_k6000`,
  `build/caps_fl12_results_intel`,
  `build/caps_fl12_overlay_results_k6000_fl12_typed_set`; console logs
  `build/caps_fl12_results_k6000_console.txt`,
  `build/caps_fl12_results_intel_console.txt`,
  `build/caps_fl12_overlay_results_k6000_fl12_typed_set_console.txt`;
  regression log `build/caps_fl12_regression_console.txt`. Verification add-ons:
  `build/caps_fl12_case_auto_uav_k6000`,
  `build/caps_fl12_case_auto_tir_k6000`,
  `build/caps_fl12_overlay_verify_k6000_fl12_typed_set` and their
  `*_console.txt` logs.

Commands:

```bat
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --fl12-raster ^
  --results build\caps_fl12_results_k6000
tests\run_caps_probe.bat --vendor 0x8086 --device 0x3E98 --fl12-raster ^
  --results build\caps_fl12_results_intel
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set ^
  --fl12-raster --results build\caps_fl12_overlay_results_k6000_fl12_typed_set
tests\run_tests.bat build\bin\Release

rem --case auto-enables the matrix without --fl12-raster
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A ^
  --case fl12_uav_forced_samples ^
  --results build\caps_fl12_case_auto_uav_k6000
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A ^
  --case fl12_tir --results build\caps_fl12_case_auto_tir_k6000

rem overlay verify mode must fail on the expected contradictions (exit code 1)
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set ^
  --fl12-raster --verify ^
  --results build\caps_fl12_overlay_verify_k6000_fl12_typed_set
```

Every matrix schedules each of the two cases with `--debug off` and
`--debug on`. For all three runs, debug off and debug on produced the same
classification and detail for every case (only debug-message keys differ).

## Results summary

| Case (debug off = on) | K6000 (system, FL 11_0) | Intel UHD 630 (FL 12_1) | K6000 + E2 overlay (claims FL 12_0) |
|---|---|---|---|
| `fl12_uav_forced_samples` | `PASS` / `REJECT_PSO` (maxCorrect=8, required=8) | `PASS` / `OK_CORRECT` (maxCorrect=16, required=16) | `CONTRADICTS_REPORT` / `REJECT_PSO` (maxCorrect=8, required=16) |
| `fl12_tir` | `PASS` / `OK_INCORRECT` (observation on FL 11_0) | `PASS` / `OK_CORRECT` (all masks correct) | `CONTRADICTS_REPORT` / `OK_INCORRECT` |

Run totals (including the five standard preflight/control cases):

- K6000: 9 scheduled, 9 PASS, 0 CONTRADICTS_REPORT, 0 TDR, 0 skipped, 0
  harness, 0 crashed.
- Intel: 9 scheduled, 9 PASS, 0 CONTRADICTS_REPORT, 0 TDR, 0 skipped, 0
  harness, 0 crashed.
- K6000 + E2 overlay: 9 scheduled, 5 PASS (controls + baseline), 4
  CONTRADICTS_REPORT (2 cases x debug off/on), 0 TDR, 0 skipped, 0 harness, 0
  crashed.
- Regression `tests\run_tests.bat build\bin\Release`: 10 PASS, 0 FAIL.

## Additional verification

- **`--case` auto-enable** (K6000 system, no `--fl12-raster` flag):
  - `--case fl12_uav_forced_samples` scheduled only the two debug off/on runs
    for that case (2 PASS, both `REJECT_PSO`, exit code 0).
  - `--case fl12_tir` scheduled only its two debug off/on runs (2 PASS, both
    `OK_INCORRECT`, exit code 0).
  - Both matched the full-matrix classifications, confirming the case-name
    auto-enable path in `run_caps_probe.bat`.
- **`--verify` on the E2 overlay**:
  - The `fl12_typed_set` `--fl12-raster` matrix in verify mode produced the
    same 5 PASS / 4 `CONTRADICTS_REPORT` and exited with code 1, as designed
    for contradictions of the advertised FL 12_0 report.

## K6000 detail (system D3D12, FL 11_0)

### `fl12_uav_forced_samples` -- PASS / REJECT_PSO

- Root signature `0x00000000`. PSO creation succeeds for ForcedSampleCount
  0, 1, 4 and 8.
- All 16 pixels report the expected mask for each accepted count:
  - FSC 0 -> `0x1`; FSC 1 -> `0x1`; FSC 4 -> `0xF`; FSC 8 -> `0xFF`.
- ForcedSampleCount 16: `CreateGraphicsPipelineState` returns `0x80070057`
  (`E_INVALIDARG`), recorded as `pso_rejected`; `maxCorrect=8`.
- Debug on records one error at the FSC 16 PSO step:
  `ID3D12Device::CreateRasterizerState: Invalid ForcedSampleCount value: 16.
  Valid value(s) on this device: 0, 1, 4, 8.` (id 401). No other debug
  messages. Debug off/on classification identical.
- Since reported max FL is 11_0, required max is 8 and the result is a clean
  observation (`PASS`): K6000 satisfies the FL 11_0 UAV-only forced-sample row
  and exposes no FL 12_0 16-sample support.

### `fl12_tir` -- PASS / OK_INCORRECT (FL 11_0 observation)

Root signature `0x00000000`. Per forced-sample count:

| ForcedSampleCount | PSO | Full coverage (expected) | Strip coverage | Count ok |
|---|---|---|---|---|
| 0 | `0x00000000` | `0x1` (`0x1`) | `0x0` | yes |
| 1 | `0x00000000` | `0x1` (`0x1`) | `0x0` | yes |
| 4 | `0x00000000` | `0x1` (`0xF`) | `0x0` | no |
| 8 | `0x00000000` | `0x1` (`0xFF`) | `0x0` | no |
| 16 | `0x80070057` | not drawn | not drawn | rejected |

- ForcedSampleCount 4 and 8 PSO creation succeeds, and the draws complete
  without device removal or wrong-execution status, but the single-sampled RTV
  receives only the single-sample mask `0x1` and the sub-pixel strip receives
  `0x0`: forced sample rasterization is not active for single-sampled-RTV
  rendering on this FL 11_0 path.
- ForcedSampleCount 16 PSO creation is rejected with `0x80070057`; debug on
  records the same id 401 error listing valid values `0, 1, 4, 8`.
- TIR is not mandatory at FL 11_0, so the observational classification
  `OK_INCORRECT` yields `PASS`: the observed behavior is consistent with the
  card's reported FL 11_0 capability. `tir_1=1 tir_4=0 tir_8=0 tir_16=0
  rejected=1 wrong=1`.

## Intel UHD 630 positive control -- all PASS / OK_CORRECT

- `fl12_uav_forced_samples`: PSO creation succeeds for all counts 0/1/4/8/16;
  all 16 pixels report `0x1`, `0x1`, `0xF`, `0xFF`, `0xFFFF` respectively
  (`maxCorrect=16 required=16`). No debug-layer messages with debug on.
- `fl12_tir`: PSO creation succeeds for all counts and both draws match the
  expectations:
  - full coverage: `0x1`, `0x1`, `0xF`, `0xFF`, `0xFFFF`;
  - strip coverage: `0x0`, `0x0`, `0x1` (FSC 4), `0xA` (FSC 8), `0x8416`
    (FSC 16) -- each nonzero and a strict subset of the full mask.
- `tir_1=1 tir_4=1 tir_8=1 tir_16=1 rejected=0 wrong=0`; no debug-layer
  messages with debug on.
- This validates the shaders, masks, PSO setup and strip predicate: the
  expectations are achievable on a card reporting FL 12_1, and the probe is not
  demanding one specific partial-sample bit pattern.

## K6000 + E2 overlay (`fl12_typed_set`, advertises FL 12_0)

### `fl12_uav_forced_samples` -- CONTRADICTS_REPORT / REJECT_PSO

- The overlay makes the probe see `max_feature_level=12_0`, so
  `required_max_forced_samples=16`.
- Actual behavior is unchanged from stock K6000: PSO succeeds for 0/1/4/8 and
  returns the correct masks up to `0xFF`, `maxCorrect=8`; ForcedSampleCount 16
  is still rejected with `0x80070057` and debug-layer id 401 ("Valid value(s)
  on this device: 0, 1, 4, 8").
- Verdict `CONTRADICTS_REPORT` for both debug off and debug on: the reported
  FL 12_0 mandatory maximum of 16 is not accepted.

### `fl12_tir` -- CONTRADICTS_REPORT / OK_INCORRECT

- The overlay makes the probe see FL 12_0, so TIR is mandatory
  (`expect_tir_mandatory=1`).
- Actual behavior is unchanged from stock K6000: FSC 0/1 full=`0x1`, strip=`0`;
  FSC 4/8 PSOs are accepted but full coverage stays `0x1` and strip stays `0x0`
  instead of forced-sample masks; FSC 16 is rejected with `0x80070057` and
  debug-layer id 401. `tir_1=1 tir_4=0 tir_8=0 tir_16=0 rejected=1 wrong=1`.
- Verdict `CONTRADICTS_REPORT` for both debug off and debug on: the reported
  FL 12_0 mandatory TIR behavior is absent.

## Interpretation

- **The two formerly implicit FL 12_0 mandatory rows are now individually
  probed.** They complete the targeted FL 12_0 mandatory audit on K6000
  alongside typed UAV load, Tiled Resources Tier 2, Min/Max filtering and the
  earlier controls. This remains a targeted probe matrix, not a full FL 12_0
  conformance suite.
- **Stock K6000 (FL 11_0)** meets the FL 11_0 UAV-only forced-sample row (max
  8, all masks correct; 16 cleanly rejected at PSO creation) and shows no
  forced-sample rasterization on a single-sampled RTV, which is permitted at
  FL 11_0.
- **The E2 `fl12_typed_set` overlay is contradicted on both rows.** It
  advertises max FL 12_0 on K6000, yet 16-sample UAV-only rendering is rejected
  and TIR still renders as single-sample (`0x1` / strip `0x0`) with FSC 16
  rejected. This adds to the prior typed-load and tiled-functional evidence
  that overriding the reported FL to 12_0 is label-only on this hardware; no
  proxy behavior is changed by this probe.
- **Intel UHD 630** passes both rows with debug off/on, confirming the tests
  can distinguish real FL 12_x forced-sample/TIR support from K6000's FL 11_0
  behavior.
