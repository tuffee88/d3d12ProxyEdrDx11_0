# caps_probe — E1 capability hoist probes (design)

`caps_probe.exe` is a self-contained hardware probe used by the capability hoist
investigation (making a D3D12 feature level 11_0 card report 11_1 / 12_0 via minimal
call patching). E1 runs against the real system `d3d12.dll` (or, via `--d3d12 proxy`,
against the proxy); E2 (overlay verification through the proxy) builds on these cases later.

`run_caps_probe.bat` drives the case list, one process per case, and records durable
results under `build/caps_results/` (see "Crash resilience").

## Principles

- **Generic across cards.** No case depends on a specific GPU. Expectations are predicates
  over the capabilities the card itself reports (`caps_baseline.txt`); a card is judged
  against its own report. A mismatch yields `CONTRADICTS_REPORT` (the interesting finding),
  a broken harness yields `HARNESS_ERROR`.
- **Adapter selection.** `--adapter auto` (default): skip software adapters (WARP / basic
  render driver), keep adapters that accept `D3D12CreateDevice(..., ppDevice = nullptr)` at
  >= 11_0, and pick the one with the LOWEST reported maximum feature level (so a dual-GPU
  host picks its 11_0 card; a single-card host picks that card). Override with
  `--adapter <index|substring>`, `--vendor 0x....`, `--device 0x....`; `--list-adapters`.
  Running the same suite on a higher-level adapter (e.g. an iGPU reporting 12_1) is a
  positive control.
- **Observation vs verification.** Cases record an observed `classification`
  (`OK_CORRECT`, `OK_INCORRECT`, `REJECT_ARGS`, `REJECT_SIG`, `REJECT_PSO`,
  `DEVICE_REMOVED`, `TIMEOUT`, `SKIPPED_*`, `HARNESS_ERROR`) and an expectation `verdict`
  (`PASS`, `CONTRADICTS_REPORT`, `TDR`, `SKIP`, `HARNESS_ERROR`). Default is observe;
  `run_caps_probe.bat --verify` fails the run on `CONTRADICTS_REPORT` / `HARNESS_ERROR`.
  Exit codes: 0 = probe completed, 1 = harness error, 2 = skipped.
- **Debug layer is a dimension.** Every execution case is run with `--debug off` and
  `--debug on`. Debug on enables the debug layer through `D3D12GetDebugInterface` +
  `EnableDebugLayer` before device creation; `ID3D12InfoQueue` messages are drained into
  the result file after each step. `--gpu-validation` is opt-in only.
- **Tiny workloads, explicit timeouts.** One dispatch of <= 64 threads per case, fence wait
  with `--timeout-ms` (default 5000), device-removed reason recorded.

## Expectation table

