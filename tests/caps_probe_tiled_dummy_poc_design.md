# caps_probe -- probe-only Tier 2 NULL-range dummy-tile POC (design)

Opt-in, self-contained POC for a narrow tiled-resource workaround venue on hardware
that reports Tier 1: manually replace NULL tile ranges with zero-filled dummy
tile(s) in probe/harness code. It adds one case (`tiled_t2_dummy_poc`) and one
opt-in matrix (`--tiled-dummy-poc`). It changes nothing in the proxy, the default
`run_caps_probe.bat` schedule, `tiled_tier_check`, the six `--tiled-functional`
cases, or any E1/E2/SFI0/hoist/`fl12_*` case. No proxy hooks, resource tracking,
or `d3d12.lib` imports are added.

## Scope

The Stage 0 Intel gameplay trace shows real Tier 2+ usage (NULL-only unmaps,
remap-after-unmap, multi-tile/mip mappings), while the K6000 TDRs on a NULL tile
read and packs mips at Tier 1 sizes. This POC tests whether a harness-side
mapping substitution -- replacing what would be a NULL range with a NONE range
pointing at a zero-filled dummy heap tile -- is sufficient for sampled reads,
remap-after-unmap, shared dummy aliasing, and packed/separate mip tiling.

The substitution happens entirely in the probe: the POC never sends
`D3D12_TILE_RANGE_FLAG_NULL` to D3D12. It logs the substituted tile counts and
`*_hardware_null_ranges=0` so the mechanism is explicit.

## Non-goals

- Actual proxy implementation, `CreateReservedResource`/`UpdateTileMappings`
  interception, dynamic NULL patching, or resource tracking.
- Hardware NULL-tile reads/writes (covered separately by `tiled_t2_null`; this
  POC avoids all NULL flags).
- Writes to dummy tiles (dummy tiles are read-only zero fill).
- `CopyTiles` / `CopyTileMappings`, tile-mapping copy, SKIP/REUSE ranges.
- Status/clamp shader ops (`CheckAccessFullyMapped`), Min/Max filtering, or
  compressed BC formats (the real title uses BC1/BC4/BC5/BC7; this POC uses
  R32G32B32A32_FLOAT and R8G8B8A8_UNORM to isolate mapping behavior).
- Proving DeathLoop becomes playable on the K6000 or eliminates its second
  loading-screen TDR.

## Case flow (`--case tiled_t2_dummy_poc`)

Setup is the same as the other tiled cases: select adapter, open device/debug
layer, require `TiledResourcesTier >= 1` (otherwise
`SKIPPED_TILED_NOT_SUPPORTED`), create queue/allocator/list/fence. PSOs are the
existing plain compute sample (`g_sh_tiled_sample_plain`, point clamp sampler
with `MaxLOD=0`) and mip-load (`g_sh_tiled_load_mip`) blobs over the existing
tiled compute root signature; no new shaders or generated blobs are needed.

A 256x256 R8G8B8A8_UNORM reserved scratch resource (4 standard 128x128 tiles) is
mapped over 4 heap tiles and initialized to zeros; this zero-filled dummy region
is reused by both sub-tests.

### 1. Core substitution, remap, and shared alias (128x128 RGBA32F, 4 tiles)

- Pool: 9 tiles = 4 data tiles (`0..3`), 4 zero dummy tiles (`4..7`), 1 fresh
  data tile (`8`).
- Zero the dummy region via the scratch resource, map all 4 data tiles, upload
  four distinct quadrant colors (TL `(0.25,0.5,0.75,1)`, TR red, BL green,
  BR blue), and verify all four point-sampled reads.
- **Substitute NULL:** map tiles 0..2 to data tiles and tile 3 to dummy tile 4
  in one `UpdateTileMappings` call using only NONE ranges. Verify mapped
  quadrants keep their colors and tile 3 reads zero.
- **Remap to fresh tile:** map tile 3 to fresh tile 8, upload the texture with
  BR yellow (tiles 0..2 rewritten with the same content), verify tile 3 reads
  yellow. Map tile 3 back to old data tile 3 and verify its blue content was
  preserved.
- **Shared dummy alias:** map tiles 1 and 3 both to the same dummy tile 4 while
  tiles 0 and 2 stay on data tiles. Verify tiles 1 and 3 both read zero and
  tiles 0/2 keep their colors. Remap tile 1 to its data tile and verify tile 1
  is red again while tile 3 still reads zero. Read-only; no dummy writes.

