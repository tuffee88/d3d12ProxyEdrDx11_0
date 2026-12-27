# caps_probe — FL 12_0 mandatory sub-32-bit hoist POC (design)

Opt-in, self-contained second hoist-patch case covering the remaining mandatory
typed-UAV-load formats for D3D12 feature level 12_0. It changes nothing in the
proxy and leaves `hoist_patch` and all E1/E2/SFI0 cases untouched. Files:
`tests/caps_probe.cpp` (`hoist_patch_fl12` case, `HoistPatchFl12` helper),
`tests/shaders/typed_load_fl12.hlsl`, 12 precompiled `g_sh_hoist_fl12_*` blobs,
and the `--hoist-patch-fl12` matrix in `tests/run_caps_probe.bat`.

## Scope: FL 12_0 mandatory formats not covered by `hoist_patch`

D3D12 feature level 12_0 mandates typed UAV loads for **18 formats**: the three
baseline scalar formats (`R32_FLOAT/UINT/SINT`) plus the 15-format all-or-nothing
set. `hoist_patch` covers the R32 members:

- baseline `R32_FLOAT/UINT/SINT` (identity controls),
- `R32G32_FLOAT/UINT/SINT` and `R32G32B32A32_FLOAT/UINT/SINT`.

This case covers the remaining **12 sub-32-bit members** of the mandatory set:

- 4-component 16-bit: `R16G16B16A16_FLOAT`, `R16G16B16A16_UINT`, `R16G16B16A16_SINT`
- 4-component 8-bit: `R8G8B8A8_UNORM`, `R8G8B8A8_UINT`, `R8G8B8A8_SINT`
- scalar 16-bit: `R16_FLOAT`, `R16_UINT`, `R16_SINT`
- scalar 8-bit: `R8_UNORM`, `R8_UINT`, `R8_SINT`

Other optional formats (e.g. `R16G16B16A16_UNORM`, `R10G10B10A2_*`,
`R11G11B10_FLOAT`, `R16G16_*`, `R8G8_*`) are out of scope for this POC.
Unsupported formats skip with `SKIPPED_HOIST_FL12_UNSUPPORTED_FORMAT`.

## Scope boundary: precompiled lowering stands in for a DXBC rewriter

Same boundary as `hoist_patch`: the POC does not rewrite DXBC/DXIL. The patcher
selects and validates a precompiled lowered shader blob paired with the input
format (`tests/shaders/typed_load_fl12.hlsl`). In a real proxy this selection
stands in for a future instruction-lowering pass; the view remap is what a
proxy would do at `CreateUnorderedAccessView`.

## Lowering model

Every supported format remaps the source view to a raw scalar typed
`R32_UINT` view over the **same byte span**, then the lowered shader does the
unpack/decode in-shader and writes the original component raw bits to the same
`dst[tid*4 + c]` R32_UINT layout as `typed_load.hlsl`:

| Source format group | Bytes/elem | `R32_UINT` view for 16 elements | Shader reads | Decode (per component) |
|---|---|---|---|---|
| `R16G16B16A16_*` | 8 | 32 elements | words `tid*2`, `tid*2+1` | low/high 16-bit half of each word |
| `R8G8B8A8_*` | 4 | 16 elements | word `tid` | bytes 0..3 of the word |
| `R16_*` scalar | 2 | 8 elements | word `tid>>1` | low/high half selected by `tid&1` |
| `R8_*` scalar | 1 | 4 elements | word `tid>>2` | byte selected by `tid&3` |

Decode functions (`typed_load_fl12.hlsl`):

- FLOAT 16: manual IEEE half-to-float bit conversion (handles zero/subnormal/
  inf/nan), output float bits.
- UNORM 8: `float(b) / 255.0f`, output float bits.
- UINT 8/16: zero-extended value as uint bits.
- SINT 8/16: sign-extended int32, output two's-complement uint bits (matching
  `CompareLoadLane`'s Sint masking/sign extension).

Scalar sub-32-bit formats have no vector to split, so the shader write only
component 0 (`dst[tid*4 + 0]`) exactly like the scalar original; components 1..3
are not compared.

## Patcher helper

`HoistPatchFl12(const HoistPatchInput& in) -> HoistPatchResult` reuses the
`HoistPatchResult` shape from `hoist_patch`. Rules:

- `newFormat = R32_UINT`; `newNumElements = (oldNumElements * elemBytes) / 4`;
  `newFirstElement = (oldFirstElement * elemBytes) / 4`; `StructureByteStride = 0`;
  `Flags` preserved.
