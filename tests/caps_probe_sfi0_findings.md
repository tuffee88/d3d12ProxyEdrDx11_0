# caps_probe — SFI0-strip experiment findings

Probe-only experiment described in `tests/caps_probe_sfi0_design.md`; proxy code
and existing E1/E2 cases are unchanged.

## Setup

- K6000: vendor `0x10DE`, device `0x103A`, driver R475.14, max FL 11_0.
- Intel UHD 630 positive control: vendor `0x8086`, device `0x3E98`, max FL 12_1.
- Matrix: 12 multi-component formats x 6 modes x debug off/on = 144 variants per
  adapter (plus 5 preflight keys per results root). Debug off and debug on were
  separate processes.
- Durable results: `build/caps_results/` (K6000, E1 root) and
  `build/caps_sfi0_results_intel/` (Intel control).

Commands:

```bat
tests\run_caps_probe.bat build\bin\Release --sfi0-strip ^
  --vendor 0x8086 --device 0x3E98 --results build\caps_sfi0_results_intel
tests\run_caps_probe.bat build\bin\Release --sfi0-strip --vendor 0x10DE --device 0x103A
rem then --sfi0-strip --sfi0-all-modes for both adapters (zero_rehash/drop_rehash/bad_hash)
```

Formats: `R32G32_FLOAT/UINT/SINT`, `R32G32B32A32_FLOAT/UINT/SINT`,
`R16G16B16A16_FLOAT/UINT/SINT`, `R8G8B8A8_UNORM/UINT/SINT`.

## Results (counts are 12 formats x debug off/on = 24 per cell)

| Mode | Intel UHD 630 | K6000 |
|---|---|---|
| `baseline` | `OK_CORRECT` 24 | `REJECT_PSO` 24 (`E_INVALIDARG`, debug 622) |
| `strip` | `REJECT_PSO` 24 (debug 322) | `REJECT_PSO` 24 (debug 322 only) |
| `strip_rehash` | `OK_CORRECT` 24 | `OK_INCORRECT` 24 |
| `zero_rehash` | `OK_CORRECT` 24 | `OK_INCORRECT` 24 |
| `drop_rehash` | `OK_CORRECT` 24 | `OK_INCORRECT` 24 |
| `bad_hash` | `REJECT_PSO` 24 (debug 322) | `REJECT_PSO` 24 (debug 622 + 322) |

- Every debug-off classification equals its debug-on counterpart on both
  adapters. Debug-on adds the messages quoted above and zero messages on the
  accepted `strip_rehash`/`zero_rehash`/`drop_rehash` runs.
- No `DEVICE_REMOVED`, `TIMEOUT`, `CRASHED`, or `HARNESS_ERROR` in any run.
- `orig_checksum_valid=1` for every checked-in blob, and
  `patched_checksum_valid=1` for every accepted patched blob; `strip` and
  `bad_hash` are deliberately stale (`patched_checksum_valid=0`).

## First failure point

