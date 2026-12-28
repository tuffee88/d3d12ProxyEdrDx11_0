# Proxy PSO and device-removed trace logging (design)

Opt-in, trace-only diagnostic logging and failing-PSO evidence dumps added to
the proxy for the Valhalla and Ratchet & Clank: Rift Apart FL 12_0 feasibility
spike. It records PSO creation results/descriptors/shader-blob metadata,
device-removed-reason queries, and (when explicitly enabled) dumps blobs
referenced by failed PSO creations without changing behavior, return values,
capabilities, or COM identity.

## Scope

- Proxy module `dllAuxPso.cpp` / `dllAuxPso.h`; config in
  `dllAuxCfg.cpp/.h`; install in `dllmain.cpp`.
- INI keys under `[Proxy]` (all default off; boolean `0/1`, `true/false`, etc.
  using the existing parser; invalid values warn and fall back to `0`):
  - `PsoTrace` (default `0`) - enables `[pso_trace]` logging.
  - `PsoDump` (default `0`) - enables failed-PSO blob/manifest dumping; requires
    `PsoTrace=1` (otherwise logs a warning and disables dumping).
  - `PsoDumpDir` (default `pso_dump`) - dump root; relative paths resolve
    against the proxy DLL directory (same resolution as `LogFile`), absolute
    paths are accepted for evidence collection.
  - `StructuredUavPair` (default `0`) - experimental proxy POC: pairs a buffer
    UAV descriptor rewrite with substitute structured compute shaders (see the
    dedicated section below). Unlike the trace switches, this changes what is
    passed to the D3D12 runtime and is only safe under the scope caveats listed
    there.
  All values are included in the `Proxy caps config:` summary line.
- Hooked `ID3D12Device` vtable slots in place, per-vtable original lookup and
  uninstall, matching the existing `dllAuxTiled.cpp` pattern:
  - slot 10 `CreateGraphicsPipelineState` (only when `PsoTrace=1`)
  - slot 11 `CreateComputePipelineState` (when `PsoTrace=1` or
    `StructuredUavPair=1`)
  - slot 16 `CreateRootSignature` (only when `PsoDump=1` and `PsoTrace=1`)
  - slot 19 `CreateUnorderedAccessView` (only when `StructuredUavPair=1`)
  - slot 37 `GetDeviceRemovedReason` (only when `PsoTrace=1`)
- Installed in `Proxy_D3D12CreateDevice` only when `SUCCEEDED(hD)`,
  `ppDevice != nullptr`, `*ppDevice != nullptr`, and `config.caps.psoTrace` or
  `config.caps.structuredUavPair` is set. Installed independently of capability
  overrides (`CapsTrace` / `TiledTrace` are not required and are not enabled by
  `PsoTrace` or `StructuredUavPair`).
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

Hook install line includes device identity and adapter LUID (queried via
`ID3D12Device::GetAdapterLuid()` under SEH):

```text
[pso_trace] device=<ptr> adapter_luid=0x<high><low> nodes=<n> root_sig_hook=<0/1> compute_hook=<0/1> uav_hook=<0/1> structured_uav_pair=<0/1>
```

Graphics PSO line (`[pso_trace]`):

```text
api=CreateGraphicsPipelineState call=<n> device=<ptr> hr=0x<hr> hr_name=<label> pso=<ptr>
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
api=CreateComputePipelineState call=<n> device=<ptr> hr=0x<hr> hr_name=<label> pso=<ptr>
root_sig=<ptr> flags=0x<hex> node_mask=<n> cached_pso_bytes=<n>
stages=<CS|none>
```

- Conservative rasterization and forced sample count come from
  `RasterizerState`. ROV support is not a field of
  `D3D12_GRAPHICS_PIPELINE_STATE_DESC` (it is a device capability queried via
  `CheckFeatureSupport`; use `CapsTrace=1` alongside `PsoTrace=1` to capture
  it; `CapsTrace=1` logs all `D3D12_OPTIONS` fields including double precision,
  output-merger logic op, resource binding tier, PS stencil ref, ROVs,
  conservative tier, GPU VA bits, standard swizzle, cross-node/cross-adapter,
  viewport/RT array index without GS, and resource heap tier).
- Per-stage shader line (logged for each present stage):

```text
shader call=<n> device=<ptr> api=<PSO api> stage=<VS|PS|DS|HS|GS|CS>
bytes=<n> hash=0x<16 hex> container=<DXBC|DXBC+DXIL|other>
dxil=<0/1> sfi0=<0/1> sfi0_flags=0x<hex>
typed_uav_additional_sfi0=<0/1> chunks=<comma-separated FourCCs>
fault=<0/1> sfi0_bits=<comma-separated labels>
signatures=<chunk=semantic[,semantic...][;chunk=...]|none>
```

  Hash is FNV-1a 64-bit over the bytecode. For a DXBC container the header and
  chunk table are bounds-checked; the full chunk FourCC list is logged;
  `SFI0` bit `0x800` (`TypedUavLoadAdditionalFormats`) is read from the first
  DWORD of the SFI0 payload, matching `tests/dxbc_strip.h` `ReadSfi0Info`;
  `sfi0_bits` names all known SFI0 bits (and reports `unknown_0x...` for any
  unlabelled bits). Input/output signature chunks `ISGN`/`OSGN`/`PCSG`
  (24-byte elements), `OSG5` (28-byte elements), and
  `ISG1`/`OSG1`/`PSG1` (32-byte elements) are parsed for semantic-name and
  semantic-index hints, bounds-checked and capped at 64 elements. Blob
  inspection is wrapped in SEH: a malformed/bogus blob pointer yields `fault=1`
  and no crash.
- Device-removed reason line:

```text
api=GetDeviceRemovedReason call=<n> hr=0x<hr> hr_name=<label> device=<ptr>
```

