# Proxy PSO and device-removed trace logging (findings)

Design: `tests/pso_trace_design.md`. Implementation: `dllAuxPso.cpp/.h`,
`dllAuxCfg.cpp/.h` (`PsoTrace`, `PsoDump`, `PsoDumpDir`),
`dllAuxCaps.cpp` (remaining `D3D12_OPTIONS` fields), `dllmain.cpp`
(install/uninstall), `d3d12_proxy.ini`, `README.md`, mock device, and
overlay/regression tests.

## Setup

- Run date: 2026-12-28. Host: Windows 10 19045.
- Adapter for real-device checks: K6000, vendor `0x10DE`, device `0x103A`,
  driver R475.14. Known baseline: FL `11_0`, SM `6.5`,
  `TiledResourcesTier=1`, `TypedUAVLoadAdditionalFormats=0`,
  `MinPrecisionSupport=0`, `ROVsSupported=0`,
  `ConservativeRasterizationTier=0`, resource binding Tier 2.
- Build: CMake Release full build of `build/` succeeded with no compiler
  warnings.
- Evidence root (gitignored): `build/pso_trace_results/` (initial PsoTrace
  implementation) and `build/pso_dump_results/` (PsoDump + trace enrichment):
  - `build/pso_dump_results/regression_mock.txt` -
    `tests\run_tests.bat build\bin\Release`.
  - `build/pso_dump_results/overlay_mock.txt` - mock phase (11 tests incl.
    `pso_dump`, `pso_dump_disabled`, `pso_dump_dir_fail`).
  - `build/pso_dump_results/overlay_real_pso_trace_k6000.txt` - real-device
    `pso_trace` profile on K6000 (debug off and on).
  - `build/pso_dump_results/overlay_real_pso_dump_k6000.txt` - real-device
    `pso_dump` profile on K6000 (debug off and on).
  - `build/pso_dump_results/mock_fixtures/`, `mock_results/`,
    `real_trace_fixtures/`, `real_trace_results/`, `real_fixtures/`,
    `real_results/` - kept fixtures, `overlay_test` outputs, proxy logs and
    the real `abs_dump/failed_pso_*.json` manifest
    (`real_fixtures/real/pso_dump/abs_dump/`).

Commands:

```bat
tests\run_tests.bat build\bin\Release
tests\run_caps_overlay.bat build\bin\Release --phase mock ^
  --fixtures-root build\pso_dump_results\mock_fixtures ^
  --results-root build\pso_dump_results\mock_results
tests\run_caps_overlay.bat build\bin\Release --phase real --profile pso_trace ^
  --vendor 0x10DE --device 0x103A ^
  --fixtures-root build\pso_dump_results\real_trace_fixtures ^
  --results-root build\pso_dump_results\real_trace_results
tests\run_caps_overlay.bat build\bin\Release --phase real --profile pso_dump ^
  --vendor 0x10DE --device 0x103A ^
  --fixtures-root build\pso_dump_results\real_fixtures ^
  --results-root build\pso_dump_results\real_results
```

## Results

| Run | Result |
|---|---|
| `tests\run_tests.bat build\bin\Release` | 10 PASS, 0 FAIL |
| Mock overlay phase (11 tests incl. `pso_trace`, `pso_dump`, `pso_dump_disabled`, `pso_dump_dir_fail`, `transparent`, `config_warnings`) | 11 PASS, 0 FAIL |
| Real K6000 `real_pso_trace` debug off | PASS |
| Real K6000 `real_pso_trace` debug on | PASS |
| Real K6000 `real_pso_dump` debug off | PASS |
| Real K6000 `real_pso_dump` debug on | PASS |

### Opt-in / transparency

- With no INI or `PsoTrace` unset, slots 10/11/37 are not in the proxy module
  and no `Pso trace:`/`[pso_trace]` line is logged; `transparent` and
  `data_size_unknown` still pass, and `CheckFeatureSupport` remains unhooked.
- `PsoTrace=maybe` logs `Invalid PsoTrace` and falls back to `PsoTrace=0`;
  `[pso_trace]` remains disabled and other overrides/config warnings behave as
  before.
- `PsoTrace=1` alone installs the three PSO/device-removed hooks without
  hooking `CheckFeatureSupport` (slot 13), confirming independence from
  `CapsTrace`/`TiledTrace` and capability overrides.

### Mock trace content (`pso_trace`)

- Config summary logs `CapsTrace=0, TiledTrace=0, PsoTrace=1`; hook-install
  line logs.
- Graphics PSO: forwarded to fake original (`E_NOTIMPL`), output left null,
  descriptor fields logged (`node_mask=3`, blend, conservative, forced sample
  count `8`, depth state, RTV/DSV values), stage summary `VS|PS`, both shader
  blobs parsed (`bytes=72`, `container=DXBC+DXIL`, `dxil=1`, `sfi0=1`,
  `sfi0_flags=0x00000800`, `typed_uav_additional_sfi0=1`,
  `chunks=DXIL,SFI0`, `fault=0`).
- Compute PSO: forwarded (`E_NOTIMPL`), call sequence `2`, `node_mask=2`,
  `stages=CS`, shader blob parsed for `CS`.
- Null graphics descriptor: forwarded, fails, logged as `desc=null` without
  crashing.
