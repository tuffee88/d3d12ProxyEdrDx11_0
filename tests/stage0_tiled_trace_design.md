# Stage 0 tiled-resource tracing design (DeathLoop / Void Engine)

Stage 0 is a timeboxed, trace-only spike to observe real-world Tiled Resources
Tier 2 API usage without changing behavior. It does not emulate Tier 2 and
leaves all default proxy behavior and existing probe matrices unchanged.

## Goal and non-goals

- **Goal:** make an opt-in `[tiled_trace]` log of tiled-resource creation,
  heap creation, tiling queries, tile mappings, and tiled copies so we can see
  what a game (DeathLoop / another Void Engine title) actually asks D3D12 to do
  before deciding whether any emulation is worth building.
- **In particular:** capture `NULL` tile ranges, resource flags/layout, initial
  unmapped state of reserved resources, and `CopyTileMappings`/`CopyTiles`
  usage. The existing synthetic `tiled_t2_null` probe shows NULL reads TDR on
  K6000; Stage 0 needs a real-game trace to tell how often/where that matters.
- **Non-goals:** no mapping rewrite, no dummy-tile allocation, no shader
  lowering, no capability override changes. Stage 1+ is out of scope until a
  real trace demonstrates which deltas are actually used.

## Configuration

INI key `[Proxy] TiledTrace` defaults to `0` (config key added to the sample
`d3d12_proxy.ini` and README):

| Key | Values | Effect |
|---|---|---|
| `TiledTrace` | `0` (default), `1` | Installs trace-only tiled-resource hooks on the device/queue/command-list vtables and logs `[tiled_trace]` lines. Also turns on the existing `[caps_trace]` `CheckFeatureSupport` logging so tiling caps/feature-level queries are visible without setting `CapsTrace=1`. |

Combining `TiledTrace=1` with `LogEnabled=1` (default) and the existing E2
overrides (`OverrideFeatureLevel=12_0`, `OverrideTiledResourcesTier=2`, etc.)
lets us observe how DeathLoop reacts to the label-only overlay. With only
`TiledTrace=1` there are no overrides: `CheckFeatureSupport` results pass
through unchanged.

Validation errors (non-boolean `TiledTrace`) log a warning and fall back to
`0`, matching the existing `CapsTrace` handling.

## Hooked entry points

No COM wrappers are added. The proxy keeps the same in-place per-vtable slot
patch approach as `CheckFeatureSupport`: the original function pointer is saved
per `(vtable, slot)` and called after (or around) logging, so COM identity,
`QueryInterface`, `GetDevice`, and refcounts stay unchanged. All patched slots
are restored on `DLL_PROCESS_DETACH`. Hooks are installed immediately after
`D3D12CreateDevice` succeeds, before the device is returned to the game.

### Device (`ID3D12Device` slots, 0-based)

| Slot | Method | Trace behavior |
|---|---|---|
| 8 | `CreateCommandQueue` | Forwards call; on success patches the returned queue's vtable mapping slots; logs queue type/flags. |
| 12 | `CreateCommandList` | Forwards call; on success patches the returned command list's `CopyTiles` slot. |
| 13 | `CheckFeatureSupport` | Existing caps hook; logs `[caps_trace]` when `CapsTrace=1` **or** `TiledTrace=1`; overrides unchanged. |
| 27 | `CreateCommittedResource` | Forwarded unchanged; logged only when `Layout` is a 64KB tiled layout to avoid row-major noise. |
| 28 | `CreateHeap` | Logs heap size, alignment, flags, and heap type (tile pools / placed resources). |
| 29 | `CreatePlacedResource` | Logs heap/offset/state/desc/flags for placed-resource paths. |
| 30 | `CreateReservedResource` | Logs desc/flags/state and marks `initial_tiles=UNMAPPED` (reserved resources start with all tiles unmapped until `UpdateTileMappings`). |
| 42 | `GetResourceTiling` | Logs total tiles, packed-mip info, standard tile shape, requested/returned counts, and one `GetResourceTiling.tiling` line per returned `D3D12_SUBRESOURCE_TILING` entry after the call. Also merges the returned entries into the per-resource tiling cache. |

### Versioned device interfaces (only patched when the device supports them)

The device object is queried for `ID3D12Device4`, `ID3D12Device8`, and
`ID3D12Device9`; versioned slots are patched only on success:

