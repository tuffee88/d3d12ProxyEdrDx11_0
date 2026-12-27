# caps_probe — SFI0-strip experiment (design)

Opt-in, self-contained probe experiment for the E1 typed-UAV findings. It changes
nothing in the proxy and leaves existing E1/E2 cases untouched. The only new
production-code surface is the `sfi0_strip` case in `tests/caps_probe.cpp` and the
`--sfi0-strip` matrix in `tests/run_caps_probe.bat`.

## Question

E1/E2 established that the K6000 runtime rejects the multi-component typed-load
shader blobs with `E_INVALIDARG` and debug message 622 ("Shader uses new Typed UAV
Load formats, but the device does not support this"), while the same execution
works on Intel UHD 630. The checked-in fxc blobs carry a `SFI0` DXBC part whose
first DWORD is `0x800` (`D3D_SHADER_FEATURE_TYPED_UAV_LOAD_ADDITIONAL_FORMATS`)
for exactly the multi-component load blobs; scalar `f1/u1/i1` blobs have no
`SFI0` part.

This experiment isolates the first rejection point in the runtime/driver path:

1. Is the DXBC header checksum validated at `CreateComputePipelineState`?
2. Is the `SFI0` `0x800` feature flag the runtime gate that produces message 622?
3. Once a PSO is accepted, does the K6000 UMD execute the patched bytecode
   correctly, incorrectly, or reject/crash?

## Blob patch modes (`--sfi0-mode`)

The probe copies the selected typed-load blob, parses the DXBC chunk table
(`ParseDxbcChunks`), and applies one patch. The DXBC header bytes 4..19 are the
container checksum (not a plain MD5 over the whole file): it matches the
vkd3d/RenderDoc `vkd3d_compute_dxbc_checksum` formulation, implemented in
`DxbcChecksum` (`Md5` with the quirky `num_bits` / `num_bits2` padding). The probe
logs `orig_checksum_valid` and `patched_checksum_valid` so every run self-checks
both the original blob and the patched result.

| Mode | SFI0 flags | Checksum | Purpose |
|---|---|---|---|
| `baseline` | unchanged | unchanged | unmodified control |
| `strip` | clear bit `0x800` | unchanged (stale) | tests whether the container checksum is checked |
| `strip_rehash` | clear bit `0x800` | recomputed | the actual SFI0 strip |
| `zero_rehash` | entire flags DWORD = 0 | recomputed | zero rather than bit-clear |
| `drop_rehash` | `SFI0` chunk removed, container rebuilt | recomputed | drop the part entirely |
| `bad_hash` | unchanged | first checksum byte flipped | checksum-validation control |

`baseline` and `bad_hash` do not require the `0x800` bit. `strip`/`strip_rehash`
skip with `SKIPPED_SFI0_BIT_ABSENT` if the bit is not set; any mode on a blob with
no `SFI0` chunk skips with `SKIPPED_SFI0_ABSENT` (e.g. scalar `f1/u1/i1`).

## Case flow and outputs

`caps_probe.exe --case sfi0_strip --param <format> --sfi0-mode <mode>`:

1. Selects the typed-load blob for the format family/components, logs format,
   blob name/size, SFI0 offset/size, original and patched flags/checksum, patch
   byte offset/count, and whether the checksum was recomputed.
2. Opens the explicitly selected adapter and checks `FORMAT_SUPPORT`; a format
   without `FORMAT_SUPPORT1_BUFFER` is `SKIPPED_BUFFER_UNSUPPORTED`. The case
   deliberately does not require `--all-formats` for optional formats and does
   not consult `UAV_TYPED_LOAD` support (the point is to run the patched blob on
   non-supporting formats).
3. Creates the root signature, source/destination buffers, typed views, then
   marks the write-ahead step and calls `CreateComputePipelineState` with the
   patched bytes.
4. On PSO acceptance, runs the standard typed-load dispatch (`<= 16` threads),
   waits on the fence with `--timeout-ms`, always checks `GetDeviceRemovedReason`,
   reads back all lanes, logs `actual_lanes` (`0x........` comma list) and
   `mismatches`, and classifies the result.
5. Drains debug-layer messages at `device`, `views`, `pso` and `dispatch`.

Verdict mapping uses `VerdictFromExperiment`: every completed observation is
`PASS` (the experiment records behavior, it does not assert a report claim);
`DEVICE_REMOVED`/`TIMEOUT` -> `TDR`, `HARNESS_ERROR` -> `HARNESS_ERROR`,
`SKIPPED_*` -> `SKIP`. Classifications are the E1 vocabulary (`OK_CORRECT`,
`OK_INCORRECT`, `REJECT_PSO`, `DEVICE_REMOVED`, `TIMEOUT`, `REJECT_SIG`,
`SKIPPED_*`, `HARNESS_ERROR`). Default ledger key is
`sfi0_strip_<format>_<mode>_debug_<off|on>`.

## Interpreting the outcome

- `baseline` rejecting with debug message 622 and `strip` rejecting with 322
  ("Compute Shader is corrupt or in an unrecognized format") shows checksum
  validation precedes the feature gate.
- `strip_rehash` rejected with message 622 means the runtime checks more than the
  `SFI0` flag (e.g. SHEX/RDEF or another part); try `zero_rehash`/`drop_rehash`
  and the diagnostics in `tests/caps_probe_sfi0_findings.md`.
- `strip_rehash` accepted with `OK_CORRECT` means `SFI0` was the only runtime
  gate and the driver can execute the format.
- `strip_rehash` accepted with `OK_INCORRECT` means `SFI0` was the runtime gate
  but the driver's execution path is degraded; inspect `actual_lanes` to see how.
- `DEVICE_REMOVED`/`TIMEOUT` (TDR) or a missing result file (`CRASHED`) means
  the driver/UMD rejected or mishandled the gated bytecode; record the step
  marker and stop before trying broader formats or proxy hooks.

## Safety envelope

- Probe-only; no change to proxy code or existing cases.
- One process per (format, mode, debug) variant; claims are isolated.
- Crash resilience is the standard E1 envelope: `KEEP_TEST_FILES=1`,
  `D3D12_PROXY_DISABLE_PIX=1` always set, write-ahead `RUN` before root
  signature/resources/views/PSO/dispatch, durable ledger/case files, `[CRASHED]`
  detection, `--retry-crashed` and `--timeout-ms 5000` default.
- Run the Intel UHD 630 positive control first for every mode; it must accept
  `baseline`, `strip_rehash`, `zero_rehash`, `drop_rehash` correctly and must
  reject `strip`/`bad_hash` (checksum control).
- K6000 runs use the explicit `--vendor 0x10DE --device 0x103A` filter, debug off
  first, then debug on, one variant at a time via the driver's resume ledger.

## Matrix and usage

Default matrix: 12 multi-component formats (the six 32-bit vector favorites
`R32G32_FLOAT/UINT/SINT`, `R32G32B32A32_FLOAT/UINT/SINT`, plus the six remaining
multi-component set formats `R16G16B16A16_FLOAT/UINT/SINT` and
`R8G8B8A8_UNORM/UINT/SINT`) x modes `baseline`, `strip`, `strip_rehash` x debug
off/on.

```bat
rem Intel positive control (durable separate results root)
tests\run_caps_probe.bat build\bin\Release --sfi0-strip ^
  --vendor 0x8086 --device 0x3E98 --results build\caps_sfi0_results_intel

rem K6000 (default results root build\caps_results)
tests\run_caps_probe.bat build\bin\Release --sfi0-strip --vendor 0x10DE --device 0x103A

rem single variant / extra modes
tests\run_caps_probe.bat build\bin\Release --case sfi0_strip --param R32G32_FLOAT ^
  --sfi0-mode strip_rehash --vendor 0x10DE --device 0x103A
tests\run_caps_probe.bat build\bin\Release --sfi0-strip --sfi0-all-modes ^
  --vendor 0x8086 --device 0x3E98 --results build\caps_sfi0_results_intel
```

`--sfi0-mode <m>` in the batch driver restricts the matrix to one patch mode;
`--sfi0-all-modes` adds `zero_rehash`, `drop_rehash`, `bad_hash`.
`--case sfi0_strip` automatically selects the SFI0 matrix route.
