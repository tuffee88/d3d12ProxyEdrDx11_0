# caps_probe — E1 results and findings

Run date: 2026-12-27. Host: Windows 10 19045, NVIDIA Quadro K6000 (GK110, driver R475.14)
plus Intel UHD Graphics 630 (12_1 positive control). Raw durable output lives in the
gitignored `build/caps_results/` (ledger, per-case files, `caps_baseline.txt`); this file is
the in-repo analysis so a fresh session can pick up E2 without the build tree.

Reproduce:

```bat
tests\run_caps_probe.bat --results build\caps_results
tests\run_caps_probe.bat --results build\caps_results --all-formats
tests\run_caps_probe.bat --results <tmp> --adapter Intel --all-formats
```

## K6000 run summary

All 108 scheduled runs completed: **82 PASS, 18 CONTRADICTS_REPORT, 8 SKIP**, 0 TDR,
0 CRASHED, 0 HARNESS_ERROR. Every execution case produced the same classification with
`--debug off` and `--debug on`. Debug layer is available on this host
(`debug_available` = `DEBUG_AVAILABLE`); debug-on PSO rejections record the expected
debug-layer error message in the case file, no other errors/warnings.

Baseline (`caps_baseline.txt`):

- Adapter: NVIDIA Quadro K6000, vendor/device `0x10DE`/`0x103A`, UMD `30.0.14.7514`,
  LUID `0x00000000000135C1`.
- Max feature level `11_0`; HighestShaderModel `6.5`.
- WaveOps 1 (lanes 32..32), Int64ShaderOps 1, ExpandedComputeResourceStates 1,
  DoublePrecisionFloatShaderOps 1.
- ResourceBindingTier `2`, ResourceHeapTier `1`, TiledResourcesTier `1`.
- TypedUAVLoadAdditionalFormats `0`; MinPrecisionSupport `0`; Native16BitShaderOps `0`;
  RenderPassesTier `0`; no ROV/conservative raster/barycentrics/RT.

Controls and feature tests (all PASS, debug off = debug on):

| Case | Classification |
|---|---|
| `level_above_max_rejected` | `OK_CORRECT` (11_1 rejected, 11_0 accepted) |
| `sm60_wave_pso` | `OK_CORRECT` (PSO accepted) |
| `sm60_wave_dispatch` | `OK_CORRECT` (wave sum/readback correct) |
| `sm60_int64_dispatch` | `OK_CORRECT` |
| `minprec_min16_shader` | `OK_CORRECT` (fp32 promotion) |
| `typed_store` R32_FLOAT | `OK_CORRECT` |
| `typed_load` R32_FLOAT (baseline) | `OK_CORRECT` |
| `requires_flag_check` | `OK_CORRECT` (multi-component blobs carry 0x800; scalar blobs clear) |
| `uav_slots` 8 / 9 / 64 | `OK_CORRECT` |
| `uav_slots` 65 | `REJECT_SIG` (expected: Tier 2 limit 64) |
| `unbounded_uav_range` | `REJECT_SIG` (expected: Tier 2) |
| `tiled_tier_check` | `OBSERVED` (Tier 1) |

## Typed UAV load matrix on K6000

`TypedUAVLoadAdditionalFormats` is reported `0`, so non-baseline formats are judged in
observe mode (reject = PASS, correct = conservative finding = PASS, wrong = contradiction).

- **Set formats (15):**
  - Multi-component formats — R32G32B32A32\_{FLOAT,UINT,SINT}, R16G16B16A16\_{FLOAT,UINT,SINT},
    R8G8B8A8\_{UNORM,UINT,SINT} (9 formats): `REJECT_PSO` (0x80070057). Matches the report.
  - Scalar sub-32-bit formats — R16\_{FLOAT,UINT,SINT}, R8\_{UNORM,UINT,SINT} (6 formats):
    PSO creation **succeeds**, dispatch completes, but readback is wrong. The values match
    the driver reading 4-byte words at the element index instead of applying the view
    format (e.g. R16_UINT element 0 = 0x00040001 = elem0|elem1<<16; R8_UINT element 0 =
    0x0A070401 = four raw bytes). These 6 formats × debug off/on = 12 contradictions.
