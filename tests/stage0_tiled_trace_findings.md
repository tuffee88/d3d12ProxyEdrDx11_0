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

## DeathLoop / Void Engine attempt

No runnable DeathLoop executable is present on this host:

- `HKCU\Software\Valve\Steam\SteamPath` is
  `C:\Program Files (x86)\Steam`; no DeathLoop `appmanifest_*.acf` exists there.
- `C:\Program Files (x86)\Steam\steamapps\common\DEATHLOOP` contains only
  `d3d12.dll` and `d3d12_original_vkd3d.dll` (no `.exe` or game data).
- No `Deathloop.exe` was found under `C:\Program Files`, `C:\Program
  Files (x86)`, `C:\Games`, or `H:\`.

Therefore no real-game log could be captured in this session. The DeathLoop
command path is ready for a machine with the game installed:

```ini
[Proxy]
FeatureLevel=auto
LogEnabled=1
LogFile=d3d12_proxy.log
OverrideFeatureLevel=12_0
OverrideTiledResourcesTier=2
TiledTrace=1
```

Place the built proxy `d3d12.dll` in the game folder (with `d3d12_original.dll`
copied from the same Windows install, if desired) and inspect
`d3d12_proxy.log` for `[tiled_trace]` lines.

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