| Case | Expectation |
|---|---|
| `level_above_max_rejected` | request above reported max fails; request at reported max succeeds |
| `sm60_wave_pso` / `sm60_wave_dispatch` | if HighestShaderModel >= 6.0 and WaveOps: PSO accepted + correct; else rejection expected |
| `sm60_int64_dispatch` | if SM >= 6.0 and Int64ShaderOps: accepted + correct; else rejection expected |
| `typed_load` set format | `TypedUAVLoadAdditionalFormats` true -> `OK_CORRECT`; false -> observe (correct = conservative cap finding, reject = expected, incorrect = anomaly) |
| `typed_load` optional format | per-format `FORMAT_SUPPORT2_UAV_TYPED_LOAD` decides the same way; format must support buffers (`FORMAT_SUPPORT1_BUFFER`), else `SKIPPED_BUFFER_UNSUPPORTED` |
| `typed_load` baseline format (R32_FLOAT/UINT/SINT) | always `OK_CORRECT` |
| `typed_store` | always `OK_CORRECT` (typed UAV stores are legal at 11_0) |
| `uav_slots N` | limit = f(ResourceBindingTier, reported FL): Tier1+FL11_0 => 8; Tier1+>=11_1 => 64; Tier2 => 64; Tier3 => 64 boundary (65 allowed). N <= limit -> `OK_CORRECT`; N > limit on Tier <= 2 -> rejection expected. `limit` / `limit+1` resolve from baseline. |
| `unbounded_uav_range` | Tier 3 -> `OK_CORRECT`; Tier <= 2 -> rejection expected |
| `minprec_min16_shader` | always `OK_CORRECT` (min precision may be promoted to fp32) |
| `requires_flag_check` | multi-component typed-load fxc blobs carry `D3D_SHADER_REQUIRES_TYPED_UAV_LOAD_ADDITIONAL_FORMATS`; scalar `f1/u1/i1` (baseline R32_* only) are expected clear, recorded for reference |
| `tiled_tier_check` | report-only (unchanged); functional probes are the opt-in `tiled_*` cases below |
| `tiled_t1_baseline` | opt-in Tier 1 baseline: reserved 256x256 R8G8B8A8 mapped tiles initialized and sampled -> `OK_CORRECT`; skip if TiledResourcesTier < 1 |
| `tiled_t2_nonpacked_mip` | opt-in Tier 2: 384x384x3 mips, mip 1 (192x192 >= standard tile) must be non-packed and mip 0/mip 1 reads correct; on Tier 1 hardware verdict is observational; on Tier 2+ `OK_INCORRECT` -> `CONTRADICTS_REPORT` |
| `tiled_t2_null` | opt-in Tier 2: 2x2-tile reserved texture, 3 mapped + 1 NULL; mapped quadrants read back content, NULL reads zero, mapped writes persist, NULL writes discarded; device removal -> `TDR` |
| `tiled_t2_clamp_status` | opt-in Tier 2: LOD-clamp graphics PS + status compute PS; clamped samples and mapped/NULL `CheckAccessFullyMapped` must be correct; PSO rejection recorded (`REJECT_PSO`) |
| `tiled_t2_minmax` | opt-in Tier 2 / FL 12_0: plain PS with linear control + Min/Max static samplers; linear = (96,96,128)/255, min = (0,0,128)/255, max = (192,192,128)/255; accepted-but-wrong -> `OK_INCORRECT` |
| `tiled_t2_formats_arrays` | opt-in Tier 2: 3 representative formats (R8G8B8A8_UNORM, R16G16B16A16_FLOAT, R32G32B32A32_FLOAT) corner/center samples, 2-slice mapped array content, and array status shader; setup vs status rejections separated |
| `tiled_*` functional matrix | opt-in (default schedule unchanged) via `--tiled-functional`; see `tests/caps_probe_tiled_design.md` and `tests/caps_probe_tiled_findings.md` |
| `tiled_t2_dummy_poc` | opt-in probe-only NULL-range dummy-tile substitution POC: harness maps would-be NULL ranges to zero-filled dummy tile(s) via NONE ranges; sampled reads, remap-after-unmap, shared dummy alias, packed/separate mip tiling; `OK_CORRECT` expected on Tier 1+; see `tests/caps_probe_tiled_dummy_poc_design.md` and `tests/caps_probe_tiled_dummy_poc_findings.md` |
| `fl12_uav_forced_samples` | opt-in FL 11_0/12_0: graphics PSO with no RTV/DSV, SampleDesc.Count=1, UAV-only PS writing `SV_Coverage`; ForcedSampleCount 0/1/4/8/16 must report masks `0x1/0x1/0xF/0xFF/0xFFFF` on all 16 pixels; mandatory max is 8 at FL 11_0 and 16 at FL 12_0 (`REJECT_PSO` at 16 on FL 12_0 -> `CONTRADICTS_REPORT`) |
| `fl12_tir` | opt-in FL 11_1/12_0: single-sampled R32_UINT RTV, no DSV, depth disabled; ForcedSampleCount 0/1/4/8/16 must produce full mask and (for FSC >= 4) a nonzero strict-subset mask for a 45% sub-pixel strip; mandatory at FL 11_1+ (`OK_INCORRECT`/`REJECT_PSO` -> `CONTRADICTS_REPORT`), observational at FL 11_0 |
| `fl12_*` probe matrix | opt-in (default schedule unchanged) via `--fl12-raster`; naming either case with `--case` auto-enables it; see `tests/caps_probe_fl12_raster_design.md` and `tests/caps_probe_fl12_raster_findings.md` |
| `sfi0_strip` | opt-in SFI0 container-patch experiment (probe-only); see `tests/caps_probe_sfi0_design.md` and `tests/caps_probe_sfi0_findings.md` |
| `hoist_patch` | opt-in R32 hoist-patch POC: original vector PSO/view vs scalar-R32 lowered shader + R32 view remap; `after=OK_CORRECT` expected; scalar R32 identity controls; see `tests/caps_probe_hoist_design.md` and `tests/caps_probe_hoist_findings.md` |
| `hoist_patch_fl12` | opt-in FL 12_0 mandatory sub-32-bit hoist POC (12 `R16*`/`R8*` formats): raw `R32_UINT` view remap + in-shader unpack/decode; `after=OK_CORRECT` expected; see `tests/caps_probe_hoist_fl12_design.md` and `tests/caps_probe_hoist_fl12_findings.md` |

