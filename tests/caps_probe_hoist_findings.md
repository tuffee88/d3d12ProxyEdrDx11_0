# caps_probe — R32 hoist-patch POC findings

Probe-only POC described in `tests/caps_probe_hoist_design.md`; proxy code and
existing E1/E2/SFI0 cases are unchanged.

## Setup

- K6000: vendor `0x10DE`, device `0x103A`, driver R475.14, max FL 11_0.
- Intel UHD 630 positive control: vendor `0x8086`, device `0x3E98`, max FL 12_1.
- Matrix: 9 formats (3 scalar R32 identity controls + 6 32-bit typed vector
  formats) x debug off/on = 18 variants per adapter.
- Durable results: `build/caps_results/` (K6000, E1 root) and
  `build/caps_hoist_results_intel/` (Intel control).

Commands:

```bat
tests\run_caps_probe.bat build\bin\Release --hoist-patch ^
  --vendor 0x8086 --device 0x3E98 --results build\caps_hoist_results_intel
tests\run_caps_probe.bat build\bin\Release --hoist-patch --vendor 0x10DE --device 0x103A
```

The POC uses precompiled scalar-R32 shader blobs (`g_sh_hoist_*`, no `SFI0`,
valid DXBC checksum) in place of a real DXBC rewriter, plus the view descriptor
remap in `HoistPatchR32`.

## Results

### K6000

| Input format | `patch_needed` | View remap | `before` | `after` | `after_mismatches` |
|---|---|---|---|---|---|
| `R32_FLOAT` | 0 | `[16] -> [16]` | `OK_CORRECT` | `OK_CORRECT` | 0 |
| `R32_UINT` | 0 | `[16] -> [16]` | `OK_CORRECT` | `OK_CORRECT` | 0 |
| `R32_SINT` | 0 | `[16] -> [16]` | `OK_CORRECT` | `OK_CORRECT` | 0 |
| `R32G32_FLOAT` | 1 | `[16] -> R32_FLOAT[32]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R32G32_UINT` | 1 | `[16] -> R32_UINT[32]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R32G32_SINT` | 1 | `[16] -> R32_SINT[32]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R32G32B32A32_FLOAT` | 1 | `[16] -> R32_FLOAT[64]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R32G32B32A32_UINT` | 1 | `[16] -> R32_UINT[64]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R32G32B32A32_SINT` | 1 | `[16] -> R32_SINT[64]` | `REJECT_PSO` | `OK_CORRECT` | 0 |

- All six vector formats: `patch_verified=1`, `patch_demonstrated=1`,
  `after_pso_debug_errors_clean=1`.
- Debug on: the original vector PSO fails with `E_INVALIDARG` + debug message
  622 ("Shader uses new Typed UAV Load formats..."); the patched PSO is accepted
  with zero debug messages and zero mismatches.
- Debug off and debug on results are identical (`after_actual_lanes` bit-for-bit
  equal for every format).
- Scalar R32 controls are identity (`patch_needed=0`, `patch_verified=1`,
  `patch_demonstrated=0`, `lanes_identical=1`).
- No `DEVICE_REMOVED`, `TIMEOUT`, `HARNESS_ERROR`, or `CRASHED`.

### Intel UHD 630 positive control

- All 9 formats: `before=OK_CORRECT`, `after=OK_CORRECT`, `after_mismatches=0`,
  `after_pso_debug_errors_clean=1`, `lanes_identical=1` (patched output equals
  original vector output bit-for-bit), `patch_demonstrated=0`.
- Debug off and debug on identical.

### Cross-adapter / patch metadata

- For every one of the 9 formats, K6000 `after_actual_lanes` equals Intel's
  original vector `before_actual_lanes` bit-for-bit, and equals Intel's patched
  `after_actual_lanes`. The hoisted result is not merely "accepted": it reproduces
  the original vector values exactly.
- For vector inputs the log shows `original_sfi0_present=1`,
  `original_sfi0_flags=0x800`, `original_checksum_valid=1`;
  `patched_sfi0_present=0`, `patched_sfi0_flags=0`, `patched_checksum_valid=1`;
  `view_byte_span_equal=1` (e.g. `R32G32B32A32_UINT[16]` 256 bytes ->
  `R32_UINT[64]` 256 bytes).
- Example first-element lane bits (`R32G32_UINT`): original/Intel
  `0x00000001, 0x00000008`; K6000 patched after `0x00000001, 0x00000008`.
  (`R32G32B32A32_FLOAT`: `0x00000000, 0x3E800000, 0x3F000000, 0x3F400000`.)

## Conclusion

- The hoist hypothesis is confirmed end-to-end on K6000 within baseline FL11_0
  typed-buffer rules: scalar `R32_*` view with scaled `NumElements` plus a shader
  that issues `NC` scalar R32 loads reconstructs the vector element bit-exactly,
  including values that the SFI0-stripped original vector shader degraded to
  `(raw dword, 0, 0, 1)`.
- No capability hoist is involved: the patched shader and view are ordinary
  baseline scalar R32 typed accesses. No TDR, crash, UMD rejection, or debug
  error was observed.
- A real proxy would need a DXBC/DXIL lowering pass (this POC used precompiled
  paired blobs) plus `CreateUnorderedAccessView`/`CreateComputePipelineState`
  hook plumbing and descriptor-target interception. This POC shows the data path
  and validation semantics work; it does not implement the rewriter.
- Scope: compute shaders, typed *buffer* UAVs, six 32-bit vector formats, 16
  elements at `FirstElement=0` (the `FirstElement` scaling rule is implemented
  and logged but not exercised with a nonzero base offset). Textures, SRVs,
  graphics pipelines, sub-32-bit unpack math, stores sharing the remapped view,
  and descriptor-heap copies are non-goals here.