- Device4 slot 60 `CreateCommandList1` (patches returned list's `CopyTiles` slot)
- Device4 slot 64 `CreateReservedResource1`
- Device8 slot 99 `CreateCommittedResource2` (64KB layouts only)
- Device8 slot 100 `CreatePlacedResource1`
- Device9 slot 123 `CreateCommandQueue1` (patches returned queue's mapping slots)

Versioned slot numbers are absolute 0-based vtable indices including all
inherited `ID3D12Device`/`ID3D12DeviceN` methods. They are patched on the vtable
of the `QueryInterface`-returned interface pointer, since newer interfaces may
have a different vtable base from the original `ID3D12Device`.

The base `ID3D12Device` slots are always present and are patched
unconditionally. `CreateCommittedResource1` and `CreateHeap1` are not separately
hooked in this stage.

### Command queue (`ID3D12CommandQueue` slots, 0-based)

| Slot | Method | Trace behavior |
|---|---|---|
| 8 | `UpdateTileMappings` | Logs before forwarding: resource desc/flags, heap, region count/coordinates/sizes (first 8 details), range count, mapping flags, pointer presence, and full summary counts across all ranges (`null_ranges`, `null_tiles`, `skip_tiles`, `reuse_tiles`, `none_tiles`). Range details (first 16) log each flag name/value, heap offset, and tile count. After forwarding, updates the per-resource tile-state map (NONE->mapped, NULL->explicit NULL, SKIP leaves state unchanged) and cumulative mapping totals. |
| 9 | `CopyTileMappings` | Logs destination/source resource, start coordinates, region size, and mapping flags before forwarding. After forwarding, copies the destination tile-state range from the source resource when both tilings are known. |

D3D12 exposes `UpdateTileMappings` and `CopyTileMappings` only on
`ID3D12CommandQueue`; command lists do not have these two methods.

### Graphics command list (`ID3D12GraphicsCommandList` slot 18)

`ID3D12CommandList` adds `GetType` at slot 8 before
`ID3D12GraphicsCommandList` methods begin, so `Close` is slot 9,
`CopyResource` is slot 17, and `CopyTiles` is slot 18.

- `CopyTiles`: logs tiled resource, start coordinate, region size, buffer,
  buffer offset, and copy flags before forwarding, then increments the
  resource's `copy_tiles_calls` counter. Bundles created through
  `CreateCommandList`/`CreateCommandList1` are patched the same way.

### Per-resource tiling cache and rollups

While `TiledTrace=1`, the trace keeps an in-memory registry keyed by raw
`ID3D12Resource*` (trace-only; no references are retained). Entries are
created when a tiled resource is created (`CreateCommittedResource*` with a
64KB layout, `CreatePlacedResource*` with a 64KB layout,
`CreateReservedResource*`) and lazily when `GetResourceTiling`,
`UpdateTileMappings`, `CopyTileMappings`, or `CopyTiles` first mentions a
resource.

- At creation (and if a lazily discovered entry is missing tiling), the trace
  queries the saved original `ID3D12Resource::GetResourceTiling` entry point
  through the resource's device to capture the full tiling: total tile count,
  packed-mip info, standard tile shape, and every `D3D12_SUBRESOURCE_TILING`.
  The game's own calls and return values are untouched; only the saved original
  function pointer is called with a private output array.
- If a resource pointer is reused (a creation hook sees an existing entry for
  the same pointer), the prior entry's rollup is emitted first and a fresh
  entry starts. Rollups for all remaining resources are emitted once at
  `DLL_PROCESS_DETACH` before the patched slots are cleared.
- Tile state is one byte per overall tile index: `NeverMapped` (initial),
  `Mapped` (any NONE/REUSE_SINGLE_TILE range), or explicit `Null`
  (NULL range). SKIP ranges consume range slots without changing tile state.
  For packed mips, regions starting at a packed-mip subresource map into the
  packed tile range starting at `packed_start_tile`; packed entries in the
  per-subresource tiling array have zero tile dimensions.

## Log format

Every traced call gets a monotonically increasing `seq` and a `[tiled_trace]`
prefix in `d3d12_proxy.log`. Example lines from the Intel smoke run:

```
[tiled_trace] seq=3 CreateReservedResource hr=0x00000000 resource=... state=0x0 initial_tiles=UNMAPPED desc={dim=3 w=128 h=128 depth_or_array=1 mips=1 fmt=2(R32G32B32A32_FLOAT) sample=1/0 layout=2 flags=0x4 alignment=0}
[tiled_trace] seq=4 GetResourceTiling resource=... total_tiles=4 packed_mips=0 packed_tiles=0 standard_tile_shape=64x64x1 requested_tilings=1 returned_tilings=1 first_tiling=0
[tiled_trace] seq=5 CreateHeap hr=0x00000000 heap=... size=262144 alignment=0 flags=0x44 heap_type=1
[tiled_trace] seq=6 UpdateTileMappings queue=... resource=... heap=... regions=1 ranges=1 mapping_flags=0x0 range_flags_ptr=1 offsets_ptr=1 counts_ptr=1 null_ranges=0 null_tiles=0 skip_tiles=0 reuse_tiles=0 none_tiles=4 desc={...}
[tiled_trace]   range[0] flag=0x0(NONE) heap_offset=0 tile_count=4
[tiled_trace] seq=7 UpdateTileMappings ... ranges=2 ... null_ranges=1 null_tiles=1 ... none_tiles=3 ...
[tiled_trace]   range[1] flag=0x1(NULL) heap_offset=0 tile_count=1
```

Range flags are printed both numerically and by name (`NONE`, `NULL`, `SKIP`,
`REUSE_SINGLE_TILE`). Summary counts always cover the full arrays; only the
per-entry detail lines are capped (8 regions, 16 ranges) with a truncation
marker so huge mapping calls neither drop the counts nor flood the log.

`ProxyDxgiFormatName` now includes display-only names for the BC formats
(e.g. `fmt=71(BC1_UNORM)`, `fmt=80(BC4_UNORM)`, `fmt=98(BC7_UNORM)`); the names
are not enabled as `OverrideTypedUavLoadFormats` tokens.

Enriched trace lines emitted in addition to the call lines above:

```
[tiled_trace] seq=4 GetResourceTiling.tiling resource=... tiling_index=0 start_tile=0 width_tiles=2 height_tiles=2 depth_tiles=1 tiles=4
[tiled_trace] rollup resource=... kind=RESERVED created_seq=3 desc={...} tiling=known total_tiles=4 mapped_tiles=1 explicit_null_tiles=0 never_mapped_tiles=3 num_standard_mips=1 num_packed_mips=0 packed_tiles=0 packed_start_tile=0 std_tile_shape=256x256x1 update_calls=1 null_mapping_calls=0 mapping_none_ranges=1 mapping_null_ranges=0 mapping_skip_ranges=0 mapping_reuse_ranges=0 mapping_none_tiles=1 mapping_null_tiles=0 mapping_skip_tiles=0 mapping_reuse_tiles=0 first_mapping_seq=6 last_mapping_seq=6 first_null_seq=0 last_null_seq=0 get_tiling_calls=2 first_get_tiling_seq=4 last_get_tiling_seq=5 copy_tile_mappings_calls=0 copy_tiles_calls=0
[tiled_trace] rollup.subresource resource=... tiling_index=0 start_tile=0 width_tiles=2 height_tiles=2 depth_tiles=1 tiles=4 mapped_tiles=1 explicit_null_tiles=0 never_mapped_tiles=3
[tiled_trace] rollup.packed resource=... start_tile=... packed_tiles=... num_packed_mips=... mapped_tiles=... explicit_null_tiles=... never_mapped_tiles=...
[tiled_trace] rollup.complete resources=1
```

`rollup.packed` is emitted when the resource reports packed mips or packed
tiles. `rollup.subresource` is emitted for every entry returned by the full
tiling query, including zero-dimension packed-mip entries. `tiling` is
`known`, `partial` (only game-returned partial entries seen), or `unknown`
(when the internal full query failed). Each rollup line stays well under the
2048-character `ProxyLog` buffer with the standard descriptor text.

## Files

- `dllAuxTiled.h` / `dllAuxTiled.cpp`: vtable hook manager and trace hooks.
- `dllAuxCfg.h` / `dllAuxCfg.cpp`: `TiledTrace` parsing, validation warning, and config log.
- `dllAuxCaps.cpp`: `CheckFeatureSupport` tracing enabled by `CapsTrace || TiledTrace`.
- `dllmain.cpp`: installs the tiled hooks when `TiledTrace=1`; uninstalls on detach.
- `CMakeLists.txt`: builds `dllAuxTiled.cpp`.
- `d3d12_proxy.ini`, `README.md`: document the opt-in key.

## Limitations / safety notes

- Trace-only: hooks forward the same pointers, sizes, and flags to the original
  vtable entries; no return values are modified.
- `UpdateTileMappings` calls `pResource->GetDesc()` before forwarding to log the
  resource descriptor/flags. This is a read-only query on a live resource.
- Resource tracking is keyed by raw pointer with no retained references and no
  destruction hook. An entry can outlive its resource; pointer reuse is
  detected empirically by a later creation hook seeing the same pointer, at
  which point the old rollup is emitted and a fresh entry starts. Queue /
  command-list / command-list execution ordering is not correlated beyond the
  shared `seq` counter.
- Tile-state tracking interprets `UpdateTileMappings` region/range layout at
  the API level (box traversal is x-fastest then y then z; non-box regions walk
  linearly from the region start's overall tile index; `pRangeTileCounts==NULL`
  means all region tiles for one range and one tile per range otherwise;
  `pRangeFlags==NULL` means NONE). It does not validate against driver
  acceptance, and `CopyTileMappings` tile-state latching assumes matching
  overall tile indexing between source and destination.
- `ReuseSingleTile` ranges are counted in `mapping_reuse_*` and treated as
  mapped for tile-state purposes. SKIP ranges consume range slots and leave
  existing tile state unchanged.
- `CopyTileMappings` and `CopyTiles` hooks are implemented and follow the same
  forwarding pattern; DeathLoop's K6000/Intel traces and the Stage 0 smoke
  tests do not call them, so those paths are only exercised by the synthetic
  tiled probes when present.
- In-place vtable patches are process-wide per vtable base; the saved-original
  table prevents double patching and restores slots on detach. Multiple device
  vtables / queue vtables / command-list vtables are tracked independently.
- The initial-unmapped marker reflects D3D12 semantics for
  `CreateReservedResource*`; rollups classify tiles that never received a
  mapping range as `never_mapped_tiles` even if a game might conceptually treat
  them as NULL.