- Byte span must be a nonzero multiple of 4; source byte offset
  (`FirstElement * elemBytes`) must be 4-byte aligned for the R32_UINT view,
  otherwise the helper returns an error (harness). The POC tests
  `NumElements=16, FirstElement=0`, so all 12 formats divide evenly; the
  `FirstElement` rule is implemented and logged but not exercised with a nonzero
  base offset.
- Validation every run: original blob checksum valid; lowered blob checksum
  valid; lowered blob has no `SFI0` chunk with `0x800`; byte spans equal.
- Log fields are the same as `hoist_patch` (`patch_needed` is always 1 here,
  `original_sfi0_*`, `patched_sfi0_*`, checksum validity, view format/count/
  FirstElement/byte span before+after, `patch_summary`).

## Case flow (`--case hoist_patch_fl12 --param <format>`)

Same shared runner (`RunHoistPatchCase`) as `hoist_patch`, one process per
(format, debug):

1. Resolve format; unsupported -> `SKIPPED_HOIST_FL12_UNSUPPORTED_FORMAT`; open
   adapter/device/debug; check `FORMAT_SUPPORT1_BUFFER` for the original format
   and `R32_UINT`; missing -> `SKIPPED_BUFFER_UNSUPPORTED`.
2. **Before:** original typed-load shader + original format view; `before_pso`,
   optional `before_dispatch`; log `before_classification`, debug messages
   (`before_pso` includes 622 on K6000 for the multi-component formats; the
   scalar sub-32-bit formats are accepted-and-wrong there).
3. **Patch:** `MarkStep patch`; call `HoistPatchFl12`; log metadata.
4. **After:** `R32_UINT` view from `patchedViewDesc`; `after_pso` from lowered
   blob; dispatch on the same input bytes; check debug errors, fence timeout,
   `GetDeviceRemovedReason`, readback and compare all lanes against the original
   format's expected values; log `after_actual_lanes`, `after_mismatches`,
   `after_classification`, `after_pso_debug_errors_clean`.
5. Summary: `patch_verified`, `patch_demonstrated` (before != OK_CORRECT and
   verified), `lanes_identical` (before == after, for the Intel control).
   Top-level classification = after; verdict via `VerdictFromExpectation(true,
   after)`.

Default ledger key: `hoist_patch_fl12_<format>_debug_<off|on>`.

## Expected results

- **Intel UHD 630 control:** all 12 formats `before=OK_CORRECT`,
  `after=OK_CORRECT`, `after_mismatches=0`, `lanes_identical=1`,
  `patch_demonstrated=0`, no debug errors/TDR.
- **K6000:** the six multi-component formats `before=REJECT_PSO` (debug 622),
  the six scalar sub-32-bit formats `before=OK_INCORRECT`; all 12
  `after=OK_CORRECT`, `after_mismatches=0`, `patch_demonstrated=1`, no debug
  errors/TDR, and `after_actual_lanes` identical to Intel's original vector
  output bit-for-bit. Debug off and debug on must agree.

## Safety envelope

Probe-only; no proxy changes; no edits to existing cases. One process per
(format, debug); `KEEP_TEST_FILES=1`, `D3D12_PROXY_DISABLE_PIX=1`; write-ahead
`RUN` markers before root signature/resources/views/PSO/dispatch; durable
ledger/case files; `[CRASHED]` detection/`--retry-crashed`; `--timeout-ms`
default 5000; `GetDeviceRemovedReason` checked; tiny workload (16 threads, one
1x1x1 dispatch); debug off/on separate.

## Matrix and usage

Matrix: 12 formats x debug off/on = 24 variants per adapter.

```bat
rem Intel positive control (separate durable results root)
tests\run_caps_probe.bat build\bin\Release --hoist-patch-fl12 ^
  --vendor 0x8086 --device 0x3E98 --results build\caps_hoist_fl12_results_intel

rem K6000 (default results root build\caps_results)
tests\run_caps_probe.bat build\bin\Release --hoist-patch-fl12 --vendor 0x10DE --device 0x103A

rem single format (--case auto-routes to the fl12 matrix)
tests\run_caps_probe.bat build\bin\Release --case hoist_patch_fl12 ^
  --param R16G16B16A16_FLOAT --vendor 0x10DE --device 0x103A
```

Non-goals: textures, SRVs, graphics pipelines, stores sharing the remapped view,
descriptor-heap copies, optional non-FL12_0 sub-32-bit formats, actual
DXBC/DXIL rewriting.
