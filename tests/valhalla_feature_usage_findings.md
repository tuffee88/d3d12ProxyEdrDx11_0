# AC Valhalla feature-usage findings (K6000, FL 11_0)

Third AAA data point, following `tests\aaa_investigation_recap.md`. This is a
post-hoc analysis of the existing Valhalla smoke logs (no new runs): the smoke
was stopped after four attempts because Valhalla is not a stable experiment
target on this K6000 (two hard machine freezes with tracing, a post-intro game
crash with `PsoTrace=1`, and the same post-intro crash on the full baseline).
Scope of the evidence is therefore **startup -> warning screen -> menu -> intro
-> first post-intro PSO burst**, not gameplay.

The question is what the title asked the driver for, and what it did with the
answer, compared with Ratchet & Clank: Rift Apart (R&C) and DeathLoop.

## Sources

| Source | What it can answer |
|---|---|
| `build\valhalla_smoke_k6000_run1_evidence\valhalla_smoke_k6000.log` (77,719 lines, 18,266,356 bytes, SHA-256 `9E8667B4...1DC0AF`) | **Run 1, the only run with caps + tiled tracing** (`TiledTrace=1`, `PsoTrace=1`, `PixAttach=0`, `FeatureLevel=auto`). Window `00:08:30.476`-`00:10:03.334`, ends at the first-screen hard freeze. The "hooks installed" line prints `CapsTrace=0, TiledTrace=1`; `[caps_trace]` lines are present because logging is enabled by `capsTrace || tiledTrace`, so all `CheckFeatureSupport` calls in this window are captured. |
| `build\valhalla_smoke_k6000_run2_psoonly_evidence\after_intro_crash.log` (41,442 lines) | **Run 2b** (`TiledTrace=0`, `PsoTrace=1`), `00:38:26`-`00:43:37`. Reached menu, intro and the post-intro PSO burst (game-only crash). PSO evidence only. |
| `build\valhalla_smoke_k6000_after_low_evidence\valhalla_smoke_k6000_after_low.log` (2,178 lines) | **Run 3** (`PsoTrace=1`), `00:46:42`-`00:47:21`, hard freeze at the first-screen transition. PSO evidence only. |
| `build\valhalla_smoke_k6000_baseline_evidence\baseline_after_low_final.log` (30 lines) | **Run 4** (full baseline, `TiledTrace=0`, `PsoTrace=0`). No per-call tracing; only used to note that the post-intro crash is independent of tracing hooks. |
| `build\rnc_transparent_trace\d3d12_proxy.log` (444,224,075 bytes; `TiledTrace=1`, `CapsTrace=1`) | R&C comparison (`CheckFeatureSupport` census, tiled creation calls, device request). |
| `build\stage0_deathloop_second_loading_loaded.log` | DeathLoop comparison on K6000 with `OverrideFeatureLevel=12_0` + `OverrideTiledResourcesTier=2` (label-only tier hoist); capped at the second-loading TDR. |
| `build\stage0_intel_gameplay.log` | DeathLoop native Tier 3 Intel positive control. |
| `tests\stage0_tiled_trace_findings.md` | DeathLoop tiled-resource behaviour and controls (incl. the native-Tier-1 run). |

All Valhalla runs used the same proxy DLL
(`build\bin\Release\d3d12.dll`, SHA-256 `9E9B4D9B...C4DDC87`) and
`FeatureLevel=auto`, with no capability overrides: every `[caps_trace]` line in
run 1 has `applied=0`, and the log has 0 WARN/ERROR lines.

## What caps the game saw

- `00:08:37.205`: `D3D12CreateDevice requested=12_1`; auto probe 12_1/12_0/11_1
  all `DXGI_ERROR_UNSUPPORTED`, 11_0 `S_FALSE` (supported); device created
  `11_0` `S_OK` at `00:08:37.500`.
- `00:09:40.338`: second device, `requested=11_0`, created `11_0` `S_OK` at
  `00:09:40.339`.
- `CheckFeatureSupport(D3D12_OPTIONS)` (2 calls, both at `00:08:37.550`),
  untruncated values:

