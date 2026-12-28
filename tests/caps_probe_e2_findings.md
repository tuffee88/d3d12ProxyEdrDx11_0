# caps_probe — E2 capability overlay findings

E2 verifies the proxy's `CheckFeatureSupport` overlay (`tests/caps_probe_e2_design.md`)
on the K6000 (11_0 target) with the Intel UHD 630 as positive control. E1 system
results are in `tests/caps_probe_e1_findings.md` and `build/caps_results/`; E2
results are durable under `build/caps_overlay_results/<profile>/` (K6000) and
`build/caps_overlay_results_intel/<profile>/` (Intel). `D3D12_PROXY_DISABLE_PIX=1`
and `KEEP_TEST_FILES=1` were set for every run; batch files keep CRLF.

## How to reproduce

```
tests\run_caps_overlay.bat --phase mock
tests\run_caps_overlay.bat --phase real
tests\run_caps_overlay.bat --phase matrix --vendor 0x10DE --device 0x103A
tests\run_caps_overlay.bat --phase matrix --vendor 0x8086 --device 0x3E98 ^
    --results-root build\caps_overlay_results_intel ^
    --fixtures-root build\caps_overlay_fixtures_intel
```

An explicit adapter filter is mandatory under an overlay: every adapter reports
the overridden max feature level, so `--adapter auto` cannot distinguish the
K6000 from the Intel/Basic Render adapters.

## Overlay implementation status

- Config parsing in `dllAuxCfg.*`; vtable hook in `dllAuxCaps.*`; hook
  install/restore and `OverrideFeatureLevel` device-creation cap in `dllmain.cpp`.
- Unconfigured + `CapsTrace=0` never touches the device vtable.
- Hook patches `ID3D12Device::CheckFeatureSupport` (slot 13) in place per vtable
  base; no COM wrapper, so QI identity, refcounts, `ID3D12CommandQueue::GetDevice`
  and debug-layer behavior are unchanged; slots restored on `DLL_PROCESS_DETACH`.
- Overrides only modify named fields after the original call succeeds and only
  when `DataSize >= sizeof(struct)`; unknown features, short/null buffers and
  failed calls pass through untouched.

### Pure-logic (mock fake device) and real-device tests

All pass:

- Mock (`MOCK_RETURN_DEVICE=1`, fake 11_0 device, writable vtable):
  `transparent`, `data_size_unknown`, `merge_options`, `caps_trace`,
  `feature_level`, `formats_list`, `config_warnings` (7/7).
- Real device (`--debug off` and `--debug on`): `real_transparent`,
  `real_com`, `real_getdevice`, `real_overrides` (8/8).
- `tests\run_tests.bat` mock proxy regression still passes (10/10).

## Matrix results

### K6000 (`--vendor 0x10DE --device 0x103A`)

| Profile | PASS | CONTRADICTS_REPORT | SKIP | TDR/crash/harness |
|---|---:|---:|---:|---:|
| `unconfigured` | 46 | 12 | 0 | 0 |
| `fl12_label` | 46 | 12 | 0 | 0 |
| `fl12_typed_set` (`--all-formats`) | 64 | 36 | 8 | 0 |
| `fl12_typed_32` (`--all-formats --typed-32`) | 11 | 12 | 0 | 0 |

### Intel UHD 630 positive control (`--vendor 0x8086 --device 0x3E98`)

| Profile | PASS | CONTRADICTS_REPORT | SKIP | TDR/crash/harness |
|---|---:|---:|---:|---:|
| `unconfigured` | 56 | 2 | 0 | 0 |
| `fl12_label` | 56 | 2 | 0 | 0 |
| `fl12_typed_set` (`--all-formats`) | 72 | 28 | 8 | 0 |
| `fl12_typed_32` (`--all-formats --typed-32`) | 23 | 0 | 0 | 0 |

All debug-off/debug-on pairs produced identical verdicts, classifications and
data on both adapters; no TDR, crash or harness error occurred.

## Findings

### 1. `unconfigured` control vs E1 system

All 58 case verdicts/classifications match E1 system results, and the
`caps_baseline` values are identical (K6000: max 11_0, SM 6.5, binding tier 2,
tiled tier 1, typed-UAV additional formats 0, min precision 0).

One pre-existing proxy behavior is visible in the probe-derived cases: the
`FeatureLevel=auto` path resolves a requested level down to 11_0 and calls the
original capability probe at the resolved level, so `D3D12CreateDevice(...,
ppDevice=null)` returns `S_FALSE` for any requested level. Therefore
`adapters`/`level_above_max_rejected` report probe max 12_2 on *all* adapters
(including K6000), while `CheckFeatureSupport(FEATURE_LEVELS)` truthfully reports
11_0. This is not caused by the E2 hook (the vtable is untouched) and is why E1
system results used `--d3d12 system`.

With `OverrideFeatureLevel=12_0` the explicit cap bounds the probe max to 12_0:
`level_above_max_rejected` then reports `above(12_1)=rejected` (0x887A0004) and
`at_max(12_0)=accepted`, and `CheckFeatureSupport(FEATURE_LEVELS)` reports 12_0
on every adapter, so the probe max and `CheckFeatureSupport` agree at the
override ceiling.

