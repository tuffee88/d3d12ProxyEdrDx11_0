# triangle_demo — canonical VS/PS typed-UAV-load triangle findings

Standalone demo described in `tests/triangle_demo_design.md`; proxy code and
the E1/E2/SFI0/hoist probe cases are unchanged. This is the first test of the
typed-UAV-load behavior through a **canonical graphics pipeline**
(`CreateGraphicsPipelineState` with a vertex shader doing the typed load,
ordinary POSITION vertex buffer and pixel shader), where the earlier SFI0,
field-level and hoist results were all from compute PSOs.

## Setup

- K6000: vendor `0x10DE`, device `0x103A`, driver R475.14, max FL 11_0,
  `TypedUAVLoadAdditionalFormats = 0`.
- Intel UHD 630 positive control: vendor `0x8086`, device `0x3E98`, max FL 12_1.
- Matrix: modes 1, 2, 3 x debug layer off/on = 6 runs per adapter. One process
  per run, 512x512 `R8G8B8A8_UNORM`, dark-blue clear `(0, 0, 0.2, 1)` (green is
  deliberately 0 so `sum_g` is contributed only by the triangle).
- Shader blobs (checked in `tests/generated/shaders_generated.h`, compiled from
  `tests/shaders/triangle.hlsl` with fxc 10.0.22621.0):
  - `tri_orig_vs`: 716 bytes, DXBC checksum valid, `SFI0` present, flags `0x804`
    (bit `0x800` = `TYPED_UAV_LOAD_ADDITIONAL_FORMATS`).
  - `tri_hoist_vs`: 1000 bytes, checksum valid, `SFI0` present, flags `0x4`.
  - `tri_ps`: 520 bytes, pass-through pixel shader, no `SFI0`.
- Views over the same 48-byte default-heap UAV buffer (three float4 colors
  red, green, blue):
  - slot 0: `R32G32B32A32_FLOAT`, `NumElements = 3`.
  - slot 1: `R32_FLOAT`, `NumElements = 12` (same 48-byte span).

Commands:

```bat
tests\run_triangle_demo.bat build\bin\Release --vendor 0x8086 --device 0x3E98 ^
  --results build\caps_triangle_results_intel
tests\run_triangle_demo.bat build\bin\Release --vendor 0x10DE --device 0x103A ^
  --results build\caps_triangle_results_k6000
```

Durable results: `build/caps_triangle_results_k6000/` (K6000) and
`build/caps_triangle_results_intel/` (Intel control), each with `ledger.txt`
and `cases\mode<N>_debug_<off|on>.{bmp,txt}`.

## Results

### Per-run ledger (from `ledger.txt`)

