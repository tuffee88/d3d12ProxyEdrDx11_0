# Stage 0 tiled-resource tracing findings

Stage 0 implements the opt-in `TiledTrace=1` trace-only instrumentation
described in `tests/stage0_tiled_trace_design.md`. It leaves default proxy
behavior and existing probe matrices unchanged: the key defaults to `0`, and
with it off no tiled-resource or `CheckFeatureSupport` hooks are installed.

## Build and regression

- `cmake --build build --config Release --parallel` succeeded (proxy DLL plus
  all existing test/probe executables).
- `tests\run_tests.bat build\bin\Release` passed **10/10** cases.
- Default-off real-device check: `overlay_test --test real_transparent --debug
  off` against a fixture with no `TiledTrace` key passed, confirming the vtable
  stays unhooked and no hook-install line is logged. Evidence:
  `build/stage0_smoke_default_real_transparent.out`,
  `build/stage0_smoke_default_real_transparent_proxy.log`.

## Trace-only smoke tests (existing tiled probes through the proxy)

A fixture with `TiledTrace=1`, `LogEnabled=1`, and the proxy DLL was staged at
`build/stage0_fixtures/real/tiled_trace` (system `d3d12.dll` copied as
`d3d12_original.dll`, plus `d3d12core.dll`). Existing probe cases were driven
with `tests\run_caps_probe.bat --d3d12 proxy --proxy-dir ...`; the proxy log was
copied beside each result set as `proxy_tiled_trace.log`.

### K6000 `tiled_t1_baseline` (Tier 1 control)

- Result: **2/2 PASS**, `OK_CORRECT` (debug off/on). Evidence:
  `build/stage0_smoke_tiled_k6000_baseline`.
- Trace (`proxy_tiled_trace.log`) shows the hooks installed and the full call
  sequence: `CreateCommandQueue` (patches queue mapping slots),
  `CreateCommandList` (patches list `CopyTiles` slot), `CreateReservedResource`
  (`layout=2` = 64KB undefined swizzle, `initial_tiles=UNMAPPED`),
  `GetResourceTiling` (`total_tiles=4`, `standard_tile_shape=128x128x1`),
  `CreateHeap` (`size=262144`, `flags=0x44`), and `UpdateTileMappings` with
  `ranges=1 none_tiles=4` plus `range[0] flag=0x0(NONE) heap_offset=0
  tile_count=4`.
- The logged result matches the probe's intended Tier 1 setup and does not
  alter the existing `OK_CORRECT` outcome.

### Intel UHD 630 `tiled_t2_null` (NULL-range trace)

- Result: **2/2 PASS**, `OK_CORRECT` (debug off/on). Evidence:
  `build/stage0_smoke_tiled_intel_null`.
- Trace highlights:
  - `CreateReservedResource` descriptor `128x128 R32G32B32A32_FLOAT`,
    `flags=0x4` (`ALLOW_UNORDERED_ACCESS`), `initial_tiles=UNMAPPED`.
  - Initial mapping: `ranges=1 none_tiles=4`, `range[0] flag=NONE
    tile_count=4`.
  - Second mapping: `ranges=2 null_ranges=1 null_tiles=1 none_tiles=3`, with
    `range[0] flag=0x0(NONE) heap_offset=0 tile_count=3` and
    `range[1] flag=0x1(NULL) heap_offset=0 tile_count=1`.
- This is the exact synthetic NULL-tile usage pattern the trace needs to detect
  in a real game: a resource is initially unmapped, then `UpdateTileMappings`
  explicitly marks a range with `D3D12_TILE_RANGE_FLAG_NULL`.

## Slot bug found during DeathLoop startup (fixed)

An initial DeathLoop attempt with `TiledTrace=1` passed the anti-tamper check
but crashed during engine initialization with an access violation at
`d3d12.dll+0x85A7` (`Error 0xC0000005`). Evidence:
`build/stage0_deathloop_tiled_trace.log`,
`build/stage0_deathloop_crash.png`, `build/stage0_deathloop_CrashReport.txt`,
`build/stage0_deathloop_Minidump.dmp`.

The crash was inside `Hook_CopyTiles` dereferencing `R9+4` with `R9=0x1F`.
The caller (`dxgi.dll+0x7852D`) invoked vtable slot 17 with two arguments:
slot 17 on `ID3D12GraphicsCommandList` is `CopyResource`, while `CopyTiles`
is slot 18 because `ID3D12CommandList::GetType` occupies slot 8. The hook had
therefore replaced `CopyResource` with `Hook_CopyTiles`, which interpreted the
leftover `R9` as a `D3D12_TILE_REGION_SIZE*`.

