# Proxy PSO and device-removed trace logging (design)

Opt-in, trace-only diagnostic logging added to the proxy for the Valhalla and
Ratchet & Clank: Rift Apart FL 12_0 feasibility spike. It records PSO creation
results/descriptors/shader-blob metadata and device-removed-reason queries
without changing behavior, return values, capabilities, or COM identity.

## Scope

- New proxy module `dllAuxPso.cpp` / `dllAuxPso.h`.
- New INI key under `[Proxy]`: `PsoTrace` (default `0`; boolean `0/1`,
  `true/false`, etc. using the existing parser; invalid values warn and fall
  back to `0`). Included in the `Proxy caps config:` summary line.
- Hooked `ID3D12Device` vtable slots in place, per-vtable original lookup and
  uninstall, matching the existing `dllAuxTiled.cpp` pattern:
  - slot 10 `CreateGraphicsPipelineState`
  - slot 11 `CreateComputePipelineState`
  - slot 37 `GetDeviceRemovedReason`
- Installed in `Proxy_D3D12CreateDevice` only when `SUCCEEDED(hD)`,
  `ppDevice != nullptr`, `*ppDevice != nullptr`, and `config.caps.psoTrace` is
  set. Installed independently of capability overrides (`CapsTrace` /
  `TiledTrace` are not required and are not enabled by `PsoTrace`).
- Uninstalled in `DLL_PROCESS_DETACH` via `ProxyPsoUninstallAll()` before the
  existing tiled/caps uninstall calls.
- No COM wrapper: QueryInterface identity/refcounts and child `GetDevice`
  behavior are unchanged.

## Logging

Hooks are trace-only: they call the original function, log from the result and
descriptor, and return the original HRESULT/pointer unchanged. No extra driver
call is made on a failed PSO (a subsequent game `GetDeviceRemovedReason` call
is captured by the slot 37 hook). A null PSO descriptor is logged safely
without dereferencing it.

Graphics PSO line (`[pso_trace]`):

```text
api=CreateGraphicsPipelineState call=<n> hr=0x<hr> hr_name=<label> pso=<ptr>
root_sig=<ptr> flags=0x<hex> node_mask=<n> cached_pso_bytes=<n>
sample_count=<n> sample_quality=<n> sample_mask=0x<hex>
alpha_to_coverage=<0/1> independent_blend=<0/1>
fill=<n> cull=<n> conservative=<n> front_ccw=<0/1>
depth_clip=<0/1> multisample=<0/1> antialiased_line=<0/1>
forced_sample_count=<n> depth_enable=<0/1> depth_write=<n> depth_func=<n>
stencil_enable=<0/1> ib_strip_cut=<n> topology=<n>
num_rtv=<n> rtv0=<value>(<name>) dsv=<value>(<name>)
stages=<VS|PS|DS|HS|GS|none>
```

Compute PSO line:

```text
api=CreateComputePipelineState call=<n> hr=0x<hr> hr_name=<label> pso=<ptr>
root_sig=<ptr> flags=0x<hex> node_mask=<n> cached_pso_bytes=<n>
stages=<CS|none>
```

- Conservative rasterization and forced sample count come from
  `RasterizerState`. ROV support is not a field of
  `D3D12_GRAPHICS_PIPELINE_STATE_DESC` (it is a device capability queried via
  `CheckFeatureSupport`; use `CapsTrace=1` alongside `PsoTrace=1` to capture
  it).
- Per-stage shader line (logged for each present stage):

```text
shader call=<n> api=<PSO api> stage=<VS|PS|DS|HS|GS|CS>
bytes=<n> hash=0x<16 hex> container=<DXBC|DXBC+DXIL|other>
dxil=<0/1> sfi0=<0/1> sfi0_flags=0x<hex>
typed_uav_additional_sfi0=<0/1> chunks=<comma-separated FourCCs>
fault=<0/1>
```

  Hash is FNV-1a 64-bit over the bytecode. For a DXBC container the header and
  chunk table are bounds-checked; the full chunk FourCC list is logged;
  `SFI0` bit `0x800` (`TYPED_UAV_LOAD_ADDITIONAL_FORMATS`) is read from the
  first DWORD of the SFI0 payload, matching `tests/dxbc_strip.h`
  `ReadSfi0Info`. Blob inspection is wrapped in SEH: a malformed/bogus blob
  pointer yields `fault=1` and no crash.
- Device-removed reason line:

```text
api=GetDeviceRemovedReason call=<n> hr=0x<hr> hr_name=<label>
```

Call sequence counters are per-process, per-hook (`psoCallSequence`,
`deviceRemovedCallSequence`). `LogEnabled=0` still emits to
`OutputDebugString` per existing `ProxyLog` behavior, but writes no log file.

## Tests

- `tests/overlay_test.cpp`:
  - `transparent` / `data_size_unknown`: default config leaves slots 10/11/37
    and `CheckFeatureSupport` unhooked.
  - `config_warnings`: invalid `PsoTrace=maybe` warns, falls back to
    `PsoTrace=0`, and leaves `[pso_trace]` disabled.
  - `pso_trace` (mock fake device): slots hooked, config/hook-install logged,
    graphics/compute PSO HRESULT/descriptor/shader blob logged, null desc
    logged safely, `GetDeviceRemovedReason` HRESULT logged, refcount valid.
  - `real_pso_trace` (real proxy device, debug off/on): slots hooked without
    hooking slot 13, config/hook-install logged, healthy
    `GetDeviceRemovedReason` returns `S_OK` and logs, invalid graphics/compute
    PSO failures logged, QI identity and refcount balanced.
- `tests/run_caps_overlay.bat`: mock `pso_trace` fixture and real `pso_trace`
  profile (plus invalid `PsoTrace` line in the invalid fixture).

## Non-goals

- Changing PSO creation behavior, emulating hoists, or rewriting shader blobs.
- Tracking PSOs/resources, wrapping COM objects, or intercepting draw/dispatch.
- Calling `GetDeviceRemovedReason` internally on PSO failure (would add a
  driver query the application did not make).
- Game files, game registry, INI edits, anti-debug/DRM/anti-cheat work.