```
typed_uav_additional=0 tiled_tier=1 min_precision=0 double_precision=1
output_merger_logic=1 resource_binding_tier=2 ps_stencil_ref=0 rovs=0
conservative_tier=0 max_gpu_va_bits=40 standard_swizzle_64k=0
cross_node_sharing_tier=0 cross_adapter_row_major=0
vp_rt_array_index_no_gs=0 resource_heap_tier=1
```

- `CheckFeatureSupport` census, run 1 (49,273 calls total):

| feature | calls | notes |
|---|---|---|
| `FORMAT_SUPPORT` (3) | 38,430 | 34 distinct formats; top: BC7_UNORM 14,592; R8_UNORM 5,843; BC1_UNORM_SRGB 4,528; BC1_UNORM 2,694; BC3_UNORM 2,144; BC3_UNORM_SRGB 2,143; BC4_UNORM 1,324; R8G8B8A8_UNORM 1,119; R16G16B16A16_FLOAT 602. All returned real driver bits (`applied=0`). |
| `D3D12_OPTIONS2` (18) | 10,510 | ~90-97/s during the ~20 s first screen; i.e. polled about 3x per frame (`ROOT_SIGNATURE` and other decoded fields are not in the log for this feature; passthrough). |
| `ROOT_SIGNATURE` (12) | 240 | Root-signature (de)serialization checks; neither other title queried this feature. |
| `MULTISAMPLE_QUALITY_LEVELS` (4) | 88 | passthrough |
| `FEATURE_LEVELS` (2) | 3 | `max_before=11_0 max_after=11_0 applied=0` |
| `D3D12_OPTIONS` (0) | 2 | values above |

Valhalla did **not** query `ARCHITECTURE`, `ARCHITECTURE1`, `SHADER_MODEL`,
`D3D12_OPTIONS1/3/4/5/6/7`, `EXISTING_HEAPS`, or any newer option struct in the
captured window.

## a) Extended UAV format support - requested in shaders and rejected

Valhalla is a second real title blocked by the same `SFI0` `0x800`
`TypedUavLoadAdditionalFormats` gate that R&C hit (debug message 622):

| Run | Shader with `typed_uav_additional_sfi0=1` | Result |
|---|---|---|
| Run 1 | 133 distinct compute shaders, all `CreateComputePipelineState` | **133 / 133 `E_INVALIDARG` (`0x80070057`)** |
| Run 2b | 134 attempts / 133 distinct (one retried), same hash set as run 1 (overlap 133/133) | **134 / 134 `E_INVALIDARG`** |
| Run 3 | 133 distinct, same hashes | **133 / 133 `E_INVALIDARG`** |

Cross-tab of every `[pso_trace] shader` against its create call:

| Run | `tua=0` result | `tua=1` result |
|---|---|---|
| Run 1 | 4,026 graphics `S_OK` + 1,293 compute `S_OK` | 133 compute `E_INVALIDARG`, **0 `S_OK`** |
| Run 2b | 176 graphics `S_OK` + 34 compute `S_OK` | 134 compute `E_INVALIDARG`, **0 `S_OK`** |

Details:

- All 133 blobs are compute (`stage=CS`), `container=DXBC` (`dxil=0`), 1,240 to
  65,460 bytes, `sfi0=1 sfi0_flags=0x00000800`. No graphics shader carries the
  bit; no `tua=1` shader ever produces a PSO.
- The 133-hash set is identical in run 1 and run 2b, i.e. it is the engine's
  normal startup compute warmup, not a one-off probe. Run 1 attempted them in
  two bursts (`00:08:57.813`+, `00:09:35.373`+); runs 2b/3 attempted them as
  calls 1-133 immediately after device creation (`00:38:35.725`+ /
  `00:46:51.868`+).
- The engine does not retry them (each once; one hash twice in run 2b) and does
  not abort: valid non-TUA compute and graphics PSOs keep being created and the
  game reaches menu and intro. Whether it skips those passes or substitutes a
  fallback is **not observable** in these logs.
- Separately, of the 38,430 `FORMAT_SUPPORT` calls, 10,224 returned the
  `D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW` bit and 668 returned
  `D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD`; these are ordinary format checks and
  were passed through unchanged (no per-format UVA override was configured).