- `GetDeviceRemovedReason`: forwarded `E_NOTIMPL`, logged as
  `call=1 hr=0x80004001 hr_name=E_NOTIMPL`.
- Device refcount remains valid after PSO hook installation.

### Real K6000 trace content (`real_pso_trace`)

Both debug-off and debug-on passed the same checks: QI identity preserved and
refcount balanced, healthy `GetDeviceRemovedReason` logged
`hr=0x00000000 hr_name=S_OK`, and invalid empty graphics/compute PSO
descriptors returned failure (`E_INVALIDARG`) and produced `[pso_trace]` lines
with `stages=none`. No device removal or coupled behavior change occurred.

Example log excerpt (debug off):

```text
Proxy caps config: OverrideFeatureLevel=off, ... CapsTrace=0, TiledTrace=0, PsoTrace=1, PsoDump=0, PsoDumpDir=...
[pso_trace] device=000001FF... adapter_luid=0x0000000000000000 nodes=0 root_sig_hook=0
Pso trace: hooks installed (CreateGraphicsPipelineState, CreateComputePipelineState, GetDeviceRemovedReason)
[pso_trace] api=GetDeviceRemovedReason call=1 hr=0x00000000 hr_name=S_OK device=000001FF...
[pso_trace] api=CreateGraphicsPipelineState call=1 device=000001FF... hr=0x80070057 hr_name=E_INVALIDARG ... stages=none
[pso_trace] api=CreateComputePipelineState call=2 device=000001FF... hr=0x80070057 hr_name=E_INVALIDARG ... stages=none
```

### Enrichment and failing-PSO dump results

- `pso_trace` mock still hooks only slots 10/11/37 (not 13 or 16), creates no
  `pso_dump` directory, logs `PsoDump=0`, and now emits device identity on
  hook/PSO/shader lines plus adapter LUID on hook install. Synthetic shader
  blobs log `sfi0_bits=TypedUavLoadAdditionalFormats` /
  `ViewportAndRtArrayIndexFromAnyShaderFeedingRasterizer` and
  `signatures=ISGN=POSITION;OSGN=SV_Position;OSG5=TEXCOORD2;PSG1=DEPTH`.
- `caps_trace` mock logs all 15 `D3D12_OPTIONS` fields while preserving the
  existing checked fields.
- `pso_dump` mock:
  - Default `<fixture>\pso_dump\{shaders,rootsigs}` created on demand; slot 16
    hooked and fake root signature captured in memory (node mask 7, 48 bytes)
    but not written until a failed PSO referenced it.
  - Graphics and compute failed PSOs returned `E_NOTIMPL` unchanged with null
    output. Identical 72-byte DXBC blobs across VS/PS/CS and retries produced
    exactly one content-addressed `shaders/<hash>_72.dxbc`; the 48-byte root
    signature produced exactly one `rootsigs/<hash>_48.bin`; file bytes and
    names matched independently computed FNV-1a hashes.
  - Three calls with the same graphics/compute shapes and one distinct compute
    shape produced three `shape_id` entries; retried entries showed
    `calls:2`/`retries:1`, the new shape `calls:1`/`retries:0`. Manifest
    contained first/last call/time, `E_NOTIMPL`/`0x80004001`, device identity,
    root-signature identity/file, stage hashes/files, SFI0/signature hints,
    full blend/rasterizer/depth-stencil/sample/RTV/DSV/stream-output fields.
  - Device refcount remained valid.
- `pso_dump_disabled` mock: `PsoDump=1` with `PsoTrace=0` logged
  `PsoDump=1 requires PsoTrace=1`, summary `PsoDump=0`, hooked no slots 10/11/16,
  created no directory and emitted no `[pso_trace]` lines.
- `pso_dump_dir_fail` mock: INI `PsoDumpDir=blocker.txt\pso_dump` where
  `blocker.txt` is a file logged `[WARN] Pso dump: could not create dump
  directory ... dumping disabled`; slot 16 still installed, PSO return stayed
  `E_NOTIMPL`, `[pso_trace]` continued, no dump attempts occurred.
- `real_pso_dump` K6000 (debug off/on): absolute `PsoDumpDir` created on
  demand, slot 16 hooked, invalid real graphics/compute descriptors failed with
  `E_INVALIDARG` and produced one `failed_pso_*.json` with both APIs, `stages:
  "none"`, empty `shader_stages`, `root_sig_file:null`; no unreferenced
  shaders/root signatures were written. QI identity/refcount balanced.

## Notes / next step

- Game evidence for Valhalla and Ratchet & Clank: Rift Apart is not collected
  in this change (both titles require spoofed/proxied FL 12_0 and
  debugging-friendly builds are being installed). Enable `LogEnabled=1` and
  `PsoTrace=1` (optionally `CapsTrace=1`) in the fixture/game-side proxy INI
  and collect `[pso_trace]`/`[caps_trace]` logs to attribute failures to
  mandatory FL 12_0 gaps (Tiled Tier 2, typed UAV additional formats, Min/Max,
  forced sample count/TIR) versus optional features (conservative raster/ROV,
  etc.).
- No game files, game registry, or game-side behavior were modified; the
  earlier dummy-tile POC and default proxy behavior remain unchanged.
