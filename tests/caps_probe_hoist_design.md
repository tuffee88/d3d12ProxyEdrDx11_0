# caps_probe — R32 hoist-patch POC (design)

Opt-in, self-contained probe POC following the SFI0-strip findings
(`tests/caps_probe_sfi0_findings.md`). It changes nothing in the proxy and leaves
existing E1/E2 cases untouched. The only production-code surface is the
`hoist_patch` case and its helper in `tests/caps_probe.cpp`, six precompiled
lowered shader blobs, and the `--hoist-patch` matrix in
`tests/run_caps_probe.bat`.

## Question

The SFI0-strip experiment showed that bypassing the `SFI0` `0x800` gate on K6000
lets the UMD accept the unmodified multi-component `ld` but execute a degraded
scalar raw-dword fetch (component 0 = raw first dword, components 1..3 = `0,0,1`).
The K6000 scalar R32 typed-load path (E1 `typed_load R32_FLOAT/UINT/SINT`) is
`OK_CORRECT`.

This POC tests whether a software "hoist" recovers correct vector semantics on
K6000 within baseline FL11_0 typed-buffer rules:

- **shader side:** replace the vector typed load with `NC` scalar R32 typed loads
  (`RWBuffer<float/uint/int>`) at indices `tid*NC + c`;
- **CPU/view side:** present the same source bytes through a matching scalar
  `R32_*` view with `NumElements` and `FirstElement` multiplied by `NC`.

No typed-vector capability is hoisted. Everything uses baseline FL11_0 typed
buffers and scalar R32 types.

## Scope boundary: precompiled lowering stands in for a DXBC rewriter

The POC does **not** rewrite DXBC/DXIL instructions. Instead the patcher selects
and validates a precompiled scalar-R32 shader blob paired with the input
format's family and component count (`tests/shaders/typed_load_r32.hlsl`,
compiled by `build_shaders.bat` into `g_sh_hoist_f2/f4/u2/u4/i2/i4`). In a real
proxy this selection stands in for a future instruction-lowering pass; the view
descriptor remap is exactly what a proxy would do at `CreateUnorderedAccessView`.

The POC isolates the semantic/validation question: does swapping in a scalar-R32
lowered shader plus an R32-scalar source view recover correct vector results on
K6000? If it passes, the remaining engineering work for a real proxy is the
bytecode rewriter and hook plumbing, not uncertainty about the data path.

In a real proxy the two hooks are separate (`CreateUnorderedAccessView` and
`CreateComputePipelineState`); here both go through one helper,
`HoistPatchR32`, which logs every before/after field. No root-signature patch is
needed because UAV descriptor-table formats live in the view/descriptor, not in
the root signature.

## Patcher helper

```cpp
struct HoistPatchInput {
    const FormatInfo* format;
    const ShaderBlob* originalShader;
    D3D12_UNORDERED_ACCESS_VIEW_DESC sourceViewDesc;
    UINT logicalElementCount;
};

struct HoistPatchResult {
    bool ok;
    bool patchNeeded;                 // false for scalar R32_* identity controls
    bool unsupported;                 // true -> SKIPPED_HOIST_UNSUPPORTED_FORMAT
    const unsigned char* shaderData;
    size_t shaderSize;
    D3D12_UNORDERED_ACCESS_VIEW_DESC patchedViewDesc;
    // plus original/patched SFI0+checksum metadata, byte spans, summary, err
};

HoistPatchResult HoistPatchR32(const HoistPatchInput& in);
```

Supported inputs: scalar `R32_FLOAT/UINT/SINT` and the six 32-bit typed vector
formats (`R32G32_FLOAT/UINT/SINT`, `R32G32B32A32_FLOAT/UINT/SINT`). Anything
else returns `unsupported=true` and the case skips with
`SKIPPED_HOIST_UNSUPPORTED_FORMAT`. The format does not need `--all-formats`.

Rules:

- Scalar R32 (components=1): `patchNeeded=false`, original shader and view
  unchanged (identity control).
- Vector 32-bit: `newFormat = R32_<same family>`; `newNumElements =
  oldNumElements * components`; `newFirstElement = oldFirstElement * components`;
  `StructureByteStride = 0`; `Flags` preserved; view byte span must stay equal;
  select `hoist_<family><components>`.
- Validation on every run:
  - original blob's DXBC checksum valid (`original_checksum_valid=1`);
  - lowered blob's DXBC checksum valid (`patched_checksum_valid=1`);
  - lowered blob has no `SFI0` chunk (or at least no `0x800` bit);
  - lower blob size/spans logged (`original_blob`, `patched_blob`,
    `original_sfi0_present/flags`, `patched_sfi0_present/flags`).

The lowered blobs are ordinary fxc `cs_5_0` shader containers (`RDEF`, `ISGN`,
`OSGN`, `SHEX`, `STAT`, no `SFI0`).

## Shader lowering stand-in

`tests/shaders/typed_load_r32.hlsl` compiles six variants
(`K_F2/K_U2/K_I2/K_F4/K_U4/K_I4`). Each loads `NC` scalar elements at
`src[tid.x*NC + c]`, reinterprets to raw bits (`asuint` for float, direct for
uint, cast for int), and writes them to the same destination layout as
`typed_load.hlsl`: `dst[tid.x*4 + c]` of `RWBuffer<uint>`. Expected output is
therefore bit-identical to the original vector shader.

