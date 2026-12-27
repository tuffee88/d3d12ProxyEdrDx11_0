# triangle_demo — canonical VS/PS typed-UAV-load triangle (design)

`tests/triangle_demo.exe` is a small standalone D3D12 graphics example that
makes the typed-UAV-load investigation results visible on screen. It is a
classic graphics pipeline triangle (POSITION vertex buffer -> vertex shader ->
pixel shader -> RTV) whose vertex shader fetches the per-vertex colors with a
typed UAV load. Nothing else is non-baseline FL 11_0.

It is a **demo, not part of the proxy or the probe matrix**:

- no proxy or E1/E2/SFI0/hoist case code is changed;
- it links `dxgi.lib`/`user32` only and resolves the three flat D3D12 exports
  (`D3D12CreateDevice`, `D3D12GetDebugInterface`,
  `D3D12SerializeRootSignature`) from System32 `d3d12.dll` via
  `LoadLibraryExW(..., LOAD_LIBRARY_SEARCH_SYSTEM32)`. That lets it run directly
  from `build\bin\Release\` (which also contains the proxy/test `d3d12.dll` and
  `d3d12_original.dll`) without loading the proxy. All other calls are COM
  interface methods.

It brings together the three findings:

1. **Baseline rejection** (`caps_probe_e1_findings.md` / `caps_probe_sfi0_findings.md`):
   multi-component typed UAV loads carry `SFI0` bit `0x800` and are rejected at
   PSO creation on K6000 (`E_INVALIDARG`, debug message 622).
2. **SFI0 strip+rehash = wrong lowering** (`caps_probe_sfi0_findings.md`):
   clearing `SFI0` `0x800` and recomputing the DXBC container checksum makes
   K6000 accept the PSO and execute a degraded raw-dword load path.
3. **R32 hoist patch** (`caps_probe_hoist_findings.md`): a precompiled
   scalar-R32 lowered shader plus an `R32_*` view remap over the same byte span
   restores correct semantics on K6000 within baseline FL 11_0.

## Modes

The window starts in mode 1; keys `1`/`2`/`3` switch mode, `Esc` quits. The
window title and console show the active mode's PSO status, HRESULT and debug
message IDs (e.g. `PSO REJECTED hr=0x80070057 [debug 622]`).

### Mode 1 — `original` (vector typed load)

- Vertex shader `tri_orig_vs` (`tests/shaders/triangle.hlsl`, `K_VECTOR=1`):
  ```hlsl
  RWBuffer<float4> src : register(u0);
  ...
  o.color = src[vid];
  ```
- View: `R32G32B32A32_FLOAT[3]`, 48 bytes, descriptor slot 0.
- Geometry: ordinary POSITION vertex buffer (3 `float3` positions) and a
  trivial pass-through pixel shader (`g_sh_tri_ps`).
- fxc stamps `SFI0` flags `0x804` (bit `0x800` =
  `TYPED_UAV_LOAD_ADDITIONAL_FORMATS`).
- **K6000:** `CreateGraphicsPipelineState` fails `E_INVALIDARG`
  (`0x80070057`); with `--debug`, debug message 622 from
  `ID3D12Device::CreateVertexShader` ("Shader uses new Typed UAV Load
  formats, but the device does not support this..."). The demo does not draw;
  it clears the target to dark blue `(0.0, 0.0, 0.2, 1.0)` and reports the
  rejection.
- **Intel UHD 630 (positive control):** PSO accepted, draws the RGB triangle.

This confirms the gate is the same for a graphics PSO / vertex shader as for
the compute PSOs in the probe (the SFI0 findings explicitly had not tested
`CreateGraphicsPipelineState`).

### Mode 2 — `strip_rehash` (authentic wrong lowering)

- Shader: a runtime copy of the **same** `tri_orig_vs` blob with:
  - `SFI0` flags `0x804 -> 0x4` (clear `0x800`; byte offset 552 in the
    716-byte blob),
  - DXBC container checksum recomputed and verified (`dxbc_strip.h`,
    `StripSfi0Rehash`).
- View: unchanged original `R32G32B32A32_FLOAT[3]` (slot 0). No lowered
  shader and no scalar view are involved.
- This mirrors the probe's `strip_rehash` mode. Clearing the bit without
  rehashing would be rejected as corrupt (debug 322); rehashing makes K6000
  accept the PSO with zero debug errors.
- **K6000:** PSO accepted, draw issued, no debug errors. The UMD executes the
  multi-component typed load on its degraded raw-dword path: per element it
  returns `(raw first dword, 0, 0, 1)` (components 1..2 zero; component 3
  `1.0f` for the float family). For the three float4 vertex colors:
  - red `(1,0,0,1)` -> `(1,0,0,1)`
  - green `(0,1,0,1)` -> `(0,0,0,1)`
  - blue `(0,0,1,1)` -> `(0,0,0,1)`
  The interpolated triangle therefore has only the red channel (red at the top
  vertex fading to black along the bottom edge) instead of the RGB gradient.
  No TDR, crash, or rejection.
- **Intel UHD 630:** the stripped blob still executes the full vector load;
  the triangle is pixel-identical to modes 1 and 3 (the corruption is
  K6000-specific, not an artifact of stripping the container).

### Mode 3 — `hoisted_r32` (patched/corrected)

- Vertex shader `tri_hoist_vs` (`K_HOIST=1`): precompiled lowered stand-in for
  a DXBC lowering pass:
  ```hlsl
  RWBuffer<float> src : register(u0);
  ...
  const uint base = vid * 4u;
  o.color = float4(src[base + 0u], src[base + 1u], src[base + 2u], src[base + 3u]);
  ```
- View: `R32_FLOAT[12]` over the same 48-byte color buffer (slot 1):
  `NumElements = 3 * 4`, `FirstElement = 0`, `StructureByteStride = 0`,
  `Flags` unchanged; byte span `3*16 == 12*4 == 48`.
- Lowered blob metadata: 1000 bytes, valid checksum, `SFI0` present with
  flags `0x4` (no `0x800` bit).
- Both views are created up front from the same UAV buffer; mode 3 binds the
  scalar view and the lowered PSO. This is the same view remap and lowered
  shader pairing as `HoistPatchR32` in `caps_probe.cpp`, just applied to a
  vertex shader and an `R32_FLOAT` color buffer.
- **Both adapters:** PSO accepted, zero debug errors, draws the RGB triangle.
- On K6000 the red-channel sum equals mode 2's exactly, while G and B are
  restored; the image matches Intel's reference within 1 LSB per channel
  (fixed-function interpolation/UNORM rounding differs slightly between the
  two rasterizers; see findings).

## Data layout / why colors, not positions

- The source buffer is 3 `float4` values (48 bytes): red, green, blue.
- Triangle positions come from a normal upload-heap vertex buffer (3 `float3`,
  NDC top `(0, 0.8, 0)`, bottom-left `(-0.75, -0.7, 0)`, bottom-right
  `(0.75, -0.7, 0)`), so geometry is always correct. Only the color load goes
  through the restricted typed UAV path.
- If vertex positions were stored in the restricted `float4` format, the
  degraded `(x, 0, 0, 1)` positions would collapse the triangle to a line
  instead of visibly corrupting it. Keeping positions in a classic vertex
  buffer makes both the corruption (red-only triangle) and the recovery
  (RGB triangle) easy to see.
- Color buffer contents are stored as `R32G32B32A32_FLOAT` so that component 0
  is already the float red value: mode 2 literally preserves only the first
  component.

## Code map

| File | Purpose |
|---|---|
| `tests/triangle_demo.cpp` | Standalone Win32/D3D12 app: args, adapter selection, device/debug layer, root signature, source color buffer + two UAV views, three PSOs, swapchain/window path, headless offscreen + readback/BMP/summary path, key handling, frame loop. |
| `tests/dxbc_strip.h` | Header-only minimal DXBC chunk parser, quirky DXBC checksum (MD5 with `num_bits`/`num_bits2` padding), `ReadSfi0Info`, and `StripSfi0Rehash`. Same algorithms as `tests/caps_probe.cpp`'s SFI0 helpers; kept separate so the demo is standalone. |
| `tests/shaders/triangle.hlsl` | `tri_orig_vs` (`K_VECTOR`), `tri_hoist_vs` (`K_HOIST`), `tri_ps` (`K_PS`). |
| `tests/shaders/build_shaders.bat` | Added three fxc invocations: `g_sh_tri_orig_vs` (`vs_5_0`), `g_sh_tri_hoist_vs` (`vs_5_0`), `g_sh_tri_ps` (`ps_5_0`). |
| `tests/generated/shaders_generated.h` | Regenerated checked-in blobs `g_sh_tri_orig_vs` (716 bytes), `g_sh_tri_hoist_vs` (1000 bytes), `g_sh_tri_ps` (520 bytes). Existing blobs unchanged. |
| `tests/run_triangle_demo.bat` | Headless evidence driver: modes 1..3 x debug off/on, one process per run, BMP + stdout log per run, durable `ledger.txt`. CRLF. |
| `tests/triangle_demo_findings.md` | Results on K6000 and Intel UHD 630, pixel-diff analysis, scope. |
| `tests/CMakeLists.txt` | New `triangle_demo` executable target (`dxgi`, `user32`; no `d3d12.lib` import). |

## Headless / automated mode

`--headless` (implied by `--dump <file.bmp>`) skips window and swapchain:
it creates a 512x512 `R8G8B8A8_UNORM` offscreen render target + RTV, renders
one frame of the selected mode, copies the texture to a READBACK buffer,
maps it, computes summary metrics, optionally writes a top-down 32-bit BMP
(rows swizzled RGBA -> BGRA), and prints one machine-readable line:

```
RESULT|mode=..|name=..|debug=0|1|adapter=VVVV:DDDD|view=..[N]|view_bytes=48|vs=..|vs_bytes=..|
orig_sfi0_present=..|orig_sfi0_flags=0x..|orig_checksum_valid=..|used_sfi0_present=..|
used_sfi0_flags=0x..|used_checksum_valid=..|strip_applied=..|strip_byte_offset=..|
strip_patched_flags=0x..|strip_checksum_valid=..|pso_hr=0x........|pso_accepted=..|
debug_errors=..|debug_ids=..|draw_issued=..|digest=16hex|sum_r=..|sum_g=..|sum_b=..|
nonblack_pixels=..|nonzero_g_pixels=..|nonzero_b_pixels=..|device_removed=0x........
```

- `digest` is FNV-1a over all RGBA readback bytes in row-major order.
- `sum_r/g/b` are 8-bit channel sums over the whole 512x512 frame. The clear
  color is dark blue `(0, 0, 0.2, 1)` (green = 0 on purpose):
  - rejected mode 1 on K6000: `sum_r=0, sum_g=0`, `sum_b=51*262144`;
  - degraded mode 2 on K6000: `sum_g=0` exactly (triangle has R only);
  - correct modes: `sum_r`, `sum_g` nonzero and roughly balanced, `sum_b`
    includes the blue clear background plus the triangle's blue channel.
- With `--debug`, the full set of per-mode PSO metadata is printed before the
  RESULT line, including `debug_msg: id=.. desc=..` for each error.

### CLI

```
triangle_demo.exe [--mode 1|2|3] [--vendor 0x10DE] [--device 0x103A]
                  [--debug] [--frames N] [--timeout-ms N]
                  [--headless] [--dump <file.bmp>]