## Proxy PSO/device-removed trace (`PsoTrace`)

Separate from the probe cases above, the proxy has an opt-in, trace-only
`PsoTrace=1` key under `[Proxy]` for the Valhalla / Ratchet & Clank FL 12_0
diagnostic spike. It hooks `ID3D12Device` slots 10/11/37
(`CreateGraphicsPipelineState`, `CreateComputePipelineState`,
`GetDeviceRemovedReason`) in place, logs `[pso_trace]` HRESULT/descriptor/
shader-blob metadata and device-removed queries, and does not change behavior
or capability reporting. Optional `PsoDump=1` (requires `PsoTrace=1`, default
off) additionally dumps deduplicated shader/root-signature blobs and a per-run
manifest only for failed PSO creations; `PsoDumpDir` defaults to `pso_dump`
under the proxy DLL directory. Default is off; it installs independently of
`CapsTrace`/`TiledTrace`/capability overrides. `CapsTrace=1` logs all
`D3D12_OPTIONS` fields. See `tests/pso_trace_design.md` and
`tests/pso_trace_findings.md`.

## Files

- `tests/caps_probe.cpp` — probe executable (no `d3d12.lib` import; resolves exports with
  `GetProcAddress`).
- `tests/run_caps_probe.bat` — crash-agnostic driver and ledger reader.
- `tests/shaders/*.hlsl`, `tests/shaders/build_shaders.bat` — HLSL sources and blob
  regeneration (fxc + dxc, dev-time only).
- `tests/generated/shaders_generated.h` — checked-in precompiled shader blobs; the probe
  needs no shader compiler at runtime.
- `tests/caps_probe_sfi0_design.md` - SFI0-strip experiment design (`--sfi0-strip`).
- `tests/caps_probe_sfi0_findings.md` - SFI0-strip experiment findings.
- `tests/caps_probe_hoist_design.md` - R32 hoist-patch POC design (`--hoist-patch`).
- `tests/caps_probe_hoist_findings.md` - R32 hoist-patch POC findings.
- `tests/caps_probe_hoist_fl12_design.md` - FL 12_0 mandatory sub-32-bit hoist POC design (`--hoist-patch-fl12`).
- `tests/caps_probe_hoist_fl12_findings.md` - FL 12_0 mandatory sub-32-bit hoist POC findings.
- `tests/caps_probe_tiled_design.md` - functional Tiled Resources Tier 1 / Tier 2 probe design (`--tiled-functional`).
- `tests/caps_probe_tiled_findings.md` - functional Tiled Resources Tier 1 / Tier 2 findings (K6000, Intel control, E2 overlay).
- `tests/caps_probe_tiled_dummy_poc_design.md` - probe-only NULL-range dummy-tile substitution POC design (`--tiled-dummy-poc`).
- `tests/caps_probe_tiled_dummy_poc_findings.md` - probe-only NULL-range dummy-tile substitution POC findings (K6000, Intel control, E2 overlay).
- `tests/pso_trace_design.md`, `tests/pso_trace_findings.md` - opt-in proxy `PsoTrace` PSO/device-removed trace design and findings.
- `tests/caps_probe_fl12_raster_design.md` - FL 12_0 UAV-only forced sample count and target-independent rasterization probe design (`--fl12-raster`).
- `tests/caps_probe_fl12_raster_findings.md` - FL 12_0 UAV-only forced sample count and TIR findings (K6000, Intel control, E2 overlay).
- `tests/triangle_demo_design.md`, `tests/triangle_demo_findings.md` - standalone canonical VS/PS triangle demo (modes original / SFI0 strip+rehash / hoisted scalar R32) that visualizes the three findings; not part of the probe matrix.
- `tests/triangle_demo.cpp`, `tests/dxbc_strip.h`, `tests/shaders/triangle.hlsl`, `tests/run_triangle_demo.bat` - triangle demo sources and headless evidence driver.

## Case notes

