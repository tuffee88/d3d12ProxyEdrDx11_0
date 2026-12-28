# Proxy PSO and device-removed trace logging (findings)

Design: `tests/pso_trace_design.md`. Implementation: `dllAuxPso.cpp/.h`,
`dllAuxCfg.cpp/.h` (`PsoTrace`, `PsoDump`, `PsoDumpDir`),
`dllAuxCaps.cpp` (remaining `D3D12_OPTIONS` fields), `dllmain.cpp`
(install/uninstall), `d3d12_proxy.ini`, `README.md`, mock device,
overlay/regression tests, and offline replay testcase
(`tests/run_pso_replay.bat`, `tests/CMakeLists.txt` `pso_replay_host`).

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
  - `build/rnc_ab_full/` - durable copy of the R&C FL 12_0 full-override
    `pso_dump_ab_full/` manifest and 35 blobs (30 unique failed shapes).
  - `build/pso_replay_results/` - replay outputs/logs:
    - root `replay_output.txt`, `fixture\d3d12_proxy.log` - K6000 debug off.
    - `debug_on\replay_output.txt`, `debug_on\fixture\d3d12_proxy.log` - K6000
      debug on with matching SDK layers.
    - `sdk_layers_1.608.2\d3d12SDKLayers.dll` - official Microsoft
      `Microsoft.Direct3D.D3D12` 1.608.2 x64 debug layer extracted from NuGet
      package (not committed; matches `R&C\D3D12\D3D12Core.dll` file version).
    - `regression_mock.txt`, `overlay_mock.txt`,
      `overlay_real_pso_dump_after_replay.txt` - post-change regression/mock/
      real `pso_dump` reruns.
    - `default_adapter\replay_output.txt` - negative control on the default
      Intel adapter (`pso_hr=0x00000000`, expected replay failure).
    - `all_shapes\replay_output.txt`, `all_shapes_debug_on\replay_output.txt` -
      full 30-shape sweep (compute + graphics) on K6000 with the game Agility
      core, debug off/on, both `30/30` matched `E_INVALIDARG`.
    - `all_shapes_console.txt`, `all_shapes_debug_on_console.txt` - console
      copies of the sweep runs.
    - `step1_single_debug_off\replay_output.txt`,
      `step1_shape1_debug_on\replay_output.txt` - single-shape default and
      graphics `shape_id=1` replay reruns after the sweep changes.
    - `step1_regression_mock.txt`, `step1_overlay_mock.txt`,
      `step1_overlay_real_pso_dump.txt` - post-change regression, mock phase and
      real `pso_dump` profile reruns.
    - `step1_mock_fixtures/`, `step1_mock_results/`,
      `step1_real_pso_dump_fixtures/`, `step1_real_pso_dump_results/` - kept
      fixtures/manifests proving `input_layout` capture (mock has one POSITION
      element; real empty-descriptor run records `num_elements=0`).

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
rem Replay of the full-override R&C manifest on K6000, debug off:
tests\run_pso_replay.bat build\bin\Release ^
  "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\pso_dump_ab_full\failed_pso_20261228_180136_426.json" ^
  --debug off --luid 0x00000000000135C1
rem Same replay with matching 1.608.2 debug layer:
tests\run_pso_replay.bat build\bin\Release ^
  "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\pso_dump_ab_full\failed_pso_20261228_180136_426.json" ^
  --debug on --luid 0x00000000000135C1 ^
  --sdklayers build\pso_replay_results\sdk_layers_1.608.2\d3d12SDKLayers.dll ^
  --results-root build\pso_replay_results\debug_on
rem Full 30-shape sweep from the durable manifest, debug off/on:
tests\run_pso_replay.bat build\bin\Release ^
  build\rnc_ab_full\failed_pso_20261228_180136_426.json ^
  --all --debug off --luid 0x00000000000135C1 ^
  --d3d12core "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\D3D12\D3D12Core.dll" ^
  --results-root build\pso_replay_results\all_shapes
tests\run_pso_replay.bat build\bin\Release ^
  build\rnc_ab_full\failed_pso_20261228_180136_426.json ^
  --all --debug on --luid 0x00000000000135C1 ^
  --d3d12core "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\D3D12\D3D12Core.dll" ^
  --sdklayers build\pso_replay_results\sdk_layers_1.608.2\d3d12SDKLayers.dll ^
  --results-root build\pso_replay_results\all_shapes_debug_on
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
| R&C manifest replay K6000 debug off | PASS (`root_sig_hr=S_OK`, `pso_hr=E_INVALIDARG`) |
| R&C manifest replay K6000 debug on | PASS (1 matching validation message) |
| R&C full sweep K6000 debug off (`--all`) | PASS (30/30 shapes matched `E_INVALIDARG`) |
| R&C full sweep K6000 debug on (`--all`) | PASS (30/30 matched; 27x typed-UAV + 3x DS/PS linkage) |
| R&C `--shape-id 1` graphics replay debug on | PASS (`E_INVALIDARG`, DS/PS linkage messages) |
| Post-sweep mock + real `pso_dump` reruns | PASS (11/11 mock, 2/2 real) |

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

### R&C FL 12_0 full-override A/B and replay results

- The game-side A/B run enabled the full override set (`OverrideFeatureLevel=12_0`,
  `OverrideTypedUavLoad=1`, `OverrideTypedUavLoadFormats=set`,
  `OverrideTiledResourcesTier=2`, `OverrideMinPrecision=16bit`) plus
  `PsoTrace=1`, `PsoDump=1`, `CapsTrace=1`. Visual result was unchanged.
