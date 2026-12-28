@echo off
rem Probe-only capability experiment for the typed-UAV "raw lowering" shader
rem patch idea. Stages a fresh fixture with the probe executable, the inbox
rem d3d12.dll loader, and the selected Agility D3D12Core.dll (plus matching
rem SDK layers when debug is requested), compiles its two cs_5_0 shaders at
rem run time with D3DCompiler_47.dll, and dispatches three cases:
rem   raw-shader_on_raw-view     (control)
rem   raw-shader_on_typed-view   (experiment: RWByteAddressBuffer shader
rem                               against an R32G32_UINT typed buffer UAV)
rem   typed-shader_on_typed-view (typed-UAV gate control)
rem Never loads the proxy DLL, never links d3d12.lib, and writes only under
rem the results root (fixture\*, shaders\*, probe_output.txt).
rem
rem Usage: run_typed_uav_raw_probe.bat [bin-dir] [options]
rem   bin-dir                  directory with typed_uav_raw_probe.exe
rem                            (default ..\build\bin\Release relative to this script)
rem   --d3d12core <path>       Agility D3D12Core.dll to stage (or env
rem                            TYPED_UAV_RAW_D3D12CORE / PSO_REPLAY_D3D12CORE)
rem   --sdklayers <path>       matching d3d12SDKLayers.dll (or env
rem                            TYPED_UAV_RAW_SDKLAYERS / PSO_REPLAY_SDKLAYERS, or
rem                            a d3d12SDKLayers.dll beside D3D12Core.dll)
rem   --sdk-version <n>        D3D12SDKVersion export value (default 608)
rem   --debug on|off           enable the D3D12 debug layer (default off)
rem   --luid <hex>             select the DXGI adapter by 64-bit adapter LUID
rem   --vendor <hex>           select the DXGI adapter by vendor id
rem   --device <hex>           select the DXGI adapter by device id
rem   --expect-result <label>  expected raw-on-typed verdict: any (default),
rem                            supported, supported-with-debug-errors,
rem                            wrong-output, runtime-error, rejected-at-pso
rem   --matrix                 run the raw-store/load address/format matrix mode
rem                            (single-thread ops, widths 1/2/4, raw/R32/UINT/
rem                            R32G32/R32G32B32A32/structured-8 views, small
rem                            and large view bounds) instead of the 3-case probe.
rem                            Reuse note: this mode closed the shape-8 raw-lowering
rem                            investigation. Raw typed-view accesses are byte-
rem                            addressed but on K6000 bounded to NumElements bytes
rem                            (so only the prefix survives; OOB ops silently drop
rem                            with no debug message), and dword splitting cannot
rem                            extend that bound. See the detailed comments in
rem                            typed_uav_raw_probe.cpp (RunMatrix) and the
rem                            "Deeper matrix" section of tests\pso_trace_findings.md.
rem                            Diagnostic evidence only, not a fix path.
rem   --results-root <dir>     output root (default
rem                            <bin-dir>\..\..\pso_replay_results\typed_uav_raw_probe)
rem
rem Exit code: 0 probe completed and controls passed, 1 control/execution/
rem expectation failure, 2 harness/setup error.

setlocal EnableExtensions

set "SCRIPT_DIR=%~dp0"
set "BIN_DIR="
set "RESULTS_ROOT="
set "D3D12CORE="
set "SDKLAYERS="
set "SDK_VERSION="
set "DEBUG_ARG=off"
set "EXTRA_ARGS="