## Case flow (`--case hoist_patch --param <format>`)

One process per (format, debug); both stages live in that process.

1. Resolve format and typed-load blob; reject unsupported formats with
   `SKIPPED_HOIST_UNSUPPORTED_FORMAT`; select adapter and open device/debug.
2. Check `FORMAT_SUPPORT1_BUFFER` for the original format and for the scalar R32
   format; either missing -> `SKIPPED_BUFFER_UNSUPPORTED`.
3. Create root signature (one 2-UAV descriptor table, registers u0/u1), source/
   upload/dst/readback buffers (16 elements, 256 bytes), and two descriptor
   heaps (`before`, `after`).
4. **Before stage:** original vector view + original vector blob.
   - `MarkStep views_before`, `MarkStep before_pso`; create PSO; drain debug
     messages as `before_pso`.
   - If accepted: `MarkStep before_dispatch`; copy input, dispatch 1x1x1, read
     back all lanes, log `before_actual_lanes`, `before_mismatches`,
     `before_classification`; drain debug as `before_dispatch`; restore resource
     states (`COMMON`).
   - A before-stage TDR/harness error stops the case with that classification.
5. `MarkStep patch`: call `HoistPatchR32`; log `patch_needed`,
   `original_blob`/`patched_blob` sizes, SFI0/checksum metadata, view
   format/FirstElement/NumElements/byte span before+after, `view_byte_span_equal`,
   `patch_summary`.
6. **After stage:** create `after` source view from `patchedViewDesc` directly
   (honoring `FirstElement`) and destination `R32_UINT` view; `MarkStep
   views_after`, `MarkStep after_pso`; create PSO from patched shader; drain
   debug as `after_pso`; log `after_hr_pso`, `after_pso_debug_errors_clean`.
   - On acceptance: `MarkStep after_dispatch`; same dispatch with the same input
     buffer; fence wait with `--timeout-ms`; always check
     `GetDeviceRemovedReason`; read back and compare all lanes against the
     original vector expected values (`CompareLoadLane`); log
     `after_actual_lanes`, `after_mismatches`, `after_classification`,
     `after_detail`.
7. Summary fields: `patch_verified = (after == OK_CORRECT && after_pso debug
   errors == 0)`; `patch_demonstrated = (before != OK_CORRECT && patch_verified)`;
   `lanes_identical = (before_actual_lanes == after_actual_lanes)`, non-empty.
8. Top-level `classification` = after classification; `verdict` via
   `VerdictFromExpectation(true, afterClass)` (correct patch = `PASS`, wrong data
   or rejected PSO = `CONTRADICTS_REPORT`, TDR/harness as usual). Detail:
   `format=... before=... after=... view=<before>[N]-><after>[M] ...`.

Default ledger key: `hoist_patch_<format>_debug_<off|on>`.

## Expected results and interpretation

- **Intel UHD 630 positive control:** `before=OK_CORRECT`, `after=OK_CORRECT`,
  `before_actual_lanes == after_actual_lanes` bit-for-bit,
  `patch_demonstrated=0`, `lanes_identical=1`, no debug errors/TDR.
- **K6000:** for the six vector formats `before=REJECT_PSO` (debug message 622
  when debug on), `after=OK_CORRECT`, `mismatches=0`,
  `after_pso_debug_errors_clean=1`, no TDR/crash;
  `patch_verified=1`, `patch_demonstrated=1`. Scalar R32 controls are
  `before=OK_CORRECT`, `after=OK_CORRECT`, `patch_needed=0`.
  Debug off and debug on must agree.
- After-rejection on K6000 would contradict the scalar-R32-view hypothesis; a
  mismatch would mean the lowered shader/view remap is not sufficient.

## Safety envelope

- Probe-only; no proxy code or existing E1/E2 case changes.
- One process per (format, debug); `KEEP_TEST_FILES=1`,
  `D3D12_PROXY_DISABLE_PIX=1` always set by the batch driver.
- Write-ahead `RUN` markers before root signature, resources, each view/PSO/
  dispatch step; durable ledger/case files; `[CRASHED]` detection;
  `--retry-crashed`; fence timeout `--timeout-ms` default 5000;
  `GetDeviceRemovedReason` checked after every wait; debug layer off/on separate.
- Tiny workload: 16 threads / one 1x1x1 dispatch.

## Matrix and usage

Matrix: 9 formats (3 scalar R32 identity controls + 6 vector formats) x debug
off/on = 18 cases per adapter. CLI `--param <format>` filters one format;
`--case hoist_patch` auto-routes to the matrix.

```bat
rem Intel positive control (separate durable results root)
tests\run_caps_probe.bat build\bin\Release --hoist-patch ^
  --vendor 0x8086 --device 0x3E98 --results build\caps_hoist_results_intel

rem K6000 (default results root build\caps_results)
tests\run_caps_probe.bat build\bin\Release --hoist-patch --vendor 0x10DE --device 0x103A

rem single format
tests\run_caps_probe.bat build\bin\Release --case hoist_patch --param R32G32_FLOAT ^
  --vendor 0x10DE --device 0x103A
```

Non-goals for this POC: textures, graphics pipelines, SRVs, sub-32-bit unpack
math, descriptor-heap copy interception, and actual DXBC/DXIL instruction
rewriting.