## b) Tiled Resources - Tier 2 not exercised, native Tier 1 used for real

Valhalla requests FL `12_1` (which presupposes the FL 12_0/12_1 mandatory
Tier 2 tiling and 18-format typed-UAV set), but after the proxy hands it a
real `11_0` device that reports `tiled_tier=1` it never does anything
Tier-2-only. Instead it uses tiled resources heavily and correctly
within Tier 1:

- **Probe before the caps query:** two `CreateReservedResource` calls for a
  1x1 `R8G8B8A8_UNORM`, `flags=0x4` (ALLOW_UNORDERED_ACCESS), `layout=2`
  resource, never mapped (same address, `seq=1,2` at `00:08:37.536-.537`),
  ~13 ms before the `D3D12_OPTIONS` query at `00:08:37.550`.
- **Totals over `00:08:37.536`-`00:10:03.333`** (tiled-trace `seq` up to 3882):

| Call | Count | Detail |
|---|---|---|
| `CreateReservedResource` | 379 | 366 texture calls + 13 buffer calls (372 distinct addresses; some reused) |
| `UpdateTileMappings` | 567 | 3,204 `NONE` tiles mapped (2,356 across 553 calls for textures, 848 across 14 calls for buffers) |
| `UpdateTileMappings` flags | - | **0 NULL tiles, 0 NULL ranges, 0 SKIP, 0 REUSE**, 0 multi-range calls; 0 calls with a null heap |
| `CopyTileMappings` / `CopyTiles` | **0** | both hooks are installed and log unconditionally when `TiledTrace=1`, so zero lines means zero calls |
| `GetResourceTiling` | 6,649 lines | 553 header calls + 6,096 per-tiling lines |
| `CreateHeap` / `CreatePlacedResource` | 56 / 2,208 | placed resources are the non-tiled engine heap allocations |

- 366 distinct resource addresses receive mappings, every one with > 0 tiles.
  Of the 379 create calls (372 distinct addresses, some addresses reused after
  release), 6 distinct resources are never mapped: the 1x1 probe and 5 late
  UAV-flagged sparse buffers.
- **Texture create calls (366, incl. 2 probes):** 1024-4096 px wide, 7-11 mips,
  `layout=2` (64 KB swizzle), `flags=0x0`: BC1_UNORM_SRGB 99, BC7_UNORM 148,
  BC1_UNORM 46, BC3_UNORM 32, BC3_UNORM_SRGB 21, BC7_UNORM_SRGB 7, A8_UNORM 5,
  BC4_UNORM 4, BC5_UNORM 1, B8G8R8A8_UNORM 1 (plus the two 1x1 R8G8B8A8
  probes). Release rollups at `00:09:45.692-.700` show the shape: six
  1024x1024, 11-mip BC1/BC7 textures with 11 or 22 total tiles, 1-2
  `mapped_tiles`, `packed_tiles=1`, `never_mapped_tiles` 10 or 20, standard
  tile shape 512x256x1 or 256x256x1. This is virtual-texture-style streaming
  with only the packed-tail (plus an occasional low) mip resident.
- **Buffer create calls (13):** `dim=1`, `fmt=0`, `layout=1`; 8 with `flags=0x4`
  (UAV sparse buffers, up to 125,829,120 bytes) and 5 with `flags=0x0` (up to
  1,610,612,736 bytes). 8 of them are mapped (5 non-UAV + 3 UAV, seq 56-91)
  and take the 848 mapped buffer tiles; the 5 late UAV-flagged buffers
  (seq 292-297) are created but never mapped before the freeze.
- **Timing:** two phases - `00:08:37`-`00:09:00` (263 creates, 254 mappings)
  and `00:09:40`-`00:10:03` (116 creates, 313 mappings). The activity continues
  up to the run-1 freeze, on the same queue `0x18BF2609690` created at
  `00:08:37.548`; a copy queue (type 3) is created with the second device at
  `00:09:41.960`.

## c) Comparison with R&C and DeathLoop

