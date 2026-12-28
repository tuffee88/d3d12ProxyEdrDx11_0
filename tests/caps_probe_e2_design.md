# caps_probe — E2 capability overlay design

E2 verifies the proxy's capability overlay (D3D12 `CheckFeatureSupport` patching)
against real adapters and a mock device. E1 findings live in
`tests/caps_probe_e1_findings.md`; E1 only observed what the driver reports, E2
tests what the proxy reports when configured to hoist caps.

## Inputs from E1

- K6000 (FL 11_0): SM 6.5/wave/int64 work; ResourceBindingTier 2 (64 UAV slots);
  `TypedUAVLoadAdditionalFormats` is false and `TiledResourcesTier` is 1.
- Non-baseline typed UAV loads on K6000 are broken in two ways: multi-component set
  formats reject PSO creation, scalar sub-32-bit formats are accepted and return
  reinterpreted raw words. Intel UHD 630 is the positive control.
- The follow-up functional Tiled Resources probe
  (`tests/caps_probe_tiled_design.md`, `tests/caps_probe_tiled_findings.md`)
  confirms Tier 1 mapped-tile content works on K6000, but every tested Tier 2
  delta fails: mips are still packed, NULL-tile reads TDR, LOD-clamp/status PSOs
  are rejected, Min/Max filters silently fall back to linear, and the array
  status PSO is rejected. An `OverrideTiledResourcesTier=2` overlay changes only
  the report, not driver behavior.
- Therefore the overlay must be explicit, observable, and must not silently make a
  game rely on a capability the driver cannot execute.

## INI keys (`[Proxy]` section, all default to passthrough)

| Key | Values | Effect |
|---|---|---|
| `FeatureLevel` (existing) | `auto` or `11_0`..`12_2` | Device-creation level resolution (unchanged). |
| `OverrideFeatureLevel` | `off`/empty (default), `11_0`..`12_2` | Advertised max feature level. `CheckFeatureSupport(FEATURE_LEVELS)` reports the highest requested level `<=` override. Also caps `D3D12CreateDevice`: requests above the override fail with `DXGI_ERROR_UNSUPPORTED`, so the cap probe and the reported max agree. |
| `OverrideTypedUavLoad` | `auto`/empty (default), `0`/`off`, `1`/`on` | Overrides `D3D12_FEATURE_D3D12_OPTIONS.TypedUAVLoadAdditionalFormats`. `on` also defaults `OverrideTypedUavLoadFormats` to the 15-format set. |
| `OverrideTypedUavLoadFormats` | `set`, `baseline`, `optional`, `all`, `none`, or comma/space list of DXGI format names/numbers | Overrides `D3D12_FEATURE_FORMAT_SUPPORT.Support2` bit `UAV_TYPED_LOAD` (0x40) for the listed formats, but only when the original result has `FORMAT_SUPPORT1_BUFFER`. `set` = the 15 typed-UAV additional formats (R32G32B32A32/R16G16B16A16/R8G8B8A8 + scalar R16/R8). Explicit list replaces the default set. |
| `OverrideTiledResourcesTier` | `off`/empty, `0`..`3` | Overrides `D3D12_FEATURE_D3D12_OPTIONS.TiledResourcesTier`. Label-only on K6000: the functional probe shows Tier 2 behavior is absent, so a Tier 2 value must only be used to validate reporting (see `tests/caps_probe_tiled_findings.md`). |
| `OverrideMinPrecision` | `off`/empty, `none`/`0`, `10bit`/`1`, `16bit`/`2`, `both`/`3` | Overrides `D3D12_FEATURE_D3D12_OPTIONS.MinPrecisionSupport`. |
| `CapsTrace` | `0` (default), `1` | Enables `[caps_trace]` log lines for every `CheckFeatureSupport` call (feature, DataSize, HRESULT, before/after values, applied override). Does not change return values. |

Rules:

- Unset/`auto` means pure passthrough. With no override and `CapsTrace=0` the proxy
  does not hook the device at all (device pointer and vtable untouched).
- Only fields named by an override are changed, only when the original call
  succeeded, and only when `DataSize >= sizeof(the structure being modified)`.
  Unknown features, failed calls and short buffers pass through untouched.
- Consistency warning (logged once at init): `OverrideTypedUavLoadFormats` is set
  while `OverrideTypedUavLoad` is not `1`; the format list is still applied
  independently (`FORMAT_SUPPORT` answer only), and the warning flags the mismatch.
- `CapsTrace=1` writes to the normal proxy log (`LogEnabled=1` required to see it).

## Hook architecture

- No COM wrapper. `Proxy_D3D12CreateDevice` installs a per-vtable-slots patch of
  `ID3D12Device::CheckFeatureSupport` (vtable index 13, shared by all
  `ID3D12DeviceN` interfaces on the object) after the original call succeeds.
- The original slot pointer is saved and called from the hook. The vtable mapping
  preserves COM identity, `AddRef`/`Release` counts, `QueryInterface` and
  `ID3D12CommandQueue::GetDevice` semantics (no wrapper/leak vector).
- Patched vtables are tracked (one entry per vtable base) so repeated device
  creation does not double-patch. `DLL_PROCESS_DETACH` restores the original slots.
- `D3D12CreateDevice` with `OverrideFeatureLevel` rejects requests above the
  advertised max before touching the original DLL.

## E2 test catalogue

### Pure-logic / mock device (`run_caps_overlay.bat`, `overlay_test.exe`)

The mock `d3d12_original.dll` can return a fake device (`MOCK_RETURN_DEVICE=1`)
with a writable vtable and deterministic `CheckFeatureSupport` answers, so config
parsing and byte-level merge logic are tested without a GPU.

