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

## Second-loading-screen crash on K6000 is a GPU TDR

Continuing DeathLoop past the first startup segment on the K6000 (`TiledTrace=1`,
`OverrideFeatureLevel=12_0`, `OverrideTiledResourcesTier=2`) produced a second
loading-screen crash about 42 s into the run (`12:48:07`–`12:48:57`, 97,242
lines, 0 WARN/ERROR). Evidence:
`build/stage0_deathloop_second_loading_loaded.log` (and matching `.ini`,
`_CrashReport.txt`, `_events.txt`, `_crash.png`, `_Minidump.dmp`).

The trace segment contains:

- 1,813 `CreateReservedResource` / `GetResourceTiling` / `UpdateTileMappings`
  triples, formats 71/72/80/84/98/99 (BC1/BC4/BC5/BC7 families), 256x256 through
  4096x4096, 7–11 mips, all `layout=2`, `initial_tiles=UNMAPPED`.
- 1,751 mappings of 1 tile; 56 calls of 2 tiles, 4 of 3, 1 of 6, 1 of 11 —
  1,892 tiles total into 3x64 MB heaps with valid tile offsets.
- Every mapping uses `flag=0x0(NONE)`; there are **no explicit NULL ranges**, no
  SKIP/REUSE, no `CopyTileMappings`/`CopyTiles`, and every resource is mapped
  only once. Only the packed-tail tile is mapped; high-resolution mip tiles stay
  `UNMAPPED`.

The crash is a **GPU timeout (TDR)**, not a proxy-hook fault:

- `build/stage0_deathloop_second_loading_CrashReport.txt`: access violation in
  `DEATHLOOP` at `D3D12Core.dll+0xb575e`, GPU `Quadro K6000`, driver `47514`,
  `GPU device removed error code : 0x887A0006`.
- `build/stage0_deathloop_second_loading_events.txt`: Display 4101 at
  `12:49:03` (`nvlddmkm` stopped responding and recovered), WER `D3DDRED2`
  (`VEN_10DE`, driver `30.0.14.7514`, `P3=0x887A0006`, `P5=Deathloop.exe`), and
  `LiveKernelEvent` `P1=141` with a `WATCHDOG` dump.
- The proxy log has no WARN/ERROR and stalls at the crash; the access-violation
  stack is inside `D3D12Core.dll`, not the proxy.

A reproduction with `TiledTrace=1` at `13:09:03` produced the identical
1,813-resource trace and TDR at `13:09:49`; the process stayed alive after the
log stalled. Evidence: `build/stage0_deathloop_repro_tiled_trace.log` and
`build/stage0_deathloop_repro_events.txt`.

## Controls: tracing is not the trigger; the Tier 2 hoist is

- **Control 1 — `TiledTrace=0`, same capability overrides.** Run `13:10:35`,
  log only 105 lines, 0 tiled traces, still TDR at `13:11:25` (`Display 4101`,
  `D3DDRED2`, `LiveKernelEvent 141`), same crash folder `20261228_131125`, same
  `D3D12Core.dll+0xb575e` / `0x887A0006` crash report. Tracing is therefore not
  the trigger. Evidence:
  `build/stage0_deathloop_control_no_trace.{ini,log,_CrashReport.txt,_events.txt}`.
- **Control 2 — no `OverrideTiledResourcesTier` (keep
  `OverrideFeatureLevel=12_0`).** Run `13:11:46`, native `tiled_tier=1`, proxy
  created an FL 11_0 device, log had only 4 tiled lines (2 queues), no reserved
  resources, no Display/TDR events. The game instead hung with empty crash
  folder `20261228_131207` and WER Application Hang 1002 at `13:13:46`.
  Evidence:
  `build/stage0_deathloop_control_tier_native.{ini,log,_events.txt}`.

So the K6000 TDR follows from hoisting the Tier 2 label and running the
resulting tiled workload; removing the hoist avoids the TDR but leaves the game
hung on native Tier 1.

## Intel UHD 630 native Tier 3 gameplay trace

To capture what real Tier 2+ usage looks like, DeathLoop was run on the Intel
UHD 630 with no capability overrides. GPU preference for both DeathLoop paths
was temporarily set to `GpuPreference=1;` (original values backed up in
`build/stage0_intel_gpu_prefs_backup.txt`), and the INI was:

```ini
[Proxy]
FeatureLevel=auto
LogEnabled=1
LogFile=d3d12_proxy.log
TiledTrace=1
PixAttach=0
```

