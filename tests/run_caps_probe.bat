@echo off
rem E1 caps_probe driver: stateless, one process per case, durable ledger under
rem build\caps_results (see tests\caps_probe_design.md).
rem
rem Usage: run_caps_probe.bat [bin-dir] [options]
rem   bin-dir            directory containing caps_probe.exe (default ..\build\bin\Release)
rem   --adapter <spec>   auto (default) | index | substring
rem   --vendor <0x....>  adapter vendor id filter
rem   --device <0x....>  adapter device id filter
rem   --case <name>      run only this case (e.g. --case typed_load)
rem   --param <value>    with --case, run only this parameter (e.g. --param R16_FLOAT)
rem   --d3d12 <mode>     system (default) | proxy (fixture-local d3d12.dll)
rem   --proxy-dir <dir>  with --d3d12 proxy: directory containing the proxy d3d12.dll
rem   --all-formats      also schedule the individually-optional typed UAV formats
rem   --typed-32         focused 32-bit typed UAV format matrix only
rem   --sfi0-strip       SFI0-strip experiment matrix only (sfi0_strip case)
rem   --sfi0-mode <m>    with --sfi0-strip: restrict to one patch mode
rem   --sfi0-all-modes   with --sfi0-strip: also schedule zero_rehash, drop_rehash, bad_hash
rem   --hoist-patch      R32 hoist-patch POC matrix only (hoist_patch case)
rem   --hoist-patch-fl12  FL 12_0 mandatory sub-32-bit hoist POC matrix
rem   --tiled-functional functional Tiled Resources Tier 1 / Tier 2 probe matrix
rem   --tiled-dummy-poc  probe-only NULL-range dummy-tile substitution POC
rem   --fl12-raster      FL 12_0 UAV-only forced sample count and TIR probe matrix
rem   --gpu-validation   enable GPU-based validation (requires debug layer)
rem   --results <dir>    results root (default <bin-dir>\..\..\caps_results)
rem   --verify           exit non-zero on CONTRADICTS_REPORT / TDR as well
rem   --observe          force observe mode (default)
rem   --retry-crashed    re-run a case whose last run crashed the process/machine
rem   --list-adapters    print adapters and exit
rem
rem Exit code: 0 all scheduled cases completed in observe mode, 1 harness error /
rem CRASHED / verify-mode failure, 2 skipped (nothing run or setup missing).

setlocal EnableExtensions EnableDelayedExpansion

rem Always set: the PIX runtime crashes the process on proxy unload otherwise.
set "D3D12_PROXY_DISABLE_PIX=1"

set "SCRIPT_DIR=%~dp0"
set "BIN_DIR="
set "D3D12_MODE=system"
set "PROXY_DIR_ARG="
set "ADAPTER_ARGS=--adapter auto"
set "RESULTS_DIR="
set "ALL_FORMATS=0"
set "TYPED_32=0"
set "SFI0_STRIP=0"
set "SFI0_ALL_MODES=0"
set "SFI0_MODE_FILTER="
set "HOIST_PATCH=0"
set "HOIST_PATCH_FL12=0"
set "TILED_FUNCTIONAL=0"
set "TILED_DUMMY_POC=0"
set "FL12_RASTER=0"
set "GPU_VALIDATION=0"
set "VERIFY=0"
set "RETRY_CRASHED=0"
set "FILTER_CASE="
set "FILTER_PARAM="
set "DO_LIST=0"