| Feature / behaviour | Valhalla (run 1, K6000) | R&C (K6000) | DeathLoop K6000 (tier-2 label) | DeathLoop Intel (native) |
|---|---|---|---|---|
| `D3D12CreateDevice` requested | **12_1** -> 11_0 | 11_0 | 12_0 (x10) | 12_0 (x10) |
| `D3D12_OPTIONS` returned | `tua=0, tier=1` | `tua=0, tier=1` | `tua=0, tier=2` (label) | `tua=1, tier=3` |
| `FEATURE_LEVELS` | 3 | 1 | 4 | 2 |
| `FORMAT_SUPPORT` | 38,430 | 243,597 | 63,197 | 146,307 |
| `MULTISAMPLE_QUALITY_LEVELS` | 88 | 36 | 21 | 38 |
| `ROOT_SIGNATURE` | **240** | 0 | 0 | 0 |
| `D3D12_OPTIONS2` | 10,510 | 104,299 | 23,004 | 52,798 |
| `ARCHITECTURE` / `SHADER_MODEL` / `OPTIONS1` | 0 | 2 / 9 / 4 | 1 / 0 / 0 | 1 / 0 / 0 |
| `OPTIONS3` / `OPTIONS4` / `OPTIONS5` | 0 / 0 / 0 | 1 / 3 / 1 | 1 / 0 / 1 | 1 / 0 / 1 |
| `OPTIONS6` / `OPTIONS7` / `EXISTING_HEAPS` | 0 / 0 / 0 | 0 / 1 / 0 | 1 / 0 / 1 | 1 / 0 / 1 |
| Other | - | feature 46 (unknown) x2 | - | - |
| `CreateReservedResource` | **379** | **0** | 227 startup, 1,813 at 2nd load | 4,079 |
| `UpdateTileMappings` | **567** (3,204 NONE tiles, 0 NULL) | 0 | 1,813 at startup/2nd load | 6,015 (incl. 728 NULL-only calls) |

(DeathLoop's native-Tier-1 control run created no reserved resources and hung
before reaching gameplay; the tiered workload only appeared with the Tier-2
label hoist or on Intel's native Tier 3 - see
`tests\stage0_tiled_trace_findings.md`.)

**New relative to R&C and DeathLoop**

- **FL 12_1 requested** at device creation (R&C asked for 11_0, DeathLoop for
  12_0); the proxy's auto mode resolves it to a real 11_0 device.
- **Real Tiled Resources Tier 1 usage on the K6000 under native caps.**
  Valhalla is the first observed title that actually creates and maps reserved
  resources while running on the unmodified Tier-1 K6000: 364 non-probe texture
  creates (BC1/3/4/5/7, A8, BGRA) plus 2 probes and 13 sparse-buffer creates
  (8 mapped), 3,204 mapped tiles, and every mapping Tier-1-safe. R&C does not tile at all; DeathLoop only tiled
  under the label-only Tier-2 hoist (TDR at second loading) or on Intel Tier 3,
  and hung on native Tier 1 without creating reserved resources.
- **Sparse buffers** (UAV-flagged and plain) alongside virtual textures;
  DeathLoop's K6000 trace was BC textures only.
- `CheckFeatureSupport(ROOT_SIGNATURE)` (240 calls) - neither other title asks
  this feature.

**Shared with one or both**

- `D3D12_OPTIONS2` polling at about 3x per frame (both other titles do this,
  R&C 104,299 calls, DeathLoop 23,004/52,798).
- Typed-UAV-additional compute PSO rejection (R&C's dominant failure family:
  27 compute shapes, 649 failed calls, debug id 622). Valhalla is a smaller but
  cleaner instance: 133 distinct compute shaders, all rejected, no graphics
  shaders, no retry storm.
- Low `D3D12_OPTIONS` `tiled_tier` on K6000 (1) and `typed_uav_additional=0`.

**Not observed in Valhalla's captured window** (absence of evidence only):
no `D3D12_OPTIONS`-family checks beyond 2, no OPTIONS5/6/7/12/13 or feature ids
> 18 (no ray-tracing, VRS, sampler-feedback, mesh-shader or enhanced-barrier
capability queries); all 9,028 shader blobs in run 1 are DXBC (`dxil=0`); PSO
stages are only VS/PS/CS/DS/HS (no GS/AS/MS).