- `transparent`: no override -> fake baseline answers, unknown feature and wrong
  DataSize pass through with the exact HRESULT and untouched bytes.
- `merge_options`: override TiledResourcesTier/MinPrecision/TypedUavLoad -> only
  those fields change; every other field keeps its sentinel/fake value; FORMAT_SUPPORT
  gains only bit 0x40 and only for listed buffer-capable formats.
- `formats_list`: explicit `OverrideTypedUavLoadFormats` list, default `set` coupling,
  portable format name/number parsing, no-buffer format not spoofed.
- `feature_level`: reported max clamps to requested list; `D3D12CreateDevice` above
  override fails with `DXGI_ERROR_UNSUPPORTED`, at/below succeeds.
- `data_size_unknown`: short DataSize, null data, unknown feature, failed original
  calls all pass through without writes beyond DataSize.
- `config_warnings`: bad values and inconsistent config produce WARN lines and safe
  defaults; config summary logs parsed values.
- `caps_trace`: `[caps_trace]` lines cover FEATURE_LEVELS, OPTIONS, FORMAT_SUPPORT and
  an unknown feature with DataSize/HRESULT/before/after.

### Real-device proxy tests (native `d3d12_original.dll`)

- `real_transparent`: unconfigured proxy returns the same device pointer/refcounts,
  and `caps_probe --d3d12 proxy` baseline matches the system d3d12 baseline.
- `real_com_identity`: QI returns the same device pointer, AddRef/Release balanced,
  `ID3D12CommandQueue::GetDevice` returns the same device pointer and no refcount leak.
- `real_overrides`: FEATURE_LEVELS/OPTIONS/FORMAT_SUPPORT overrides visible, unrelated
  fields unchanged, debug layer on and off both work through the proxy.
- `real_getdevice`: command queue/allocator/command list through the proxy, `GetDevice`
  consistency, then release without leaked device references.

### Overlay matrix via `caps_probe --d3d12 proxy` (durable per profile)

Profiles (each has its own results directory/ledger under
`build/caps_overlay_results/<profile>/`):

1. `unconfigured`: control, no overlay keys; CheckFeatureSupport-based results
   must match E1 system results. (The proxy's pre-existing auto feature-level
   resolution still makes `D3D12CreateDevice` capability probes succeed at any
   requested level, so the probe-derived max is 12_2 while CheckFeatureSupport
   reports the real 11_0; `OverrideFeatureLevel` bounds the probe max so the two
   agree. See E2 findings.)
2. `fl12_label`: `OverrideFeatureLevel=12_0` only (no typed UAV spoof).
3. `fl12_typed_set`: `OverrideFeatureLevel=12_0`, `OverrideTypedUavLoad=1`,
   `OverrideTypedUavLoadFormats=set`, `OverrideTiledResourcesTier=2`,
   `OverrideMinPrecision=16bit`; full set matrix plus explicit optional sweep
   (`--all-formats`).
4. `fl12_typed_32`: `OverrideFeatureLevel=12_0`, `OverrideTypedUavLoad=1`,
   `OverrideTypedUavLoadFormats=R32_FLOAT,R32_UINT,R32_SINT,R32G32_FLOAT,R32G32_UINT,R32G32_SINT,R32G32B32A32_FLOAT,R32G32B32A32_UINT,R32G32B32A32_SINT`,
   `OverrideTiledResourcesTier=2`; focused 32-bit typed UAV format matrix
   (`--all-formats --typed-32`, because `R32G32_*` are in the optional format group).

Expected interpretation: with a truthful card (Intel positive control) the spoofed
caps match reality -> PASS. On K6000, spoofed additional-format bits make the probe
expect success, so PSO rejects and wrong data become `CONTRADICTS_REPORT`; the 32-bit
matrix records exactly which 32-bit formats reject, which (if any) are correct, and
which are accepted-but-wrong.

The `fl12_typed_set` fixture also sets `OverrideTiledResourcesTier=2` and can be
driven with the opt-in `--tiled-functional` matrix
(`tests/run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy
--proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set --tiled-functional`).
That experiment is **label-only**: the K6000 still exhibits Tier 1 packing, NULL
read TDR, status/clamp PSO rejection and linear Min/Max behavior; the six tiled
cases report 7 PASS (controls + baseline), 8 `CONTRADICTS_REPORT` and 2 `TDR`
(debug off/on). Findings are recorded in `tests/caps_probe_tiled_findings.md`.

The same fixture can be driven with the opt-in `--fl12-raster` matrix
(`tests/run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy
--proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set --fl12-raster`) to
exercise the two implicit FL 12_0 mandatory raster rows: UAV-only maximum forced
sample count and target-independent rasterization. On K6000 the advertised
FL 12_0 is **label-only** for both rows as well: FSC 16 is rejected (max stays
8) and TIR stays single-sample with FSC 16 rejected; the matrix reports 5 PASS
(preflight/controls) and 4 `CONTRADICTS_REPORT` (debug off/on). Findings are
recorded in `tests/caps_probe_fl12_raster_findings.md`.

## Crash resilience / reproducibility

- `run_caps_overlay.bat` stages fixtures under `build/caps_overlay_fixtures/<profile>`
  (proxy DLL, original DLL, optional `d3d12core.dll`, INI), runs `overlay_test.exe`
  pure-logic/real tests, then drives `run_caps_probe.bat --d3d12 proxy --proxy-dir`
  per profile. Results are durable and resumable through the existing caps_probe
  ledger/in_progress rules.
- `D3D12_PROXY_DISABLE_PIX=1` is always set. Batch files keep CRLF line endings.