:parse_args
if "%~1"=="" goto :args_done
set "ARG=%~1"
if /I "%ARG%"=="--adapter" (
    set "ADAPTER_ARGS=--adapter "%~2""
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--vendor" (
    set "ADAPTER_ARGS=%ADAPTER_ARGS% --vendor %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--device" (
    set "ADAPTER_ARGS=%ADAPTER_ARGS% --device %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--case" (
    set "FILTER_CASE=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--param" (
    set "FILTER_PARAM=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--results" (
    set "RESULTS_DIR=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--d3d12" (
    set "D3D12_MODE=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--proxy-dir" (
    set "PROXY_DIR_ARG=--proxy-dir "%~2""
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--all-formats" (
    set "ALL_FORMATS=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--typed-32" (
    set "TYPED_32=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--sfi0-strip" (
    set "SFI0_STRIP=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--sfi0-all-modes" (
    set "SFI0_ALL_MODES=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--sfi0-mode" (
    set "SFI0_MODE_FILTER=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--hoist-patch" (
    set "HOIST_PATCH=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--hoist-patch-fl12" (
    set "HOIST_PATCH_FL12=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--tiled-functional" (
    set "TILED_FUNCTIONAL=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--tiled-dummy-poc" (
    set "TILED_DUMMY_POC=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--fl12-raster" (
    set "FL12_RASTER=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--gpu-validation" (
    set "GPU_VALIDATION=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--verify" (
    set "VERIFY=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--observe" (
    set "VERIFY=0"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--retry-crashed" (
    set "RETRY_CRASHED=1"
    shift
    goto :parse_args
)
if /I "%ARG%"=="--list-adapters" (
    set "DO_LIST=1"
    shift
    goto :parse_args
)
if not defined BIN_DIR set "BIN_DIR=%~1"
shift
goto :parse_args

:args_done
if not defined BIN_DIR set "BIN_DIR=%SCRIPT_DIR%..\build\bin\Release"
for %%I in ("%BIN_DIR%") do set "BIN_DIR=%%~fI"
set "PROBE_EXE=%BIN_DIR%\caps_probe.exe"
if not exist "%PROBE_EXE%" (
    echo ERROR: caps_probe.exe not found: "%PROBE_EXE%"
    exit /b 2
)

if "%DO_LIST%"=="1" (
    "%PROBE_EXE%" --list-adapters --d3d12 %D3D12_MODE% %PROXY_DIR_ARG% %ADAPTER_ARGS%
    exit /b %ERRORLEVEL%
)

if not defined RESULTS_DIR set "RESULTS_DIR=%BIN_DIR%\..\..\caps_results"
for %%I in ("%RESULTS_DIR%") do set "RESULTS_DIR=%%~fI"
set "CASES_DIR=%RESULTS_DIR%\cases"
set "CONSOLE_DIR=%RESULTS_DIR%\console"
set "LEDGER=%RESULTS_DIR%\ledger.txt"
set "INPROGRESS=%RESULTS_DIR%\in_progress.txt"
mkdir "%RESULTS_DIR%" >nul 2>&1
mkdir "%CASES_DIR%" >nul 2>&1
mkdir "%CONSOLE_DIR%" >nul 2>&1
if not exist "%RESULTS_DIR%\" (
    echo ERROR: could not create results directory "%RESULTS_DIR%"
    exit /b 1
)

set "PROBE_EXTRA="
if "%GPU_VALIDATION%"=="1" set "PROBE_EXTRA=%PROBE_EXTRA% --gpu-validation"
if "%ALL_FORMATS%"=="1" set "PROBE_EXTRA=%PROBE_EXTRA% --all-formats"
set "PROBE_D3D12=--d3d12 %D3D12_MODE% %PROXY_DIR_ARG%"

set /a PASS_COUNT=0
set /a CONTRA_COUNT=0
set /a TDR_COUNT=0
set /a SKIP_COUNT=0
set /a HARNESS_COUNT=0
set /a CRASHED_COUNT=0
set "DEBUG_ON_AVAILABLE=1"

echo Running caps_probe (E1)
echo Probe:   "%PROBE_EXE%"
echo Results: "%RESULTS_DIR%"
echo Adapter: %ADAPTER_ARGS%
if "%ALL_FORMATS%"=="1" echo Formats: set + optional (all)
if "%TYPED_32%"=="1" echo Formats: 32-bit typed UAV focus
if "%SFI0_STRIP%"=="1" echo Formats: SFI0-strip experiment
if defined SFI0_MODE_FILTER echo SFI0:    mode %SFI0_MODE_FILTER% only
if "%HOIST_PATCH%"=="1" echo Formats: R32 hoist-patch POC
if "%HOIST_PATCH_FL12%"=="1" echo Formats: FL 12_0 sub-32-bit hoist-patch POC
if "%TILED_FUNCTIONAL%"=="1" echo Cases:   functional Tiled Resources Tier 1 / Tier 2 probes
if "%TILED_DUMMY_POC%"=="1" echo Cases:   probe-only NULL-range dummy-tile substitution POC
if "%FL12_RASTER%"=="1" echo Cases:   FL 12_0 UAV-only forced sample count and target-independent rasterization probes
if "%VERIFY%"=="1" echo Mode:    verify

rem -- Report an in-flight case from a previous run that never finished. -------
call :scan_last_run
if not defined LAST_RUN_KEY goto :crash_done
call :key_in_ledger "%LAST_RUN_KEY%"
if "%KEY_STATE%"=="1" goto :crash_done
if "%RETRY_CRASHED%"=="1" (
    echo [INFO] previous run stopped inside %LAST_RUN_KEY% ^(step %LAST_RUN_STEP%^); retrying
    goto :crash_done
)
>>"%LEDGER%" echo RESULT^|%LAST_RUN_KEY%^|CRASHED^|CRASHED^|last step %LAST_RUN_STEP%
echo [CRASHED] %LAST_RUN_KEY% step=%LAST_RUN_STEP%
set /a CRASHED_COUNT+=1
:crash_done

rem -- Preflight (no debug-layer dimension) -----------------------------------
call :run_case "adapters" "" "off" "adapters"
call :run_case "caps_baseline" "" "off" "caps_baseline"
call :run_case "level_above_max_rejected" "" "off" "level_above_max_rejected"
call :run_case "debug_available" "" "off" "debug_available"
call :run_case "requires_flag_check" "" "off" "requires_flag_check"
call :read_debug_available

if /I "%FILTER_CASE%"=="sfi0_strip" set "SFI0_STRIP=1"
if /I "%FILTER_CASE%"=="hoist_patch" set "HOIST_PATCH=1"
if /I "%FILTER_CASE%"=="hoist_patch_fl12" set "HOIST_PATCH_FL12=1"
if /I "%FILTER_CASE%"=="tiled_t1_baseline" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_nonpacked_mip" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_null" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_clamp_status" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_minmax" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_formats_arrays" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_bc_mapall" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_bc_packed_tail" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_bc_nevermapped_mip" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_bc_null_mip" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_bc_dummy_mapped_mip" set "TILED_FUNCTIONAL=1"
if /I "%FILTER_CASE%"=="tiled_t2_dummy_poc" set "TILED_DUMMY_POC=1"
if /I "%FILTER_CASE%"=="fl12_uav_forced_samples" set "FL12_RASTER=1"
if /I "%FILTER_CASE%"=="fl12_tir" set "FL12_RASTER=1"
if "%TYPED_32%"=="1" goto :typed_32_matrix
if "%SFI0_STRIP%"=="1" goto :sfi0_matrix
if "%HOIST_PATCH%"=="1" goto :hoist_matrix
if "%HOIST_PATCH_FL12%"=="1" goto :hoist_fl12_matrix
if "%TILED_FUNCTIONAL%"=="1" goto :tiled_functional_matrix
if "%TILED_DUMMY_POC%"=="1" goto :tiled_dummy_poc_matrix
if "%FL12_RASTER%"=="1" goto :fl12_raster_matrix

rem -- Controls + SM 6.0 -----------------------------------------------------
call :both "sm60_wave_pso" ""
call :both "sm60_wave_dispatch" ""
call :both "sm60_int64_dispatch" ""
call :both "minprec_min16_shader" ""
call :both "typed_store" "R32_FLOAT"
call :both "typed_load" "R32_FLOAT"
call :both "typed_load" "R16G16B16A16_FLOAT"

rem -- Supported-as-a-set typed UAV load matrix -------------------------------
call :both "typed_load" "R32G32B32A32_FLOAT"
call :both "typed_load" "R32G32B32A32_UINT"
call :both "typed_load" "R32G32B32A32_SINT"
call :both "typed_load" "R16G16B16A16_UINT"
call :both "typed_load" "R16G16B16A16_SINT"
call :both "typed_load" "R8G8B8A8_UNORM"
call :both "typed_load" "R8G8B8A8_UINT"
call :both "typed_load" "R8G8B8A8_SINT"
call :both "typed_load" "R16_FLOAT"
call :both "typed_load" "R16_UINT"
call :both "typed_load" "R16_SINT"
call :both "typed_load" "R8_UNORM"
call :both "typed_load" "R8_UINT"
call :both "typed_load" "R8_SINT"

rem -- Individually optional typed UAV load formats (only with --all-formats) --
if "%ALL_FORMATS%"=="1" (
    call :both "typed_load" "R16G16B16A16_UNORM"
    call :both "typed_load" "R16G16B16A16_SNORM"
    call :both "typed_load" "R32G32_FLOAT"
    call :both "typed_load" "R32G32_UINT"
    call :both "typed_load" "R32G32_SINT"
    call :both "typed_load" "R10G10B10A2_UNORM"
    call :both "typed_load" "R10G10B10A2_UINT"
    call :both "typed_load" "R11G11B10_FLOAT"
    call :both "typed_load" "R8G8B8A8_SNORM"
    call :both "typed_load" "R16G16_FLOAT"
    call :both "typed_load" "R16G16_UNORM"
    call :both "typed_load" "R16G16_UINT"
    call :both "typed_load" "R16G16_SNORM"
    call :both "typed_load" "R16G16_SINT"
    call :both "typed_load" "R8G8_UNORM"
    call :both "typed_load" "R8G8_UINT"
    call :both "typed_load" "R8G8_SNORM"
    call :both "typed_load" "R8G8_SINT"
    call :both "typed_load" "R16_UNORM"
    call :both "typed_load" "R16_SNORM"
    call :both "typed_load" "R8_SNORM"
    call :both "typed_load" "A8_UNORM"
    call :both "typed_load" "B5G6R5_UNORM"
    call :both "typed_load" "B5G5R5A1_UNORM"
    call :both "typed_load" "B4G4R4A4_UNORM"
)

rem -- UAV slot boundary cases ------------------------------------------------
call :both "uav_slots" "8"
call :both "uav_slots" "9"
call :both "uav_slots" "64"
call :both "uav_slots" "65"
call :both "unbounded_uav_range" ""

rem -- Report-only ------------------------------------------------------------
call :run_case "tiled_tier_check" "" "off" "tiled_tier_check_debug_off"
goto :summary

rem -- Focused 32-bit typed UAV format matrix (--typed-32) --------------------
:typed_32_matrix
call :both "typed_load" "R32_FLOAT"
call :both "typed_load" "R32_UINT"
call :both "typed_load" "R32_SINT"
call :both "typed_load" "R32G32_FLOAT"
call :both "typed_load" "R32G32_UINT"
call :both "typed_load" "R32G32_SINT"
call :both "typed_load" "R32G32B32A32_FLOAT"
call :both "typed_load" "R32G32B32A32_UINT"
call :both "typed_load" "R32G32B32A32_SINT"
goto :summary

rem -- SFI0-strip experiment matrix -------------------------------------------
rem One process per (format, mode, debug) variant. Default modes baseline,
rem strip, strip_rehash; --sfi0-all-modes adds zero_rehash/drop_rehash/bad_hash.
:sfi0_matrix
call :sfi0_format "R32G32_FLOAT"
call :sfi0_format "R32G32_UINT"
call :sfi0_format "R32G32_SINT"
call :sfi0_format "R32G32B32A32_FLOAT"
call :sfi0_format "R32G32B32A32_UINT"
call :sfi0_format "R32G32B32A32_SINT"
call :sfi0_format "R16G16B16A16_FLOAT"
call :sfi0_format "R16G16B16A16_UINT"
call :sfi0_format "R16G16B16A16_SINT"
call :sfi0_format "R8G8B8A8_UNORM"
call :sfi0_format "R8G8B8A8_UINT"
call :sfi0_format "R8G8B8A8_SINT"
goto :summary

:sfi0_format
call :sfi0_one "%~1" "baseline"
call :sfi0_one "%~1" "strip"
call :sfi0_one "%~1" "strip_rehash"
if "%SFI0_ALL_MODES%"=="1" (
    call :sfi0_one "%~1" "zero_rehash"
    call :sfi0_one "%~1" "drop_rehash"
    call :sfi0_one "%~1" "bad_hash"
)
exit /b 0

:sfi0_one
rem %1=format %2=mode
if defined SFI0_MODE_FILTER if /I not "%~2"=="%SFI0_MODE_FILTER%" exit /b 0
call :run_case "sfi0_strip" "%~1" "off" "sfi0_strip_%~1_%~2_debug_off" "--sfi0-mode %~2"
call :run_case "sfi0_strip" "%~1" "on" "sfi0_strip_%~1_%~2_debug_on" "--sfi0-mode %~2"
exit /b 0

rem -- R32 hoist-patch POC matrix --------------------------------------------
rem Scalar R32 identity controls + six 32-bit typed vector formats.
:hoist_matrix
call :both "hoist_patch" "R32_FLOAT"
call :both "hoist_patch" "R32_UINT"
call :both "hoist_patch" "R32_SINT"
call :both "hoist_patch" "R32G32_FLOAT"
call :both "hoist_patch" "R32G32_UINT"
call :both "hoist_patch" "R32G32_SINT"
call :both "hoist_patch" "R32G32B32A32_FLOAT"
call :both "hoist_patch" "R32G32B32A32_UINT"
call :both "hoist_patch" "R32G32B32A32_SINT"
goto :summary

rem -- FL 12_0 mandatory sub-32-bit hoist-patch POC matrix -------------------
rem All mandatory non-R32 typed-UAV-load formats (the 15-format set minus the
rem three R32G32B32A32 formats already covered by hoist_patch).
:hoist_fl12_matrix
call :both "hoist_patch_fl12" "R16G16B16A16_FLOAT"
call :both "hoist_patch_fl12" "R16G16B16A16_UINT"
call :both "hoist_patch_fl12" "R16G16B16A16_SINT"
call :both "hoist_patch_fl12" "R8G8B8A8_UNORM"
call :both "hoist_patch_fl12" "R8G8B8A8_UINT"
call :both "hoist_patch_fl12" "R8G8B8A8_SINT"
call :both "hoist_patch_fl12" "R16_FLOAT"
call :both "hoist_patch_fl12" "R16_UINT"
call :both "hoist_patch_fl12" "R16_SINT"
call :both "hoist_patch_fl12" "R8_UNORM"
call :both "hoist_patch_fl12" "R8_UINT"
call :both "hoist_patch_fl12" "R8_SINT"
goto :summary

rem -- Functional Tiled Resources Tier 1 / Tier 2 probes (--tiled-functional) --
:tiled_functional_matrix
call :both "tiled_t1_baseline" ""
call :both "tiled_t2_nonpacked_mip" ""
call :both "tiled_t2_null" ""
call :both "tiled_t2_clamp_status" ""
call :both "tiled_t2_minmax" ""
call :both "tiled_t2_formats_arrays" ""
call :both "tiled_t2_bc_mapall" ""
call :both "tiled_t2_bc_packed_tail" ""
call :both "tiled_t2_bc_nevermapped_mip" ""
call :both "tiled_t2_bc_null_mip" ""
call :both "tiled_t2_bc_dummy_mapped_mip" ""
goto :summary

rem -- Probe-only NULL-range dummy-tile substitution POC (--tiled-dummy-poc) --
:tiled_dummy_poc_matrix
call :both "tiled_t2_dummy_poc" ""
goto :summary

rem -- FL 12_0 mandatory raster rows (--fl12-raster) --------------------------
:fl12_raster_matrix
call :both "fl12_uav_forced_samples" ""
call :both "fl12_tir" ""
goto :summary

:summary
echo.
echo Passed: %PASS_COUNT%  Contradicts: %CONTRA_COUNT%  TDR: %TDR_COUNT%  Skipped: %SKIP_COUNT%  Harness: %HARNESS_COUNT%  Crashed: %CRASHED_COUNT%
echo Ledger: "%LEDGER%"

set "EXIT_CODE=0"
if %HARNESS_COUNT% gtr 0 set "EXIT_CODE=1"
if %CRASHED_COUNT% gtr 0 set "EXIT_CODE=1"
if "%VERIFY%"=="1" if %CONTRA_COUNT% gtr 0 set "EXIT_CODE=1"
if "%VERIFY%"=="1" if %TDR_COUNT% gtr 0 set "EXIT_CODE=1"
if %PASS_COUNT%==0 if %CONTRA_COUNT%==0 if %TDR_COUNT%==0 if %SKIP_COUNT%==0 if %HARNESS_COUNT%==0 if %CRASHED_COUNT%==0 set "EXIT_CODE=2"
exit /b %EXIT_CODE%

rem ===========================================================================
rem -- Run one case twice (debug off, then debug on) --------------------------
rem %1=case %2=param
:both
set "BOTH_KEY=%~1"
if not "%~2"=="" set "BOTH_KEY=%~1_%~2"
call :run_case "%~1" "%~2" "off" "%BOTH_KEY%_debug_off"
call :run_case "%~1" "%~2" "on" "%BOTH_KEY%_debug_on"
exit /b 0

rem -- Run one case -----------------------------------------------------------
rem %1=case %2=param %3=debug(off|on) %4=key [%5=extra probe args]
:run_case
set "CASE_NAME=%~1"
set "CASE_PARAM=%~2"
set "CASE_DEBUG=%~3"
set "KEY=%~4"
set "CASE_EXTRA=%~5"
if defined FILTER_CASE if /I not "%CASE_NAME%"=="%FILTER_CASE%" exit /b 0
if defined FILTER_PARAM if /I not "%CASE_PARAM%"=="%FILTER_PARAM%" exit /b 0

rem Debug layer known unavailable: record a durable skip without launching.
if /I "%CASE_DEBUG%"=="on" if "%DEBUG_ON_AVAILABLE%"=="0" (
    >>"%LEDGER%" echo RESULT^|%KEY%^|SKIP^|SKIPPED_DEBUG_UNAVAILABLE^|debug layer unavailable
    echo [SKIP] %KEY% ^(SKIPPED_DEBUG_UNAVAILABLE^)
    set /a SKIP_COUNT+=1
    exit /b 0
)

call :key_in_ledger "%KEY%"
if "%KEY_STATE%"=="1" (
    echo [SKIP] %KEY% ^(already in ledger^)
    set /a SKIP_COUNT+=1
    exit /b 0
)

set "PROBE_ARGS=--case "%CASE_NAME%" --key "%KEY%" --results "%RESULTS_DIR%" --debug %CASE_DEBUG% %PROBE_D3D12% %ADAPTER_ARGS% %PROBE_EXTRA% %CASE_EXTRA%"
if not "%CASE_PARAM%"=="" set "PROBE_ARGS=%PROBE_ARGS% --param "%CASE_PARAM%""
set "CONSOLE_FILE=%CONSOLE_DIR%\%KEY%.out"
"%PROBE_EXE%" %PROBE_ARGS% > "%CONSOLE_FILE%" 2>&1
set "PROBE_RC=%ERRORLEVEL%"

set "CASE_FILE=%CASES_DIR%\%KEY%.txt"
set "CASE_VERDICT="
set "CASE_CLASS="
set "CASE_DETAIL="
if exist "%CASE_FILE%" (
    for /f "usebackq tokens=1,* delims==" %%A in (`findstr /B /C:"verdict=" "%CASE_FILE%"`) do set "CASE_VERDICT=%%B"
    for /f "usebackq tokens=1,* delims==" %%A in (`findstr /B /C:"classification=" "%CASE_FILE%"`) do set "CASE_CLASS=%%B"
    for /f "usebackq tokens=1,* delims==" %%A in (`findstr /B /C:"detail=" "%CASE_FILE%"`) do set "CASE_DETAIL=%%B"
)

if not defined CASE_VERDICT goto :v_noresult
if /I "%CASE_VERDICT%"=="PASS" goto :v_pass
if /I "%CASE_VERDICT%"=="CONTRADICTS_REPORT" goto :v_contra
if /I "%CASE_VERDICT%"=="TDR" goto :v_tdr
if /I "%CASE_VERDICT%"=="SKIP" goto :v_skip
if /I "%CASE_VERDICT%"=="HARNESS_ERROR" goto :v_harness
goto :v_noresult

:v_pass
echo [PASS] %KEY% ^(%CASE_CLASS%^)
set /a PASS_COUNT+=1
exit /b 0

:v_contra
echo [FAIL] %KEY% CONTRADICTS_REPORT ^(%CASE_CLASS%^): !CASE_DETAIL!
set /a CONTRA_COUNT+=1
exit /b 0

:v_tdr
echo [TDR] %KEY% ^(%CASE_CLASS%^): !CASE_DETAIL!
set /a TDR_COUNT+=1
echo        waiting 3s for TDR recovery...
ping -n 4 127.0.0.1 >nul
exit /b 0

:v_skip
echo [SKIP] %KEY% ^(%CASE_CLASS%^)
set /a SKIP_COUNT+=1
exit /b 0

:v_harness
echo [FAIL] %KEY% HARNESS_ERROR ^(%CASE_CLASS%^): !CASE_DETAIL!
set /a HARNESS_COUNT+=1
exit /b 0

:v_noresult
rem No result file (or unknown verdict): the process died before FinishCase.
>>"%LEDGER%" echo RESULT^|%KEY%^|CRASHED^|CRASHED^|no result file exit=%PROBE_RC%
echo [CRASHED] %KEY% exit=%PROBE_RC% ^(no result file; see "%CONSOLE_FILE%"^)
set /a CRASHED_COUNT+=1
exit /b 0

rem -- Read debug_available preflight result ----------------------------------
:read_debug_available
set "DBG_FILE=%CASES_DIR%\debug_available.txt"
if not exist "%DBG_FILE%" exit /b 0
findstr /B /C:"classification=DEBUG_UNAVAILABLE" "%DBG_FILE%" >nul 2>&1
if not errorlevel 1 (
    set "DEBUG_ON_AVAILABLE=0"
    echo [INFO] debug layer unavailable; debug-on cases will be recorded as SKIPPED_DEBUG_UNAVAILABLE
)
exit /b 0

rem -- Ledger lookup: sets KEY_STATE=1 if the key is already recorded ---------
rem (a CRASHED entry is ignored when --retry-crashed is active)
:key_in_ledger
set "KEY_STATE=0"
if not exist "%LEDGER%" exit /b 0
findstr /B /C:"RESULT|%~1|" "%LEDGER%" >nul 2>&1
if errorlevel 1 exit /b 0
set "KEY_STATE=1"
if "%RETRY_CRASHED%"=="1" (
    findstr /B /C:"RESULT|%~1|CRASHED|" "%LEDGER%" >nul 2>&1
    if not errorlevel 1 set "KEY_STATE=0"
)
exit /b 0

rem -- Inspect in_progress.txt: an unmatched trailing RUN line is a crash -----
:scan_last_run
set "LAST_RUN_KEY="
set "LAST_RUN_STEP="
set "LAST_LINE="
if not exist "%INPROGRESS%" exit /b 0
for /f "usebackq tokens=1,* delims=:" %%A in (`findstr /n "^" "%INPROGRESS%"`) do set "LAST_LINE=%%B"
if not defined LAST_LINE exit /b 0
for /f "tokens=1,2,3" %%A in ("%LAST_LINE%") do (
    if /I "%%A"=="RUN" (
        set "LAST_RUN_KEY=%%B"
        set "LAST_RUN_STEP=%%C"
    )
)
exit /b 0