### 2. Mip/tiling substitution (384x384 R8G8B8A8_UNORM, 3 mips)

- Mirrors `tiled_t2_nonpacked_mip`: 3 mips (384, 192, 96). Pool = all resource
  data tiles + 4 zero dummy tiles.
- Map each standard subresource using its `GetResourceTiling` start/count
  coordinate (subresource index, tile coordinate 0,0), plus the packed mip tail
  at coordinate `Subresource = NumStandardMips` when `NumPackedMips > 0`.
  The full-map region/tile totals are logged and must cover all resource tiles.
- Upload mip 0 red, mip 1 blue, mip 2 green; verify point-sampled mip 0 and
  `Load` reads of mip 1 (96,96,1) and mip 2 (48,48,2).
- **Separate-mip branch** (applicable when mip 1 owns tiles, e.g. Intel Tier 3):
  map mip 1's tile range to the dummy region, verify mip 1 reads zero while
  mip 0 stays red and mip 2 stays green; map mip 1 back to its original heap
  offset and verify blue returns.
- **Packed-tail branch** (applicable when packed mips exist, e.g. K6000 native
  Tier 1 and the Tier 2 overlay): map the packed tail tile range to the dummy
  region, verify packed mip(s) read zero while mip 0 stays red; map the packed
  range back to its original heap offset and verify mip 1 blue / mip 2 green
  return. The ordering of packed mip reads accounts for a mip being separate in
  unusual tilings by checking only mips whose subresource reports zero tiles.
- Each branch logs its applicability and result; non-applicable branches count
  as passing so the same case covers both tilings.

## Classification and verdict

- Expected result on any Tier 1+ adapter, including K6000 native Tier 1, the
  K6000 E2 overlay claiming Tier 2, and Intel Tier 3: `OK_CORRECT` / `PASS`.
- `classification=OK_CORRECT` when all core checks and all applicable mip checks
  pass; otherwise `OK_INCORRECT`.
- Verdict uses `VerdictFromExpectation(true, cls)` (device removal/timeout still
  maps to `TDR`; harness errors to `HARNESS_ERROR`).
- Detail summary:
  `nullDummyRead=.. remap=.. sharedAlias=.. mipBaseline=.. mipSeparate=..(present=..) mipPacked=..(present=..)`.
- Per-step `MarkStep` markers, debug-message drain, fence timeout, and
  `GetDeviceRemovedReason` checks match the existing tiled cases.

## Matrix and usage

Matrix: 1 case x debug off/on = 2 runs per adapter (plus standard preflight
controls scheduled by the driver).

```bat
rem K6000 system (Tier 1 report)
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --tiled-dummy-poc ^
  --results build\caps_tiled_dummy_poc_results_k6000

rem Intel UHD 630 native Tier 3 positive control
tests\run_caps_probe.bat --vendor 0x8086 --device 0x3E98 --tiled-dummy-poc ^
  --results build\caps_tiled_dummy_poc_results_intel

rem K6000 through the E2 overlay fixture claiming FL 12_0 / Tier 2
tests\run_caps_probe.bat --vendor 0x10DE --device 0x103A --d3d12 proxy ^
  --proxy-dir build\caps_overlay_fixtures\real\fl12_typed_set ^
  --tiled-dummy-poc --results build\caps_tiled_dummy_poc_overlay_results_k6000_fl12_typed_set
```

Results: `<results>\ledger.txt`, `<results>\cases\tiled_t2_dummy_poc_debug_{off,on}.txt`,
`<results>\console\...`.

## Implementation files

- `tests/caps_probe.cpp`: `TiledRangeMap`/`UpdateTiledRanges` explicit-coordinate
  helper, `CaseTiledT2DummyPoc` case, `RunMain` dispatch entry, usage text.
- `tests/run_caps_probe.bat`: `--tiled-dummy-poc` flag and single-case matrix;
  `--case tiled_t2_dummy_poc` auto-enables it. Existing matrices unchanged.

## Safety envelope

Probe-only, opt-in, one process per case; write-ahead `RUN` markers; durable
ledger/case files; `[CRASHED]` detection and `--retry-crashed`; `--timeout-ms`
default 5000; debug off/on separate; batch files remain CRLF. Tiny workloads and
no hardware NULL ranges are submitted, so the POC does not intentionally trigger
the K6000 NULL-read TDR.
