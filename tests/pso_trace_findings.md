# Proxy PSO and device-removed trace logging (findings)

Design: `tests/pso_trace_design.md`. Implementation: `dllAuxPso.cpp/.h`,
`dllAuxCfg.cpp/.h` (`PsoTrace`, `PsoDump`, `PsoDumpDir`),
`dllAuxCaps.cpp` (remaining `D3D12_OPTIONS` fields), `dllmain.cpp`
(install/uninstall), `d3d12_proxy.ini`, `README.md`, mock device,
overlay/regression tests, offline replay testcase
(`tests/run_pso_replay.bat`, `tests/CMakeLists.txt` `pso_replay_host`), and
offline DXBC audit tool (`tests/dxbc_inspect.cpp`, `tests/mini_json.h`,
`tests/CMakeLists.txt` `dxbc_inspect`).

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
    - `dxbc_audit\dxbc_audit.txt` - step-2 `dxbc_inspect` audit of all 33
      unique blobs referenced by the durable R&C manifest, plus `shapes:` and
      `summary:` sections (759 lines, `audit: PASS`).
    - `dxbc_audit\dxbc_audit_negative_strip0x800.txt` and
      `dxbc_audit\negatives\840D5690ABD30F29_2264_strip0x800_rehash.dxbc` -
      negative control: a copy of the shape-8 cs_5_0 blob with only SFI0
      `0x800` cleared and the DXBC checksum recomputed at
      `build\pso_replay_results\dxbc_audit\negatives\`; the tool reports
      `checksum: valid`, `sfi0: flags=0x00000000`, `notes: none`,
      `verdict: missing-flag` and exits 1.
    - `dxbc_audit\dxbc_audit_real_dump_manifest.txt` - audit of the post-step-1
      real `pso_dump` manifest (2 invalid empty-descriptor shapes, 0 blobs);
      PASS confirms the tool handles manifests with no `shader_stages`.
    - `dxbc_audit\typed_load_matrix.txt` - extended step-2 `dxbc_inspect`
      audit of the durable R&C manifest (913 lines, `audit: PASS`): adds RDEF
      parsing/cross-check, per-UAV typed store/atomic counts, and the
      `typed-load-matrix` section (79 shape/UAV rows, 9 format-summary rows).
    - `dxbc_audit\typed_load_matrix_negative_strip0x800.txt` - rerun of the
      stripped-`0x800` negative control with the extended tool: `checksum:
      valid`, RDEF matched (`uint2` -> `R32G32_UINT`), still `missing-flag`,
      exit 1, `audit: FINDINGS (1)`.
    - `sfi0_gate_probe\manifest\failed_pso_20261228_180136_426.json` - staged
      copy of the durable manifest whose shape-8 stage points at the
      strip-`0x800`/rehash blob (manifest hash `0x350E288E40D4E379`,
      `sfi0_flags=0x0`, `sfi0_bits=none`); source manifest/blobs untouched.
    - `sfi0_gate_probe\k6000_debug_off\replay_output.txt`,
      `sfi0_gate_probe\k6000_debug_off_console.txt` - K6000 replay of the
      stripped shape 8 with the original `E_INVALIDARG` expectation: PSO
      returned `S_OK` (`pso_hr=0x00000000`), so only the old expectation failed.
    - `sfi0_gate_probe\k6000_debug_off_accept\replay_output.txt`,
      `sfi0_gate_probe\k6000_debug_off_accept_console.txt` - same K6000 replay
      with `--expect-hr 0x00000000`: PASS, exit 0.
    - `sfi0_gate_probe\k6000_debug_on\replay_output.txt`,
      `sfi0_gate_probe\k6000_debug_on_console.txt` - same replay with matching
      1.608.2 debug layers: `pso_hr=0x00000000`, `stored messages after replay:
      0`, PASS, exit 0.
    - `step2_regression_mock.txt`, `step2_overlay_mock.txt`,
      `step2_overlay_real_pso_dump.txt`, `step2_single_default.txt` - post-
      `mini_json.h` extraction regression, mock phase, real `pso_dump`
      profile, and default single-shape replay (still selects `shape_id=8`,
      `calls=623`/`retries=622`, `E_INVALIDARG`); outputs kept under
      `step2_mock_*`, `step2_real_pso_dump_*`, `step2_single_default\`.
    - `igpu_all_shapes\replay_output.txt`, `igpu_all_shapes_console.txt` -
      full 30-shape replay sweep on the Intel UHD Graphics 630 iGPU
      (`vendor=0x8086 device=0x3E98 luid=0x00000000000131B5`) with the game
      Agility 1.608.2 core, debug off, `--expect-hr 0x00000000`: 27/27 compute
      shapes `S_OK`, 3/3 graphics shapes `E_INVALIDARG`, summary
      `shapes=30 matched=27 mismatched=3 errors=0` (exit 1 only because one
      expected HR was applied to all shapes).
    - `igpu_all_shapes_debug_on\replay_output.txt`,
      `igpu_all_shapes_debug_on_console.txt` - same iGPU sweep with matching
      1.608.2 debug layers: compute 27/27 `S_OK` with 0 stored messages each;
      graphics 3/3 `E_INVALIDARG` with 8 stored messages each (6x id 660,
      1x id 662, 1x id 664, all server-side DS->PS linkage).
    - `igpu_single_shape8\replay_output.txt`,
      `igpu_single_shape8_console.txt` - default single-shape replay on the
      iGPU still selects `shape_id=8` (`calls=623`/`retries=622`) and returns
      `S_OK` with `--expect-hr 0x00000000` (PASS).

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
rem iGPU (Intel UHD 630) same-manifest sweep, debug off/on:
tests\run_pso_replay.bat build\bin\Release ^
  build\rnc_ab_full\failed_pso_20261228_180136_426.json ^
  --all --debug off --vendor 0x8086 --device 0x3E98 --expect-hr 0x00000000 ^
  --d3d12core "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\D3D12\D3D12Core.dll" ^
  --results-root build\pso_replay_results\igpu_all_shapes
tests\run_pso_replay.bat build\bin\Release ^
  build\rnc_ab_full\failed_pso_20261228_180136_426.json ^
  --all --debug on --vendor 0x8086 --device 0x3E98 --expect-hr 0x00000000 ^
  --d3d12core "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\D3D12\D3D12Core.dll" ^
  --sdklayers build\pso_replay_results\sdk_layers_1.608.2\d3d12SDKLayers.dll ^
  --results-root build\pso_replay_results\igpu_all_shapes_debug_on
rem Step-2 static audit of every unique blob in the durable manifest:
build\bin\Release\dxbc_inspect.exe ^
  --manifest build\rnc_ab_full\failed_pso_20261228_180136_426.json ^
  --out build\pso_replay_results\dxbc_audit\dxbc_audit.txt
rem Negative control: strip 0x800 + recompute checksum, audit single blob:
build\bin\Release\dxbc_inspect.exe ^
  build\pso_replay_results\dxbc_audit\negatives\840D5690ABD30F29_2264_strip0x800_rehash.dxbc ^
  --out build\pso_replay_results\dxbc_audit\dxbc_audit_negative_strip0x800.txt
rem Extended audit with RDEF cross-check + typed-load matrix:
build\bin\Release\dxbc_inspect.exe ^
  --manifest build\rnc_ab_full\failed_pso_20261228_180136_426.json ^
  --out build\pso_replay_results\dxbc_audit\typed_load_matrix.txt
build\bin\Release\dxbc_inspect.exe ^
  build\pso_replay_results\dxbc_audit\negatives\840D5690ABD30F29_2264_strip0x800_rehash.dxbc ^
  --out build\pso_replay_results\dxbc_audit\typed_load_matrix_negative_strip0x800.txt
rem SFI0 gate probe (staged manifest copy, shape 8 only, K6000, Agility 1.608.2):
tests\run_pso_replay.bat build\bin\Release ^
  build\pso_replay_results\sfi0_gate_probe\manifest\failed_pso_20261228_180136_426.json ^
  --shape-id 8 --debug off --vendor 0x10DE --device 0x103A ^
  --expect-hr 0x80070057 ^
  --d3d12core "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\D3D12\D3D12Core.dll" ^
  --results-root build\pso_replay_results\sfi0_gate_probe\k6000_debug_off
tests\run_pso_replay.bat build\bin\Release ^
  build\pso_replay_results\sfi0_gate_probe\manifest\failed_pso_20261228_180136_426.json ^
  --shape-id 8 --debug off --vendor 0x10DE --device 0x103A ^
  --expect-hr 0x00000000 ^
  --d3d12core "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\D3D12\D3D12Core.dll" ^
  --results-root build\pso_replay_results\sfi0_gate_probe\k6000_debug_off_accept
tests\run_pso_replay.bat build\bin\Release ^
  build\pso_replay_results\sfi0_gate_probe\manifest\failed_pso_20261228_180136_426.json ^
  --shape-id 8 --debug on --vendor 0x10DE --device 0x103A ^
  --expect-hr 0x00000000 ^
  --d3d12core "C:\Program Files (x86)\Steam\steamapps\common\Ratchet & Clank - Rift Apart\D3D12\D3D12Core.dll" ^
  --sdklayers build\pso_replay_results\sdk_layers_1.608.2\d3d12SDKLayers.dll ^
  --results-root build\pso_replay_results\sfi0_gate_probe\k6000_debug_on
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
| Step-2 `dxbc_inspect` audit of durable R&C manifest | PASS (33/33 blobs, 27/27 compute genuine, 0 over-marked/missing, 3/3 DS/PS linkage mismatches) |
| Step-2 negative control (strip `0x800`, rehash, reuse blob) | FINDINGS (exit 1, `missing-flag`, checksum valid) |
| Post-`mini_json.h` regression, mock, real `pso_dump`, default replay | PASS (10/10, 11/11, 2/2, shape 8 `E_INVALIDARG`) |
| R&C full sweep iGPU Intel UHD 630 debug off (`--all`, `--expect-hr 0`) | 27/27 compute `S_OK`; 3/3 graphics `E_INVALIDARG`; 0 errors |
| R&C full sweep iGPU debug on (`--all`, `--expect-hr 0`) | 27/27 compute `S_OK` with 0 messages; 3/3 graphics `E_INVALIDARG` with 8 DS/PS messages each |
| iGPU default single-shape replay (`--expect-hr 0`) | PASS (shape 8, `S_OK`) |
| Extended step-2 audit + RDEF cross-check + typed-load matrix | PASS (79 rows, 277/277 bindings matched, 0 format mismatches, 168 loads / 77 stores / 1 UAV atomic) |
| Extended negative control on stripped-`0x800` blob | FINDINGS (exit 1, `missing-flag`, RDEF matched) |
| Stripped-SFI0 shape-8 gate probe K6000 debug off (old `E_INVALIDARG` expectation) | PSO `S_OK` (`0x00000000`); only old expectation mismatched |
| Stripped-SFI0 shape-8 gate probe K6000 debug off (`--expect-hr 0`) | PASS (exit 0, device not removed) |
| Stripped-SFI0 shape-8 gate probe K6000 debug on (`--expect-hr 0`) | PASS (exit 0, 0 stored debug messages) |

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

### Step 2: static DXBC audit (`dxbc_inspect`)

- Tool: `build\bin\Release\dxbc_inspect.exe` (Release build clean; dynamically
  loads `%SystemRoot%\System32\D3DCompiler_47.dll!D3DDisassemble`, never links
  `d3d12.lib`, read-only on manifest/blobs). Manifest run:
  `dxbc_inspect: manifest=build\rnc_ab_full\failed_pso_20261228_180136_426.json
  shapes=30 blobs=33`, exit 0, `audit: PASS`.
- Container/integrity: 33/33 DXBC checksums valid, 0 disassembly failures;
  27 `cs_5_0`, 3 `ds_5_0`, 1 `ps_5_0`, 1 `vs_5_0`, 1 `hs_5_0` (6 graphics
  blobs across 3 shapes); SFI0 absent on VS/PS/HS, present on all 27 CS and
  all 3 DS blobs. Manifest cross-check over all 39 stage references: 0
  `sfi0_flags` mismatches, 0 `bytes` mismatches, 0 stage mismatches (absent
  manifest SFI0 matches absent chunk = 0). SFI0-to-disassembler-note
  cross-check: 33/33 consistent.
- SFI0 flags observed on compute: `0x800` x19, `0x808` x7, `0x818` x1 - i.e.
  all 27 compute blobs carry `0x800` (`TypedUavLoadAdditionalFormats`); only
  known bits appear (`0x8` 64 UAV slots, `0x10` minimum-precision data types,
  `0x800`, `0x2000`), no unknown bits. DS blobs carry only `0x2000`
  (`ViewportAndRtArrayIndexFromAnyShaderFeedingRasterizer`).
- Typed-UAV verdict: 168 `ld_uav_typed*` instructions across the 27 CS blobs;
  every compute blob loads from at least one non-baseline (non-`float`/`uint`/
  `sint`) UAV format, resolved through the Resource Bindings table
  (`uint2`, `uint4`, `float2`, `float3`, `float4`, `unorm`, ...), so
  **27/27 compute blobs are `genuine`, 0 `over-marked`, 0 `missing-flag`, 0
  `unknown`**. No compute blob is over-marked; the `0x800` requirement is
  real shader content, not stale/tool-inflated flags.
- Compute subsystem families (blobs / shapes calls):
  - `vfx-bitonic-sort`: 3 blobs, 625 calls: shape 8
    (`840D5690ABD30F29_2264`, blob[10]) reads `uint2` from `g_PreSortOutput`
    and is the dominant 623-call shape; shape 9 (`B50249819920E3E7_1268`,
    blob[11]); shape 7 (`D91F7D09C0B33C20_1960`, blob[9]).
  - `vfx-index-pair-sort`: 3 blobs, 3 calls (shapes 25/26/27, e.g. shape 25
    reads `uint` and `uint2` from `g_VFXIndexPairsOutput`).
  - `terrain-paint`: 7 blobs, 7 calls (shapes 14, 15, 17, 18, 19, 20, 22).
  - `terrain-procedural`: 4 blobs, 4 calls (shapes 16, 21, 23, 24; some also
    carry `0x808`).
  - `terrain-clipmap-splat`: 1 blob, 1 call (shape 13).
  - `skin-fuzz`: 2 blobs, 2 calls (shapes 10/11; `float3`/`float2`/`unorm`).
  - `voxel-cone-trace`: 2 blobs, 2 calls (shapes 28/29; `float4`).
  - `bc-compress`: 2 blobs, 2 calls (shapes 5/6; `uint4`).
  - `volumetric-clouds`: 1 blob, 1 call (shape 12).
  - `texture-copy`: 1 blob, 1 call (shape 4; `float4`).
  - `spd-downsample`: 1 blob, 1 call (shape 30; `float4` 2D-array, SFI0
    `0x818` with minimum-precision `0x10`).
- Negative control: clearing only SFI0 `0x800` in the shape-8 blob and
  recomputing the DXBC checksum produced `checksum: valid`,
  `sfi0=0x00000000`, `notes: none`, `verdict: missing-flag` (still 2 typed
  load instructions), exit 1, `audit: FINDINGS (1)`. The disassembler notes are
  derived from SFI0 (they disappear with the bit), so the instruction-level
  verdict is the independent check and works in both directions.
- Graphics (`shape 1/2/3`, VS|PS|DS|HS): DS blobs each carry `SFI0 0x2000`
  (`9A642B4F0BED67AF_7988`, `ECE86C2ED3551DEA_7976`, `4D9C175E59D429C8_7976`),
  all three `genuine` because each contains
  `dcl_output_siv o1.x, rendertarget_array_index`; this flag is not the
  reported validation failure. Linkage: `VS->HS` 5/5 rows OK and `HS->DS` 5/5
  OK for all 3 shapes; `DS->PS` mismatches 6 of 7 PS input rows for all 3
  shapes (`1/7` matched). DS writes `SV_POSITION` reg 0, `SV_RenderTargetArrayIndex`
  reg 1 and `TEXCOORD0..7` regs 2..9 (TEXCOORD4..7 declared, `Used` empty),
  while PS expects `SV_POSITION` reg 0, `TEXCOORD0..4` regs 1..5 (used) and
  `SV_RenderTargetArrayIndex` reg 6 (unused): TEXCOORD0..4 are shifted by one
  register (and TEXCOORD1.z / TEXCOORD4.xy are read downstream but never
  written upstream), and `SV_RenderTargetArrayIndex` is at input reg 6 vs
  output reg 1. This is an inherent DS/PS signature incompatibility, matching
  the replay debug-layer messages 660/662/664, separate from the compute
  typed-UAV gate.
- `mini_json.h` extraction: post-refactor `tests\run_tests.bat` 10/10, mock
  overlay 11/11, real `pso_dump` profile 2/2, and default single-shape replay
  still selects `shape_id=8` (`calls=623`, `retries=622`) and matches
  `E_INVALIDARG` on K6000 with Agility 1.608.2; all PASS.

### iGPU replay confirmation (same manifest, Intel UHD 630)

- The same durable R&C manifest was replayed on the Intel UHD Graphics 630
  iGPU (`vendor=0x8086 device=0x3E98 luid=0x00000000000131B5`) using the game
  Agility 1.608.2 `D3D12Core.dll`, explicit adapter filter, debug off and on.
  All 30 root signatures recreated `S_OK` and `GetDeviceRemovedReason` stayed
  `S_OK` after every shape.
- Debug off, `--expect-hr 0x00000000`: all 27 compute shapes (shape 4..30)
  returned `S_OK` (0x00000000); all 3 graphics shapes (shape 1..3) returned
  `E_INVALIDARG` (0x80070057). Internal summary:
  `replay-summary: shapes=30 matched=27 mismatched=3 errors=0`. The script
  exits 1 only because `--all` applies the single `--expect-hr` to every
  shape and the 3 graphics shapes did not match the compute success expectation;
  there were 0 harness errors.
- Debug on (matching 1.608.2 `d3d12SDKLayers.dll`): every one of the 27 compute
  shapes returned `S_OK` with 0 stored debug messages (the K6000 typed-UAV
  id 622 message is absent because the iGPU supports the capability); each of
  the 3 graphics shapes returned `E_INVALIDARG` with the identical 8 stored
  server-side DS->PS linkage messages (6x id 660, 1x id 662, 1x id 664) seen
  on the K6000.
- Default single-shape replay on the iGPU (no `--shape-id`/`--all`, debug off)
  still selected `shape_id=8` (`calls=623`, `retries=622`) and returned `S_OK`
  with `--expect-hr 0x00000000` (PASS).
- Interpretation: the 27 compute PSO failures are specific to the K6000's
  missing typed-UAV capability and disappear unchanged on a capable adapter,
  confirming the real-content `SFI0 0x800` audit. The 3 graphics failures
  reproduce identically on a different vendor/architecture, confirming they
  are a hardware-independent DS/PS shader-signature mismatch, not the
  `0x2000` capability gate and not a K6000-only issue.

### Step-1/Step-2 follow-up: typed-load requirement matrix (`dxbc_inspect`)

- `dxbc_inspect` now parses the DXBC `RDEF` chunk (28-byte SM5 header,
  32-byte resource records, bounds-checked names) and derives the
  disassembler-style format token from `D3D_RESOURCE_RETURN_TYPE` plus the
  `D3D_SIF_TEXTURE_COMPONENTS` bits (`((flags >> 2) & 3) + 1` components).
  Across all 33 blobs, all 277 `Resource Bindings` rows matched RDEF by name
  and register: **277 matched, 0 format mismatches, 0 unmatched**. This
  validates the audit's format assumptions instead of trusting the
  disassembler token alone.
- DXGI mapping: the RDEF-validated 32-bit formats map directly to
  `float`->`R32_FLOAT`, `float2`->`R32G32_FLOAT`, `float3`->`R32G32B32_FLOAT`,
  `float4`->`R32G32B32A32_FLOAT`, `uint`->`R32_UINT`, `uint2`->`R32G32_UINT`,
  `uint4`->`R32G32B32A32_UINT`. `unorm` resolves to a 1-component UNORM
  (`R8_UNORM` or `R16_UNORM`); RDEF does not encode component bit width, so
  the exact width requires the bound UAV view. The single `unorm` case is
  shape 11 `g_SkinFuzzMaskOutput` (u1).
- Static instruction totals on compute: 168 typed loads, 77 typed stores,
  and 1 UAV atomic across 27 blobs. The only UAV atomic is shape 30
  `imm_atomic_iadd` on structured `spdGlobalAtomic` (u1, RDEF
  `struct`/`r/w`, stride 24); it is structured-buffer content, not typed-UAV
  format evidence. (`atomic_or g0` is groupshared, not a UAV.) No typed
  UAV atomics exist.
- Per-format matrix (compute shape/UAV rows; `calls` is unique shape calls
  within that format, so rows with multiple formats per shape are not
  additive; the 27 non-baseline-load shapes total 649 calls):

  | Format | RDEF / DXGI | Class | Rows | Blobs | Shapes | Calls | Loads | Stores | Atomics | Families |
  |---|---|---|---:|---:|---:|---:|---:|---:|---:|---|
  | `float` | `R32_FLOAT` | baseline | 2 | 1 | 1 | 1 | 0 | 2 | 0 | voxel-cone-trace |
  | `float2` | `R32G32_FLOAT` | additional | 1 | 1 | 1 | 1 | 1 | 1 | 0 | skin-fuzz |
  | `float3` | `R32G32B32_FLOAT` | additional | 2 | 2 | 2 | 2 | 2 | 2 | 0 | skin-fuzz |
  | `float4` | `R32G32B32A32_FLOAT` | additional | 61 | 17 | 17 | 17 | 146 | 54 | 0 | texture-copy, volumetric-clouds, terrain-clipmap-splat, terrain-paint, terrain-procedural, voxel-cone-trace, spd-downsample |
  | `struct` | `n/a(structured/raw)` | structured | 1 | 1 | 1 | 1 | 0 | 0 | 1 | spd-downsample |
  | `uint` | `R32_UINT` | baseline | 3 | 3 | 3 | 3 | 3 | 0 | 0 | vfx-index-pair-sort |
  | `uint2` | `R32G32_UINT` | additional | 6 | 6 | 6 | 628 | 12 | 12 | 0 | vfx-bitonic-sort, vfx-index-pair-sort |
  | `uint4` | `R32G32B32A32_UINT` | additional | 2 | 2 | 2 | 2 | 3 | 5 | 0 | bc-compress |
  | `unorm` | `UNORM1(R8_UNORM or R16_UNORM)` | additional | 1 | 1 | 1 | 1 | 1 | 1 | 0 | skin-fuzz |

- Call-weighted priority is unchanged and even more concentrated once
  validated: `uint2` covers 628 calls (625 `vfx-bitonic-sort` including the
  623-call shape 8, plus 3 `vfx-index-pair-sort`), and every non-baseline
  load-required format also has typed stores (77 stores total). Baseline
  `float`/`uint` accesses exist alongside the non-baseline ones and do not
  require `0x800` by themselves.
- Other SFI0 bits: 19 compute blobs carry only `0x800`; 7 carry `0x808`
  (shapes 15, 16, 19, 21, 22, 23, 24, all terrain paint/procedural,
  adding `64UavSlots`); shape 30 carries `0x818` (also
  `MinimumPrecisionDataTypes`). Every matrix row records its blob's exact
  SFI0 word, and the audit still reports 27/27 `genuine` with PASS.
- Caveats for ad-hoc patching: the matrix is static instruction presence,
  not proof that every load executes at runtime; call counts are PSO-creation
  attempts, not dispatches; `unorm` bit width is unresolved offline; typed
  stores/atomics show the same UAVs are written as well as read. A correct
  shader-level workaround would have to preserve both typed load and store
  semantics (or rewrite the whole access pattern), not just clear a flag.

### Stripped-SFI0 gate probe (shape 8, K6000, Agility 1.608.2)

- Staged evidence: copied the durable R&C dump into
  `build\pso_replay_results\sfi0_gate_probe\manifest`, replaced only the
  shape-8 `shaders/840D5690ABD30F29_2264.dxbc` with the already-built
  negative-control blob (SFI0 `0x00000000`, checksum valid, same 2264-byte
  size, FNV-1a64 `0x840D5690ABD30F29` -> `0x350E288E40D4E379`), and updated
  only that stage's manifest hash/`sfi0_flags`/`sfi0_bits`. The durable
  manifest and source blobs were not modified.
- K6000 debug off, `--shape-id 8` (calls=623, retries=622): root signature
  recreated `S_OK`, `pso_hr=0x00000000`, `GetDeviceRemovedReason()` stayed
  `S_OK`. Replaying with the original `--expect-hr 0x80070057` failed only
  because the PSO now succeeded; `--expect-hr 0x00000000` gave PASS, exit 0.
- K6000 debug on with matching 1.608.2 `d3d12SDKLayers.dll`: `pso_hr=
  0x00000000`, `[debug] stored messages after replay: 0`,
  `GetDeviceRemovedReason()` `S_OK`, PASS, exit 0.
- Interpretation: for shape 8 on Agility 1.608.2, the typed-UAV
  capability gate is enforced from the SFI0 metadata word (after the DXBC
  container checksum validates), not by scanning the instruction stream,
  and the debug layer does not cross-check the missing `0x800` against the
  two non-baseline `uint2` typed loads. Metadata-only SFI0
  strip+rehash is therefore sufficient for PSO **creation acceptance** on
  the K6000 under this runtime.
- That is not execution correctness: `tests/dxbc_strip.h` and the earlier
  triangle demo already documented that a stripped blob is accepted and
  executes the degraded raw-dword load path (first component raw, rest
  0/0/1). Shape 8's `uint2` bitonic sort reads and writes two-component
  pairs, so flag stripping alone would corrupt data. `dxbc_inspect` still
  reports `missing-flag` for the stripped blob by design: its static audit
  is intentionally stricter than this runtime's metadata-only validation.
  Any usable ad-hoc patch would need real shader translation/rewrite (for
  example scalarized baseline-format typed access or structured replacements)
  in addition to metadata handling, and should be re-probed against newer
  Agility versions if the goal is maintainability across runtime updates.
  The raw-opcode-lowering variant is ruled out by the probe section below.

### Raw-lowering capability probe (K6000 + iGPU, Agility 1.608.2)

Follow-up to the shape-8 fix idea: if a typed buffer UAV shader is lowered to
raw opcodes (`dcl_uav_raw` / `ld_raw_indexable` / `store_raw`, byte offsets
`elementIndex * elementSize`, SFI0 `0x800` legitimately absent) while the
application's UAV descriptor stays typed `R32G32_UINT`, will the runtime
accept it and will the K6000 execute it correctly? Probe:
`tests\typed_uav_raw_probe.cpp` via `tests\run_typed_uav_raw_probe.bat`,
fixture staged with the same Agility 1.608.2 `D3D12Core.dll` used by the game
(and matching `d3d12SDKLayers.dll` for debug-on runs), `--sdk-version 608`,
8-element/64-byte `uint2` buffer, one dispatch of `(1,1,1)` with
`[numthreads(8,1,1)]`.

Compiled shader evidence (run time `D3DCompile`, `cs_5_0`):

- raw shader: 572 bytes, SFI0 absent, `dcl_uav_raw u0`,
  `ld_raw_indexable(raw_buffer)`, `store_raw u0.xy`; uses spec byte offsets
  `i * 8`.
- typed shader: 584 bytes, checksum valid, SFI0 `0x00000800`
  (`typed_uav_additional=1`), `dcl_uav_typed_buffer (uint,uint,uint,uint)`,
  `ld_uav_typed_indexable(buffer)(uint,uint,uint,uint)`, `store_uav_typed`.

Stored evidence (gitignored) under
`build\pso_replay_results\typed_uav_raw_probe\`:
`k6000_debug_off\probe_output.txt`, `k6000_debug_on\probe_output.txt`,
`igpu_debug_off\probe_output.txt`, `igpu_debug_on\probe_output.txt`
(each with `shaders\raw_cs.dxbc` and `shaders\typed_cs.dxbc`).

| Adapter | Debug | raw shader / raw view | raw shader / typed view | typed shader / typed view |
| --- | --- | --- | --- | --- |
| K6000 (0x10DE:0x103A) | off | `pso_hr=S_OK`, output match, verdict `supported` | `pso_hr=S_OK`, dispatch/wait `S_OK`, output mismatch, verdict `wrong-output` | `pso_hr=0x80070057 (E_INVALIDARG)`, verdict `rejected-at-pso` |
| K6000 (0x10DE:0x103A) | on | output match, 0 stored debug messages, `supported` | `pso_hr=S_OK`, dispatch/wait `S_OK`, output mismatch, **0 stored debug messages**, `wrong-output` | `E_INVALIDARG`, id=622 error ("Shader uses new Typed UAV Load formats, but the device does not support this"), 1 stored message, `rejected-at-pso` |
| Intel UHD 630 (0x8086:0x3E98) | off | output match, `supported` | `pso_hr=S_OK`, dispatch/wait `S_OK`, output mismatch, `wrong-output` | `pso_hr=S_OK`, output match, `supported` |
| Intel UHD 630 (0x8086:0x3E98) | on | output match, 0 messages, `supported` | `pso_hr=S_OK`, dispatch/wait `S_OK`, output mismatch, **0 stored debug messages**, `wrong-output` | `pso_hr=S_OK`, output match, 0 messages, `supported` |

Observed raw-on-typed readback on both adapters (identical pattern): element 0
is transformed correctly (`(0x2000,0x1001)`), while elements 1..7 remain at
their original values, e.g. element 1 stays `(0x1001,0x2003)` instead of
`(0x2003,0x1002)`. The raw shader addresses bytes `0,8,16,...,56`; against
the typed R32G32_UINT descriptor only the byte-offset-0 element is affected,
so the typed descriptor's element stride is not compatible with raw byte
offsets. No device-removed/hung state occurred in any case
(`GetDeviceRemovedReason()` stayed `S_OK`).

K6000 caps printed by the probe: `TypedUAVLoadAdditionalFormats=0`
(typed-shader PSO rejected with debug id=622); iGPU:
`TypedUAVLoadAdditionalFormats=1` (typed control succeeds). The fixture's
loaded runtime path and `sdk_version_export=608` are printed in every
`probe_output.txt`.

Interpretation / decision:

- Raw-on-typed is not rejected at PSO creation and the debug layer does not
  validate the shader declaration against the descriptor view type: on both
  K6000 and iGPU, debug off and on, PSO creation, dispatch and wait succeeded
  with **zero** debug messages (debug on), yet the result was wrong. This is
  a silent mis-execution, not a catchable validation error.
- Raw lowering of typed buffer UAVs (declaration/opcode swap to raw at
  `elementIndex * elementSize`, with or without SFI0 `0x800` rehash) is
  therefore **not a viable correctness fix** for shape 8 or the other
  non-baseline typed buffer UAV shapes when the application-created UAV
  descriptor remains typed R32G32_UINT. Combined with the stripped-SFI0 gate
  probe (accepted with 0 debug messages on K6000 but executes the degraded
  raw-dword path), both shader-only routes tested on K6000 fail execution
  correctness; they only get past PSO creation.
- K6000 execution correctness for these shaders requires either changing what
  the application binds (descriptor format/data layout, outside this probe's
  shader-only scope) or avoiding the non-baseline typed-UAV path entirely;
  metadata-only acceptance is not sufficient and would corrupt VFX sort data.

#### Deeper matrix: raw-on-typed address/bounds/width behavior

To rule out address-scaling, dword-splitting or side-effect-suppression
explanations, the probe's `--matrix` mode ran 1170 single-thread ops per
configuration (widths 1/2/4, store-only and load-only, raw/R32_UINT/
R32G32_UINT/R32G32B32A32_UINT/structured-8 views, 64-byte and 1024-byte view
coverage over a 1024-byte resource, addresses
`0,1,2,3,4,5,6,7,8,12,16,24,32,48,56,60,64,128,256,512`) on K6000 and UHD 630,
debug off and on, Agility 1.608.2. Stored evidence (gitignored):
`build\pso_replay_results\typed_uav_raw_probe\{k6000,igpu}_matrix_debug_{off,on}\probe_output.txt`.

All four runs completed with `RESULT: PASS (matrix completed)`, zero debug-layer
messages with debug on, identical result lines with debug off vs on, and
`GetDeviceRemovedReason() == S_OK` throughout. Findings:

- **No address scaling or hidden element multiplier.** In-bounds raw
  `Store`/`Load` hit byte offset `addr` (dword `addr / 4`) against every view
  format on both vendors. E.g. `R32G32_UINT` at `addr=4` touches dword 1, not
  element 4; the typed element stride is not applied to raw opcodes.
- **No blanket side-effect suppression.** In-bounds stores always modify the
  resource; out-of-bounds stores are silently dropped (no write anywhere in the
  1024-byte resource, no debug message, no device removal). Out-of-bounds loads
  return 0. No stray write ever landed outside the declared view.
- **Bounds are reinterpreted per descriptor/view kind.** Effective accessible
  byte range (an access is kept only while `addr + width*4 <= bound`; boundary
  accesses clip or drop):
  - raw descriptor (`R32_TYPELESS`+RAW): full declared view size (`64`/`1024`
    bytes), all widths, both vendors;
  - structured `UNKNOWN` stride 8: full view size (`NumElements*8`), all widths,
    both vendors;
  - **K6000 typed views**: bound = `NumElements` **bytes** (`view_bytes /
    format_stride`) for all ops and widths. A 64-byte `R32G32_UINT` view has
    `NumElements=8`, so only bytes 0..7 are accessible — exactly the first
    element at byte offsets `0,8,...,56`; elements 1..7 are OOB and dropped.
    Large `R32G32_UINT` (`NumElements=128`) stops at byte 128 (16 of 128
    elements), `R32G32B32A32_UINT` large (`NumElements=64`) stops at byte 64.
  - **UHD 630 typed views**: all loads and width-1 stores use the full view
    size (`NumElements*stride`); width-2/4 stores are 4-byte-aligned-only
    (unaligned `addr=1..3,5..7` dropped) and bounded by `NumElements` bytes.
- **Vendor width-1 store granularity differs.** UHD 630 width-1 stores are
  byte-granular (unaligned `addr=1` merges bytes across dwords); K6000 width-1
  stores round down to a full-dword write at `addr & ~3` while bounds-checking
  `addr + 4`.
- **Splitting a `uint2` into two width-1 stores does not rescue K6000**:
  K6000 width-1 stores are still bounded by `NumElements` bytes, so the same
  prefix-only drop occurs. On UHD 630 width-1 stores/loads would cover the full
  typed view, but that is iGPU-specific and irrelevant to the K6000 target.

Decision: unchanged and now directly evidenced. Raw access to a typed
descriptor is not address-scaled or side-effect-suppressed; the typed view's
`NumElements` is interpreted as a byte bound for raw access on K6000 (and for
width-2/4 stores on UHD 630), silently dropping all accesses beyond a short
prefix. There is no compensable address mapping, and dword splitting cannot
extend the bound. Shader-only raw lowering against an application-created typed
`R32G32_UINT` descriptor remains **not a viable correctness fix**; a matching
raw/structured descriptor (application-side change) or typed-UAV-capable
hardware is required.

Reuse note: the same semantics and the "diagnostic evidence only, not a fix
path" warning are documented inline in `tests/typed_uav_raw_probe.cpp` (file
header, `RunMatrix` header, address list and output-format comments) and in
`tests/run_typed_uav_raw_probe.bat`, so future work does not have to re-derive
them from this document.

### Structured-UAV paired-rewrite POC (shape 8, K6000 + iGPU, Agility 1.608.2)

Follow-up to the closed raw-lowering investigation: change **both** the
descriptor and the shader for shape 8. View `R32G32_UINT` (typed,
`FirstElement=F`, `NumElements=N`, stride 0) becomes structured
`DXGI_FORMAT_UNKNOWN` stride 8 (`FirstElement=F`, `NumElements=N` unchanged);
shader `RWBuffer<uint2> u0` becomes `RWStructuredBuffer<uint2> u0` with the
same element indices, same `u0` register and same root-signature layout. POC:
`tests\structured_uav_pair_probe.cpp` via
`tests\run_structured_uav_pair_probe.bat`, fixture staged with the same Agility
1.608.2 `D3D12Core.dll` and matching debug layers, `--sdk-version 608`.

Compiled shader evidence (run time `D3DCompile`, `cs_5_0`, shape-8 bitonic-sort
body reconstructed from the dumped disassembly; 256 threads, 512-element
groupshared sort ascending by component `.y`, 512-element group clamp):

- typed reconstruction: 2116 bytes, checksum valid, SFI0 `0x00000800`
  (`typed_uav_additional=1`), disassembly has `dcl_uav_typed_buffer=1`,
  `ld_uav_typed_indexable=2`, `store_uav_typed=2`.
- structured counterpart: 2244 bytes, checksum valid, **SFI0 absent**,
  disassembly has `dcl_uav_structured=1`, `ld_uav_typed_indexable=0`,
  `store_uav_typed=0`; all typed buffer UAV instructions are gone.
- The probe asserts those SFI0 conditions before device creation. Shader blobs
  are written to `shaders\typed_cs.dxbc` / `shaders\structured_cs.dxbc` under
  each results directory.

Test setup: one 1100-element `uint2` buffer (three dispatch groups, the last
partial with 76 elements), unique deterministic input pairs, and views for
full coverage (`FirstElement=0`, `NumElements=1100`) plus non-zero offset
coverage (`FirstElement=16`, `NumElements=600`, two groups with the last
partial at 88; sentinel elements outside the view must stay untouched). Six
cases per run: original typed-on-typed, paired structured-on-structured, the
two mismatched negative controls (shader-only structured-on-typed and
descriptor-only typed-on-structured), and typed/structured offset pairings.

Stored evidence (gitignored) under
`build\pso_replay_results\structured_uav_pair_probe\`:
`{k6000,igpu}_debug_{off,on}\probe_output.txt` plus each run's `shaders\*`.
All four runs exited 0 with `RESULT: PASS`, no device removal
(`GetDeviceRemovedReason()==S_OK`), and identical behavior debug off vs on.

| Adapter / debug | typed-on-typed full + offset | structured-on-structured full + offset | structured-on-typed (shader-only) | typed-on-structured (descriptor-only) |
| --- | --- | --- | --- | --- |
| K6000, debug off | `E_INVALIDARG` at PSO | `S_OK`, correct sorted output, 0 msg | wrong-output (all readback zeros, no writes landed) | `E_INVALIDARG` at PSO |
| K6000, debug on | `E_INVALIDARG` at PSO, debug id=622 (typed-UAV capability), 1 message | `S_OK`, correct sorted output, **0 messages** | wrong-output (all zeros), **0 messages** | `E_INVALIDARG` at PSO, debug id=622, 1 message |
| UHD 630, debug off | `S_OK`, correct output | `S_OK`, correct output, 0 msg | wrong-output (all zeros) | wrong-output (first element untouched) |
| UHD 630, debug on | `S_OK`, correct output, 0 messages | `S_OK`, correct output, **0 messages** | wrong-output (all zeros), **0 messages** | wrong-output (first element untouched), 0 messages |

Interpretation / decision:

- **Paired structured rewrite works on the K6000.** The structured shader has
  no `SFI0 0x800` and creates a compute PSO with `S_OK` despite
  `TypedUAVLoadAdditionalFormats=0`; dispatch, wait and readback succeed with
  zero debug messages, and the result is bit-exact against the expected
  per-group sort. The non-zero `FirstElement`/shorter-view pairing also matches
  bit-exactly with sentinels preserved, so keeping `FirstElement` and
  `NumElements` unchanged across the typed->structured view conversion is
  correct for the tested shape.
- **Semantic equivalence to the original typed path is confirmed on the
  iGPU.** With the same initial data, typed-on-typed and
  structured-on-structured produce bit-identical sorted output on both full
  and offset views. The paired conversion changes only the descriptor format/
  stride and shader declaration, not the sorted data.
- **Pairing is required; mismatches are not benign.** Structured shader on a
  typed view silently leaves the buffer zeroed on both vendors with **zero**
  debug messages even with debug on (wrong output, no validation error).
  Typed shader on a structured view is wrong-output on the UHD 630 and still
  rejected on the K6000 because its SFI0 `0x800` metadata is unchanged. A
  descriptor-only or shader-only game patch would therefore not be safe.
- **Scope/caveat:** this POC validates the paired semantics and descriptor math
  using a synthetic shape-8-equivalent HLSL shader compiled at run time; it is
  not an automatic binary DXBC rewriter for the dumped 2264-byte shape-8 blob
  and is not integrated into the proxy. A game-side version would still need
  the matching executable rewrite for all `uint2` shaders under a consistent
  rule (6 blobs / 628 calls, shapes 8 and 25-27) or a controlled replay path,
  plus descriptor-copy/table/aliasing validation before scaling. The `u0`
  binding and root signature need no changes for shape 8.

### Proxy structured-UAV pairing POC (`StructuredUavPair=1`, K6000 + iGPU, Agility 1.608.2)

The paired rule was then integrated into the proxy as an opt-in experiment
(`StructuredUavPair=1`, default `0`). With the flag off, slots 10/11/16/37,
logs and behavior are unchanged; with the flag on, the proxy patches
`CreateUnorderedAccessView` (slot 19) and `CreateComputePipelineState` (slot
11), rewriting `R32G32_UINT`/stride-0/NONE buffer UAV descriptors to
`DXGI_FORMAT_UNKNOWN` stride 8 and substituting exact-FNV-1a64 matches of the
six captured `uint2` blobs with precompiled structured counterparts embedded in
`tests\generated\structured_uav_counterparts_generated.h`. The counterpart
sources are the six reconstructed HLSL files under `tests\structured_uav_shaders\`;
they are compiled offline with Windows SDK `fxc` (`cs_5_0`) and the proxy has no
runtime `D3DCompiler_47` dependency.

Counterpart table (original FNV-1a64 hash, original bytes -> structured bytes):

| Shape | Family | Original hash | Orig B | Structured B | HLSL source |
| --- | --- | --- | ---: | ---: | --- |
| 8 | `vfx-bitonic-sort` | `0x840D5690ABD30F29` | 2264 | 2272 | `bitonic_full.hlsl` |
| 7 | `vfx-bitonic-sort` | `0xD91F7D09C0B33C20` | 1960 | 1968 | `bitonic_merge.hlsl` |
| 9 | `vfx-bitonic-sort` | `0xB50249819920E3E7` | 1268 | 1284 | `bitonic_compare.hlsl` |
| 26 | `vfx-index-pair-sort` | `0xBFEAB385D552DB9E` | 2116 | 2236 | `indexpair_full.hlsl` |
| 25 | `vfx-index-pair-sort` | `0x492902C619538575` | 1812 | 1932 | `indexpair_merge.hlsl` |
| 27 | `vfx-index-pair-sort` | `0xC8FBAE81B6936B09` | 1424 | 1440 | `indexpair_compare.hlsl` |

All six counterparts are checksum-valid, have no SFI0 chunk, and contain no
non-baseline typed UAV instructions. The index-pair shapes keep the baseline
`R32_UINT` typed load from `u0` (count source) and change only the `uint2` UAV
(`u2`) to structured.

Verification (all artifacts under gitignored `build\pso_replay_results\`):

- `run_caps_overlay.bat --phase mock`: 13/13 pass, including new
  `structured_uav_pair`, `structured_uav_pair_trace` and invalid
  `StructuredUavPair=maybe` warning checks. The new mock profiles verify slot
  11/19 installation and slot 10/16/37 non-installation in structured-only
  mode, the exact rewrite fields (format/stride/FirstElement/NumElements and
  unchanged negatives), null-descriptor handling, non-whitelisted compute PSO
  passthrough, no `[pso_trace]` call lines in structured-only mode, and full
  coexistence with `PsoTrace=1`.
- `run_pso_replay.bat ... --shape-id <7|8|9|25|26|27> --expect-hr 0x00000000
  --structured-uav-pair on --d3d12core build\pso_replay_results\fixture_agility\D3D12\D3D12Core.dll`
  on the K6000 (Agility 1.608.2, debug off and debug on with matching
  `sdk_layers_1.608.2\d3d12SDKLayers.dll`): all 12 runs PASS with `pso_hr=S_OK`,
  `device not removed`, and **0 stored debug-layer messages** in every debug-on
  run. Proxy logs show one `[structured_uav_pair] compute PSO substitute` and
  one `compute PSO result hash=... hr=0x00000000 hr_name=S_OK` per replay, plus
  the detach summary (`compute_calls=1 compute_matches=1 ... uav_rewrites=0`,
  because the replay host creates no UAV descriptors). Evidence:
  `build\pso_replay_results\structured_uav_pair_probe\k6000_replay_shape{7,8,9,25,26,27}_debug_{off,on}\`.
- Control without the flag:
  `--shape-id 8 --structured-uav-pair off` on the K6000 still returns
  `0x80070057` (`E_INVALIDARG`), confirming the substitution is what unblocks
  PSO creation
  (`...\k6000_replay_shape8_flag_off_debug_off\`).
- UHD 630 control: shape 8 with `--structured-uav-pair on` also creates with
  `S_OK` and no device removal
  (`...\igpu_replay_shape8_debug_off\`), showing the paired rewrite is accepted
  by a typed-UAV-capable adapter too. This replay only checks PSO creation, not
  dispatch output; output equivalence is covered by the standalone paired probe
  above.

Scope / caveats (also documented in `tests\pso_trace_design.md`):

- The slot-19 rewrite is process-wide for matching `R32G32_UINT` buffer UAV
  descriptors, not tied to a particular PSO or dispatch. Any typed shader
  consuming such a descriptor that is not one of the six substituted shaders
  (for example a hidden store-only `R32G32_UINT` shader absent from the failed
  manifest) would receive a structured view with a typed shader and produce
  wrong output. Live-game use requires an inventory showing every
  `R32G32_UINT` buffer UAV in the process belongs to one of these six shaders.
- Only descriptors created via `CreateUnorderedAccessView` are visible. Root
  UAV descriptors bypass slot 19; if the game binds a `uint2` buffer that way,
  the shader is structured but the view is not. Descriptor-table descriptors
  and copies of already-rewritten descriptors are covered.
- Only the six exact blobs are substituted; the other 21 compute failure shapes
  (other formats) and the graphics DS/PS shapes are untouched and still fail on
  the K6000. This POC therefore addresses the 628-call `uint2` family, not the
  whole failing set.
- No game folder, registry or game-side files were modified during the
  offline proxy POC work; the live-game trial below was staged separately in
  the game folder by the tester.

Decision (offline proxy POC): keep `StructuredUavPair` opt-in and default off
as a validated experimental proxy POC for the six `uint2` compute blobs. It is
not a general shader translator or a complete fix for the K6000 failing-PSO set.

### Live-game trial of `StructuredUavPair=1` (R&C, K6000, Agility 1.608.2)

The new proxy DLL plus an INI with `StructuredUavPair=1`, `PsoTrace=1`,
`PsoDump=1`, `CapsTrace=1`, and the existing capability overrides
(`OverrideFeatureLevel=12_0`, `OverrideTypedUavLoad=1`,
`OverrideTypedUavLoadFormats=set`, `OverrideTiledResourcesTier=2`,
`OverrideMinPrecision=16bit`) was run in the game folder. Evidence written
there (not committed): `d3d12_proxy_ab_full2.log` (230,819,095 bytes,
1,484,885 lines) and
`pso_dump_ab_full2\failed_pso_20261228_220741_996.json` plus 27 shader blobs
and 2 root-signature blobs.

Observed result: the game boots with the new DLL and the hooks install on both
devices. The `uint2` POC behaved as intended in the real game:

- All six whitelisted blobs matched and substituted (`compute_matches=6`), and
  every substituted PSO returned `S_OK`:
  - `0xD91F7D09C0B33C20` (`bitonic_merge.hlsl`), `S_OK`
  - `0x840D5690ABD30F29` (`bitonic_full.hlsl`), `S_OK`
  - `0xB50249819920E3E7` (`bitonic_compare.hlsl`), `S_OK`
  - `0x492902C619538575` (`indexpair_merge.hlsl`), `S_OK`
  - `0xBFEAB385D552DB9E` (`indexpair_full.hlsl`), `S_OK`
  - `0xC8FBAE81B6936B09` (`indexpair_compare.hlsl`), `S_OK`
- Detach summary:
  `Structured-UAV pairing summary: compute_calls=335 compute_matches=6
  uav_buffer_views=2889 uav_rewrites=32 uav_null_descs=0 uav_skipped=0`.
  The 32 rewrites all occurred during load in a 30 ms window and were
  `R32G32_UINT->UNKNOWN stride=0->8 first=0 count=131072` (1 MiB each). No
  skipped/null descriptors, no `[WARN]`/`[ERROR]` lines, no device-removed
  errors; all 1,194,636 `GetDeviceRemovedReason` calls returned `S_OK`.
- Manifest comparison: the earlier run had 30 failed shapes (27 compute + 3
  graphics), including all six `uint2` shapes (shape 8 alone had 623 calls /
  622 retries). The live run's manifest has 24 failed shapes (21 compute + 3
  graphics); all six `uint2` shapes are absent, and the six substituted PSOs
  each created once with `S_OK`. The other 308 compute PSO creations succeeded
  normally; the 21 remaining compute failures are the unchanged pre-existing
  non-`uint2` shapes, each failing once with `E_INVALIDARG`.
- The tester noted some foliage appearing to render that was not visible before
  (plausible because the VFX/index-pair sort PSOs now create and dispatch), but
  most of the game's graphics remain missing. That is consistent with the
  remaining failures below rather than a `uint2` regression.

Remaining live failures (offline `dxbc_inspect` classification of the 21
compute shapes): `texture-copy` 1 (`float4` 2D typed UAV), `bc-compress` 2
(`uint4` 2D), `skin-fuzz` 2 (`float3`/`float2`/`unorm` 2D),
`volumetric-clouds` 1 (`float4` 2D), `terrain-clipmap-splat` 1 (`float4` 2D
array), `terrain-paint` 7 (`float4` 2D), `terrain-procedural` 4,
`voxel-cone-trace` 2, and `spd-downsample` 1. The 3 `water-tessellation`
graphics shapes still fail with the same DS/PS linkage mismatch (4 calls, one
retry); both groups are untouched by the `uint2` buffer rule. Most remaining
compute shapes are 2D `RWTexture2D` typed-UAV users, so a buffer structured-UAV
substitution does not directly apply; fixing them would be a separate, much
larger experiment (2D texture UAV translation or typed-UAV-capable hardware).

Decision: close the structured-UAV pairing / `uint2` avenue for now. The POC
is validated offline and live for the six `uint2` compute PSOs, but it is only
one narrow slice of the K6000 failing set and does not restore most game
graphics. Keep `StructuredUavPair` default off and opt-in unless a wider
inventory/2D-UAV effort is undertaken. The remaining graphics gap is
characterized and attributed to the 21 non-`uint2` typed-UAV compute shapes
(mostly 2D) plus the 3 water-tessellation graphics shapes, not to this hook.

## Notes / next step

- The unmodified dumped compute PSOs are rejected by the Agility 1.608.2
  runtime on the real K6000 with the typed-UAV capability validation message,
  proving the failure is native runtime/device validation, not a proxy or
  manifest issue. Spoofed caps do not change it.
- Step 2 static audit confirms every one of the 27 compute failures genuinely
  needs `SFI0 0x800` (168 typed loads from non-baseline formats, 27/27
  `genuine`, 0 over-marked), dominated by VFX bitonic sort (625 calls) and
  terrain paint/procedural shaders. The RDEF-validated matrix adds 77 typed
  stores and one structured UAV atomic, with `uint2` alone covering 628 calls
  and `unorm` width still unresolved offline.
- The stripped-SFI0 gate probe shows the current Agility 1.608.2 runtime
  validates typed-UAV capability from SFI0 metadata rather than scanning
  instructions (shape 8 accepted with `S_OK` and 0 debug messages). That makes
  metadata-only PSO acceptance possible on the K6000, but execution correctness
  still requires shader rewriting/translation; flag stripping alone is not a
  shippable fix.
- This is real shader content, so the proxy cannot honestly satisfy the K6000's
  `TypedUAVLoadAdditionalFormats=0` gate for these shaders without capability
  hardware/runtime actually supports; any shader-level workaround would be a
  separate diagnostic experiment.
- The graphics failures are a separate inherent DS/PS signature linkage
  mismatch (3 shapes, 6/7 rows mismatched; DS `0x2000` itself is genuine and
  not the failure), tracked separately from the compute capability gate.
  They reproduce with the same 8 linkage messages on the iGPU, so they are
  hardware-independent and likely an app-side shader permutation/fallback path.
- The iGPU replay confirms the split directly: 27/27 compute PSOs succeed on
  the Intel UHD 630 with zero debug messages; only the 3 DS/PS graphics shapes
  still fail. Remaining compute work on K6000 would require typed-UAV-capable
  hardware or a separate shader-rewriting experiment; graphics work would need
  to determine whether the game tolerates the 3 failed shapes via fallback.
- The structured paired-rewrite POC now shows the K6000 accepts and correctly
  executes a shape-8-equivalent structured shader with SFI0 `0x800` absent
  against an UNKNOWN stride-8 UAV view (debug off/on, zero debug messages,
  full and offset views), and produces bit-identical output to the original
  typed path on the UHD 630. The follow-up opt-in proxy hook was then validated
  offline and in a live R&C trial for the six captured `uint2` compute blobs;
  it eliminated those six failures (and the 622 shape-8 retries) in-game, but
  most graphics remain missing because of the remaining 21 non-`uint2`
  typed-UAV compute shapes and 3 water-tessellation graphics shapes. The
  structured-UAV/`uint2` avenue is closed for now; the next game investigation
  moves on to the last AAA title. See the live-game trial section above for
  exact counts and evidence names.
- No game files, game registry, or game-side behavior were modified by the
  proxy test harness; the live trial was manually staged in the game folder by
  the tester, and the earlier dummy-tile POC and default proxy behavior remain
  unchanged.