:parse_args
if "%~1"=="" goto :args_done
set "ARG=%~1"
if /I "%ARG%"=="--results-root" (
    set "RESULTS_ROOT=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--d3d12core" (
    set "D3D12CORE=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--sdklayers" (
    set "SDKLAYERS=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--sdk-version" (
    set "SDK_VERSION=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--debug" (
    set "DEBUG_ARG=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--luid" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --luid %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--vendor" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --vendor %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--device" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --device %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--expect-result" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --expect-result %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--matrix" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --matrix"
    shift
    goto :parse_args
)
if not defined BIN_DIR if exist "%~1\*" (
    set "BIN_DIR=%~1"
    shift
    goto :parse_args
)
echo ERROR: unexpected argument: %~1
exit /b 2

:args_done
if not defined BIN_DIR set "BIN_DIR=%SCRIPT_DIR%..\build\bin\Release"
for %%I in ("%BIN_DIR%") do set "BIN_DIR=%%~fI"
if not defined D3D12CORE if defined TYPED_UAV_RAW_D3D12CORE set "D3D12CORE=%TYPED_UAV_RAW_D3D12CORE%"
if not defined D3D12CORE if defined PSO_REPLAY_D3D12CORE set "D3D12CORE=%PSO_REPLAY_D3D12CORE%"
if not defined D3D12CORE (
    echo ERROR: D3D12Core.dll path is required
    echo        pass --d3d12core ^<path^> pointing at the Agility D3D12Core.dll to probe
    exit /b 2
)
if not exist "%D3D12CORE%" (
    echo ERROR: Agility D3D12Core.dll not found: "%D3D12CORE%"
    exit /b 2
)
for %%I in ("%D3D12CORE%") do set "D3D12CORE=%%~fI"
for %%I in ("%D3D12CORE%") do set "D3D12CORE_DIR=%%~dpI"
if not defined SDKLAYERS if defined TYPED_UAV_RAW_SDKLAYERS set "SDKLAYERS=%TYPED_UAV_RAW_SDKLAYERS%"
if not defined SDKLAYERS if exist "%D3D12CORE_DIR%d3d12SDKLayers.dll" set "SDKLAYERS=%D3D12CORE_DIR%d3d12SDKLayers.dll"
if not defined SDKLAYERS if defined PSO_REPLAY_SDKLAYERS set "SDKLAYERS=%PSO_REPLAY_SDKLAYERS%"
if defined SDKLAYERS (
    if not exist "%SDKLAYERS%" (
        echo ERROR: SDK layers DLL not found: "%SDKLAYERS%"
        exit /b 2
    )
    for %%I in ("%SDKLAYERS%") do set "SDKLAYERS=%%~fI"
)
if not defined SDK_VERSION set "SDK_VERSION=608"
if not defined RESULTS_ROOT set "RESULTS_ROOT=%BIN_DIR%\..\..\pso_replay_results\typed_uav_raw_probe"
for %%I in ("%RESULTS_ROOT%") do set "RESULTS_ROOT=%%~fI"

set "PROBE_EXE=%BIN_DIR%\typed_uav_raw_probe.exe"
set "NATIVE_D3D12=%SystemRoot%\System32\d3d12.dll"
set "FIXTURE_DIR=%RESULTS_ROOT%\fixture"

if not exist "%PROBE_EXE%" (
    echo ERROR: probe executable not found: "%PROBE_EXE%"
    exit /b 2
)
if not exist "%NATIVE_D3D12%" (
    echo ERROR: native system d3d12.dll not found: "%NATIVE_D3D12%"
    exit /b 2
)

mkdir "%RESULTS_ROOT%" >nul 2>&1
if not exist "%RESULTS_ROOT%\" (
    echo ERROR: could not create results root "%RESULTS_ROOT%"
    exit /b 2
)
if exist "%FIXTURE_DIR%" rmdir /s /q "%FIXTURE_DIR%"
mkdir "%FIXTURE_DIR%\D3D12" >nul 2>&1
if not exist "%FIXTURE_DIR%\D3D12\" (
    echo ERROR: could not create fixture directory "%FIXTURE_DIR%"
    exit /b 2
)

copy /Y "%PROBE_EXE%" "%FIXTURE_DIR%\typed_uav_raw_probe.exe" >nul
if errorlevel 1 (
    echo ERROR: could not copy probe executable into fixture
    exit /b 2
)
copy /Y "%NATIVE_D3D12%" "%FIXTURE_DIR%\d3d12.dll" >nul
if errorlevel 1 (
    echo ERROR: could not copy inbox d3d12.dll into fixture
    exit /b 2
)
copy /Y "%D3D12CORE%" "%FIXTURE_DIR%\D3D12\D3D12Core.dll" >nul
if errorlevel 1 (
    echo ERROR: could not copy Agility D3D12Core.dll into fixture
    exit /b 2
)
if defined SDKLAYERS (
    copy /Y "%SDKLAYERS%" "%FIXTURE_DIR%\D3D12\d3d12SDKLayers.dll" >nul
    if errorlevel 1 (
        echo ERROR: could not copy Agility d3d12SDKLayers.dll into fixture
        exit /b 2
    )
)

echo Running typed-UAV raw-lowering capability probe
echo Binary:     "%BIN_DIR%"
echo D3D12Core:  "%D3D12CORE%"
if defined SDKLAYERS echo SDKlayers:  "%SDKLAYERS%"
echo Debug:      %DEBUG_ARG%
echo Fixture:    "%FIXTURE_DIR%"
echo Results:    "%RESULTS_ROOT%"
echo.

pushd "%FIXTURE_DIR%"
"%FIXTURE_DIR%\typed_uav_raw_probe.exe" --debug %DEBUG_ARG% --sdk-version %SDK_VERSION% %EXTRA_ARGS% --shader-dir "%RESULTS_ROOT%\shaders" > "%RESULTS_ROOT%\probe_output.txt" 2>&1
set "PROBE_RC=%ERRORLEVEL%"
popd
type "%RESULTS_ROOT%\probe_output.txt"
echo.
if "%PROBE_RC%"=="0" (
    echo [PASS] typed_uav_raw_probe
) else (
    echo [FAIL] typed_uav_raw_probe ^(exit %PROBE_RC%^)
)
exit /b %PROBE_RC%