Evidence: `build/stage0_deathloop_intel.ini`,
`build/stage0_intel_gameplay.log` (42.04 MB, 235,994 lines,
`13:14:11.434`–`13:26:46.420`, 0 WARN/ERROR), `build/stage0_intel_gameplay.ini`,
`build/stage0_intel_gameplay_events.txt`, earlier main-menu/options logs
`build/stage0_intel_mainmenu.log` / `build/stage0_intel_menu_options.log`, and
screenshots `build/stage0_intel_t121s.png`,
`build/stage0_intel_after_click.png`, `build/stage0_intel_gameplay_t30s.png`
through `build/stage0_intel_gameplay_t121s.png`, and
`build/stage0_intel_gameplay2_t30s.png`.

Native caps confirmed `tiled_tier=3`, `typed_uav_additional=1`,
`min_precision=2`, with no overrides applied. The run reached the main-menu
artwork, entered gameplay via a mouse click on the menu option, and ran in
gameplay until process exit at `13:26:46`. No Display 4101/TDR, `D3DDRED2`,
`LiveKernelEvent`, Application Hang, or new crash folder was observed. Gameplay
was very slow on the iGPU and had visible rendering errors, as expected on this
host, but the trace is valid for API-usage purposes.

Trace totals:

- 4,079 `CreateReservedResource` (formats 71/72/80/84/98/99 plus 4 format-0
  resources), 5,682 `GetResourceTiling`, 6,015 `UpdateTileMappings`, 910
  `CreateHeap`, 97 `CreateCommandList`, 2 `CreateCommandQueue`.
- 4,044 distinct resources appear in `UpdateTileMappings`. 5,287 calls are
  NONE-only and map 18,701 tiles; 728 calls are NULL-only and unmap 1,169 ranges
  / 3,925 tiles; 0 calls mix NONE and NULL; 0 SKIP; 0 REUSE.
- All 728 NULL calls pass `heap=0x0` (`NULL` heap pointer) and are submitted on
  the single queue `0x0000022DCFFBA320`.
- 910 heaps were created; 889 are referenced by mappings. Sizes: 278x64 KB,
  263x128 KB, 226x256 KB, 54x1 MB, 43x16 MB (`flags=0xC0`), 41x512 KB, 5x64 MB
  (`flags=0x44`), all `heap_type=1`. No mapping offset exceeded its heap's tile
  capacity; maximum nonzero offset was 1023 in a 64 MB heap.
- 0 `CopyTileMappings` and 0 `CopyTiles` calls.

What the real title actually does:

- **NULL unmaps are routine, and resources are remapped afterwards.** 676
  resources receive NULL ranges; every one of them was first mapped with NONE
  mappings (no resource starts out with a NULL mapping call). 187 NULL calls
  occur at `13:22:38` on entering gameplay, and 541 occur at `13:26:41` during
  shutdown. 56 resources are mapped again after an earlier NULL unmap wave:
  typically mapped during startup, unmapped at `13:22:38`, remapped during
  gameplay around `13:23:48`–`13:23:50`, then unmapped again at shutdown
  `13:26:41`; the other 4 are remapped once at `13:22:40`, immediately after
  entering gameplay, with no later shutdown unmap in this log.
- **Non-packed / multi-tile mip mappings are used in gameplay.** Unlike the
  K6000 startup trace (one packed-tail tile per resource), the Intel gameplay
  trace maps multi-tile ranges: 4-tile NONE mappings x321 calls, 8-tile x47,
  16-tile x76, 256-tile x39, plus 189- and 225-tile calls, and multi-region
  calls (`regions=2` / `3`, e.g. 5 tiles over two regions). 22,626 tiles are
  mapped across the 4,044 resources (header aggregate; per-range detail lines
  log only the first 16 ranges, which accounts for 22,555 tiles in the detail
  sum).
- **Caveat in the Stage 0 detail log:** when `UseBox=0` the title leaves
  `Width`/`Height`/`Depth` in `D3D12_TILE_REGION_SIZE` uninitialized, so the
  `region_size[...]` box dimensions can be garbage. `NumTiles` is authoritative
  and all aggregate counts (`null_tiles`, `none_tiles`, etc.) are computed from
  the real range counts. All NULL calls had at most 3 ranges, so none of the
  NULL detail lines were truncated by the 16-range cap.
- No status/clamp PSO, Min/Max, or NULL-write evidence is visible in the API
  trace itself; those rely on the existing synthetic K6000 probe results in
  `tests/caps_probe_tiled_findings.md`.

## Step 1–2 enriched trace validation and BC evidence