The versioned device slots were also off by the inherited interface method
counts (Device4 `CreateCommandList1` 60, `CreateReservedResource1` 64;
Device8 `CreateCommittedResource2` 99, `CreatePlacedResource1` 100;
Device9 `CreateCommandQueue1` 123). They are now patched on the
`QueryInterface`-returned interface's vtable.

Fix verification:

- Release build succeeded; `tests\run_tests.bat build\bin\Release` passed
  **10/10**.
- Added isolated real-GPU `overlay_test --test real_command_list` smoke test
  (creates queue/list/resources, executes `CopyResource`, waits on a fence) run
  against a `TiledTrace=1` fixture. Result: **PASSED**; log contains tiled
  trace entries and no `CopyTiles` line, confirming `CopyResource` is no longer
  misrouted. Evidence: `build/stage0_smoke_command_list_trace.out`,
  `build/stage0_smoke_command_list_trace_proxy.log`.
- Re-ran existing tiled probes with the fixed proxy: K6000
  `tiled_t1_baseline` **2/2 PASS** (`build/stage0_smoke_tiled_k6000_baseline_fixed`)
  and Intel UHD 630 `tiled_t2_null` **2/2 PASS** with the expected NULL range
  trace (`build/stage0_smoke_tiled_intel_null_fixed`).

## DeathLoop / Void Engine trace (startup segment)

After the slot fix the proxy was redeployed to
`C:\Program Files (x86)\Steam\steamapps\common\DEATHLOOP` with:

```ini
[Proxy]
FeatureLevel=auto
LogEnabled=1
LogFile=d3d12_proxy.log
OverrideFeatureLevel=12_0
OverrideTiledResourcesTier=2
TiledTrace=1
PixAttach=0
```

DeathLoop ran for ~35 seconds past the previous crash point; it was still
running when intentionally stopped, and no new crash folder was created.
Evidence: `build/stage0_deathloop_tiled_trace_after_slot_fix.log`.

Startup-segment findings (`[tiled_trace]`, ~35 s run):

- 227 `CreateReservedResource` calls, all `layout=2` (64KB undefined
  swizzle), `flags=0x0`, `state=0xC0`, `initial_tiles=UNMAPPED`; dimensions
  range from `256x256` (mips=7) through `4096x4096` (mips=11), formats
  71/72/80/84/99.
- 227 `GetResourceTiling` calls with packed mips (`packed_mips=6/7`,
  `packed_tiles=1`) and standard tile shapes `512x256x1` or `256x256x1`.
- 227 `UpdateTileMappings` calls, each `regions=1 ranges=1`,
  `null_ranges=0 null_tiles=0 skip_tiles=0 reuse_tiles=0 none_tiles=1`,
  mapping a single tile to the same 64MB tile heap. Observed heap offsets run
  consecutively `0..226`, i.e. one tile mapped per reserved resource in this
  segment; non-packed tiles are not mapped here.
- 16 `CreateCommandList`, 3 `CreateCommandQueue`, and 2 `CreateHeap` calls
  (64MB, `alignment=65536`, `flags=0x44`, `heap_type=1`).
- No `CopyTileMappings`, `CopyTiles`, NULL ranges, or SKIP/REUSE range usage
  appeared in this startup segment.
- `[caps_trace]` confirms the label-only `D3D12_OPTIONS` overlay applied
  `TiledResourcesTier=2`; no warnings/errors were logged.

This segment only covers early initialization/startup. A longer run reaching
gameplay is still needed to observe NULL-tile reads/writes, tile remapping, or
other Tier 2 behavior.

## What to look for in a DeathLoop trace

- `CreateReservedResource*` resources and their `desc`/`flags`, followed by
  `initial_tiles=UNMAPPED`: confirms tiled resources are used before any
  mapping.
- `UpdateTileMappings` with `null_ranges > 0` / `null_tiles > 0` or
  `flag=...NULL...`: direct evidence of NULL tile usage; correlate the resource
  pointer/descriptor with later shader reads and the observed TDR.
- `GetResourceTiling` `packed_mips`/`packed_tiles` and tile shapes: shows
  whether the title relies on Tier 2 non-packed mip behavior.
- `CopyTileMappings` / `CopyTiles` lines: tile-remapping/copy patterns not
  exercised by the synthetic probe cases.
- `[caps_trace] CheckFeatureSupport(D3D12_OPTIONS ...)` tiled tier and
  feature-level lines: confirms the advertised overlay plus what else the game
  queries before/after the failure.

## Next step (future, not Stage 0)

Run DeathLoop (or another Void Engine title) through the fixture above and stop
if further Tier 2 usage appears: status/clamp PSO rejection, Min/Max reliance,
non-packed mip assumptions, or NULL writes. If the trace confirms only the
narrow read-only NULL case, Stage 1's dummy-tile remap shim can be scoped; per
the existing `tiled_t2_null` finding, a read-only zero-tile shim must not be
assumed to satisfy NULL writes.
