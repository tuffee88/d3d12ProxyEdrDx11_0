# AAA investigation recap: FL 12_0 mandate vs Kepler R475.14 FL 11_0

Scope: the mandatory D3D12 feature-level 12_0 feature set, measured against
the FL 11_0 baseline plus optional surface of NVIDIA Kepler (Quadro K6000,
GK110, driver R475.14 / UMD 30.0.14.7514). The three live data points are
DeathLoop (Void Engine), Ratchet & Clank: Rift Apart (R&C, Insomniac) and
Assassin's Creed Valhalla. This is a summary only; source evidence stays in the
linked findings documents and gitignored `build\` evidence folders.

The short version: on the mandatory 12_0 delta the Kepler stack has two
high-impact gaps (18-format typed UAV loads, Tiled Resources Tier 2) plus two
rows no observed title uses yet (UAV-only forced sample count 16, TIR). Real
titles match the probe model at the mechanism level, and they split into three
adaptivity classes: caps-branching degradation (Valhalla), no adaptation /
retry expectations (R&C), and hard Tier-2 dependency (DeathLoop).

## Scope and conventions

- **Target:** mandatory FL 12_0 rows vs the Kepler FL 11_0 baseline and the
  optional capabilities the Kepler R475.14 stack actually exposes.
- **Not primary targets:** features that only became mandatory at FL 12_1 or
  later, and optional 12_0 rows. See "Out of scope" at the end.
- **Requested FL is not the sorting criterion.** A title that asks for 12_1
  can still exercise only 11_0-baseline + 11_0-optional features.
- **Evidence ladder** used throughout: requested FL -> created/reported FL ->
  caps queried -> API attempted -> PSO accepted -> behaves correctly ->
  content complete. "Continues" is not "accepted", and "accepted" is not
  "correct".

Evidence levels for the three titles: R&C and Valhalla reach "PSO accepted /
continues" (not correctness; R&C's live structured-UAV trial was verified
visually only by foliage appearing, not pixel-exact). DeathLoop reaches
device-removal/hang on K6000 and API-usage evidence on Intel Tier 3. Synthetic
probes plus Intel replay are the only sources at "behaves correctly".

## Starting point: Kepler R475.14 FL 11_0

| Category | Rows | Quadro K6000 (R475.14, Agility 1.608.2) |
|---|---|---|
| FL 11_0 mandatory baseline | SM 6.0 / 5.1, Resource Binding Tier 1, typed UAV loads for the 3 baseline formats (`R32_FLOAT/UINT/SINT`) | present; card reports SM 6.5 and RBT 2 |
| 11_0 optional, **present** on Kepler | SM 6.5 (wave ops/int64), Resource Binding Tier 2 (64 UAV slots; 65 and unbounded rejected as Tier 2 requires), Tiled Resources Tier 1, typed stores, double precision, output-merger logic | working; this is the surface the POCs build on |
| 11_0 optional, **absent** on Kepler and mandatory at 12_0 | `TypedUAVLoadAdditionalFormats` (15-format set; 18 total with the 3 baseline formats), Tiled Resources Tier 2 (incl. Min/Max filters, non-packed mips, NULL/clamp/status), max UAV-only forced sample count 16, TIR | the actual FL 12_0 delta |
| 12_0 mandatory already met | Resource Binding Tier 2, Shader Model 6.0 | no lowering or POC needed |
| 12_0 optional, 12_1+ mandatory, or other optional axes | ROVs, Conservative Rasterization Tier 1 only become mandatory at 12_1; `MinPrecisionSupport`, `StandardSwizzle64KBSupported`, heap tier, cross-node/adapter | not primary targets (see "Out of scope") |

Full `D3D12_OPTIONS` result on the K6000:

```
typed_uav_additional=0 tiled_tier=1 min_precision=0 double_precision=1
output_merger_logic=1 resource_binding_tier=2 ps_stencil_ref=0 rovs=0
conservative_tier=0 max_gpu_va_bits=40 standard_swizzle_64k=0
cross_node_sharing_tier=0 cross_adapter_row_major=0
vp_rt_array_index_no_gs=0 resource_heap_tier=1
```

Positive control: Intel UHD 630 (FL 12_1, Tiled Tier 3, `tua=1`, min
precision 2) passes the rows that fail on the K6000.

## The FL 12_0 mandatory delta

| FL 12_0 mandatory row | FL 11_0 rule | K6000 R475.14 probe status | Live-title evidence |
|---|---|---|---|
| Typed UAV loads for 18 formats (3 baseline + 15-format all-or-nothing set) | 3 baseline formats; additional formats optional | `tua=0`. 9 multi-component set formats reject (debug id 622, SFI0 `0x800`); 6 scalar set formats are accepted and return wrong data (no SFI0); 3 optional scalar formats (`R16_UNORM`, `R16_SNORM`, `R8_SNORM`) are also accepted-wrong; remaining buffer-capable optional formats reject or skip | R&C: 27 compute shapes / 649 `E_INVALIDARG`; Valhalla: 133 compute shaders / 133 `E_INVALIDARG`; no `SFI0=0x800` shader ever accepted |
| Tiled Resources Tier 2 | optional (Kepler ships Tier 1, which is functional) | `tier=1`. Tier 1 baseline `OK_CORRECT`; every Tier 2 delta tested fails: non-packed mips stay packed, NULL read TDRs (`0x887A0006`), clamp/status PSOs reject (ids 93/322), Min/Max silently return linear, array status PSO rejected | DeathLoop depends on Tier-2 paths (TDR under label, hang on native Tier 1); Valhalla tiles Tier-1-only for real; R&C creates no reserved resources |
| Max UAV-only forced sample count 16 | max 8 at 11_0 (already 16 at 11_1) | max remains 8; `ForcedSampleCount=16` rejected at PSO creation (`E_INVALIDARG`, debug id 401) | none observed |
| Target-independent rasterization (TIR) | not active at 11_0 (mandatory from 11_1, incl. 12_0) | PSOs accepted but full coverage stays `0x1` and the sub-pixel strip stays `0x0`; FSC 16 still rejected | none observed |
| Min/Max filters | no at 11_0 (optional 11_1) | accepted, silently return the linear value (covered by `tiled_t2_minmax`) | none observed |

What is *not* a 12_0 red on this card: Resource Binding Tier 2 (64 UAV slots,
higher tiers optional) and Shader Model 6.0 (card reports 6.5 under Agility).
ROVs and Conservative Rasterization are optional at 12_0; they only become
mandatory at 12_1. MinPrecision is an optimisation flag (promotion to fp32 is
legal and works), not a 12_0 requirement.

## Theoretical model and probe / POC evidence

### Typed UAV loads (18 mandatory formats)

- **The gate is the SFI0 `0x800` metadata bit**, checked after the DXBC
  container checksum. Stripping/rehashing gets PSO creation accepted on the
  K6000 with zero debug messages, but execution falls back to a degraded
  raw-dword path (wrong data). Raw opcodes against a typed `R32G32_UINT` view
  are also silently wrong (K6000 uses `NumElements` as a byte bound, so only a
  prefix is visible). So **no shader-only or view-only route works**.
  Source: `caps_probe_sfi0_findings.md`, typed-UAV raw-lowering matrix.
- **Hoist POC**: lowering a shader to raw `R32_UINT` views over the same byte
  span *and* generating shader-side unpack/decode recovers exact FL 12_0
  semantics for all 18 mandatory formats (the 3 baseline `R32_*` formats, the
  six 32-bit vector formats in the 15-set and the 12 sub-32-bit formats; the
  harness also covers the optional `R32G32_*` trio), on compute typed buffers,
  loads only. All patched PSOs are accepted with zero debug messages; output
  matches Intel bit-for-bit (`caps_probe_hoist_fl12_findings.md`,
  `caps_probe_hoist_findings.md`).
- The triangle demo confirms the same in a canonical VS graphics pipeline
  (mode 3: hoisted scalar R32 patch is correct on K6000 and Intel; mode 2:
  SFI0 strip+rehash corrupts output). Source: `triangle_demo_findings.md`.
- **Structured-pair POC**: for the captured `uint2` buffer shader, changing
  *both* the view (`R32G32_UINT` -> `UNKNOWN` stride 8) and the shader
  (typed -> structured) works on K6000, bit-exact against Intel; either side
  alone is silently wrong (`pso_trace_findings.md`, structured-UAV section).
- **Runtime-version caveat:** the same shape on the same K6000 is rejected
  (`E_INVALIDARG`, debug id 622) under the game's Agility 1.608.2
  `D3D12Core.dll`, but returns `S_OK` on the inbox OS runtime. K6000 rejection
  is therefore jointly "driver + user-mode D3D12 core version"; pin the
  runtime and adapter for every measurement. Inbox acceptance is not
  correctness (same degraded path expected, not verified).
- **Silent-wrong scalar formats:** the six scalar sub-32-bit set formats (and
  three optional scalar formats) carry no SFI0, are accepted, and return wrong
  data. A title that branches only on PSO failure cannot detect these.
  Observed live failures so far are all SFI0 `0x800` rejects; whether any
  shipping title silently hits the scalar formats is unmeasured.
- **Not a FL feature:** R&C's 3 graphics shapes (4 calls) fail on both K6000
  and Intel with debug ids 660/662/664 - an inherent DS->PS signature mismatch.
  Exclude this from the 12_0 audit.

### Tiled Resources: Tier 1 present, Tier 2 absent

- **Tier 1 is a complete, working path on the K6000**, not just "degraded
  Tier 2". `tiled_t1_baseline` passes (2D, arrays, three formats); Tier 1 is
  optional at 11_0 and present on Kepler, so it belongs to the working
  surface, while Tier 2 is the promoted-to-mandatory gap.
- **Tier 2 is truly absent on K6000**: NULL tile reads TDR (`0x887A0006`),
  clamp/status PSOs are rejected (ids 93/322; array status 232), non-packed
  mips stay packed, and Min/Max samplers silently return linear. The E2
  overlay fixture reporting `TiledResourcesTier=2` and FL 12_0 changes none of
  this (7 PASS, 8 `CONTRADICTS_REPORT`, 2 TDR). Label-only Tier 2 is unsafe
  without emulation/lowering or proof the title never touches those paths.
  Sources: `caps_probe_tiled_findings.md`, `caps_probe_e2_findings.md`.
- **Tier-1-safe checklist** for trace logs: zero NULL tiles / NULL ranges /
  SKIP / REUSE, packed mips, no clamp/status/MinMax use. Zero
  `CopyTileMappings`/`CopyTiles` is *not* a discriminator - none of the titles
  used them.
- Step-3 dummy-map experiment is documented as aborted
  (`stage3_tiled_dummy_map_poc_retrospective.md`): mapping high-res unused
  tiles to a shared zero-filled dummy avoids the targeted never-mapped/NULL
  TDR data path, but does not prove title-level playability.

### Forced sample count 16 and TIR

The two implicit FL 12_0 mandatory raster rows E1 did not probe individually
are covered by `caps_probe_fl12_raster_findings.md`: on the stock K6000,
UAV-only max forced sample count is 8 and TIR behaves as FL 11_0 requires
(not active); under the `fl12_typed_set` label claiming FL 12_0, FSC 16 is
still rejected (id 401) and FSC 4/8 TIR PSOs render single-sample (FSC 16
rejected). Intel passes both. There is no lowering POC for either row, and no
observed live title uses or queries for them in the captured windows.

## What the live titles do

| | R&C (K6000) | DeathLoop (K6000) | Valhalla (K6000) |
|---|---|---|---|
| `D3D12CreateDevice` requested -> created | 11_0 -> 11_0 | 12_0 -> 11_0 (proxy; label 12_0 in overlay runs) | **12_1 -> 11_0** (first device); second device 11_0 -> 11_0 |
| `D3D12_OPTIONS` returned | `tua=0, tier=1` | `tua=0, tier=2` label only / stock tier 1 | `tua=0, tier=1` |
| Caps queries in window | broad: `ARCHITECTURE`, `ARCHITECTURE1`, `SHADER_MODEL`, `OPTIONS1/3/4/5/7`, `OPTIONS2` x104,299, feature 46 x2 | `ARCHITECTURE`, `OPTIONS3/5/6`, `EXISTING_HEAPS`, `OPTIONS2` x23,004 (K6000) | only 6 kinds: `OPTIONS` x2, `FEATURE_LEVELS` x3, `FORMAT_SUPPORT` x38,430, `MULTISAMPLE` x88, `ROOT_SIGNATURE` x240, `OPTIONS2` x10,510 |
| Reserved resources / mappings | **0 / 0** (heaps + placed resources only) | 227 startup + 1,813 at second loading under tier-2 label; native Tier 1: 0 before hang; Intel T3: 4,079 / 6,015 | **379 create calls** (366 texture incl. 2 probes + 13 buffers), 567 `UpdateTileMappings`, 3,204 NONE tiles |
| Typed-UAV SFI0 `0x800` | 27 unique compute shapes, 649 calls fail; dominant shape 623 calls / 622 retries | not traced in window | **133 unique CS**, 133 `E_INVALIDARG`; no retry storm |
| Outcome | continues, missing foliage; full override A/B visual unchanged, no TDR; DS/PS shapes fail on K6000 + Intel | T2 label TDR ~42 s; native T1 hang; Intel T3 reaches gameplay | warning -> menu -> intro; post-intro crash even on zero-trace baseline |

### R&C (typed-UAV and tiled control)

- Baseline: 14,938 graphics calls (4 fail, 3 shapes) and 957 compute calls
  (649 fail, 27 shapes), zero device removal.
- All 27 compute shapes are genuine non-baseline typed-UAV users (168 loads,
  77 stores) and fail with debug id 622 / SFI0 `0x800`. The dominant shape 8
  (`uint2` bitonic sort) accounts for 623 calls / 622 retries; `uint2` covers
  628 of the 649 calls.
- The 3 graphics shapes fail identically on K6000 and Intel (DS->PS signature
  mismatch), so they are not part of the 12_0 gap.
- Full-override A/B (`OverrideFeatureLevel=12_0`, `OverrideTypedUavLoad=1`,
  `OverrideTypedUavLoadFormats=set`, `OverrideTiledResourcesTier=2`,
  `OverrideMinPrecision=16bit`): device still real FL 11_0; visuals unchanged;
  no TDR/device removal; compute failure set unchanged (649 calls, same 27
  shapes). The Tier-2 label did no harm because the trace shows **zero
  reserved-resource calls** - the hazardous path was never exercised.
- Offline replay confirms 30/30 shapes fail as expected on K6000 with the game
  Agility 1.608.2 runtime; same shape returns `S_OK` on inbox runtime (see
  runtime caveat above).
- Live `StructuredUavPair=1` trial: all six `uint2` blobs substituted, `S_OK`,
  called once; 32 `R32G32_UINT` buffer descriptors rewritten; failed manifest
  shrank 30 -> 24 shapes; 623-call retry storm vanished; visible foliage
  appeared. Still missing 21 compute shapes (mostly 2D `RWTexture2D` typed
  UAVs: `float4`, `uint4`, `float3`, `float2`, `unorm`) plus the 3 DS/PS
  shapes. Buffer-only lowering does not cover these.

### DeathLoop (tiled-resource test)

- K6000 with `OverrideFeatureLevel=12_0` + `OverrideTiledResourcesTier=2`:
  gets past startup, TDRs at the second loading screen (~42 s, `0x887A0006`).
  Trace: 227 reserved at startup, 1,813 at second loading, all `layout=2`,
  7/11 mips; 1,892 tiles mapped into 3 x 64 MB heaps, every call NONE, no
  NULL/SKIP/REUSE, no `CopyTileMappings`/`CopyTiles`; only packed-tail tiles
  mapped.
- Controls prove the hoist, not tracing, is the trigger: trace off still
  TDRs; removing the Tier-2 override avoids the TDR but the game **hangs on
  native Tier 1** (empty crash folder, WER Application Hang 1002), with only
  4 tiled lines and no reserved resources created.
- Intel UHD 630 native Tier 3 gameplay trace shows the real Tier-2 workload:
  4,079 `CreateReservedResource`, 5,682 `GetResourceTiling`, 6,015
  `UpdateTileMappings`, 910 `CreateHeap`; 4,044 resources mapped. 728
  NULL-only calls unmap 1,169 ranges / 3,925 tiles across 676 resources
  (always `heap=0`); 56 resources are remapped after an unmap wave;
  non-packed multi-tile mip mappings (4/8/16/256 tiles) and multi-region calls
  occur in gameplay; no `CopyTileMappings`/`CopyTiles`; plus 4 format-0
  buffers (the K6000 traces are BC textures only).
- Match: the Intel workload exercises exactly the Tier-2 delta the probe matrix
  says is absent on K6000 (NULL/unmap/remap semantics, non-packed mips,
  multi-region), and K6000 probe evidence (NULL TDR, dummy-tile mitigation
  data path) is consistent with the title's TDR. Per-instance attribution of
  every TDR is still not proven by the trace alone.

### Valhalla (caps-branching degradation; FL 12_1 request)

Full detail: `tests\valhalla_feature_usage_findings.md`.

- First device created `00:08:37.205`: `requested=12_1`; auto probe rejects
  12_1/12_0/11_1, accepts 11_0 (`S_FALSE`), device created FL 11_0 `S_OK`.
  Second device at `00:09:40.338`: `requested=11_0` -> 11_0. Both have caps
  and tiled hooks installed.
- It then reads caps: two `D3D12_OPTIONS` queries see `tua=0, tier=1`. Only
  6 feature kinds are queried in the captured window (no `ARCHITECTURE`,
  `SHADER_MODEL`, `OPTIONS1/3/4/5/6/7`, no feature id > 18). All 49,273
  `CheckFeatureSupport` results are passed through unchanged (`applied=0`).
- Typed-UAV: 133 distinct compute shaders carry SFI0 `0x800`
  (`typed_uav_additional_sfi0=1`, all DXBC `dxil=0`, 1,240-65,460 bytes).
  All 133 `CreateComputePipelineState` calls return `E_INVALIDARG`; the same
  133 hashes appear in run 2b (134 attempts, one duplicate) and run 3. Every
  `S_OK` PSO has `tua=0` (run 1: 4,026 graphics + 1,293 compute; run 2b: 176
  graphics + 34 compute). Zero exceptions. The engine does not retry or
  abort; it continues to menu and intro. Whether those 133 passes are skipped,
  replaced or just lost is not observable in these logs, and their resource
  types (buffer vs `RWTexture2D`, loads vs stores) have not been extracted
  from DXBC yet.
- Tiled: two 1x1 `R8G8B8A8_UNORM` UAV-flagged probes at `00:08:37.536-.537`,
  ~13 ms before the caps query. Then 379 `CreateReservedResource` calls (372
  distinct addresses; 366 texture calls = 364 non-probe texture calls
  (BC1/3/4/5/7, A8, BGRA) + 2 probes; 13 buffer calls), 567
  `UpdateTileMappings` calls mapping 3,204
  NONE tiles (2,356 via 553 texture calls; 848 via 14 buffer calls), zero
  NULL/SKIP/REUSE/NULL-range/multi-range calls, zero
  `CopyTileMappings`/`CopyTiles`, 6,649 `GetResourceTiling` lines (553 header
  + 6,096 sub-lines), 56 `CreateHeap` / 2,208 `CreatePlacedResource`.
- 366 distinct resources receive mappings (all with >0 tiles). 6 distinct
  resources are never mapped: the probe and 5 late UAV sparse buffers
  (`seq=292-297`). Of the 13 buffers (8 UAV-flagged, 5 plain), 8 are mapped
  (3 UAV + 5 plain) and take the 848 tiles; the 5 late UAV buffers are never
  mapped before the freeze. Buffers reserve up to 1,610,612,736 bytes
  (non-UAV) / 125,829,120 bytes (UAV).
- Mapping is virtual-texture-style streaming: layouts `layout=2` (64 KB
  swizzle) / buffers `layout=1`; release rollups at `00:09:45.692-.700` show
  1024x1024, 11-mip BC1/BC7 textures with 11 or 22 total tiles, only 1-2
  mapped, packed-tail mip resident, 10-20 never mapped. Two activity phases
  (`00:08:37`-`00:09:00`: 263 creates / 254 mappings; `00:09:40`-`00:10:03`:
  116 creates / 313 mappings), same queue; a copy queue appears with the
  second device at `00:09:41.960`.
- Outcome: run 1 hard froze at `00:10:03.334` at the first-screen transition.
  Run 3 froze similarly; run 2b reached menu/intro and crashed post-intro;
  baseline run 4 with zero tracing (30-line log) still crashed post-intro at
  `00:59:17`. Valhalla is unstable on this K6000 even without instrumentation
  and is evidence for the caps path, not a working overlay-only title.

## Where the real world and the theory diverge

| Topic | Theory / POC | Real titles |
|---|---|---|
| Capability hoists | label-only, no functional gain, can TDR/hang | DeathLoop TDR/hang confirms; R&C ran with the full override set and no TDR because it never created a reserved resource; Valhalla with honest 11_0 used Tier 1 for real |
| Requested FL | FL 12_0 is the target feature set | R&C asked 11_0, DeathLoop 12_0, Valhalla 12_1; Valhalla exercises only 11_0-baseline + 11_0-optional (Tier 1) features after an honest downgrade. Requested FL does not predict exercised rows |
| Typed UAVs | typed-buffer loads covered (hoist/structured), loads only | R&C's 21 remaining failures are mostly 2D `RWTexture2D` typed UAVs (read+write); no POC covers textures; Valhalla's 133 shaders are buffer-vs-texture-unclassified |
| Typed UAV detection | PSO rejection + silent-wrong scalar formats | Live failures seen so far are all SFI0 `0x800` PSO rejects; no live title observed hitting the no-SFI0 accepted-wrong scalar formats |
| Runtime dependence | K6000 rejects SFI0 `0x800` | Same K6000 shape rejected under Agility 1.608.2 but accepted (`S_OK`) on inbox runtime; runtime version is part of the measurement |
| Graphics pipeline | triangle demo only (typed-load VS, capability gate) | R&C adds a non-capability graphics failure family (DS/PS linkage) failing on K6000 and Intel; not a 12_0 gap |
| Tiled resources | Tier 2 absent on K6000; Tier 1 baseline works | DeathLoop needs Tier-2 semantics and TDRs/hangs; Valhalla uses Tier-1-safe patterns (379 creates, 3,204 NONE tiles) and reaches intro; R&C does not tile |
| Correctness vs acceptance | strip/raw POCs get PSO accepted but corrupt output | Shows why any fix must be validated for output, not just `S_OK`; Valhalla continues after rejecting all 133 typed-UAV PSOs, but output completeness is unverified |
| Structured pair | validated for a synthetic shape-8 equivalent | Live trial worked for six real `uint2` blobs (S_OK, descriptors rewritten, retry storm gone, foliage visible); bit-exact verified only offline; 2D textures remain |
| Capability polling | probes are one-time caps checks | `D3D12_OPTIONS2` is polled ~3x/frame by R&C (104,299) and Valhalla (10,510), 23,004 on DeathLoop; the hook logs the query, not the decoded fields |

## Adaptivity classes and bottom line

Three classes are now visible, and "requested feature level" is a weak
predictor of which one a title is in:

1. **Caps-branching degradation - Valhalla.** Requests 12_1, receives honest
   11_0, reads `D3D12_OPTIONS`, tiles only Tier-1-safely, survives 133
   typed-UAV PSO rejects with no retry storm, reaches menu/intro. Limits: the
   133 rejected passes' completeness is unknown (skipped/fallback/lost), its
   133 shaders are not classified by resource type, and it still crashes
   post-intro on the baseline.
2. **No adaptation / retry expectation - R&C.** Requests 11_0, uses optional
   typed-UAV formats in compute, retries the dominant failed shape 622 times
   (623 calls / 622 retries), ends with missing foliage; full override labels
   change nothing; 3 graphics shapes are an unrelated DS/PS bug.
3. **Hard Tier-2 dependency - DeathLoop.** Requests 12_0. Tier-2 label ->
   TDR at second loading; removing the tier override -> hang on native Tier 1
   before creating reserved resources; Intel Tier 3 trace shows routine NULL
   unmaps/remaps and non-packed multi-tile mappings.

Bottom line for the FL 12_0 target:

- Real-world usage is **consistent** with the probe model at the mechanism
  level: the SFI0 `0x800` typed-UAV gate, the absence of Tier-2 semantics,
  label-only hoists being inert/unsafe, and the need for paired lowering are
  all observed in shipping titles.
- The theoretical and POC work is **necessary but narrower than the titles
  need**: typed 2D texture UAVs (R&C's remaining 21 shapes), typed stores,
  DXIL/SM 6.6+ rewriting, Tier-2 emulation and the FSC 16 / TIR lowering rows
  are not covered by working POCs; only typed-buffer loads and the `uint2`
  structured pair have live evidence.
- **No working overlay-only path exists yet** in the sense of "no shader or
  descriptor rewriting": Valhalla's honest-downgrade path works only because
  the title branches on caps and accepts missing/rejected passes. A title that
  needs the 18-format typed-UAV loads or Tier-2 tiling cannot be satisfied
  by a reporting-only overlay.
- Operational recommendation: for any next candidate (e.g. Elden Ring), start
  with a short caps/PSO trace to place it in the class - does it query
  `D3D12_OPTIONS`/`OPTIONS2`, does it fall back or retry on PSO rejection,
  does it create reserved resources / use Tier-2-only signals - before
  considering any override. Keep overrides opt-in and default off; label-only
  hoists are diagnostic only.

## Out of scope

Features that only became mandatory at FL 12_1 or beyond (ROVs, Conservative
Rasterization Tier 1, and the FL 12_2 Ultimate set: DXR 1.1, VRS, mesh shaders,
sampler feedback) are not primary targets of this investigation and have no
POCs here; they are mentioned only to keep the scope boundary explicit. The
optional 12_0 axes the Kepler stack also lacks or exposes differently
(`MinPrecisionSupport` is 0 and is an optimisation flag, `StandardSwizzle64KBSupported`
is 0, resource heap tier 1, 40-bit GPU VA, no cross-node/adapter sharing) are
recorded as context, not treated as 12_0 gates. None of the three titles
queried feature ids beyond the 12_0-era set in the captured windows
(Valhalla none beyond 18; R&C up to feature 46 / `OPTIONS7`); that is only an
absence in startup/intro windows, not proof they are never queried later.

## Method notes and caveats

- **Timing:** Valhalla's tiled probes (`seq=1,2`) occur ~13 ms before its first
  `D3D12_OPTIONS` query; it creates two devices and a copy queue. Hooks must be
  installed before device creation; do not assume caps are queried before
  resources are created.
- **Logging config:** run 1's ini has `TiledTrace=1`, `PsoTrace=1`,
  `FeatureLevel=auto`, no `CapsTrace`; `[caps_trace]` lines are emitted because
  logging is enabled by `capsTrace || tiledTrace` (`dllAuxCaps.cpp`). The
  "hooks installed" line printing `CapsTrace=0` is therefore not a sign that
  caps were not logged.
- **Pinning:** record adapter LUID/vendor/device, driver/UMD, Agility
  `D3D12Core.dll` version, game build, and ini flags per run. Replay without
  adapter selection picked the default Intel UHD 630 and returned `S_OK` for a
  shape that fails on the K6000; the inbox OS runtime also accepted it.
- **OPTIONS2 polling:** the trace captures the query, not which fields the
  engine reads (`D3D12_OPTIONS2` is logged passthrough). A per-frame poll is
  observed behaviour, not evidence that every field is consumed.
- **Selection bias and scope:** the three titles were investigated because
  they misbehaved on the K6000; all evidence is startup/menu/intro except the
  Intel DeathLoop gameplay trace. Valhalla is unstable on the full baseline,
  R&C's live trial has visual but not pixel verification, and DeathLoop's
  K6000 TDR trace has no explicit NULL call before the TDR (the Tier-2
  dependency comes from controls + Intel workload + synthetic probes).

## References

- `tests\caps_probe_e1_findings.md`
- `tests\caps_probe_e2_findings.md`
- `tests\caps_probe_fl12_raster_findings.md`
- `tests\caps_probe_sfi0_findings.md`
- `tests\caps_probe_hoist_findings.md`
- `tests\caps_probe_hoist_fl12_findings.md`
- `tests\caps_probe_tiled_findings.md`
- `tests\caps_probe_tiled_dummy_poc_findings.md`
- `tests\stage3_tiled_dummy_map_poc_retrospective.md`
- `tests\stage0_tiled_trace_findings.md`
- `tests\triangle_demo_findings.md`
- `tests\pso_trace_findings.md`
- `tests\valhalla_feature_usage_findings.md`
- `build\rnc_transparent_trace\d3d12_proxy.log`
- `build\stage0_deathloop_second_loading_loaded.log`
- `build\stage0_intel_gameplay.log`
- `build\valhalla_smoke_k6000_run1_evidence\valhalla_smoke_k6000.log`