## Interpretation: adaptivity and the overlay question

What Valhalla adds is a **third adaptivity class**: it requests FL 12_1 but,
when given a device that honestly reports FL 11_0 (`typed_uav_additional=0`,
`tiled_tier=1`), it neither aborts nor does anything Tier-2-only. It reads
caps before choosing (`D3D12_OPTIONS` at startup, `OPTIONS2` per frame, ~38k
format checks), tiles only in ways Tier 1 allows, and carries on after all 133
typed-UAV compute PSOs are refused, reaching menu and intro with ~5,300 valid
PSOs. "Requests 12_1" therefore does not imply "hard-requires 12_1 features".

Three limits on that claim:

1. **Honest downgrade, not a capability hoist.** The proxy's `FeatureLevel=auto`
   produced a *real* 11_0 device (all `CheckFeatureSupport` results returned
   unmodified, `applied=0`); no label-only override was active. Valhalla's
   Tier-1-safe tiling is evidence it acted on the returned `tiled_tier=1`.
   The probe / DeathLoop evidence says hoisting fake caps is unsafe (Tier-2
   label -> TDR/hang; SFI0 strip -> PSO accepted, wrong data), and Valhalla
   gives no reason to think a hoist would help it.
2. **"Adapted" means did not abort and stayed Tier-1-safe, not proven-correct
   output.** The 133 typed-UAV compute passes were rejected; whether the engine
   skipped them, degraded them, or substituted something is unknown (no
   debug-layer or pixel verification). R&C's mirror lesson applies:
   rejected-then-continued does not prove content is complete or correct.
3. **One title, startup -> intro, and it crashes anyway.** On the full baseline
   (zero tracing hooks) Valhalla still crashes at the post-intro PSO burst on
   this K6000 (run 4, `00:59:17`), and with tracing it hard-froze the machine.
   Valhalla is evidence for the caps-negotiation path, not a working
   overlay-only title on K6000.

Practical upshot: a title that requests 12_1 can still live with an honest
11_0 device, so "requested feature level" is a poor filter for candidates.
The three titles now show different adaptivity classes - Valhalla branches and
degrades (with unverified completeness), R&C does not (623-call retry storm,
missing foliage), DeathLoop hangs on native Tier 1. A cheap pre-screen for any
next candidate (e.g. Elden Ring) is a short `CapsTrace=1` run: does it query
`D3D12_OPTIONS`/`OPTIONS2`, and how does it react to PSO rejection.

## Evidence pointers

- Run 1 log: `build\valhalla_smoke_k6000_run1_evidence\valhalla_smoke_k6000.log`
  (caps lines at `00:08:37.550`; first typed-UAV rejection `00:08:57.813`;
  tiled calls `00:08:37.536`-`00:10:03.333`; release rollups `00:09:45.692-.700`).
- Run 2b log:
  `build\valhalla_smoke_k6000_run2_psoonly_evidence\after_intro_crash.log`.
- Run 3 log:
  `build\valhalla_smoke_k6000_after_low_evidence\valhalla_smoke_k6000_after_low.log`.
- Run 4 baseline:
  `build\valhalla_smoke_k6000_baseline_evidence\baseline_after_low_final.log`.
- Stability notes: `build\valhalla_smoke_k6000_run1_evidence\run1_freeze_notes.txt`,
  `build\valhalla_smoke_k6000_run2_psoonly_evidence\run2_after_intro_crash_notes.txt`,
  `build\valhalla_smoke_k6000_after_low_evidence\run3_freeze_notes.txt`,
  `build\valhalla_smoke_k6000_baseline_evidence\run4_baseline_notes.txt`.
- Comparisons: `build\rnc_transparent_trace\d3d12_proxy.log`,
  `build\stage0_deathloop_second_loading_loaded.log`,
  `build\stage0_intel_gameplay.log`, `tests\stage0_tiled_trace_findings.md`.
- Prior titles summary: `tests\aaa_investigation_recap.md`.