Call sequence counters are per-process, per-hook (`psoCallSequence`,
`deviceRemovedCallSequence`). `LogEnabled=0` still emits to
`OutputDebugString` per existing `ProxyLog` behavior, but writes no log file.

## Failing-PSO dump (`PsoDump=1`)

- Opt-in, trace-only, active only after a PSO creation call returns a failure
  HRESULT. Descriptors, pointers and return values are never modified; blobs
  are copied only after the original call returned. `PsoDump=1` without
  `PsoTrace=1` warns and stays disabled.
- On first dump use the dump root and `shaders\`/`rootsigs\` subdirectories are
  created recursively on demand. Creation failure logs `WARN`, disables
  dumping, and does not affect PSO calls or return values. `PsoDumpDir`
  relative paths resolve against the DLL directory; default
  `<DLL dir>\pso_dump`.
- Content-addressed dedup: shader blobs are stored once by FNV-1a-64 hash and
  byte length as `shaders\<hash>_<bytes>.dxbc` (`.bin` for non-DXBC); captured
  root-signature blobs are stored once as `rootsigs\<hash>_<bytes>.bin`.
  Files are created with `CREATE_NEW`; existing files are reused across
  retries and runs. Retries of an already-recorded failed PSO shape update
  in-memory counters only (no per-retry disk I/O); the manifest is rewritten
  when a new unique shape is recorded and on detach.
- Root signature capture: slot 16 `CreateRootSignature` maps the returned
  root-signature pointer to a copied blob keyed by the resulting pointer,
  bounded (max 4096 captures / 64 MB). Refcounts and returned objects are
  untouched. Captured blobs are written to disk only when a failed PSO
  references that pointer.
- SEH guards wrap blob copies/hashes/log field reads; blobs that are null,
  zero length, larger than 16 MB, or fault on access are skipped with a log
  note and not dumped.
- Per-run manifest `<PsoDumpDir>\failed_pso_<timestamp>.json` (UTF-8, one per
  process launch; suffix `_N` if the same timestamp name exists) contains one
  entry per unique failed PSO shape keyed by API, device, root-signature
  pointer, flags, node mask, cached-PSO hash, full graphics/compute descriptor
  fields, and shader stage hashes/bytes/faults. Each entry records shape id,
  first/last call sequence, first/last timestamp, first/last HRESULT (bits and
  name), call count, retry count, `shader_stages` (stage, bytes, hash,
  container, DXIL, SFI0 flags/labels, signature hints, fault, relative file or
  null), and root-signature identity (`root_sig_node_mask`, hash, bytes,
  relative file or null when not captured). Graphics entries include full
  blend state (all 8 render targets), rasterizer state, depth/stencil state,
  strip cut, topology, RTV/DSV formats, sample desc/mask, stream-output
  declaration/strides, and input layout (`input_layout.num_elements` plus
  `elements[]` with semantic name/index, format, input slot, aligned byte
  offset, slot class, instance data step rate; SEH-guarded copy, capped at 64
  elements, included in the graphics shape key); compute entries include CS
  stage, flags, node mask and cached PSO. All descriptor fields needed to
  recreate the failed PSO are present. Dump files are local diagnostic evidence
  and must not be committed.

## Offline failed-PSO replay testcase

- `tests/run_pso_replay.bat [bin-dir] <manifest> [options]` drives the
  probe-only `real_pso_dump_replay` testcase in `tests/overlay_test.cpp`.
  - Default selection: the failed compute shape with the most calls (tie-break:
    retries). `--shape-id <n>` selects a specific shape, `--all` replays every
    compute and graphics shape in manifest order (mutually exclusive with
    `--shape-id`), and `--expect-hr <hex>` sets the expected PSO HRESULT
    (default `0x80070057` / `E_INVALIDARG`).
  - Validates the manifest JSON, requires the selected shape to have
    `cached_pso_bytes == 0`, unfaulted captured stage blobs, and a captured
    root signature; checks blob sizes/hashes against the manifest before
    touching the GPU.
  - Recreates the root signature with `CreateRootSignature(root_sig_node_mask,
    blob, bytes, ...)`, then builds either
    `D3D12_COMPUTE_PIPELINE_STATE_DESC` from the dumped CS blob or
    `D3D12_GRAPHICS_PIPELINE_STATE_DESC` from the dumped VS/PS/DS/HS/GS blobs
    and the manifest's blend/rasterizer/depth-stencil/stream-output/input-layout
    fields, `flags`, `node_mask`, and `root_sig`. Calls
    `CreateComputePipelineState` or `CreateGraphicsPipelineState`. Clears
    `ID3D12InfoQueue` immediately before each PSO call and prints all stored
    debug-layer messages afterward when `--debug on`, so messages are attributed
    per shape. Checks the PSO HRESULT against the expected value and that
    `GetDeviceRemovedReason()` stays `S_OK`. In `--all` mode a mismatch does not
    abort the sweep; a `replay-summary: shapes=N matched=N mismatched=N
    errors=N` line is printed. Exit 0 only on full pass; mismatch/check failure
    is 1, harness/manifest/setup error is 2.
  - Older manifests without `input_layout` (for example the R&C A/B manifest)
    replay graphics shapes with an empty input layout and print an explicit
    `manifest has no input_layout; replaying with empty input layout` note.
    New manifests capture the layout so replay is faithful.
  - Adapter selection: `--luid <hex>` (64-bit adapter LUID) or
    `--vendor <hex>` / `--device <hex>` select the DXGI adapter. Required on
    multi-GPU systems to replay on the same adapter the game used; the
    manifest does not currently carry adapter identity, so take the LUID from
    the matching `[pso_trace] device=<ptr> adapter_luid=...` line in the game
    log (the manifest `device` pointer identifies the line).
  - Runtime staging: the game uses an application-local Agility
    `D3D12\D3D12Core.dll` via the executable's `D3D12SDKVersion`/
    `D3D12SDKPath` exports. `pso_replay_host.exe` (same source compiled with
    `PSO_REPLAY_HOST=1`) exports `D3D12SDKVersion=608` (overridable with
    `--sdk-version`) and `D3D12SDKPath=".\\D3D12\\"`. `overlay_test.exe` keeps
    no such exports so existing real-device tests still use the inbox runtime.
    The script stages the manifest-adjacent game `D3D12\D3D12Core.dll` by
    default (override `--d3d12core <path>`), the inbox system `d3d12.dll` as
    `d3d12_original.dll`, and the proxy `d3d12.dll`, with a fresh fixture INI
    (`PsoTrace=0`, `PsoDump=0`, `LogEnabled=1`) under
    `<results-root>\fixture` (default `build\pso_replay_results\fixture`).
    `--structured-uav-pair on|off` appends `StructuredUavPair=<value>` to the
    fixture INI; when omitted the key is left unset (proxy default off).
  - Debug layer: `--debug on` needs a `d3d12SDKLayers.dll` matching the
    staged `D3D12Core.dll` version. Stage it with `--sdklayers <path>` (or
    place it beside the selected `D3D12Core.dll` / set
    `PSO_REPLAY_SDKLAYERS`). The game folder ships only `D3D12Core.dll`.
  - Never links `d3d12.lib`, never modifies the source manifest or dump files,
    and writes only under the results root (`fixture\*`,
    `replay_output.txt`). The source `failed_pso_*.json`, `shaders\*`,
    `rootsigs\*` are read-only inputs.

## Offline DXBC audit tool (`dxbc_inspect`)

- `dxbc_inspect [--manifest <failed_pso.json>] [--dump-dir <dir>]
  [--out <file>] [<blob.dxbc> ...]` is a standalone, probe-only executable for
  step 2 of the post-replay diagnostic plan. It never links `d3d12.lib` and
  treats manifests and shader blobs as read-only inputs.
  - Manifest mode walks `failed_pso[].shader_stages[]` in manifest order,
    resolves `file` relative to the manifest directory (or `--dump-dir`), and
    dedupes by the manifest `file` string in first-appearance order. Positional
    blobs are appended after manifest blobs. `--out` writes the same report to a
    file while still printing it to stdout.
  - Per blob: byte size, chunk list, DXBC checksum validity via
    `tests/dxbc_strip.h` (`ReadSfi0Info`), disassembled stage (`cs_5_0`,
    `ds_5_0`, ...), SFI0 presence/flags decoded to the known validation bits
    (`0x8` 64 UAV slots, `0x10` minimum precision, `0x800` typed UAV additional
    formats, `0x2000` RTA/viewport index from any shader; any other bit is
    reported as `unknown_bits`), required-feature notes, shape/stage/call/retry
    references, inferred subsystem family, cbuffers, UAV table rows (slot,
    format, dimension, baseline/additional/structured class), typed
    `ld_uav_typed*` load instructions (opcode, destination components, UAV slot
    and resolved binding), and RTA/viewport output declarations.
  - Disassembly is obtained by dynamically loading `D3DDisassemble` from
    `%SystemRoot%\System32\D3DCompiler_47.dll` (`D3DDisassemble` flags `0`,
    matching `fxc /dumpbin /Fc` comments, bindings and signatures). The
    disassembler is not part of the build; no D3DCompiler import library is
    linked.
  - RDEF cross-check: the tool also parses the DXBC `RDEF` chunk (28-byte SM5
    header, 32-byte resource records, bounds-checked names), derives the
    disassembler-style format token from `D3D_RESOURCE_RETURN_TYPE` plus
    `D3D_SIF_TEXTURE_COMPONENTS` (`((flags >> 2) & 3) + 1` components), and
    matches every `Resource Bindings` row by name and register. A mismatch or
    unmatched binding is an audit finding. Derived DXGI mapping is exact for
    32-bit `float`/`uint`/`sint` component counts (`R32*`); `unorm`/`snorm`
    report the component count and bit-width ambiguity (`R8_*` or `R16_*`)
    because RDEF does not encode component bit width.
  - UAV access accounting: `ld_uav_typed*` loads, `store_uav_typed*` stores,
    and `atomic_*`/`imm_atomic_*` instructions with a `u#` register operand are
    parsed and resolved to their UAV binding, with per-UAV load/store/atomic
    counts in the `uavs:` row and blob-level `typed_stores:`/`uav_atomics:`
    counts. Structured UAV atomics are reported but are not non-baseline typed
    format evidence for the `0x800` verdict.
  - Manifest mode adds a `typed-load-matrix:` section: one row per
    compute-shape/UAV binding with at least one typed load/store/atomic
    (shape api/calls/retries, family, blob/stage/verdict/SFI0, UAV/binding,
    disassembler format, RDEF format, DXGI mapping, class, and load/store/
    atomic counts), plus a per-format summary (unique blobs/shapes/calls,
    totals, families). The summary prints `rdef-crosscheck` counts and
    compute `typed_store_instructions`/`uav_atomic_instructions` totals.
  - SFI0 bits are cross-checked in both directions against the
    disassembler's `// Note: shader requires additional functionality:` lines.
    Because those notes are themselves emitted from the SFI0 chunk, the verdict
    is derived independently from the instruction stream: parse each
    `ld_uav_typed*` instruction, take the destination swizzle component count
    and the resource UAV slot, map the slot to the `Resource Bindings` table
    `Format` column, and treat exactly `float`, `uint`, `sint` as the baseline
    R32 formats; any wider/packed/unorm format is an additional format.
    `struct`/`mixed`/unbound targets are not typed-format evidence.
  - Verdicts: `genuine` (every present `0x800`/`0x2000` bit is required by an
    instruction/declaration and no required bit is absent), `over-marked`
    (bit present without supporting instruction), `missing-flag` (supporting
    instruction without bit), `unknown` (typed load targets an unresolved
    binding/format), `not-applicable` (neither applies). For compute blobs
    `genuine`/`not-applicable` pass; `over-marked`/`missing-flag`/`unknown`
    are findings. For graphics blobs the same verdict applies to `0x2000` and
    RTA/viewport outputs.
  - Manifest cross-checks for every stage reference: manifest `sfi0_flags`
    (absent treated as `0`) vs blob SFI0, `bytes` vs file size, and manifest
    stage (`VS`/`PS`/`DS`/`HS`/`CS`) vs disassembled shader model stage.
    Checksum failures, disassembly failures, SFI0/note mismatches, RDEF
    mismatches, manifest mismatches and compute verdict findings are reported
    in a `findings[]` list and fail the audit.
  - Graphics shapes print every stage's blob/verdict/SFI0/family plus
    adjacent-stage signature linkage: `VS->HS`, `HS->DS`, `DS->PS` (or
    `VS->PS` when there is no HS/DS). Rows are matched by semantic name+index;
    missing semantics, register mismatches and downstream-`Used` components not
    written upstream are reported. DS->PS mismatches are printed as
    observations (the captured graphics failures are inherent DS/PS linkage
    mismatches), not as audit findings; the audit summary counts them.
  - Subsystem family labels come from cbuffer/UAV names and input signatures:
    `vfx-bitonic-sort`, `vfx-index-pair-sort`, `skin-fuzz`,
    `terrain-clipmap-splat`, `terrain-paint`, `terrain-procedural`,
    `voxel-cone-trace`, `volumetric-clouds`, `bc-compress`, `texture-copy`,
    `spd-downsample`, `water-tessellation`, else `other`.
  - Exit codes: 0 audit PASS (`audit: PASS`), 1 audit findings
    (`audit: FINDINGS (n)`), 2 usage/IO/disassembler/manifest setup error.
  - Uses the shared C++14 `tests/mini_json.h` JSON reader extracted from
    `tests/overlay_test.cpp`; no WinRT, no `std::filesystem`.

