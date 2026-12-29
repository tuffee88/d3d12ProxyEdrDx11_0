# AAA investigation recap: theory vs live titles (FL 11_0 -> FL 12_0)

Preliminary recap written while Assassin's Creed Valhalla was still installing
(2026-12-28). It compares the probe / POC findings on the K6000 driver stack
with the two AAA titles investigated live so far, DeathLoop and Ratchet &
Clank: Rift Apart. It is a summary only; source evidence stays in the linked
findings documents and gitignored `build\` evidence folders.

Short version: the two live titles matched the theoretical model on every
mechanism we could compare. The divergences are the scope gaps the POCs
already flagged (typed 2D texture UAVs, non-capability graphics failures,
real Tier 2 tiled usage).

## The theoretical model (K6000, Agility 1.608.2)

K6000 baseline: FL 11_0, SM 6.5, Tiled Tier 1,
`TypedUAVLoadAdditionalFormats=0`, MinPrecision 0. Intel UHD 630 used as
positive control (FL 12_1, Tier 3).

- **Capability overrides are reporting-only.** `fl12_label` changes nothing
  functionally. `fl12_typed_set`: 9 of 15 non-baseline formats reject PSO,
  6 scalar sub-32-bit formats are accepted but return raw-dword wrong data;
  among explicit 32-bit formats only scalar `R32_*` executes correctly.
  FL 12_0 raster rows (UAV-only FSC 16, TIR) and Tiled Tier 2 are likewise
  label-only (`caps_probe_e2_findings.md`, `caps_probe_fl12_raster_findings.md`).
- **Typed-UAV gate is the SFI0 `0x800` metadata bit**, checked after the DXBC
  container checksum. Stripping/rehashing gets PSO creation accepted on K6000
  with zero debug messages, but execution falls back to a degraded raw-dword
  path (wrong data). Raw opcodes against a typed `R32G32_UINT` view are also
  silently wrong (K6000 uses `NumElements` as a byte bound, so only a prefix is
  visible). So **no shader-only route works** (`caps_probe_sfi0_findings.md`,
  typed-UAV raw-lowering matrix).
- **Hoist POC**: lowering a shader to raw `R32_UINT` views over the same byte
  span *and* generating shader-side unpack/decode recovers exact FL 12_0
  semantics for all 18 mandatory typed-UAV formats, on compute typed buffers,
  loads only. The triangle demo confirms the same in a canonical VS graphics
  pipeline. This proves the data path but needs a real DXBC/DXIL rewriter plus
  view/descriptor plumbing (`caps_probe_hoist_fl12_findings.md`,
  `triangle_demo_findings.md`).
- **Structured-pair POC**: for the captured `uint2` buffer shader, changing
  *both* the view (`R32G32_UINT` -> `UNKNOWN` stride 8) and the shader
  (typed -> structured) works on K6000, bit-exact against iGPU; either side
  alone is silently wrong (`pso_trace_findings.md`, structured-UAV section).
- **Tiled Tier 2**: T2 features are truly absent on K6000 - NULL tile read
  TDRs (`0x887A0006`), clamp/status PSOs rejected (ids 93/322), non-packed mips
  packed, Min/Max silently linear. Conclusion: label-only is unsafe without
  emulation or proof the game never touches tier-2 paths.

## Real title 1 - DeathLoop (Void Engine), the tiled-resource test

- K6000 with `OverrideFeatureLevel=12_0` + `OverrideTiledResourcesTier=2`
  gets past startup but **TDRs at the second loading screen** (~42 s,
  `0x887A0006`).
- Controls proved the hoist, not tracing, is the trigger: trace off still
  TDRs; removing the tier override avoids the TDR but the game **hangs on
  native Tier 1** instead.
- The native Tier 3 Intel gameplay trace showed the real workload: 728
  NULL-range unmaps across 676 resources (always `heap=0`), remaps after
  unmapping, non-packed multi-tile mip mappings (4/8/16/256 tiles),
  multi-region calls; no `CopyTileMappings`/`CopyTiles`.
- **Match:** this is precisely what the Tiled Tier 2 probe matrix predicted
  (NULL-read TDR, packing violations, remap semantics), and it killed the
  narrow "read-only NULL dummy shim" idea - real use needs broad emulation.
  Source: `stage0_tiled_trace_findings.md`.

## Real title 2 - Ratchet & Clank: Rift Apart, the typed-UAV test

Baseline (full override set active, real device still 11_0): 14,938 graphics
calls (4 fail, 3 shapes) and 957 compute calls (649 fail, 27 shapes); zero
device removal.

- Offline replay + `dxbc_inspect`:
  - All 27 compute shapes are **genuine** non-baseline typed-UAV users
    (168 typed loads, 77 stores), and each K6000 failure is debug message
    622 - the same `TypedUAVLoadAdditionalFormats` gate the probes identified.
    The dominant shape 8 (`uint2` bitonic sort) alone accounts for 623 calls /
    622 retries, and `uint2` covers 628 of the 649 failed calls.
  - All 3 graphics shapes fail on **both** K6000 and Intel with debug ids
    660/662/664: an inherent DS->PS signature mismatch (register-shifted
    TEXCOORDs, `SV_RenderTargetArrayIndex` at the wrong register). Independent
    of the K6000 and of any capability.
- Live proxy trial with opt-in `StructuredUavPair=1`:
  - All six `uint2` blobs substituted, `S_OK`, called once; 32 `R32G32_UINT`
    buffer descriptors rewritten, 0 skipped/null; no device removal or debug
    errors.
  - Failed manifest shrank 30 -> 24 shapes (the six `uint2` shapes gone); the
    623-call retry storm vanished; visible foliage appeared.
  - **Still missing most graphics** because 21 non-`uint2` compute shapes
    remain (mostly 2D `RWTexture2D` typed UAVs: `float4`, `uint4`, `float3`,
    `float2`, `unorm`, across terrain, BC compression, clouds, skin/fuzz,
    voxel cone tracing, etc.) plus the same 3 DS/PS graphics shapes.
- **Match:** the live failures mirror the theory one-for-one - SFI0 `0x800`
  gate for compute, and paired descriptor+shader rewrite is the only approach
  that worked correctly. Source: `pso_trace_findings.md`.

## Where the real world and the theory diverge

| Topic | Theory / POC | Real titles |
|---|---|---|
| Capability hoists | label-only, no functional gain, can TDR/hang | DeathLoop TDR/hang confirms; R&C ran with the label with no TDR (it did not exercise the hazardous tier-2 paths) |
| Typed UAVs | buffer typed UAVs covered (hoist/structured), loads-focused | R&C's remaining 21 failures are **2D texture** typed UAVs (read+write), which no POC covers - the hoist POC explicitly excluded textures |
| Graphics pipeline | triangle demo only (typed-load VS, capability gate) | R&C adds a non-capability graphics failure family (DS/PS linkage) that no caps probe could predict; it is a game shader issue, not a K6000 issue |
| Correctness vs acceptance | strip/raw POCs get PSO accepted but corrupt output | Shows why any fix must be validated for output, not just `S_OK` |
| Structured pair | validated for a synthetic shape-8 equivalent | Live POC worked for all six real `uint2` blobs, bit-exact semantics expected from offline replay |

## Bottom line

- Real-world usage is **consistent** with the theoretical findings at the
  mechanism level: the typed-UAV gate, the uselessness / danger of label-only
  overrides, and the need for paired lowering are all observed in a shipping
  game.
- The theoretical work was **necessary but narrower than what the titles
  need**: only typed *buffer* UAV compute (plus one graphics triangle) was
  exercised, whereas R&C is blocked mainly by typed *2D texture* UAVs and an
  unrelated DS/PS linkage bug, and DeathLoop by broad tier-2 tiled usage.
- AC Valhalla is the third data point, now analyzed in
  `tests\valhalla_feature_usage_findings.md`: it requests FL 12_1 but, given an
  honest 11_0 device, uses Tier-1-safe tiled resources for real (379
  `CreateReservedResource` calls, zero Tier-2-only mappings) while all 133 typed-UAV-additional
  compute PSOs are rejected with `E_INVALIDARG` - the R&C gate again, but here
  the engine carries on. So the typed-UAV gate generalizes, and a third
  adaptivity class appears: caps-branching degradation rather than abort/hang.
  (Scope: startup -> intro only; Valhalla still crashes on this K6000 even on
  the full baseline.)

## References

- `tests\caps_probe_e2_findings.md`
- `tests\caps_probe_fl12_raster_findings.md`
- `tests\caps_probe_sfi0_findings.md`
- `tests\caps_probe_hoist_fl12_findings.md`
- `tests\caps_probe_tiled_findings.md`
- `tests\stage0_tiled_trace_findings.md`
- `tests\triangle_demo_findings.md`
- `tests\pso_trace_findings.md`
- `tests\valhalla_feature_usage_findings.md`