Step 1 added the per-subresource tiling cache, one-byte-per-tile state tracking,
packed/subresource rollups emitted on pointer reuse and detach, and display-only
BC format names; Step 2 added the targeted BC/unmapped-mip probes described in
`tests/caps_probe_tiled_findings.md`. Full release build succeeded after both
steps and `tests\run_tests.bat build\bin\Release` passed **10/10**.

### Proxy rollups on Intel UHD 630

Existing tiled cases and the BC packed-tail case were run through
`build/stage2_fixture_intel` (fixture-local `d3d12.dll` refreshed from
`build/bin/Release`, `TiledTrace=1`; the batch driver sets
`D3D12_PROXY_DISABLE_PIX=1`). All results were **PASS / OK_CORRECT** with debug
off and on. Evidence: `build/tiled_step2_proxy_intel_oldprobes` (per-case log
copies for `tiled_t1_baseline`, `tiled_t2_nonpacked_mip`, `tiled_t2_null`) and
`build/tiled_step2_proxy_intel_packed_tail` (`d3d12_proxy.log` plus case/ledger).

- `tiled_t1_baseline`: `GetResourceTiling` returns one entry 2x2 = 4 tiles
  (`start_tile=0`); rollup shows `tiling=known total_tiles=4 mapped_tiles=4
  explicit_null_tiles=0 never_mapped_tiles=0`; subresource 0 matches 4/4 mapped.
- `tiled_t2_nonpacked_mip`: 384x384 3-mip resource has 14 tiles; subresources
  0/1/2 are 3x3=9, 2x2=4, 1x1=1 tiles starting at 0/9/13; rollup shows 14/14
  mapped and zero explicit-NULL/never-mapped. This differs from the K6000 packed
  layout as expected on Tier 3.
- `tiled_t2_null`: two mapping calls (all 4 NONE, then 3 NONE + 1 NULL) leave
  `mapped_tiles=3 explicit_null_tiles=1 never_mapped_tiles=0`; subresource 0
  shows 3 mapped / 1 explicit NULL. Cumulative counters reflect both calls
  (`mapping_none_tiles=7 mapping_null_tiles=1`, `update_calls=2`,
  `null_mapping_calls=1`), while state totals remain 3/1.
- `tiled_t2_bc_packed_tail`: two 1024x1024 BC4_UNORM 9-mip resources, 11 tiles
  each, `fmt=80(BC4_UNORM)`, `num_standard_mips=2 num_packed_mips=7
  packed_tiles=1 packed_start_tile=10`. The full-map resource rollup shows
  11/11 mapped (`rollup.packed ... mapped_tiles=1`); the tail-only resource
  rollup shows `total_tiles=11 mapped_tiles=1 explicit_null_tiles=0
  never_mapped_tiles=10`, with subresource 0 = 0/8 mapped, subresource 1 = 0/2
  mapped, and `rollup.packed start_tile=10 packed_tiles=1 num_packed_mips=7
  mapped_tiles=1`; `rollup.complete resources=2`. This matches the probe's
  packed-tail-only mapping semantics.

### K6000 DeathLoop second-loading trace with enriched TiledTrace

Re-ran the K6000 DeathLoop second-loading scenario with the step 1–2 proxy
(`TiledTrace=1`, `OverrideFeatureLevel=12_0`, `OverrideTiledResourcesTier=2`,
`PixAttach=0`, `LogFile` pointed at the repo `build` directory). Config:
`build/stage0_deathloop_step2_k6000.ini`; log:
`build/stage0_deathloop_step2_k6000_second_loading.log`; event capture:
`build/stage0_deathloop_step2_k6000_second_loading_events.txt`; parsed summary:
`build/stage0_deathloop_step2_k6000_second_loading_summary.txt`.

Timing and outcome:

- Proxy attach/config at `23:22:19`; first tiled line at `23:22:38`; mapping
  window `23:22:42`–`23:23:27`; last log line `23:23:34`;
  Display 4101 (`nvlddmkm` stopped responding and recovered) at `23:23:36.653`.
  The game process was hung/not responding after the TDR and was stopped; the
  game's proxy DLL/INI were restored from `build/stage0_game_before_step2/`.
- 1,813 `CreateReservedResource`, 1,813 `GetResourceTiling` (11,485 returned
  `GetResourceTiling.tiling` entries), 1,813 `UpdateTileMappings`, 3
  `CreateHeap`, 0 `CopyTileMappings`, 0 `CopyTiles`.