## Typed-UAV raw-lowering capability probe (`typed_uav_raw_probe`)

Standalone diagnostic executable that answers one follow-up question from the
shape-8 analysis: can a compute shader that declares a **raw** UAV
(`RWByteAddressBuffer` -> `dcl_uav_raw` / `ld_raw_indexable` / `store_raw`,
no `SFI0 0x800`) be dispatched against a buffer UAV descriptor that the
application created as **typed** `R32G32_UINT`? If the answer were yes, a
shader-only "raw lowering" patch (typed buffer UAV declarations, loads and
stores rewritten to raw equivalents at byte offset `elementIndex *
elementSize`) would be a candidate correctness fix for K6000. The probe is
deliberately HLSL-only: it uses no DXBC rewriting and never touches the
proxy, game or runtime files.

- `tests/typed_uav_raw_probe.cpp`: resolves `D3D12CreateDevice`,
  `D3D12GetDebugInterface`, `D3D12SerializeRootSignature` from the loaded
  `d3d12.dll` and `CreateDXGIFactory1` from `dxgi.dll` with
  `GetProcAddress`; loads `D3DCompile`/`D3DDisassemble` from
  `%SystemRoot%\System32\D3DCompiler_47.dll`. Never links `d3d12.lib`,
  `dxgi.lib` or `d3dcompiler.lib`. Exports `D3D12SDKVersion` (default `608`,
  `--sdk-version`) and `D3D12SDKPath` (`.\D3D12\`) like `pso_replay_host`, so
  the fixture-local Agility `D3D12\D3D12Core.dll` is selected by the inbox
  `d3d12.dll` loader.
- Shaders compiled at run time as `cs_5_0`, methods `CSMain`, `u0`, over an
  8-element / 64-byte buffer of `uint2` with `[numthreads(8,1,1)]`. Every
  shader loads the two dwords of element `i` and stores `(y, x + 1)` back to
  element `i` (initial element `i` is `(0x1000+i, 0x2000+3i)`), so both load
  and store are exercised for each case:
  - raw: `RWByteAddressBuffer` using `Load2(i * 8)` / `Store2(i * 8, ...)` -
    the spec byte offset a raw-lowering patch would emit. Compiles with
    `dcl_uav_raw`, `ld_raw_indexable`, `store_raw`, SFI0 absent.
  - typed: `RWBuffer<uint2>` using `g_Out[i]`. Compiles with
    `dcl_uav_typed_buffer (uint,uint,uint,uint)`, `ld_uav_typed_indexable`,
    `store_uav_typed`, SFI0 `0x00000800` (`0x800`).
- Views: one shader-visible CBV_SRV_UAV descriptor heap with two UAVs over the
  same `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS` DEFAULT buffer:
  raw view (`DXGI_FORMAT_R32_TYPELESS`, `D3D12_BUFFER_UAV_FLAG_RAW`,
  `NumElements=16` dwords, stride 0) and typed view
  (`DXGI_FORMAT_R32G32_UINT`, flags NONE, `NumElements=8`, stride 0). Root
  signature: one root UAV descriptor table at `u0` (range 1). Each case
  resets/records a direct command list that copies upload -> resource
  (`COPY_DEST`), transitions to `UNORDERED_ACCESS`, binds the descriptor
  table, dispatches `(1,1,1)`, transitions to `COPY_SOURCE`, copies to a
  readback buffer and returns to `COPY_DEST` for the next case.
- Three fixed cases per run:
  1. `raw-shader_on_raw-view` - harness control; must produce the expected
     readback and zero debug-layer errors.
  2. `raw-shader_on_typed-view` - the experiment (raw shader, typed R32G32_UINT
     view).
  3. `typed-shader_on_typed-view` - typed-UAV gate control; expected
     `E_INVALIDARG` at PSO creation on K6000, `S_OK` + correct output on a
     typed-UAV-capable adapter.
- Each case prints `pso_hr`, record error, signal/wait result,
  `GetDeviceRemovedReason`, actual vs expected readback (8 `uint2` elements),
  output match, drained `ID3D12InfoQueue` messages (when the debug layer is
  active), and a verdict label: `supported`,
  `supported-with-debug-errors`, `wrong-output`, `runtime-error` or
  `rejected-at-pso`.
- Per-run report prints the selected DXGI adapter (index, description,
  vendor, device, LUID), loaded `d3d12.dll` and resident `D3D12Core.dll` path,
  SDK version export, `TypedUAVLoadAdditionalFormats`, R32G32_UINT typed
  load/store format bits, compiled shader size/SFI0 flags/checksum validity,
  short disassembly, and the final `RESULT:` line.
- Options: `--debug on|off`, `--sdk-version <n>`, `--luid/--vendor/--device`
  adapter filters, `--shader-dir <dir>` (optional `raw_cs.dxbc`/`typed_cs.dxbc`
  dump), `--expect-result <label|any>` for repeatable assertions.
- Exit codes: 0 probe completed, raw-on-raw control and `--expect-result`
  (if given) matched; 1 control/execution/expectation failure; 2 usage or
  setup error.
- `tests/run_typed_uav_raw_probe.bat` (CRLF): mirrors
  `run_pso_replay.bat` staging. Copies
  `build\bin\Release\typed_uav_raw_probe.exe`, the inbox
  `%SystemRoot%\System32\d3d12.dll`, the selected Agility `D3D12Core.dll` and
  optional matching `d3d12SDKLayers.dll` into
  `<results-root>\fixture\`, runs the probe from that fixture with
  `--shader-dir <results-root>\shaders`, and captures stdout/stderr to
  `<results-root>\probe_output.txt`. Supports `--d3d12core`, `--sdklayers`
  (or env `TYPED_UAV_RAW_D3D12CORE`/`TYPED_UAV_RAW_SDKLAYERS`, falling back to
  `PSO_REPLAY_*`), `--sdk-version`, `--debug`, `--luid`/`--vendor`/`--device`,
  `--expect-result`, `--results-root`, and an optional `<bin-dir>` positional
  argument. Writes only under the results root; default root is
  `build\pso_replay_results\typed_uav_raw_probe`.
- Deeper matrix mode (`--matrix`, passed through by the runner) replaces the
  three-case probe with a systematic address/flags/width scan to distinguish
  address scaling, width-specific behavior, OOB drops and stray writes:
  - Buffers: one 1024-byte DEFAULT UAV resource plus a 1024-byte raw dump
    resource (`u1`), upload buffers initialized per test. Resource dwords start
    at `0x10000000 + dwordIndex`; the dump resource starts zeroed.
  - Root signature: root 32-bit constants at `b0` (`addr`, `val`; `val` is a
    unique marker per test) and a two-UAV descriptor table at `u0`/`u1`.
  - Shaders (compiled at run time, `cs_5_0`, `[numthreads(1,1,1)]`): `store1`
    (`Store`), `store2` (`Store2` with `(val, val+1)`), `store4` (`Store4` with
    `(val, val+1, val+2, val+3)`), and `load1`/`load2`/`load4` (`Load`,
    `Load2`, `Load4` from `u0`, result stored via raw `u1` at offset 0).
  - Views on `u0` (`u1` is always raw `R32_TYPELESS` + RAW): raw
    `R32_TYPELESS`+RAW, `R32_UINT`, `R32G32_UINT`, `R32G32B32A32_UINT`, and
    structured `UNKNOWN` stride 8, each with a small (64-byte,
    `NumElements=64/stride`) and a large (1024-byte,
    `NumElements=1024/stride`) view over the same resource.
  - Addresses: stores scan
    `0,1,2,3,4,5,6,7,8,12,16,24,32,48,56,60,64,128,256,512`; loads omit `60`.
  - Each test resets the allocator/command list, re-uploads initial data,
    copies uploads into both resources, dispatches `(1,1,1)`, copies both
    resources to readback buffers, waits on a fence and checks
    `GetDeviceRemovedReason()`. Store tests print every changed dword of the
    full 1024-byte resource (up to 8 explicit indices, then a count) or `none`;
    load tests print the loaded dwords (or zeros for dropped/OOB loads). After
    each view/coverage group the debug-layer messages are drained and
    summarized. Total 1170 ops per run. Exit codes match the probe (0 matrix
    completed, 1 execution/setup failure, 2 usage).

## Structured-UAV paired-rewrite POC (`structured_uav_pair_probe`)

Standalone diagnostic proof-of-concept for changing **both** sides of the
shape-8 typed buffer UAV: the descriptor and the shader. The raw-lowering
probe closed shader-only lowering against an app-created typed view; this POC
tests the paired invariant instead:

- descriptor: `R32G32_UINT` typed buffer UAV (`FirstElement=F`,
  `NumElements=N`, stride 0) -> `DXGI_FORMAT_UNKNOWN` structured buffer UAV
  (`FirstElement=F`, `NumElements=N`, `StructureByteStride=8`);
- shader: `RWBuffer<uint2> u0` -> `RWStructuredBuffer<uint2> u0`, preserving
  element indices and the `u0` register/root-signature layout.

Shape 8 is the first target because it is the dominant `uint2` offender (623
of 628 calls, one typed buffer UAV, two typed loads, two typed stores, no
atomics). Structured UAVs carry no `SFI0 0x800` typed-UAV capability
requirement.

- `tests/structured_uav_pair_probe.cpp`: dynamically resolves
  `D3D12CreateDevice`, `D3D12GetDebugInterface` and
  `D3D12SerializeRootSignature` from the loaded `d3d12.dll`,
  `CreateDXGIFactory1` from `dxgi.dll`, and loads `D3DCompile`/
  `D3DDisassemble` from `%SystemRoot%\System32\D3DCompiler_47.dll`. Never
  links `d3d12.lib`, `dxgi.lib` or `d3dcompiler.lib`. Exports
  `D3D12SDKVersion` (default `608`, `--sdk-version`) and `D3D12SDKPath`
  (`.\D3D12\`) so the fixture-local Agility `D3D12Core.dll` is selected.
- HLSL compiled at run time as `cs_5_0` (`CSMain`, `u0`, `b5`): a
  reconstruction of the shape-8 bitonic sort body (256 threads, 512-element
  groupshared bitonic sort ascending by the second component,
  `g_JobParams.w` group clamp, one 512-element window per dispatch group,
  partial trailing window) emitted with two declarations:
  - typed: `RWBuffer<uint2> g_PreSortOutput` -> `dcl_uav_typed_buffer`,
    two `ld_uav_typed_indexable`, two `store_uav_typed`, SFI0 `0x800`;
  - structured: `RWStructuredBuffer<uint2> g_PreSortOutput` ->
    `dcl_uav_structured u0, 8`, two structured UAV loads, two structured UAV
    stores, SFI0 absent.
  The probe asserts that the typed blob carries SFI0 `0x800` and the
  structured blob does not; prints size, checksum validity, SFI0 flags and
  opcode counts; optionally writes `typed_cs.dxbc`/`structured_cs.dxbc` to
  `--shader-dir`.
- Resource/views: one 1100-element `uint2` (8800-byte) DEFAULT buffer with
  `D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS` (three dispatch groups, the
  last with 76 elements) plus upload/readback staging. Root signature: four
  root 32-bit constants at `b5` (`g_JobParams`, `.w` = window count) and one
  UAV descriptor table at `u0`. Four descriptors:
  - typed full (`R32G32_UINT`, `FirstElement=0`, `NumElements=1100`);
  - structured full (`UNKNOWN`, stride 8, `FirstElement=0`, `NumElements=1100`);
  - typed offset (`R32G32_UINT`, `FirstElement=16`, `NumElements=600`);
  - structured offset (`UNKNOWN`, stride 8, `FirstElement=16`, `NumElements=600`).
  Initial elements are unique deterministic pairs `(0x50000000+i,
  (i*2654435761)^0x9E3779B9)`, so expected output is deterministic and
  sort-order-sensitive.
- Expected output is computed per 512-element dispatch window inside the view
  (a partial trailing window is sorted by its clamped count); elements outside
  an offset view remain sentinels. Full-buffer byte comparison therefore also
  checks view bounds and `FirstElement` preservation.
- Six cases per run:
  1. `typed-on-typed(full)` - original pairing control; on K6000
     `TypedUAVLoadAdditionalFormats=0` it must be rejected at PSO, on a
     typed-capable adapter it must execute with correct output and zero debug
     messages.
  2. `structured-on-structured(full)` - POC target; must create, execute,
     match the expected readback bit-exactly and emit zero debug messages on
     every adapter.
  3. `structured-on-typed(full)` - shader-only negative control
     (observational, not gated).
  4. `typed-on-structured(full)` - descriptor-only negative control
     (observational, not gated).
  5. `typed-on-typed(offset16)` - original offset control, same expectation
     rule as case 1.
  6. `structured-on-structured(offset16)` - paired offset target, must match
     the per-window sorted view and preserve sentinels.
- Per-case output mirrors the raw probe: `pso_hr`, record/signal/wait,
  `GetDeviceRemovedReason`, readback match or first mismatch element, drained
  debug-layer messages, and verdict (`supported`,
  `supported-with-debug-errors`, `wrong-output`, `runtime-error`,
  `rejected-at-pso`). A summary table prints PASS/FAIL for gated cases and
  marks the two mismatch controls observational.
- Options: `--debug on|off`, `--vendor/--device/--luid`, `--d3d12 <path>`,
  `--sdk-version <n>`, `--shader-dir <dir>`. Exit codes: 0 required cases
  passed, 1 shader/device/execution/expectation failure, 2 usage/setup error.
- `tests/run_structured_uav_pair_probe.bat` (CRLF): mirrors
  `run_typed_uav_raw_probe.bat` staging. Copies
  `build\bin\Release\structured_uav_pair_probe.exe`, the inbox
  `%SystemRoot%\System32\d3d12.dll`, the selected Agility `D3D12Core.dll` and
  optional matching `d3d12SDKLayers.dll` into
  `<results-root>\fixture\`, runs the probe with `--shader-dir
  <results-root>\shaders`, and captures stdout/stderr to
  `<results-root>\probe_output.txt`. Supports `--d3d12core`, `--sdklayers`
  (or env `STRUCTURED_UAV_PAIR_D3D12CORE`/`STRUCTURED_UAV_PAIR_SDKLAYERS`,
  falling back to `PSO_REPLAY_*`), `--sdk-version`, `--debug`,
  `--luid`/`--vendor`/`--device`, `--results-root`, and an optional
  `<bin-dir>` positional argument. Writes only under the results root; default
  root is `build\pso_replay_results\structured_uav_pair_probe`.

## Proxy structured-UAV pairing POC (`StructuredUavPair=1`)

Experimental opt-in proxy hook that applies the paired descriptor/shader rule
from the standalone POC to the six failing `uint2` compute shapes in the R&C
manifest. Default `StructuredUavPair=0` leaves all slots, behavior and log
lines unchanged (existing trace-only modes are unaffected).

- Offline shader sources: `tests/structured_uav_shaders\*.hlsl` reconstruct
  the six shapes with only the typed buffer declaration replaced by structured
  (`RWStructuredBuffer<uint2>`, same register and element indices, same
  cbuffer/group size/algorithm):
  - `vfx-bitonic-sort` (`u0` structured): `bitonic_full.hlsl`
    (`0x840D5690ABD30F29`, 2264 B), `bitonic_merge.hlsl`
    (`0xD91F7D09C0B33C20`, 1960 B), `bitonic_compare.hlsl`
    (`0xB50249819920E3E7`, 1268 B).
  - `vfx-index-pair-sort` (`u2` structured, `u0` stays baseline
    `RWBuffer<uint>`): `indexpair_full.hlsl` (`0xBFEAB385D552DB9E`, 2116 B),
    `indexpair_merge.hlsl` (`0x492902C619538575`, 1812 B),
    `indexpair_compare.hlsl` (`0xC8FBAE81B6936B09`, 1424 B).
- `tests/structured_uav_shaders\build_counterparts.bat` (CRLF, dev-time only)
  finds `fxc.exe` under the Windows Kits bin directory (override with
  `FXC_OVERRIDE`), compiles each source as `cs_5_0 /E CSMain` to a byte array
  and writes `tests/generated/structured_uav_counterparts_generated.h` with the
  hash/size/name/source/bytecode table. The checked-in header is included
  directly by `dllAuxPso.cpp`; the proxy has no runtime `D3DCompiler_47`
  dependency. All six counterparts are checksum-valid, have **no SFI0 chunk**,
  and contain no non-baseline typed UAV instructions (the index-pair `u0`
  baseline typed load remains typed).
- Matching is exact: FNV-1a64 over the original CS blob bytes plus exact
  `BytecodeLength` equality against the six whitelisted entries. Any other
  compute shader (including null/empty CS or unknown blob) is forwarded
  unchanged.
- Slot 11 substitute (installed when `StructuredUavPair=1`; shared with
  `PsoTrace=1`): copies the caller's
  `D3D12_COMPUTE_PIPELINE_STATE_DESC` to the stack, replaces only
  `CS.pShaderBytecode`/`CS.BytecodeLength` with the matched counterpart, and
  calls the original. Root signature, flags, node mask, cached PSO and every
  other field are left untouched. Logs
  `[structured_uav_pair] compute PSO substitute n=... hash=... orig_bytes=...
  repl_bytes=... family=... source=...` and the resulting HRESULT/PSO pointer.
  With `PsoTrace=1` the existing `[pso_trace]` compute line still logs the
  call/result; with only `StructuredUavPair=1` no `[pso_trace]` call lines are
  emitted.
- Slot 19 descriptor rewrite (installed only when `StructuredUavPair=1`):
  for `D3D12_UAV_DIMENSION_BUFFER` descriptors with
  `Format == DXGI_FORMAT_R32G32_UINT`, `Buffer.Flags ==
  D3D12_BUFFER_UAV_FLAG_NONE`, and `Buffer.StructureByteStride == 0`, copies
  the caller's descriptor to the stack, sets `Format = DXGI_FORMAT_UNKNOWN`
  and `Buffer.StructureByteStride = 8`, preserves `FirstElement`,
  `NumElements`, `CounterOffsetInBytes` and `Flags`, and forwards the rewritten
  descriptor to the original. All other descriptors are forwarded bit-identical.
  A null descriptor is counted/logged (`pDesc=null`, capped) and forwarded
  unchanged. A `R32G32_UINT` buffer descriptor that fails the flags/stride
  predicate is counted and logged `WARN ... skipped` (capped) and forwarded
  unchanged rather than partially rewritten. Rewrites are logged
  `[structured_uav_pair] CreateUnorderedAccessView rewrite n=...` and
  `ProxyPsoUninstallAll` logs a summary of compute calls/matches and UAV
  buffer views/rewrites/skips/null descs at process detach.
- Tests: `tests/overlay_test.cpp` adds `structured_uav_pair` (slots 11/19
  hooked, 10/16/37 not; config/hook lines; rewrite/preserve rules; negative
  non-matching formats/structured/raw/null; non-whitelisted compute PSO
  passthrough; no `[pso_trace]` lines) and `structured_uav_pair_trace`
  (coexistence with `PsoTrace=1`, trace device fields, trace compute line and
  UAV rewrite both active). `tests/run_caps_overlay.bat` adds the
  `structured_uav_pair` and `structured_uav_pair_trace` mock profiles, the
  slot-19 assertions in transparent/pso_trace profiles, and invalid
  `StructuredUavPair=maybe` warnings in `config_warnings`.
- Scope/caveats are deliberately narrow:
  - The rewrite is process-wide for matching `R32G32_UINT` buffer UAV
    descriptors, not keyed to a PSO or dispatch. A typed shader that consumes
    such a descriptor without being one of the six substituted shaders (for
    example a hidden store-only `R32G32_UINT` shader that did not appear in the
    failed manifest) would see a structured view and produce wrong results.
    Any live-game use requires an inventory showing every `R32G32_UINT` buffer
    UAV in the process belongs to one of these six shaders (or a structured
    counterpart).
  - Only CPU descriptors created via `CreateUnorderedAccessView` are visible to
    the hook. Root UAV descriptors (`RootDescriptor` root parameters /
    `RootDescriptors` in a command signature) bypass slot 19; if the game binds
    a `uint2` buffer that way the descriptor is not rewritten and the
    structured shader's stride-8 access pattern is wrong. Descriptor copies are
    fine once the source descriptor was rewritten.
  - Only these six exact original blobs are substituted; other typed-UAV
    compute failures (other formats, additional `uint2` shader variants) are
    untouched and still fail on the K6000. This POC does not fix graphics PSOs.

## Tests

- `tests/overlay_test.cpp`:
  - `transparent` / `data_size_unknown`: default config leaves slots 10/11/19/37,
    16, and `CheckFeatureSupport` unhooked.
  - `config_warnings`: invalid `PsoTrace=maybe`/`PsoDump=maybe` warn, fall back
    to `0`, and leave `[pso_trace]` and dumping disabled.
  - `pso_trace` (mock fake device): slots 10/11/37 hooked without slot 13/16,
    no `pso_dump` directory, config/hook-install with device identity/adapter
    LUID logged, graphics/compute PSO HRESULT/descriptor/shader blob logged
    with SFI0 bit labels and ISGN/OSGN/OSG5/PSG1 semantic hints, null desc
    logged safely, `GetDeviceRemovedReason` HRESULT logged, refcount valid.
  - `pso_dump` (mock fake device): default `pso_dump` dirs created on demand,
    slot 16 captured but not dumped until a failed PSO references it, graphics
    and compute failed shapes produce content-addressed blobs (bytes and names
    checked), identical blobs stored once across stages/shapes/retries,
    retries counted without new shapes, manifest has one entry per unique shape
    with descriptor fields (including the captured input layout), HRESULT/
    timestamps, retry counts, shader files and root-signature file, and PSO
    return values/output unchanged.
  - `pso_dump_disabled`: `PsoDump=1` with `PsoTrace=0` warns, disables dumping,
    does not hook slots, and creates no directory.
  - `pso_dump_dir_fail`: dump dir blocked by a file logs `WARN`, disables
    dumping, keeps `[pso_trace]` and PSO return values unchanged, writes
    nothing.
  - `structured_uav_pair` / `structured_uav_pair_trace`: see the proxy
    structured-UAV pairing POC section above.
  - `real_pso_dump` (real proxy device, debug off/on): absolute `PsoDumpDir`
    created on demand, slots 10/11/16 hooked, invalid real graphics/compute
    PSO failures recorded in one manifest with `E_INVALIDARG`/null root
    signature/no blobs, QI identity/refcount balanced.
  - Existing `real_pso_trace` behavior unchanged.
  - `real_pso_dump_replay`: manifest JSON parsing/validation, blob size/hash
    checks, selected shape summary, optional DXGI adapter filter, root
    signature recreate, replayed compute/graphics PSO HRESULT check, optional
    debug layer message dump, device-removed check; `--all` sweep mode.
- `tests/run_caps_overlay.bat`: mock `pso_trace`/`pso_dump`/
  `pso_dump_disabled`/`pso_dump_dir_fail`/`structured_uav_pair`/
  `structured_uav_pair_trace` fixtures, real `pso_trace` and `pso_dump`
  profiles, invalid `PsoTrace`/`PsoDump`/`StructuredUavPair` lines in the
  invalid fixture.
- `tests/mini_json.h`: minimal C++14 JSON reader shared by `overlay_test.cpp`
  and `dxbc_inspect.cpp` (no WinRT; string/number/integer/hex field helpers).
- `tests/dxbc_inspect.cpp`: offline DXBC audit tool described above.
- `tests/CMakeLists.txt`: adds `pso_replay_host` target (same source as
  `overlay_test.cpp` with `PSO_REPLAY_HOST=1`), `dxbc_inspect`,
  `typed_uav_raw_probe` and `structured_uav_pair_probe`; none of the targets
  links `d3d12.lib`.
- `tests/run_pso_replay.bat`: standalone replay fixture driver (CRLF),
  including `--structured-uav-pair on|off` fixture INI selection.
- `tests/structured_uav_shaders\`: six reconstructed counterpart HLSL sources
  plus `build_counterparts.bat` (CRLF) generator; checked-in output is
  `tests\generated\structured_uav_counterparts_generated.h`.
- `tests/typed_uav_raw_probe.cpp`: raw-shader-on-typed-UAV-view capability
  probe described above.
- `tests/run_typed_uav_raw_probe.bat`: standalone fixture driver for
  `typed_uav_raw_probe` (CRLF).
- `tests/structured_uav_pair_probe.cpp`: structured-view + structured-shader
  paired-rewrite POC for the shape-8 typed-UAV bitonic sort described above.
- `tests/run_structured_uav_pair_probe.bat`: standalone fixture driver for
  `structured_uav_pair_probe` (CRLF).

## Non-goals

- Changing PSO creation behavior in the trace modes, emulating hoists, or
  rewriting shader blobs generally. The only substitution/rewrite is the
  explicit opt-in `StructuredUavPair=1` POC for the six whitelisted blobs and
  matching buffer UAV descriptors described above; it is not a general DXBC
  rewriter.
- Tracking PSOs/resources, wrapping COM objects, or intercepting draw/dispatch.
- Calling `GetDeviceRemovedReason` internally on PSO failure (would add a
  driver query the application did not make).
- Dumping successful PSOs or writing dump files when no failure occurs.
- Automatic adapter selection from the manifest (manifest entries do not yet
  contain adapter LUID/vendor/device; replay takes explicit adapter filters)
  or downloading Agility SDK runtime/layer binaries.
- Shader rewriting/SFI0 stripping in the replay testcase (separate diagnostic
  experiment; replay proves the unmodified dumped shape result). Any
  stripped-SFI0 gate probe uses a separately staged manifest copy under the
  results root, never modifies source inputs, and only measures acceptance,
  not execution correctness. The raw-lowering capability probe
  (`typed_uav_raw_probe`) and the standalone structured paired-rewrite POC
  (`structured_uav_pair_probe`) are standalone diagnostic fixtures under the
  results root. The standalone paired POC validates structured-view/shader
  semantics on synthetic shape-8-equivalent HLSL; the proxy
  `StructuredUavPair=1` POC extends that to the six captured `uint2` blobs
  with process-wide descriptor rewriting, with the explicit scope caveats
  above.
- Game files, game registry, INI edits, anti-debug/DRM/anti-cheat work.