```

- Default: interactive 512x512 window starting in mode 1; keys 1/2/3 switch
  mode, Esc quits. No window resize handling (fixed client size); the swapchain
  is 2-buffer FLIP_DISCARD `R8G8B8A8_UNORM`, rendering directly to backbuffer
  RTVs. `--frames N` exits after N presented frames (scripted check).
- `--vendor/--device`: PCI ID adapter filter (default first non-software
  D3D12 adapter). Prints the selected adapter banner.
- `--timeout-ms`: per-GPU-wait timeout, default 5000. Every wait uses a fence
  and checks `GetDeviceRemovedReason()`; a failure exits 2.
- Exit codes: 0 run completed (including the documented mode-1 PSO rejection),
  1 setup/argument error, 2 GPU timeout/device removed.

### Batch driver

```bat
rem Intel positive control
tests\run_triangle_demo.bat build\bin\Release --vendor 0x8086 --device 0x3E98 ^
  --results build\caps_triangle_results_intel

rem K6000
tests\run_triangle_demo.bat build\bin\Release --vendor 0x10DE --device 0x103A ^
  --results build\caps_triangle_results_k6000

rem single mode
tests\run_triangle_demo.bat build\bin\Release --vendor 0x10DE --device 0x103A --mode 3
```

The driver runs modes 1..3 x debug off/on (6 runs per adapter) and writes
`<results>\cases\mode<N>_debug_<off|on>.bmp` + `.txt` and `<results>\ledger.txt`.

## Manual interactive check

```bat
build\bin\Release\triangle_demo.exe --vendor 0x10DE --device 0x103A
```

- On K6000: mode 1 shows the dark-blue rejected screen and the title reports
  `PSO REJECTED hr=0x80070057`; press `2` -> red-to-black triangle (title
  `PSO ok`); press `3` -> RGB triangle (title `PSO ok`); press `1` again ->
  rejected. With `--debug` the console prints debug 622 for mode 1.
- On Intel UHD 630: modes 1, 2 and 3 all show the same RGB triangle.

## Expected results

| Mode | Intel UHD 630 (control) | K6000 (FL 11_0) |
|---|---|---|
| 1 `original` | PSO ok, debug clean, RGB triangle | PSO rejected `0x80070057`; debug on: id 622; clear-only rejected frame |
| 2 `strip_rehash` | PSO ok, debug clean, RGB triangle identical to mode 1 | PSO ok, zero debug errors; degraded `(R,0,0)` triangle: `sum_g=0`, 73728 differing pixels vs mode 3 |
| 3 `hoisted_r32` | PSO ok, debug clean, RGB triangle identical to mode 1 | PSO ok, zero debug errors; RGB triangle; G/B restored; within 1 LSB of Intel per channel |

Debug off and debug on must give identical pixels and PSO results (except debug
message capture only exists with the debug layer).

## Scope, non-goals, safety

- Demo only; no proxy behavior, no existing probe cases, and no new capability
  hoist. Mode 3 uses ordinary baseline FL 11_0 scalar typed loads.
- Single triangle, single 48-byte UAV buffer, one `R32G32B32A32_FLOAT ->
  R32_FLOAT` view remap at `FirstElement=0`, 512x512, no depth/blend/MSAA,
  no resize, no resource uploads after init. `D3D12_PROXY_DISABLE_PIX=1` is
  set by the batch driver for consistency with the probe.
- Not covered: actual DXBC/DXIL rewriting (the lowered `tri_hoist_vs` blob is a
  precompiled stand-in), textures/SRVs, compute pipelines in this demo,
  descriptor-heap copy interception, graphics PSOs beyond this single VS/PS
  triangle, FL 12_0 sub-32-bit formats, stores sharing the remapped view.
- The demo does not test the proxy itself; it resolves System32 `d3d12.dll`.

## Build / shader regeneration

```bat
tests\shaders\build_shaders.bat
cmake --build build --config Release --parallel
```

(Or use the VS2022 cmake executable. Keep batch files CRLF; the checked-in
`shaders_generated.h` is CRLF.)