1. **DXBC checksum validation runs at `CreateComputePipelineState`, before the
   capability gate.** `strip` clears SFI0 `0x800` without updating the header
   checksum and is rejected with `E_INVALIDARG` + debug message 322 ("Compute
   Shader is corrupt or in an unrecognized format") on BOTH adapters — including
   Intel, which supports the format. `bad_hash` (untouched SFI0, one checksum
   byte flipped) is likewise rejected. On K6000 `bad_hash` emits 622 and 322
   (feature check and integrity check both fail); `strip` emits 322 only. The
   checksum is the DXBC container hash (custom MD5 over bytes 20..end with
   `num_bits2 = (num_bits >> 2) | 1`), not a plain MD5 of the file.
2. **With a valid checksum, the runtime `SFI0` `0x800` flag check is the gate.**
   Clearing bit `0x800` (`strip_rehash`), zeroing the flags DWORD
   (`zero_rehash`), or deleting the entire `SFI0` chunk (`drop_rehash`) and
   recomputing the checksum makes PSO creation succeed on K6000 with debug layer
   on and off, and emits zero debug messages. So no additional SHEX/RDEF
   inspection or other SFI0 bit blocks creation; with checksum fixed, the
   runtime only consults the feature flag. Intel accepts all three rehashed
   forms too, confirming the container rebuild/checksum implementation.
3. **The K6000 UMD accepts and executes the stripped bytecode, but incorrectly.**
   All 12 formats produce `OK_INCORRECT` (not rejection, not TDR) both debug off
   and on. The pattern in `actual_lanes` is uniform:
   - component 0 = the raw first 32-bit dword of the element, with no format
     conversion (for 16-bit/8-bit formats this is the packed first 32 bits);
   - components 1 and 2 = 0;
   - for 4-component formats, component 3 = `1.0f` (float family) or `1` (uint
     family); for 2-component formats component 1 = 0.

   Samples (element 0 lanes, from `actual_lanes`):

   | Shader format | Expected element 0 | Actual element 0 |
   |---|---|---|
   | `R32G32_FLOAT` | `0x00000000, 0x3E800000` | `0x00000000, 0x00000000` |
   | `R32G32_UINT` | `0x00000001, 0x00000008` | `0x00000001, 0x00000000` |
   | `R32G32B32A32_FLOAT` | `0x00000000, 0x3E800000, 0x3F000000, 0x3F400000` | `0x00000000, 0x00000000, 0x00000000, 0x3F800000` |
   | `R32G32B32A32_UINT` | `0x00000001, 0x00000008, 0x0000000F, 0x00000016` | `0x00000001, 0x00000000, 0x00000000, 0x00000001` |
   | `R16G16B16A16_FLOAT` | packed halfs `0x00000000, 0x34000000, ...` | `0x34000000, 0x00000000, 0x00000000, 0x3F800000` |
   | `R16G16B16A16_UINT` | unpacked `1, 8, 15, 22` | `0x00080001, 0x00000000, 0x00000000, 0x00000001` |
   | `R8G8B8A8_UNORM` | `0.0, 0.25, 0.5, 0.75` | `0xBF804000` (-1.00195312 as float), `0`, `0`, `0x3F800000` |
   | `R8G8B8A8_UINT` | `1, 8, 15, 22` | `0x160F0801, 0x00000000, 0x00000000, 0x00000001` |

   `R8G8B8A8_UNORM` element 0 actual `0xBF804000` is exactly the source word
   `00 40 80 BF` reinterpreted as a float; `R16G16B16A16_UINT` element 0 actual
   `0x00080001` is the first dword of the packed source. The 32-bit format
   mismatches are correspondingly limited to the zeroed/forced lanes
   (`R32G32_*`: 13–16 of 32 lanes; `R32G32B32A32_*`: 39–48 of 64 lanes).

## Conclusion

- The runtime rejection of K6000 multi-component typed loads (debug message 622)
  is enforced by the `SFI0` `0x800` feature flag, after DXBC container checksum
  validation. It is not a SHEX/RDEF parse rejection and the UMD does not refuse
  the bytecode.
- Bypassing the flag is not a usable capability hoist: the K6000 UMD then runs a
  degraded scalar raw-dword path that cannot perform the requested typed
  conversion/multi-component load. K6000's reported
  `TypedUAVLoadAdditionalFormats=0` reflects a real driver limitation, so no
  proxy-side flags/vendor hooks should be added for typed UAV loads.
- The checksum dependency also means any future bytecode rewrite in a proxy would
  have to recompute the DXBC container checksum; this experiment contains the
  helper (`DxbcChecksum`) in probe-only form.
- Not tested here: `CreateGraphicsPipelineState`, pipeline libraries,
  `CreatePipelineState`, or streaming/other DXBC containers; the conclusion is
  specific to the compute typed-load blobs and K6000/R475.14. NVAPI
  `NvAPI_D3D12_CreateComputePipelineState` and CUDA surface ground truth remain
  speculative follow-ups if another route is ever needed.
