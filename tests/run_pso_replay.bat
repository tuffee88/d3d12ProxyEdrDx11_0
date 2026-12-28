@echo off
rem Probe-only offline replay of failed PSOs (compute and graphics) from a
rem PsoDump manifest. Stages a fresh fixture with the proxy DLL, the inbox
rem D3D12 loader, the game's application-local D3D12Core.dll (Agility SDK), and
rem the replay host (which exports D3D12SDKVersion/D3D12SDKPath), recreates the
rem captured root signature and descriptor, replays the dumped shader blobs
rem through CreateComputePipelineState or CreateGraphicsPipelineState, and
rem optionally captures D3D12 debug-layer messages. Never links d3d12.lib and
rem never modifies the source manifest or dump directory; all output stays
rem under the results root.
rem
rem Usage: run_pso_replay.bat [bin-dir] <manifest> [options]
rem   bin-dir              directory with d3d12.dll, overlay_test.exe and
rem                        pso_replay_host.exe
rem                        (default ..\build\bin\Release relative to this script)
rem   manifest             path to failed_pso_*.json from PsoDump
rem   --d3d12core <path>   Agility D3D12Core.dll to replay with (default:
rem                        <manifest dir>\..\D3D12\D3D12Core.dll, i.e. the
rem                        D3D12\D3D12Core.dll beside the game directory)
rem   --sdk-version <n>    D3D12SDKVersion exported by the replay host
rem                        (default 608, matching the game's D3D12Core.dll)
rem   --sdklayers <path>   matching d3d12SDKLayers.dll to stage next to the
rem                        fixture D3D12Core.dll (optional; needed for --debug on
rem                        when the game folder does not ship SDK layers)
rem   --debug on|off       enable the D3D12 debug layer before replay
rem   --shape-id <n>       replay a specific shape id (default: busiest compute shape)
rem   --all                replay every compute/graphics shape in manifest order
rem   --expect-hr <hex>    expected PSO HRESULT (default 0x80070057 E_INVALIDARG)
rem   --luid <hex>         select the DXGI adapter by 64-bit adapter LUID
rem   --vendor <hex>       select the DXGI adapter by vendor id
rem   --device <hex>       select the DXGI adapter by device id
rem   --structured-uav-pair on|off
rem                        write StructuredUavPair=<value> into the fixture ini
rem                        (default: unset; proxy default is off)
rem   --results-root <dir> output root (default <bin-dir>\..\..\pso_replay_results)
rem
rem On multi-GPU systems pass --luid or --vendor/--device matching the adapter
rem recorded in the game's PsoTrace log; otherwise the default DXGI adapter is
rem used.
rem
rem Exit code: 0 replay matched expected HRESULT, 1 mismatch/check failure,
rem 2 harness/setup/manifest error.

setlocal EnableExtensions

set "SCRIPT_DIR=%~dp0"
set "BIN_DIR="
set "MANIFEST="
set "RESULTS_ROOT="
set "D3D12CORE="
set "SDKLAYERS="
set "SDK_VERSION="
set "STRUCTURED_UAV_PAIR="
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
if /I "%ARG%"=="--sdk-version" (
    set "SDK_VERSION=%~2"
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
if /I "%ARG%"=="--debug" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --debug %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--shape-id" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --shape-id %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--all" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --all"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--expect-hr" (
    set "EXTRA_ARGS=%EXTRA_ARGS% --expect-hr %~2"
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
if /I "%ARG%"=="--structured-uav-pair" (
    set "STRUCTURED_UAV_PAIR=%~2"
    shift
    shift
    goto :parse_args
)
if not defined BIN_DIR if exist "%~1\*" (
    set "BIN_DIR=%~1"
    shift
    goto :parse_args
)
if not defined MANIFEST (
    set "MANIFEST=%~1"
    shift
    goto :parse_args
)
echo ERROR: unexpected argument: %~1
exit /b 2

:args_done
if not defined BIN_DIR set "BIN_DIR=%SCRIPT_DIR%..\build\bin\Release"
for %%I in ("%BIN_DIR%") do set "BIN_DIR=%%~fI"
if not defined MANIFEST (
    echo ERROR: manifest path is required
    echo usage: run_pso_replay.bat [bin-dir] ^<manifest^> [--d3d12core ^<path^>] [--sdk-version ^<n^>] [--sdklayers ^<path^>] [--debug on^|off] [--shape-id ^<n^>^|--all] [--expect-hr ^<hex^>] [--luid ^<hex^>] [--vendor ^<hex^>] [--device ^<hex^>] [--structured-uav-pair on^|off] [--results-root ^<dir^>]
    exit /b 2
)
if not exist "%MANIFEST%" (
    echo ERROR: manifest not found: "%MANIFEST%"
    exit /b 2
)
for %%I in ("%MANIFEST%") do set "MANIFEST=%%~fI"
for %%I in ("%MANIFEST%") do set "MANIFEST_DIR=%%~dpI"
if not defined D3D12CORE if defined PSO_REPLAY_D3D12CORE set "D3D12CORE=%PSO_REPLAY_D3D12CORE%"
if not defined D3D12CORE set "D3D12CORE=%MANIFEST_DIR%..\D3D12\D3D12Core.dll"
if not exist "%D3D12CORE%" (
    echo ERROR: Agility D3D12Core.dll not found: "%D3D12CORE%"
    echo        pass --d3d12core ^<path^> pointing at the D3D12\D3D12Core.dll used by the game
    exit /b 2
)
for %%I in ("%D3D12CORE%") do set "D3D12CORE=%%~fI"
for %%I in ("%D3D12CORE%") do set "D3D12CORE_DIR=%%~dpI"
if not defined SDKLAYERS if defined PSO_REPLAY_SDKLAYERS set "SDKLAYERS=%PSO_REPLAY_SDKLAYERS%"
if not defined SDKLAYERS if exist "%D3D12CORE_DIR%d3d12SDKLayers.dll" set "SDKLAYERS=%D3D12CORE_DIR%d3d12SDKLayers.dll"
if defined SDKLAYERS (
    if not exist "%SDKLAYERS%" (
        echo ERROR: SDK layers DLL not found: "%SDKLAYERS%"
        exit /b 2
    )
    for %%I in ("%SDKLAYERS%") do set "SDKLAYERS=%%~fI"
)
if defined SDK_VERSION set "PSO_REPLAY_SDK_VERSION=%SDK_VERSION%"
if not defined RESULTS_ROOT set "RESULTS_ROOT=%BIN_DIR%\..\..\pso_replay_results"
for %%I in ("%RESULTS_ROOT%") do set "RESULTS_ROOT=%%~fI"

set "PROXY_DLL=%BIN_DIR%\d3d12.dll"
set "HOST_EXE=%BIN_DIR%\pso_replay_host.exe"
set "NATIVE_D3D12=%SystemRoot%\System32\d3d12.dll"
set "FIXTURE_DIR=%RESULTS_ROOT%\fixture"

if not exist "%PROXY_DLL%" (
    echo ERROR: proxy DLL not found: "%PROXY_DLL%"
    exit /b 2
)
if not exist "%HOST_EXE%" (
    echo ERROR: pso_replay_host.exe not found: "%HOST_EXE%"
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

copy /Y "%PROXY_DLL%" "%FIXTURE_DIR%\d3d12.dll" >nul
if errorlevel 1 (
    echo ERROR: could not copy proxy DLL into fixture
    exit /b 2
)
copy /Y "%HOST_EXE%" "%FIXTURE_DIR%\pso_replay_host.exe" >nul
if errorlevel 1 (
    echo ERROR: could not copy replay host into fixture
    exit /b 2
)
copy /Y "%NATIVE_D3D12%" "%FIXTURE_DIR%\d3d12_original.dll" >nul
if errorlevel 1 (
    echo ERROR: could not copy native d3d12.dll into fixture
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
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo PsoTrace=0
echo PsoDump=0
if defined STRUCTURED_UAV_PAIR echo StructuredUavPair=%STRUCTURED_UAV_PAIR%
) > "%FIXTURE_DIR%\d3d12_proxy.ini"

set "D3D12_PROXY_DISABLE_PIX=1"
echo Running failed PSO replay
echo Binary:     "%BIN_DIR%"
echo Manifest:   "%MANIFEST%"
echo D3D12Core:  "%D3D12CORE%"
if defined SDKLAYERS echo SDKlayers:  "%SDKLAYERS%"
echo Fixture:    "%FIXTURE_DIR%"
echo Results:    "%RESULTS_ROOT%"
echo.

pushd "%FIXTURE_DIR%"
"%FIXTURE_DIR%\pso_replay_host.exe" --proxy-dir "%FIXTURE_DIR%" --test real_pso_dump_replay --manifest "%MANIFEST%" %EXTRA_ARGS% > "%RESULTS_ROOT%\replay_output.txt" 2>&1
set "REPLAY_RC=%ERRORLEVEL%"
popd
type "%RESULTS_ROOT%\replay_output.txt"
echo.
if "%REPLAY_RC%"=="0" (
    echo [PASS] real_pso_dump_replay
) else (
    echo [FAIL] real_pso_dump_replay ^(exit %REPLAY_RC%^)
)
exit /b %REPLAY_RC%