- Log/manifest evidence (`build/rnc_ab_full/`, 115 MB log in the game folder):
  - Overrides active: `typed_uav_additional=1`, `tiled_tier=2`,
    `min_precision=2`, FL label `12_0` - but device still real FL `11_0`.
  - Graphics: 14,938 calls, 14,934 `S_OK`, 4 `E_INVALIDARG` -> 3 unique failed
    shapes (VS|PS|DS|HS, DS `SFI0=0x2000`). Compute: 957 calls, 308 `S_OK`,
    649 `E_INVALIDARG`; all 649 failures have CS `SFI0=0x800`
    (`TypedUavLoadAdditionalFormats`), zero `0x800` compute PSOs succeeded.
  - Dominant compute failure: 2,264-byte shader `0x840D5690ABD30F29` (623
    calls, 622 retries) plus 26 one-off compute shapes = same 27 unique compute
    failure shapes as transparent baseline. `GetDeviceRemovedReason` was
    `S_OK` on all 385,793 calls.
  - Manifest: 30 unique shapes, 33 shader blobs, 2 root-signature blobs; no
    dump warnings; finalized on normal detach. EOF at 18:02:19.
- Offline replay (`real_pso_dump_replay`):
  - Selected dominant shape: `shape_id=8`, `calls=623`, `retries=622`,
    `flags=0x0`, `node_mask=0`, `root_sig_node_mask=0`; root-signature and CS
    blob sizes/hashes matched the manifest.
  - Adapter `[1] NVIDIA Quadro K6000 vendor=0x10DE device=0x103A
    luid=0x00000000000135C1`; runtime
    `D3D12Core=...\fixture\D3D12\D3D12Core.dll` (game Agility SDK 1.608.2,
    selected via `pso_replay_host.exe` exports `D3D12SDKVersion=608`,
    `D3D12SDKPath=".\\D3D12\\"`). Root signature recreation `S_OK`.
  - Debug off: `pso_hr=0x80070057` (`E_INVALIDARG`) matched expected exactly;
    `GetDeviceRemovedReason` stayed `S_OK`.
  - Debug on (matching 1.608.2 `d3d12SDKLayers.dll`): one stored message,
    severity=1, category=5, id=622:
    `ID3D12Device::CreateComputeShader: Shader uses new Typed UAV Load formats,
    but the device does not support this. To check for support, check device
    caps via the CheckFeatureSupport() API`.
  - Negative controls during test development: passing no adapter filter chose
    the default Intel UHD 630 and PSO creation returned `S_OK`; running the
    same K6000 shape on the inbox OS runtime also returned `S_OK`. Therefore
    replay must select the game adapter (`--luid`/`--vendor`/`--device`) and
    the game's Agility core (`run_pso_replay.bat` stages both by default,
    except adapter selection which is explicit). Debug on needs matching
    `d3d12SDKLayers.dll`; the game folder ships only `D3D12Core.dll`.
- Full 30-shape replay sweep (`--all`, K6000, game Agility 1.608.2):
  - Debug off and debug on both matched `E_INVALIDARG` on all 30 shapes
    (`replay-summary: shapes=30 matched=30 mismatched=0 errors=0`); every root
    signature recreation returned `S_OK`, every PSO call failed as expected, and
    `GetDeviceRemovedReason()` stayed `S_OK` after every shape.
  - 27/27 compute shapes each produced exactly one debug-layer message:
    severity=1, category=5, id=622, the same typed-UAV-load
    (`TypedUavLoadAdditionalFormats`) capability validation message as the
    dominant shape. No other compute validation message appeared.
  - 3/3 graphics shapes (VS|PS|DS|HS, shared root signature) each produced 8
    stored debug-layer messages, all severity=1, category=5, and all Domain
    Shader -> Pixel Shader linkage errors: ids 660/662/664 report `TEXCOORD`
    hardware-register/component-mask mismatches and an output semantic never
    written by the upstream stage, and id 660 reports `SV_RenderTargetArrayIndex`
    defined for mismatched hardware registers. No typed-UAV message and no
    viewport/RT-array-index capability message appeared.
  - Consequence: the graphics failures are a separate root cause (the dumped
    DS/PS pair is inherently signature-incompatible; the DS `SFI0 0x2000` flag
    did not surface as the reported validation error), whereas all 27 compute
    failures share the single typed-UAV capability cause. Graphics failures are
    rare (4 calls, 3 shapes) compared with 649 compute failures.
  - The R&C manifest predates `input_layout` capture, so graphics replay used an
    empty input layout and printed the explicit fallback note; the VS input
    signature uses only `SV_VertexID`/`SV_InstanceID`, and the reported errors
    are DS->PS linkage, so this did not affect the failure reason. New manifests
    now capture `input_layout` (verified in mock and real `pso_dump` reruns).
- `PsoDump` manifests do not include adapter LUID/vendor/device; the replay
  script still takes explicit filters.

## Notes / next step

- The unmodified dumped compute PSOs are rejected by the Agility 1.608.2
  runtime on the real K6000 with the typed-UAV capability validation message,
  proving the failure is native runtime/device validation, not a proxy or
  manifest issue. Spoofed caps do not change it.
- Next step (step 2): static audit of all 33 unique dumped shader blobs to see
  whether the `SFI0 0x800` compute flags are genuine additional-format typed UAV
  loads or over-marked, and which subsystems the failing compute shaders belong
  to. The graphics linkage errors are tracked separately; they are not the same
  capability gate.
- No game files, game registry, or game-side behavior were modified; the
  earlier dummy-tile POC and default proxy behavior remain unchanged.