- Typed tests use typed **buffers**: the CPU encoder produces expected raw bytes for the
  store test (readback compared byte-for-byte) and pre-fills the source buffer for the load
  test. This keeps one encoder function for both directions and avoids a decoder.
  `CreateUnorderedAccessView` returns `void`, so view "rejection" is only observable through
  debug-layer messages or later steps (PSO creation / dispatch).
- MakeElem values (element `i`, component `c`): float family (float/unorm/snorm)
  `0.25f * ((i + c) % 5)`; uint family `i*3 + c*7 + 1`; int family `i*3 - 20 + c*5`.
  Float values are exactly representable in every float format under test; normalized
  comparisons use tolerance `1/max`.
- Optional formats include packed texture-format exotica (B5G6R5 etc.) that may not support
  typed buffers; those are reported as `SKIPPED_BUFFER_UNSUPPORTED` (a texture-path probe
  for them is deferred).
- `sm60_wave_dispatch`: numthreads(32,1,1), `WaveActiveSum(lane + 1)` = 528,
  `WaveReadLaneAt(lane * 3 + 1, 31 - lane)`.
- `sm60_int64_dispatch`: unsigned 64-bit mul/add/shift, low/high uints written out.
- `minprec_min16_shader`: fxc `cs_5_0` with `min16float`, `a = tid*0.5+1`, outputs `a*a`.
- Tiled functional cases use reserved `64KB_UNDEFINED_SWIZZLE` textures, 64 KiB
  tile pools mapped by `UpdateTileMappings`, copy-footprint uploads, and small
  compute/graphics readback passes. Plain shaders (no Tiled Resources shader
  ops) cover Tier 1 baseline and mapped-content checks; status/clamp-capable
  shaders are isolated to Tier 2 status sub-tests so PSO rejection is observable
  without masking plain content behavior. The NULL-tile read on K6000 triggers a
  real TDR (recorded as `TDR`); see `tests/caps_probe_tiled_findings.md`.
- FL 12_0 raster cases exercise the two implicit mandatory rows: a 4x4
  UAV-only PS writes `SV_Coverage` to a structured buffer (PSO with zero RTVs
  and no DSV, expected masks `1 << fsc`), and TIR renders a 1x1 R32_UINT RTV
  with an oversized full-coverage triangle plus a 45% left strip quad to verify
  single-sample vs forced-sample coverage. Both run ForcedSampleCount
  0/1/4/8/16 with debug off/on; device removal is recorded as `TDR`, and
  baseline FSC 0/1 harness failures are `HARNESS_ERROR`. See
  `tests/caps_probe_fl12_raster_findings.md`.

## Crash resilience

A GPU driver bug can escalate from TDR to a bugcheck. The test setup assumes the machine
may disappear at any moment:

- Durable results root (default `build/caps_results/`, override `--results <dir>`):
  - `ledger.txt`: one `RESULT|<key>|<verdict>|<classification>|<detail>` line per completed
    case, appended and flushed (`FlushFileBuffers`).
  - `in_progress.txt`: `RUN <key>` flushed before risky steps and `DONE <key>` after; the
    last unmatched `RUN` identifies the case that killed the machine.
  - `cases/<key>.txt`: full key=value result (parameters, HRESULTs, debug layer messages).
  - `caps_baseline.txt`: machine-readable capabilities of the selected adapter.
- `run_caps_probe.bat` is stateless: it skips keys already in the ledger (`--resume` is the
  default when the ledger exists), reports an unmatched `RUN` as `[CRASHED]` and records it
  so it is not retried (unless `--retry-crashed`), and never depends on console output.
- After an unexpected reboot: check `HKLM\SYSTEM\CurrentControlSet\Control\CrashControl`
  (`CrashDumpEnabled`, `AutoReboot`), then
  `Get-WinEvent -FilterHashtable @{LogName='System'; Id=1001,41,4101}` and
  `C:\Windows\LiveKernelReports`. Consider raising `TdrDelay` to 10 s (keep `TdrLevel`
  default) to avoid spurious `0x116` from shader compile time.

## Usage

```bat
tests\run_caps_probe.bat build\bin\Release --list-adapters
tests\run_caps_probe.bat build\bin\Release --adapter auto
tests\run_caps_probe.bat build\bin\Release --adapter Intel --verify
tests\run_caps_probe.bat build\bin\Release --all-formats
tests\run_caps_probe.bat build\bin\Release --tiled-functional
tests\run_caps_probe.bat build\bin\Release --fl12-raster
tests\run_caps_probe.bat build\bin\Release --retry-crashed --verify
```
