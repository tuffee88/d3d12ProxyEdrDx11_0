# d3d12ProxyEdrDx11_0
Project using proxy function and dll forwarding to try and get Elden Ring running on *DX12* hardware with Feature level 11_0  

To be honest I just got really pissed that Elden Ring crashes with the famous WSOD (White Screen of Death) on my GPU,
I never imagined that I'd actually get something working :-)

So this is it:

- Some debugging revealed that in *my* case the white screen of death is caused by failing to properly initialize DX12 
- To be more specific: The game seems to call D3D12CreateDevice with a min required feature level of D3D_FEATURE_LEVEL_12 - which is greater than the max. supported feature level on my GPU (11_0)
- After that things go downhill fast (mainly because the game doesn't seem to perform proper error handling)...

This project tries to do the following in order to *maybe* get Elden Ring working for your old non-supported D3D_FEATURE_LEVEL_11_0/ 11_1 GPUs:
- provide a "fake" d3d12.dll that will be loaded instead of the real d3d12.dll by Elden Ring 
- the "fake" d3d12.dll just forwards all but one function call to the original d3d12.dll (renamed to d3d12_original.dll)
- the "fake" d3d12.dll provides a different implementation of the failing function call D3D12CreateDevice, which resolves a supported feature level and then calls the original D3D12CreateDevice function with the same parameters but that level instead of the unsupported one requested by the game
  - `FeatureLevel=auto` (default): uses the official D3D12 capability probe (`D3D12CreateDevice(..., ppDevice = nullptr)`, which creates no device) to find the highest supported feature level between the game's requested level and 11_0
  - `FeatureLevel=11_0` (or `11_1`, `12_0`, `12_1`, `12_2`): pins a specific level and skips the capability probe
  - This *usually* leads to successfull D3D12 init and - getting ingame on various GPUs


# How to try this out ?

1. Build this project with Visual Studio 2022 (v143 toolset, x64 target) using the included solution or CMake (see [Building](#building)) **OR** just grab the dll file from the Github release here:

   https://github.com/tuffee88/d3d12ProxyEdrDx11_0/releases

Steps 2 & 3 are now *OPTIONAL*: 
If d3d12_original.dll is not present in the game folder the system d3d12.dll (from system32) will be used.

2. *OPTIONAL*: Grab the real d3d12.dll and d3d12core.dll from your windows/system32 folder, place both dlls in the Elden Ring game folder (where eldenring.exe is located) 

3. *OPTIONAL*: RENAME the real d3d12.dll to d3d12_original.dll (the one inside the game folder, NOT the dll in windows/system32)
   - Note: If you don't have d3d12core.dll in windows/system32 just omit this dll - or update your Windows version (then perform the copy of both dlls again after updating)

4. Place the new "fake" d3d12.dll in the Elden Ring game folder (where eldenring.exe is located)

5. Disable EasyAnti-Cheat: 
   - Rename start_protected_game.exe to start_protected_game_original.exe 
   - Create a copy of eldenring.exe and rename this copy to start_protected_game.exe
     - Note that only offline play will work, not disabling EasyAnti-Cheat should result in a crash with a "untrusted system files" message (or similar) and might get you banned otherwise

6. Try to launch Elden Ring, now you should get past the white screen :-) 

# Configuration

The proxy reads an optional INI file named `d3d12_proxy.ini` located next to the proxy `d3d12.dll` (usually the game folder). If the file or individual keys are missing, defaults are used. See the included `d3d12_proxy.ini` for a ready-to-copy example:

```ini
[Proxy]
; auto = probe the highest supported level from the game's requested level down to 11_0
; or pin one of: 11_0, 11_1, 12_0, 12_1, 12_2
FeatureLevel=auto
; 1 = write d3d12_proxy.log next to the DLL, 0 = disable file logging (OutputDebugString still works)
LogEnabled=1
; relative paths are resolved against the DLL directory
LogFile=d3d12_proxy.log
; 1 = opt in to Microsoft PIX capture support when installed, 0 = never load PIX (default)
; (D3D12_PROXY_DISABLE_PIX=1 also disables PIX)
PixAttach=0
; Stage 0 tiled-resource tracing (trace-only, opt-in): 1 = log tiled-resource creation/mapping calls
TiledTrace=0
; PSO and device-removed tracing (trace-only, opt-in): 1 = log PSO creation
; results/descriptors/shaders and GetDeviceRemovedReason calls
PsoTrace=0
; 1 = dump unique shader/root-signature blobs and a failed-PSO manifest for failed PSOs (requires PsoTrace=1)
PsoDump=0
; relative paths resolve against the DLL directory (default pso_dump)
PsoDumpDir=pso_dump
; Experimental opt-in POC (default 0): substitute six whitelisted uint2 compute
; shaders with precompiled structured counterparts and rewrite matching
; R32G32_UINT buffer UAV descriptors to UNKNOWN stride 8. Changes shader/descriptor
; behavior; see tests/pso_trace_design.md for scope caveats.
;StructuredUavPair=0
; E2 capability overlay keys are documented in the sample d3d12_proxy.ini
; (OverrideFeatureLevel, OverrideTypedUavLoad, OverrideTypedUavLoadFormats,
;  OverrideTiledResourcesTier, OverrideMinPrecision, CapsTrace).
```

- `FeatureLevel=auto` reproduces the old behaviour on 11_0 GPUs but gives better results if your hardware supports a higher level.
- Pin a level (for example `FeatureLevel=11_0`) to skip capability probing entirely and always request exactly that level.
- `PixAttach=1` opts in to loading `WinPixGpuCapturer.dll` when PIX is installed; `PixAttach=0` (default) never loads it regardless of how the game was launched. `D3D12_PROXY_DISABLE_PIX=1` still forces PIX off as an environment-variable fallback.
- `TiledTrace=1` enables opt-in, trace-only `[tiled_trace]` logging for tiled-resource creation and mapping calls (plus `CheckFeatureSupport` tracing), per-subresource tiling entries, and per-resource mapped/explicit-NULL/never-mapped rollups emitted on pointer reuse and detach; it does not change behavior.
- `PsoTrace=1` enables opt-in, trace-only `[pso_trace]` logging for `CreateGraphicsPipelineState`/`CreateComputePipelineState` (HRESULT, descriptor fields, device identity, shader blob hash/container/chunks/SFI0 flag names, input/output semantic hints) and `GetDeviceRemovedReason` calls; it does not change behavior or return values. `CapsTrace=1` additionally logs all `D3D12_OPTIONS` fields.
- `PsoDump=1` (requires `PsoTrace=1`, otherwise it warns and stays disabled) writes diagnostic evidence only after a PSO creation call fails: unique shader blobs under `<PsoDumpDir>\shaders\<hash>_<bytes>.dxbc` (`.bin` for non-DXBC), captured root-signature blobs under `<PsoDumpDir>\rootsigs\<hash>_<bytes>.bin`, and a per-run `<PsoDumpDir>\failed_pso_<timestamp>.json` manifest with recreatable descriptor fields, first call/time/HRESULT, retry counts, shader hashes/files and root-signature identity/blob. Identical blobs are content-addressed and stored once; retries do not do per-retry disk I/O. Relative `PsoDumpDir` paths resolve against the DLL directory (default `pso_dump`). Dump failures only log a warning and never affect PSO return values. Dump files are local diagnostic evidence, not for commit.
- `StructuredUavPair=1` is an experimental, opt-in proxy POC for the six captured `uint2` compute shaders: it substitutes those exact CS blobs with embedded precompiled structured counterparts (no runtime `D3DCompiler_47` dependency) and rewrites matching `R32G32_UINT` buffer UAV descriptors created via `CreateUnorderedAccessView` to `DXGI_FORMAT_UNKNOWN` stride 8. It changes shader/descriptor behavior, is process-wide for matching descriptors, and does not cover root UAV descriptors or other formats; keep it off outside POC validation and see `tests/pso_trace_design.md` for scope/caveats.

# Logging

The proxy writes a timestamped log to `d3d12_proxy.log` in the DLL directory (truncated on each launch) and mirrors all lines to `OutputDebugString`. The log includes the loaded config, which original DLL was loaded, every capability probe, the resolved feature level and the final `D3D12CreateDevice` result. If the log file cannot be opened, the proxy keeps working and only uses `OutputDebugString`.

PIX runtime attachment is off by default (`PixAttach=0`). Set `PixAttach=1` in `d3d12_proxy.ini` to opt in to loading the optional PIX runtime. `D3D12_PROXY_DISABLE_PIX=1` still forces PIX off even when `PixAttach=1` (useful for tests or if PIX conflicts with other overlays).

# Building

## Visual Studio 2022

Open `d3d12ProxyTst.sln` in Visual Studio 2022 and build the `Release|x64` configuration (or run `msbuild d3d12ProxyTst.sln /p:Configuration=Release /p:Platform=x64`).

## CMake

```bat
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

The proxy DLL is written to `build\bin\Release\d3d12.dll`.

# Tests

The repository contains a self-contained test harness that verifies configuration loading, feature level probing/pinning and file logging without requiring a real GPU. It uses a mock `d3d12_original.dll` that simulates adapter capabilities and records every call.

After building with CMake (tests are built by default), run:

```bat
tests\run_tests.bat build\bin\Release
```

The batch file creates isolated fixture folders under `%TEMP%`, runs each scenario, prints `[PASS]`/`[FAIL]` per case and exits with a non-zero code if any scenario fails. Set `KEEP_TEST_FILES=1` to keep the fixture folders (including logs and mock traces) for inspection.

To run the same harness against the real system `d3d12.dll` instead of the mock (requires a DX12-capable adapter), pass `--native`:

```bat
tests\run_tests.bat build\bin\Release --native
```

In native mode the system32 `d3d12.dll` is copied into each fixture as `d3d12_original.dll` (together with `d3d12core.dll` if present) and real devices are created and released. Mock trace checks are skipped, while HRESULT and proxy log checks still apply.

# Hints
1. The WSOD is just a symptom and apparently has different causes - only try this if you exhausted all other possible causes any your GPU is the likely culprit
2. You'll need to disable EasyAnti-Cheat & Online-Play won't work, see instructions above
3. If you're having problems or are just interested how this works have a look at `d3d12_proxy.log` next to the proxy DLL or use DebugView (https://docs.microsoft.com/en-us/sysinternals/downloads/debugview) and watch the eventlog while launching Elden Ring, you should see debug messages from the proxy dll like this:

   D3D12CreateDevice - LoadLibrary Result: xxxx
   
   D3D12CreateDevice - Proxy function called !
   
   D3D12CreateDevice - Original function address queried
   
   D3D12CreateDevice - CallResult: xxx

   -> this is the return code of D3D12CreateDevice and can be used to check for error messages 
(see https://docs.microsoft.com/en-us/windows/win32/direct3ddxgi/dxgi-error)

4. If you're experiencing issues after passing the WSOD try running this game via Vulkan using vkd3d-proton (especially on AMD cards):
   - You can get Windows builds at: https://www.nexusmods.com/eldenring/mods/12
   - Replace d3d12_original.dll with the d3d12.dll from vkd3d-proton and try launching the game (see optional step 2/3)

# Notes
1. So far I've received success reports for the following GPUs: 
- Geforce: 940mx, 960m, 850m, 850mx, 670, 680, 690 750ti, 760, 770, 780, 780Ti, Tesla K40*, Quadro m1200
- Radeon: R9 280x, 270x, R7 370

2. According to user reports this works *for some cards* with Assassin's Creed Valhalla and Death Stranding and Far Cry 6 too
  - Feel free to give this a shot on other DX12 games that are requiring FEATURE_LEVEL_12_0 or 11_1 if you're stuck with a DX12 card that only supports FEATURE_LEVEL_11_0.
  - If this works for other games please let me know (add a comment to the pinned issues regarding support for other games) and I'll add a note to the README so other players can find this easier.
  - Beware that you might experience crashes or graphics glitches - sorry, but that's not something that can be fixed in the scope of this project. You may try to run this using Vulkan vkd3d-proton, which *might* fix the issues but usually has a performance penalty (see hint above).
     - Especially Assassin's Creed Valhalla might be unplayable due to frequent crashes (reports from Kepler/Maxwell 1.Gen cards). If this happens to you: Sorry, but I won't be able to fix these kinds of issues    
     - Far Cry 6 has currently only been reported to work with a Radeon r7 370 4gb card

3. The whole project is very likely not a good example how to do something like this, so use with caution ! 

4. Due to the function hooking techniques employed the Debug and Release binaries might exhibit different behaviour (see source comments for more details)
  - If you're having issues with the Debug build please always try the release build and vice-versa.

5. To debug render issues Microsoft PIX (https://devblogs.microsoft.com/pix/) should work (use the attach to process option; optionally set `PixAttach=1` in `d3d12_proxy.ini` to let the proxy load the PIX runtime)

6. ReShade should also work - if 1.) the system32 d3d12.dll is used (so no d3d12_original.dll in the game folder, omit setup steps 2,3) and 2.) Microsoft PIX support is not loaded (PIX attachment is off by default; if you explicitly enable it with `PixAttach=1` while PIX is installed, rename WinPixGpuCapturer.dll or set PixAttach=0 and ReShade should work)

I just thought this might be helpful for other people stuck on Nvidia GTX 6xx or 7xx series GPUs, no guarantees or anything !

# Known Issues
- You might see some screen flickering and/or incorrect fog rendering on Nvidia GPUs 
- There have been reports of frequent crashes ingame on AMD R7 GPUs

# Donate
If this helped you please consider donating some beer money (won't be used for Coffee, I promise)

[![Donate](https://img.shields.io/badge/Donate-PayPal-green.svg)](https://www.paypal.com/cgi-bin/webscr?cmd=_s-xclick&hosted_button_id=F2DK2UNHLCFHL)