- Formats (display names now shown): 71(BC1_UNORM) 204, 72(BC1_UNORM_SRGB) 273,
  80(BC4_UNORM) 255, 84(BC5_SNORM) 499, 98(BC7_UNORM) 226,
  99(BC7_UNORM_SRGB) 356. Mips 6..11; packed mips 6 (1,142 resources) or 7
  (671); standard tile shapes 256x256x1 (1,081) or 512x256x1 (732).
- All 1,813 mapping calls are NONE-only, `regions=1`, `ranges=1`, totaling
  1,892 mapped tiles; zero NULL, SKIP, REUSE, mixed, or copy calls. Tile-count
  distribution: 1 tile x1,751, 2 x56, 3 x4, 6 x1, 11 x1.

Hypothesis-relevant structure:

- For all 1,813 resources, the mapped `none_tiles` count equals the
  `packed_tiles` reported by `GetResourceTiling`, and the mapping region's start
  subresource equals `mips - packed_mips` (the first packed subresource):
  start subresource distribution 0 (14 resources), 1 (269), 2 (387), 3 (310),
  4 (277), 5 (556). The 14 resources starting at subresource 0 have
  `packed_mips == mips` (the whole mip chain is packed, including the 11-tile
  and 6-tile mappings); on the other 1,799 resources only the packed tail is
  mapped and the standard mips remain unmapped.
- Thus the enriched trace confirms the earlier read-only finding and refines the
  large mappings: the 11-tile and 6-tile calls are not high-resolution standard
  mips, they are fully packed 256x4096 mip chains whose entire packed tail is
  mapped. The TDR still occurs with all high-resolution standard-mip tiles left
  unmapped.
- Rollup caveat: this TDR trace contains no `rollup` lines because the hung
  process was force-terminated and `DLL_PROCESS_DETACH` did not run; no
  pointer-reuse rollup happened in this segment. Per-subresource tiling lines and
  mapping summaries are present, and rollup emission itself was validated by
  the Intel proxy runs above.

### K6000 proxy PIX attach note

While validating K6000 proxy fixtures, `PixAttach=1` (the default at the time
of that test; the default is now `0`) with `WinPixGpuCapturer.dll` loaded left
callers reading
`D3D12_OPTIONS.TiledResourcesTier=0` on the K6000, even without a caps hook;
with `PixAttach=0` (or `D3D12_PROXY_DISABLE_PIX=1`) the caller reads the native
tier 1. Intel returns tier 3 in either case. All probe matrices set
`D3D12_PROXY_DISABLE_PIX=1` and all DeathLoop traces use `PixAttach=0`, so this
did not affect the evidence above; no proxy workaround was kept.

## Stage 1 decision and remaining K6000 limitations

**Decision: do not build Stage 1 tiled-resource emulation now.** The real Tier 3
trace rules out the narrow read-only NULL-tile shim contemplated earlier:
DeathLoop explicitly unmaps hundreds of resources, remaps some after unmapping,
and maps non-packed multi-tile mip ranges during gameplay. Combined with the
existing K6000 probe results (NULL reads TDR, status/clamp PSOs rejected with
debug ids 93/322, Min/Max accepted but silently wrong, non-packed mip packing
contradicts Tier 2), a usable Stage 1 would require broad shader/descriptor-level
tiled-resource emulation with dummy-tile and status semantics, not a small
mapping rewrite. That cost is out of proportion for this proxy's current scope
and risks the default behavior this project must preserve. The Step 2 BC
unmapped/NULL-mip TDRs and the enriched K6000 trace above reinforce the same
conclusion.

Remaining K6000 limitations:

- Native `TiledResourcesTier=1`. Hoisting `OverrideTiledResourcesTier=2` is a
  label-only overlay; DeathLoop's Tier 2 workload on that overlay produces a GPU
  TDR at the second loading screen.
- With the hoist removed, DeathLoop stays on native Tier 1 and hangs instead of
  reaching gameplay.
- Stage 0 `TiledTrace` remains opt-in, trace-only, and unchanged in default
  behavior; it cannot prevent the TDR or emulate NULL/remapped tiles.
- `CopyTileMappings`/`CopyTiles` remain implemented-but-unexercised by Stage 0
  smoke tests (DeathLoop called neither in the K6000 or Intel traces).

Running on hardware with native Tier 2+ (or the Intel UHD 630's native Tier 3,
accepting slow iGPU performance and rendering errors) is the working path today.
After capturing the evidence, the K6000 INI and the two registry GPU preferences
(`GpuPreference=2;`) were restored.