- **Optional formats (25, `--all-formats`):**
  - 4 lack `FORMAT_SUPPORT1_BUFFER`: A8_UNORM, B5G6R5_UNORM, B5G5R5A1_UNORM,
    B4G4R4A4_UNORM → `SKIPPED_BUFFER_UNSUPPORTED`.
  - 18 buffer-capable formats: `REJECT_PSO` (expected).
  - R16_UNORM, R16_SNORM, R8_SNORM (3 formats × debug off/on = 6 contradictions): PSO
    accepted, wrong results, same raw-word behaviour as above.

The card therefore does not merely under-report typed loads: any shader that typed-loads a
sub-32-bit scalar format can be accepted and then silently corrupt data.

## Intel UHD 630 positive control

All 16 formats whose caps say "typed load supported" (baseline R32_FLOAT + the 15 set
formats) return `OK_CORRECT`; the six unsupported-with-wrong-data K6000 formats all pass
correctly on Intel. This validates the shader blobs, the CPU encoder and the comparisons.

Optional formats on Intel: `support2` bit 0x40 is clear for all of them, yet
R16G16_FLOAT, R16G16_UINT, R16G16_SINT, R32G32_FLOAT, R32G32_UINT, R32G32_SINT,
R8G8_UINT and R8G8_SINT return correct data (conservative-cap findings). The remaining 13
buffer-capable optional formats are accepted-but-wrong (anomaly class), and the same four
packed/alpha formats are skipped for lacking buffer support.

## Implications for E2

- **11_0 → 11_1** has no red capability on this card: shader model 6.5 (waves, int64) and
  compute already work, Tiled Resources is optional at 11_1, and the one binding-tier
  requirement (Tier 2 = 64 UAV slots) is already met. A label-only `OverrideFeatureLevel`
  to 11_1 is consistent with E1.
- **11_0/11_1 → 12_0** reds on this card: `TypedUAVLoadAdditionalFormats` false and
  `TiledResourcesTier` 1 (12_0 needs 2; the follow-up functional Tier-1/Tier-2
  probe is now implemented as the opt-in `tiled_*` cases — see
  `tests/caps_probe_tiled_findings.md`, which confirms Tier-2 behavior is not
  functional on K6000). `MinPrecisionSupport` is an optimisation flag (promotion
  to fp32 is legal and works).
- **Blindly overriding `TypedUAVLoadAdditionalFormats`/formats to true is dangerous on this
  hardware.** The K6000 driver rejects PSOs for the multi-component non-baseline formats
  and silently mis-loads the scalar sub-32-bit formats. A game that believes the hoisted
  cap and then actually typed-loads those formats will either fail PSO creation or compute
  wrong pixels. An override is only safe if the game merely checks the cap, or if E2 adds
  an instrumentation/fallback story (e.g. `OverrideTypedUavLoadFormats` limited to formats
  proven functional, or `caps_trace` first to see what games really query and use).
- **Caps that are already true/working** and need no spoofing for the tested paths:
  ResourceBindingTier 2 / 64 UAV slots (8, 9, 64 correct; 65 and unbounded rejected as
  required at Tier 2), WaveOps/Int64 shader ops, typed stores, baseline typed loads.
- **Tier-2 Tiled Resources** is the other 12_0 red. Its functional probe was
  initially deferred to P2 and is now implemented as the opt-in
  `--tiled-functional` matrix (`tests/caps_probe_tiled_design.md` /
  `tests/caps_probe_tiled_findings.md`): Tier 1 mapped-tile content works on
  K6000, but every Tier 2 delta tested fails (mip packing, NULL reads TDR,
  LOD-clamp/status PSO rejection, min/max silently wrong, array status PSO
  rejection). E2 should not assume anything beyond the reported Tier 1, and an
  `OverrideTiledResourcesTier=2` overlay contradicts the functional behavior.
  The probe matrix is targeted, not a full tiled-resources conformance suite.
  The two implicit FL 12_0 rows that E1 did not individually probe -- max
  forced sample count for UAV-only rendering and target-independent
  rasterization -- are now covered by the opt-in `--fl12-raster` cases
  (`tests/caps_probe_fl12_raster_design.md` /
  `tests/caps_probe_fl12_raster_findings.md`). On K6000 the stock FL 11_0
  report matches the FL 11_0 row (UAV-only max 8; TIR not active at 11_0),
  while the E2 `fl12_typed_set` overlay claiming FL 12_0 is contradicted on
  both rows (16 rejected; TIR stays single-sample, 16 rejected).