### 2. `fl12_label` (feature-level label only)

Only `FEATURE_LEVELS`/probe max change to 12_0. `TypedUAVLoadAdditionalFormats=0`,
`TiledResourcesTier=1`, `MinPrecisionSupport=0`, every `FORMAT_SUPPORT` bit and
every typed-load execution result are identical to `unconfigured` (12
CONTRADICTS_REPORT from K6000 scalar R16/R8 set + optional raw-word returns
already seen in E1).

### 3. `fl12_typed_set` (15-format set advertised)

K6000 result breakdown (108 runs):

- 9 multi-component set formats reject PSO creation (`REJECT_PSO`,
  18 runs): `R32G32B32A32_FLOAT/UINT/SINT`, `R16G16B16A16_FLOAT/UINT/SINT`,
  `R8G8B8A8_UNORM/UINT/SINT`.
- 6 scalar set formats are accepted but return wrong data (`OK_INCORRECT`,
  12 runs): `R16_FLOAT/UINT/SINT`, `R8_UNORM/UINT/SINT` (raw 32-bit word
  reinterpretation, same signatures as E1).
- 3 optional scalar formats (`R16_UNORM`, `R16_SNORM`, `R8_SNORM`) are not in
  the advertised set but are natively accepted-and-wrong on K6000 (`OK_INCORRECT`,
  6 runs, surfaced by the optional sweep).
- Remaining 18 buffer-capable optional formats stay rejected (`PASS`,
  `REJECT_PSO`, 36 runs) and 4 no-buffer optional formats are skipped
  (`SKIPPED_BUFFER_UNSUPPORTED`, 8 runs).

In short, **none of the 15 advertised set formats executes correctly on the
K6000**: 6 return wrong results and 9 cannot even create a PSO. The overlay
honestly reports what was configured, so the probe turns each mismatch into
`CONTRADICTS_REPORT`.

Intel positive control: all 15 set formats and the 3 baseline formats pass
(`OK_CORRECT`). The 28 contradictions are the pre-existing E1 Intel
`sm60_wave_dispatch` pair plus 13 optional formats (26 runs) that E1 already
found accepted-but-wrong on Intel despite no caps bit. Comparing the 108 Intel
`fl12_typed_set` results against E1's 108-case Intel all-formats run, only
`caps_baseline`, `level_above_max_rejected` and `tiled_tier_check` differ (the
intended 12_0/tier-2 overrides); all other 105 cases are identical. This is the
expected "truthful card" positive control.

### 4. `fl12_typed_32` (explicit 32-bit formats)

K6000 result breakdown (23 runs: 5 preflight + 9 formats x debug off/on):

| Formats | Outcome (both debug off/on) |
|---|---|
| `R32_FLOAT`, `R32_UINT`, `R32_SINT` | `OK_CORRECT` (6 runs) |
| `R32G32_FLOAT`, `R32G32_UINT`, `R32G32_SINT` | `REJECT_PSO` (6 runs) |
| `R32G32B32A32_FLOAT`, `R32G32B32A32_UINT`, `R32G32B32A32_SINT` | `REJECT_PSO` (6 runs) |

So on the K6000 single-component 32-bit typed UAV loads/stores are actually
correct (and baseline `R32_FLOAT` typed store/load passes); all 64-bit and
128-bit 32-bit-component vector formats reject PSO creation even though the
overlay advertises `Support2` `UAV_TYPED_LOAD`. There are no
accepted-but-wrong 32-bit formats.

Intel positive control: all 9 formats pass both debug modes (23/23 PASS),
confirming the explicit list and the probe's 64/128-bit 32-bit format paths.

### 5. Tiled Resources Tier 2 override is label-only

The `fl12_typed_set` fixture advertises `OverrideTiledResourcesTier=2` and
`OverrideFeatureLevel=12_0`. Running the opt-in functional matrix against that
fixture (`build/caps_tiled_overlay_results_k6000_fl12_typed_set`, console
`build/caps_tiled_overlay_results_k6000_fl12_typed_set_console.txt`) gives
17 scheduled runs: 7 PASS, 8 `CONTRADICTS_REPORT`, 2 `TDR`, 0 skipped/harness/
crashed. Only `tiled_t1_baseline` passes; debug off/on pairs are identical.

| Case | Overlay result | Observed behavior |
|---|---|---|
| `tiled_t1_baseline` | `PASS` / `OK_CORRECT` | Tier 1 mapped-tile content still works. |
| `tiled_t2_nonpacked_mip` | `CONTRADICTS_REPORT` / `OK_INCORRECT` | Mips 1 and 2 still packed (`nonpacked=0`), content reads okay. |
| `tiled_t2_null` | `TDR` / `DEVICE_REMOVED` (`0x887A0006`) | NULL-tile read still hangs the device. |
| `tiled_t2_clamp_status` | `CONTRADICTS_REPORT` / `REJECT_PSO` | Clamp/status PSOs still rejected (debug ids 93/322). |
| `tiled_t2_minmax` | `CONTRADICTS_REPORT` / `OK_INCORRECT` | Min/Max still silently return the linear value. |
| `tiled_t2_formats_arrays` | `CONTRADICTS_REPORT` / `REJECT_PSO` | Mapped array content works; array status PSO still rejected. |