## Step 3 diagnostic mapping-substitution POC (aborted)

Status: **aborted and reverted**; the working tree returned to the `f9c49a3`
committed state. No proxy code or config surface was kept. The prototype diff
is saved outside the tree at `build/stage3_tiled_dummy_map_poc.diff`.

### Prototype scope

The small POC added a default-off `TiledDummyMap=0` key (requiring
`TiledTrace=1`) and extended the already-installed `UpdateTileMappings` hook.
For a narrow pattern (single region, single `NONE` range, no box, BC 2D tiled
resource whose mapping starts in the packed tail), it re-issued the completed
call as one range per standard mip with
`D3D12_TILE_RANGE_FLAG_REUSE_SINGLE_TILE`, aliasing every standard tile to the
packed-tail heap offset from the original call, and logged `[tiled_dummy]`
lines. It did not create a proxy-owned, zero-filled dummy tile pool.

### Probe check

On K6000 (`build/step3_dummy_map_fixture_k6000`,
`build/step3_dummy_map_probe_k6000.log`), `tiled_t2_bc_nevermapped_mip` debug
off/on both classified `OK_INCORRECT` (`explicit_null=0 tail_mapped_ok=1
sample_zero_ok=0 load_zero_ok=0 tail_mode=packed`). With the prototype active
the high-resolution mip 0 sample and load returned the packed-tail color
`r=0.2510 g=0 b=0 a=1` instead of zero (`sample_zero_ok=0`, `load_zero_ok=0`).
The substitution therefore aliases standard mips to the game's mapped
packed-tail tile, not to a zeroed dummy tile; it does not reproduce the
zero-filled-data path validated by the dummy-mapped BC fixture
(`tiled_t2_bc_dummy_mapped_mip`).

Config gating was checked separately: with `TiledTrace=0` and
`TiledDummyMap=1`, the proxy logged
`TiledDummyMap=1 requires TiledTrace=1; tiled dummy mapping POC disabled` and
reported `TiledDummyMap=0`.

### DeathLoop K6000 second-loading runs

All runs used `OverrideFeatureLevel=12_0`, `OverrideTiledResourcesTier=2`,
`PixAttach=0`, and the release proxy built from the working tree. Config,
launch records, and logs are under `build/stage3_deathloop_*`.

- **POC active (`TiledDummyMap=1`, `TiledTrace=1`)**: three Steam launches
  (`23:43:17`, `23:48:14`, `23:49:51`; run4 additionally had `PsoTrace=1`)
  each reached 1,799 `[tiled_dummy]` substitutions and logs ended around
  sequence 7271 with the same loading-time caps/tiled trace burst. Each process
  vanished abruptly ~58-60 s after launch, shortly after the last tiled line;
  no `rollup`/`DLL_PROCESS_DETACH` lines were emitted, and no Display 4101 TDR
  event, WER crash report, or Application Error was recorded for these runs. A
  direct `Deathloop.exe` launch while Steam was not active exited with code 1
  before D3D activity and was not a valid test. The exact cause of the abrupt
  exits (GPU fault without a logged TDR vs. a game-side exit/crash) was not
  captured; these runs are not a pass and do not demonstrate title-level
  mitigation.
- **Control (`TiledDummyMap=0`, `TiledTrace=1`)**: the clean control launch
  (`23:46:43`) reproduced the Display 4101 TDR at `23:47:34.584` with a
  `D3DDRED2` report (`DeviceRemovedReason=0x887A0006`). The POC run's 45 s
  screenshot shows the DeathLoop title splash at 504 FPS
  (`build/stage3_poc_run5_45s.png`).

### Why aborted

The shortcut prototype does not implement the tested mitigation: a real
zero-filled dummy pool needs proxy-owned heap/resource creation and
initialization plus mapping-range decomposition (game heap and dummy heap in
separate calls) and lifetime/threading handling around `UpdateTileMappings`.
That is a significant proxy surface change, beyond the agreed small POC. The
simplified alias-to-tail variant also changes tile contents to the game's
packed tail rather than zero and did not resolve DeathLoop. Per the step 3 stop
rule, the experiment was recorded and the edits were reverted.

Game files were restored from `build/stage3_game_before/` and match the
pre-step3 backup hashes: `d3d12.dll` SHA-256
`89A9BDDA649D4CC6FCBF94E76900925CE602BD0CE1B14AC5BEAE8990241066A8`,
`d3d12_proxy.ini` SHA-256
`6DCC75FA6810DA2BA06231B869468720979C77A2FB7F38CF3EFB10182E549626`.
