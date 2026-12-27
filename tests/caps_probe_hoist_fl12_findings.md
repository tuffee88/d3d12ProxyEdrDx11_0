# caps_probe — FL 12_0 mandatory sub-32-bit hoist POC findings

Probe-only POC described in `tests/caps_probe_hoist_fl12_design.md`; proxy code
and existing E1/E2/SFI0/`hoist_patch` cases are unchanged.

## Setup

- K6000: vendor `0x10DE`, device `0x103A`, driver R475.14, max FL 11_0.
- Intel UHD 630 positive control: vendor `0x8086`, device `0x3E98`, max FL 12_1.
- Matrix: all 12 FL 12_0 mandatory sub-32-bit typed-UAV-load formats x debug
  off/on = 24 variants per adapter (the remaining 6 mandatory formats are the
  R32 ones covered by `hoist_patch`).
- Durable results: `build/caps_results/` (K6000, E1 root) and
  `build/caps_hoist_fl12_results_intel/` (Intel control).

Formats: `R16G16B16A16_FLOAT/UINT/SINT`, `R8G8B8A8_UNORM/UINT/SINT`,
`R16_FLOAT/UINT/SINT`, `R8_UNORM/UINT/SINT`.

Commands:

```bat
tests\run_caps_probe.bat build\bin\Release --hoist-patch-fl12 ^
  --vendor 0x8086 --device 0x3E98 --results build\caps_hoist_fl12_results_intel
tests\run_caps_probe.bat build\bin\Release --hoist-patch-fl12 --vendor 0x10DE --device 0x103A
```

The POC uses precompiled lowered shader blobs (`g_sh_hoist_fl12_*`, no `SFI0`,
valid DXBC checksum) plus an `R32_UINT` view remap over the same byte span.

## Results

### K6000

| Source format | View remap | `before` (original) | `after` (hoisted) | `after_mismatches` |
|---|---|---|---|---:|
| `R16G16B16A16_FLOAT` | `[16] -> R32_UINT[32]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R16G16B16A16_UINT` | `[16] -> R32_UINT[32]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R16G16B16A16_SINT` | `[16] -> R32_UINT[32]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R8G8B8A8_UNORM` | `[16] -> R32_UINT[16]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R8G8B8A8_UINT` | `[16] -> R32_UINT[16]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R8G8B8A8_SINT` | `[16] -> R32_UINT[16]` | `REJECT_PSO` | `OK_CORRECT` | 0 |
| `R16_FLOAT` | `[16] -> R32_UINT[8]` | `OK_INCORRECT` | `OK_CORRECT` | 0 |
| `R16_UINT` | `[16] -> R32_UINT[8]` | `OK_INCORRECT` | `OK_CORRECT` | 0 |
| `R16_SINT` | `[16] -> R32_UINT[8]` | `OK_INCORRECT` | `OK_CORRECT` | 0 |
| `R8_UNORM` | `[16] -> R32_UINT[4]` | `OK_INCORRECT` | `OK_CORRECT` | 0 |
| `R8_UINT` | `[16] -> R32_UINT[4]` | `OK_INCORRECT` | `OK_CORRECT` | 0 |
| `R8_SINT` | `[16] -> R32_UINT[4]` | `OK_INCORRECT` | `OK_CORRECT` | 0 |

- All 12 formats: `patch_needed=1`, `patch_verified=1`,
  `patch_demonstrated=1`, `after_pso_debug_errors_clean=1` (debug on and off).
- Debug on: the six multi-component originals fail with `E_INVALIDARG` + debug
  message 622 ("Shader uses new Typed UAV Load formats..."); the six scalar
  sub-32-bit originals are accepted and return wrong data (as in E1). All 12
  patched PSOs are accepted with zero debug messages and zero mismatches.
- Debug off and debug on are identical (`after_actual_lanes` bit-for-bit equal
  for every format).
- No `DEVICE_REMOVED`, `TIMEOUT`, `HARNESS_ERROR`, or `CRASHED`.

### Intel UHD 630 positive control

- All 12 formats: `before=OK_CORRECT`, `after=OK_CORRECT`, `after_mismatches=0`,
  `after_pso_debug_errors_clean=1`, `lanes_identical=1`,
  `patch_demonstrated=0`.
- Debug off and debug on identical.

### Cross-adapter / patch metadata

- For every one of the 12 formats, K6000 `after_actual_lanes` equals Intel's
  original format `before_actual_lanes` bit-for-bit (and Intel's `after` output).
  Decode math matches the hardware format conversion within the existing
  `CompareLoadLane` tolerance (UNORM 8 uses `b/255.0f`; half floats convert
  bit-exactly; UINT zero-extends; SINT sign-extends).
- Multi-component originals show `original_sfi0_present=1`,
  `original_sfi0_flags=0x800`, `original_checksum_valid=1`; scalar sub-32-bit
  originals have no `SFI0`; all lowered blobs show `patched_sfi0_present=0`,
  `patched_checksum_valid=1`, and `view_byte_span_equal=1`.
- Example: `R16G16B16A16_FLOAT` remaps 16 elements (128 bytes) to
  `R32_UINT[32]` (128 bytes); element 0 returns
  `0x00000000, 0x3E800000, 0x3F000000, 0x3F400000` (0, 0.25, 0.5, 0.75),
  matching Intel bit-for-bit.

## Conclusion

- Together with `hoist_patch`, the hoist POC now covers all 18 FL 12_0
  mandatory typed-UAV-load formats: 6 R32 formats (3 scalar baseline controls +
  `R32G32_*` + `R32G32B32A32_*`) and the 12 sub-32-bit formats here.
- For the sub-32-bit set, lowering to raw `R32_UINT` buffer views over the same
  byte span plus shader-side unpack/decode recovers exact FL 12_0 format
  semantics on K6000 with no capability hoist, no TDR/crash, and no debug errors.
- The same boundary applies as the R32 POC: a production proxy would need a real
  DXBC/DXIL lowering pass (unpack/decode instruction synthesis) and
  view/PSO/descriptor hook plumbing; this POC validates the data path and
  validation semantics using precompiled lowered blobs.
- Scope limits: compute shaders, typed buffer UAVs, 16 elements at
  `FirstElement=0` (the byte-aligned `FirstElement` remap rule is implemented
  and logged, not exercised nonzero), loads only, no textures/SRVs/graphics
  pipelines/descriptor-heap copies, and optional non-FL12_0 sub-32-bit formats
  are not covered.