The debug-on messages are identical to the stock K6000 run (ids 93, 322, 232),
and the harness preserves device removal as the distinct `TDR` verdict rather
than folding it into `CONTRADICTS_REPORT` (case file has
`classification=DEVICE_REMOVED`). Details are in
`tests/caps_probe_tiled_findings.md`.

### 6. FL 12_0 forced-sample and TIR rows are label-only

The same `fl12_typed_set` fixture (advertises `OverrideFeatureLevel=12_0`)
also claims FL 12_0 in the two newly probed mandatory raster rows. Running the
opt-in `--fl12-raster` matrix against it
(`build/caps_fl12_overlay_results_k6000_fl12_typed_set`, console
`build/caps_fl12_overlay_results_k6000_fl12_typed_set_console.txt`) gives 9
scheduled runs: 5 PASS (preflight/controls), 4 `CONTRADICTS_REPORT` (2 cases x
debug off/on), 0 TDR, 0 skipped/harness/crashed. Debug off/on pairs are
identical.

| Case | Overlay result | Observed behavior |
|---|---|---|
| `fl12_uav_forced_samples` | `CONTRADICTS_REPORT` / `REJECT_PSO` | ForcedSampleCount 16 still rejected (`0x80070057`, debug id 401); maximum remains 8. |
| `fl12_tir` | `CONTRADICTS_REPORT` / `OK_INCORRECT` | FSC 4/8 PSOs accepted but full coverage stays `0x1` and strip `0x0`; FSC 16 rejected. |

Stock K6000 is not contradicted because the rows are either not mandatory at
FL 11_0 (TIR) or only require max 8 (UAV-only): both cases PASS observationally.
The Intel UHD 630 positive control passes both cases (`OK_CORRECT`) with debug
off/on, proving the probe expectations are achievable. A `--verify` run of the
overlay matrix exits non-zero (1) on the expected 4 contradictions. Details are
in `tests/caps_probe_fl12_raster_findings.md`.

### 7. Hook/COM/debug robustness

- `real_transparent`: unconfigured proxy leaves `CheckFeatureSupport` slot
  outside the proxy module and COM identity/refcounts balanced.
- `real_com`/`real_getdevice`: hook installed; QI returns same device pointer;
  `ID3D12DeviceChild::GetDevice` returns the same device with +1 balanced ref;
  command queue/allocator/command list release returns the device refcount to
  its initial value; debug layer state matches the requested `--debug` mode.
- `real_overrides`: FEATURE_LEVELS/OPTIONS/FORMAT_SUPPORT overrides visible and
  unrelated OPTIONS fields unchanged; probe above override rejected, at override
  accepted.
- `config_warnings`: invalid values log `WARN` and fall back to safe defaults;
  explicit format list applies independently with the documented mismatch
  warning.
- `caps_trace`: `[caps_trace]` lines emitted for FEATURE_LEVELS, D3D12_OPTIONS,
  FORMAT_SUPPORT and unknown features with size/HRESULT/before/after/applied.

## Implications

- Keep the overlay opt-in (`unconfigured` default). It does not make K6000
  execute missing typed-UAV formats; it only makes the proxy report them.
- For K6000 compatibility experiments, prefer the narrow explicit 32-bit list
  (`R32_FLOAT,R32_UINT,R32_SINT` only if single-component typed loads suffice)
  over the 15-format `set`; advertising the set guarantees PSO/correctness
  failures on K6000, while all 9 explicit 32-bit formats are safe on Intel.
- `OverrideFeatureLevel=12_0` is the only override that cleanly makes the
  K6000's probe-derived max and `CheckFeatureSupport` agree; always pair overlay
  runs with an explicit adapter filter. It remains a **reporting-only label**,
  not an execution guarantee: the targeted FL 12_0 rows probed so far (typed
  UAV additional formats, Tiled Resources Tier 2, Min/Max, UAV-only forced
  sample count 16, TIR) all fail on K6000 despite the override. In particular,
  16-sample UAV-only rendering is still rejected at PSO creation and TIR still
  renders single-sample behavior with FSC 16 rejected, so a game that depends
  on those rows would fail or render incorrectly.
- `OverrideTiledResourcesTier=2` is **label-only** on K6000, like the 11_1 label
  test. A Tier 2 hoist is unsafe without an emulation/lowering story (at minimum
  tile-mapping interception so NULL reads do not TDR, plus clamp/status shader
  lowering and Min/Max handling), or instrumentation proving a game never uses
  those paths.
- `CapsTrace=1` is ready for future game-side tracing (`d3d12_proxy.log`).
  Stage 0 adds opt-in `TiledTrace=1` trace-only tiled-resource/API logging for
  real-game profiling (see `tests/stage0_tiled_trace_design.md` and
  `tests/stage0_tiled_trace_findings.md`).