| Adapter | Mode | Debug | View | VS blob | `pso_hr` | `pso_accepted` | Debug errors (IDs) | `draw_issued` | `digest` |
|---|---|---|---|---|---|---|---|---|---|
| K6000 | 1 `original` | off | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs` | `0x80070057` | 0 | 0 (none) | 0 | `D63892E252C50383` |
| K6000 | 1 `original` | on | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs` | `0x80070057` | 0 | 1 (`622`) | 0 | `D63892E252C50383` |
| K6000 | 2 `strip_rehash` | off | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs(strip_rehash)` | `0x00000000` | 1 | 0 (none) | 1 | `876492F31A4D7773` |
| K6000 | 2 `strip_rehash` | on | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs(strip_rehash)` | `0x00000000` | 1 | 0 (none) | 1 | `876492F31A4D7773` |
| K6000 | 3 `hoisted_r32` | off | `R32_FLOAT[12]` | `tri_hoist_vs` | `0x00000000` | 1 | 0 (none) | 1 | `8AF862AD3F1C0ADB` |
| K6000 | 3 `hoisted_r32` | on | `R32_FLOAT[12]` | `tri_hoist_vs` | `0x00000000` | 1 | 0 (none) | 1 | `8AF862AD3F1C0ADB` |
| Intel | 1 `original` | off | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs` | `0x00000000` | 1 | 0 (none) | 1 | `9E8FA5E527CB4F11` |
| Intel | 1 `original` | on | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs` | `0x00000000` | 1 | 0 (none) | 1 | `9E8FA5E527CB4F11` |
| Intel | 2 `strip_rehash` | off | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs(strip_rehash)` | `0x00000000` | 1 | 0 (none) | 1 | `9E8FA5E527CB4F11` |
| Intel | 2 `strip_rehash` | on | `R32G32B32A32_FLOAT[3]` | `tri_orig_vs(strip_rehash)` | `0x00000000` | 1 | 0 (none) | 1 | `9E8FA5E527CB4F11` |
| Intel | 3 `hoisted_r32` | off | `R32_FLOAT[12]` | `tri_hoist_vs` | `0x00000000` | 1 | 0 (none) | 1 | `9E8FA5E527CB4F11` |
| Intel | 3 `hoisted_r32` | on | `R32_FLOAT[12]` | `tri_hoist_vs` | `0x00000000` | 1 | 0 (none) | 1 | `9E8FA5E527CB4F11` |

`device_removed=0x00000000` for every run; no timeout, crash or TDR.

### Channel sums and pixel classes

`sum_r`, `sum_g`, `sum_b` are 8-bit sums over all 512x512 pixels (262144
pixels); the triangle covers 73728 pixels and the clear covers 188416.

| Adapter | Mode | `sum_r` | `sum_g` | `sum_b` | `nonblack_pixels` | `nonzero_g_pixels` | `nonzero_b_pixels` |
|---|---|---|---|---|---|---|---|
| K6000 | 1 | 0 | 0 | 13369344 | 262144 | 0 | 262144 |
| K6000 | 2 | 6274040 | 0 | 9609216 | 261760 | 0 | 188416 |
| K6000 | 3 | 6274040 | 6260276 | 15869492 | 262144 | 73345 | 261761 |
| Intel | 1 | 6275912 | 6261757 | 15870973 | 262144 | 73345 | 261761 |
| Intel | 2 | 6275912 | 6261757 | 15870973 | 262144 | 73345 | 261761 |
| Intel | 3 | 6275912 | 6261757 | 15870973 | 262144 | 73345 | 261761 |

All three Intel modes have the identical digest `9E8FA5E527CB4F11`, i.e. the
stripped blob still executes the full vector load on Intel and the hoisted
blob reproduces it bit-for-bit. K6000 debug off and debug on have identical
digests in every mode.

### Mode 1 — original vector typed load (K6000 rejection on the graphics path)

- K6000: `CreateGraphicsPipelineState` returns `E_INVALIDARG`
  (`0x80070057`), independent of the debug layer. The demo issues no draw and
  clears the whole 512x512 target to dark blue: `sum_r=0`, `sum_g=0`,
  `sum_b=51*262144=13369344`, `nonblack_pixels=262144` (all pixels nonblack
  because blue is 51).
- With `--debug`, exactly one error is captured and attributed to mode 1's PSO
  creation:

  ```
  debug_msg: id=622 desc=ID3D12Device::CreateVertexShader: Shader uses new Typed UAV Load formats, but the device does not support this. To check for support, check device caps via the CheckFeatureSupport() API
  ```

- Intel: PSO accepted, zero debug errors, RGB triangle (digest
  `9E8FA5E527CB4F11`).
- **Conclusion:** the SFI0 `0x800` / `TypedUAVLoadAdditionalFormats` gate is
  enforced identically at `CreateGraphicsPipelineState` (vertex shader) as it
  is at compute PSO creation. The earlier SFI0 findings, which explicitly did
  not test graphics pipelines, extend to canonical graphics VS/PS pipelines.

### Mode 2 — SFI0 strip+rehash / wrong lowering (K6000 corruption, Intel control)

- Runtime strip: `strip_applied=1`, `strip_byte_offset=552`,
  `strip_patched_flags=0x4`, `strip_checksum_valid=1`. The same 716-byte
  original vector blob and the unchanged `R32G32B32A32_FLOAT[3]` view are
  used; only the SFI0 `0x800` bit was cleared and the DXBC checksum recomputed.
- K6000: PSO accepted (`0x00000000`), zero debug errors even with the debug
  layer enabled, draw issued. The image is not the RGB triangle and not the
  rejected clear: it is the degraded `(R, 0, 0)` triangle.
- Pixel classes in the K6000 mode 2 BMP (comparing against the clear
  `B=51,G=0,R=0`):
  - 73728 triangle pixels (same count as the correct triangle),
  - 73344 pure-red pixels `(R>0, G=0, B=0)` fading from red at the top vertex
    toward black at the bottom edge,
  - 384 pure-black pixels `(0, 0, 0)` inside the triangle near the bottom
    corners where the interpolated red rounds below 0.5,
  - 188416 clear pixels remaining, `nonzero_g_pixels=0` in the whole frame.
- The degraded output is literally component 0 of the original float4 color
  surviving as the red channel: the K6000 mode 2 red channel is identical to
  mode 3's red channel in **every** pixel (0 differing pixels), while G and B
  are lost. That matches the compute-path finding: raw first dword in
  component 0, components 1..2 zero, component 3 `1.0f` for the float family
  (`(1,0,0,1)`, `(0,0,0,1)`, `(0,0,0,1)` for red/green/blue vertices).
- Intel: *the same stripped blob with the same vector view and zero debug
  errors still draws the exact same RGB triangle as modes 1 and 3* (digest
  `9E8FA5E527CB4F11`). So the corruption is K6000-specific UMD behavior on the
  accepted-but-wrong blob, not a container/edit artifact.
- **Conclusion:** the SFI0-strip wrong-lowering finding extends end-to-end to
  graphics PSOs and vertex shaders and is visible as graphical corruption
  (red-to-black triangle) without device loss, crash, TDR, or rejection.

### Mode 3 — hoisted scalar R32 patch (K6000 and Intel correct)

- `tri_hoist_vs` (1000 bytes, `SFI0` flags `0x4`, no `0x800`, checksum valid)
  with `R32_FLOAT[12]` over the same 48 bytes: both adapters accept the PSO
  with `pso_hr=0x00000000`, zero debug errors, and draw the RGB triangle.
- K6000 mode 3 output: `sum_r=6274040`, `sum_g=6260276`, `sum_b=15869492`,
  `nonzero_g_pixels=73345`, `nonzero_b_pixels=261761`, digest
  `8AF862AD3F1C0ADB`.
- Relative to K6000 mode 2, mode 3 leaves the red channel bit-for-bit
  unchanged (`sum_r` equal, 0 differing red pixels) and restores G and B:
  every mode 2 triangle pixel had G=0 and B=0, while in mode 3 within the
  73728-pixel triangle 73345 pixels have G>0, 73345 have B>0 and 72962 have
  both >0 (the remaining edge/corner pixels near the bottom vertices still
  round one channel to 0; Intel's correct frame has the identical 72962
  both-nonzero triangle pixels). Relative to K6000 mode 1, the rejected clear
  is replaced by the drawn triangle (`sum_r` and `sum_g` become nonzero).
- **Cross-adapter comparison (K6000 mode 3 vs Intel mode 1):** 4738 of 262144
  pixels differ, every one by at most 1 LSB, in R (1872 pixels), G (1481) and B
  (1481); alpha differs in 0 pixels. This is fixed-function rasterization /
  interpolation rounding between the two implementations, not a typed-load
  semantic difference. The channel sums agree within 1872 (R) and 1481 (G, B).
  The triangle pixel count is identical (73728).
- **Conclusion:** the hoisted scalar-R32 shader + view remap that was proven
  bit-exact for compute PSOs also produces the correct graphics image on
  K6000 within baseline FL 11_0.

## Side-by-side summary

| | Intel UHD 630 (control) | K6000 (FL 11_0) |
|---|---|---|
| Mode 1 `original` | PSO ok, debug clean, RGB triangle | PSO rejected `0x80070057`; debug id 622; clear-only dark-blue frame |
| Mode 2 `strip_rehash` | PSO ok, debug clean, RGB triangle identical to mode 1 | PSO ok, zero debug errors, red-only triangle (`sum_g=0`, 73344 pure-red + 384 pure-black of 73728 triangle pixels) |
| Mode 3 `hoisted_r32` | PSO ok, debug clean, RGB triangle identical to mode 1 | PSO ok, zero debug errors, RGB triangle; G/B restored, red channel identical to mode 2, within 1 LSB of Intel |

## Visual verification

- `--headless --dump <file.bmp>` writes a top-down 32-bit BMP (RGBA readback
  rows swizzled to BMP BGRA), so the three modes can be opened directly:
  - K6000 mode 1: uniform dark blue.
  - K6000 mode 2: red at the top vertex fading to black at the bottom edge;
    left and right bottom vertices are black; no green or blue in the
    triangle.
  - K6000 mode 3 and Intel modes 1/2/3: red top vertex, green bottom-left
    vertex, blue bottom-right vertex, smooth RGB blend in the interior.
- Interactive window (`triangle_demo.exe --vendor ... --device ...`): title
  shows `mode N/3`, `PSO ok` or `PSO REJECTED hr=0x80070057 [debug 622]`;
  keys 1/2/3 switch live, Esc quits. `--frames N` was used to confirm the
  windowed swapchain path completes on both adapters (K6000 mode 1 rejected
  clear, modes 2/3 accepted; Intel all accepted) with exit code 0.

## Scope / limits

- Single 512x512 triangle, 48-byte UAV color buffer, one float4 -> scalar R32
  view remap at `FirstElement=0`, one VS/PS pipeline, no depth/blend/MSAA, no
  resize, no compute or texture paths in this demo.
- The lowered `tri_hoist_vs` blob is precompiled; this demo demonstrates the
  data path and validation behavior, not a DXBC/DXIL rewriter or proxy hook.
- The demo resolves D3D12 from System32 and does not exercise the proxy; the
  `D3D12_PROXY_DISABLE_PIX=1` setting in the driver is only for consistency
  with the probe driver.
- The SFI0 strip+rehash path is the authentic probe path (`0x800` cleared and
  checksum recomputed); other malformed variants (zero/drop/bad hash) are
  covered by the probe's SFI0 findings, not re-run here.
