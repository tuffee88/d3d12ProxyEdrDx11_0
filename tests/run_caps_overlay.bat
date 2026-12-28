@echo off
rem E2 capability overlay driver: stages proxy fixtures under
rem build\caps_overlay_fixtures\<phase>\<name>, runs overlay_test.exe
rem (pure-logic mock device + real-device COM/override tests), then drives
rem run_caps_probe.bat --d3d12 proxy --proxy-dir for each matrix profile with
rem durable per-profile results under build\caps_overlay_results\<profile>.
rem
rem Usage: run_caps_overlay.bat [bin-dir] [options]
rem   bin-dir               directory with d3d12.dll, d3d12_original.dll,
rem                         overlay_test.exe and caps_probe.exe
rem                         (default ..\build\bin\Release relative to this script)
rem   --adapter <spec>      passed to caps_probe (auto default; use an explicit
rem                         filter on K6000 because the overlay ties every
rem                         adapter's reported max feature level)
rem   --vendor <0x....>     adapter vendor id filter (passed through)
rem   --device <0x....>     adapter device id filter (passed through)
rem   --phase <phase>       mock | real | matrix | all (default all)
rem   --profile <name>      restrict matrix/real fixtures to one profile:
rem                         unconfigured | fl12_label | fl12_typed_set | fl12_typed_32 | pso_trace | pso_dump
rem   --results-root <dir>  results root (default <bin-dir>\..\..\caps_overlay_results)
rem   --fixtures-root <dir> fixtures root (default <bin-dir>\..\..\caps_overlay_fixtures)
rem
rem Environment: KEEP_TEST_FILES=1 keeps the staged fixtures after the run.
rem Always sets D3D12_PROXY_DISABLE_PIX=1 (PIX crashes on proxy unload).
rem
rem Exit code: 0 all selected tests/matrices passed, 1 failure/harness error,
rem 2 setup missing.

setlocal EnableExtensions EnableDelayedExpansion

set "D3D12_PROXY_DISABLE_PIX=1"

set "SCRIPT_DIR=%~dp0"
set "BIN_DIR="
set "ADAPTER_ARGS=--adapter auto"
set "PHASE=all"
set "FILTER_PROFILE="
set "RESULTS_ROOT="
set "FIXTURE_ROOT="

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
if /I "%ARG%"=="--phase" (
    set "PHASE=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--profile" (
    set "FILTER_PROFILE=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--results-root" (
    set "RESULTS_ROOT=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--fixtures-root" (
    set "FIXTURE_ROOT=%~2"
    shift
    shift
    goto :parse_args
)
if not defined BIN_DIR set "BIN_DIR=%~1"
shift
goto :parse_args

:args_done
if not defined BIN_DIR set "BIN_DIR=%SCRIPT_DIR%..\build\bin\Release"
for %%I in ("%BIN_DIR%") do set "BIN_DIR=%%~fI"
if not defined RESULTS_ROOT set "RESULTS_ROOT=%BIN_DIR%\..\..\caps_overlay_results"
if not defined FIXTURE_ROOT set "FIXTURE_ROOT=%BIN_DIR%\..\..\caps_overlay_fixtures"
for %%I in ("%RESULTS_ROOT%") do set "RESULTS_ROOT=%%~fI"
for %%I in ("%FIXTURE_ROOT%") do set "FIXTURE_ROOT=%%~fI"

set "PROXY_DLL=%BIN_DIR%\d3d12.dll"
set "MOCK_DLL=%BIN_DIR%\d3d12_original.dll"
set "OVERLAY_EXE=%BIN_DIR%\overlay_test.exe"
set "CAPS_PROBE=%BIN_DIR%\caps_probe.exe"
set "PROBE_DRIVER=%SCRIPT_DIR%run_caps_probe.bat"
set "NATIVE_D3D12=%SystemRoot%\System32\d3d12.dll"
set "NATIVE_D3D12CORE=%SystemRoot%\System32\d3d12core.dll"

if not exist "%PROXY_DLL%" (
    echo ERROR: proxy DLL not found: "%PROXY_DLL%"
    exit /b 2
)
if not exist "%MOCK_DLL%" (
    echo ERROR: mock original DLL not found: "%MOCK_DLL%"
    exit /b 2
)
if not exist "%OVERLAY_EXE%" (
    echo ERROR: overlay_test.exe not found: "%OVERLAY_EXE%"
    exit /b 2
)
if not exist "%CAPS_PROBE%" (
    echo ERROR: caps_probe.exe not found: "%CAPS_PROBE%"
    exit /b 2
)
if not exist "%PROBE_DRIVER%" (
    echo ERROR: run_caps_probe.bat not found: "%PROBE_DRIVER%"
    exit /b 2
)
if not exist "%NATIVE_D3D12%" (
    echo ERROR: native system d3d12.dll not found: "%NATIVE_D3D12%"
    exit /b 2
)

if /I not "%PHASE%"=="mock" if /I not "%PHASE%"=="real" if /I not "%PHASE%"=="matrix" if /I not "%PHASE%"=="all" (
    echo ERROR: invalid --phase "%PHASE%" ^(expected mock^|real^|matrix^|all^)
    exit /b 2
)
if defined FILTER_PROFILE (
    set "PROFILE_KNOWN=0"
    for %%P in (unconfigured fl12_label fl12_typed_set fl12_typed_32 pso_trace pso_dump) do (
        if /I "%FILTER_PROFILE%"=="%%P" set "PROFILE_KNOWN=1"
    )
    if "!PROFILE_KNOWN!"=="0" (
        echo ERROR: invalid --profile "%FILTER_PROFILE%"
        exit /b 2
    )
)

mkdir "%RESULTS_ROOT%" >nul 2>&1
mkdir "%FIXTURE_ROOT%" >nul 2>&1
set "TESTS_DIR=%RESULTS_ROOT%\_tests"
mkdir "%TESTS_DIR%" >nul 2>&1
if not exist "%RESULTS_ROOT%\" (
    echo ERROR: could not create results root "%RESULTS_ROOT%"
    exit /b 2
)
if not exist "%FIXTURE_ROOT%\" (
    echo ERROR: could not create fixtures root "%FIXTURE_ROOT%"
    exit /b 2
)

set /a TEST_PASS=0
set /a TEST_FAIL=0
set /a MATRIX_PASS=0
set /a MATRIX_FAIL=0

echo Running caps overlay tests (E2)
echo Binary:   "%BIN_DIR%"
echo Fixtures: "%FIXTURE_ROOT%"
echo Results:  "%RESULTS_ROOT%"
echo Adapter:  %ADAPTER_ARGS%
echo Phase:    %PHASE%
if defined FILTER_PROFILE echo Profile:  %FILTER_PROFILE%
echo.

if /I "%PHASE%"=="mock" goto :run_mock_only
if /I "%PHASE%"=="real" goto :run_real_only
if /I "%PHASE%"=="matrix" goto :run_matrix_only

call :phase_mock
call :phase_real
call :phase_matrix
goto :summary

:run_mock_only
call :phase_mock
goto :summary

:run_real_only
call :phase_real
goto :summary

:run_matrix_only
call :phase_matrix
goto :summary

:summary
echo.
echo Tests passed: %TEST_PASS%  failed: %TEST_FAIL%
echo Matrix profiles passed: %MATRIX_PASS%  failed: %MATRIX_FAIL%

if defined KEEP_TEST_FILES (
    echo Kept fixtures in "%FIXTURE_ROOT%"
) else (
    rmdir /s /q "%FIXTURE_ROOT%" >nul 2>&1
)

set "EXIT_CODE=0"
if %TEST_FAIL% gtr 0 set "EXIT_CODE=1"
if %MATRIX_FAIL% gtr 0 set "EXIT_CODE=1"
if %TEST_PASS%==0 if %MATRIX_PASS%==0 if %TEST_FAIL%==0 if %MATRIX_FAIL%==0 set "EXIT_CODE=2"
exit /b %EXIT_CODE%

rem ===========================================================================
rem -- Phase: pure-logic mock device tests ------------------------------------
rem ===========================================================================
:phase_mock
echo == Phase: mock device (pure logic) ==
set "MOCK_RETURN_DEVICE=1"
set "MOCK_MAX_FEATURE_LEVEL=11_0"
if exist "%FIXTURE_ROOT%\mock" rmdir /s /q "%FIXTURE_ROOT%\mock"

rem mock_transparent: no INI at all (defaults, passthrough, no hook).
call :stage_mock "transparent"
call :run_overlay_test "transparent" "%FIXTURE_ROOT%\mock\transparent" "transparent" "off"
call :run_overlay_test "data_size_unknown" "%FIXTURE_ROOT%\mock\transparent" "data_size_unknown" "off"

rem mock_merge: all OPTIONS/FEATURE_LEVEL/FORMAT_SUPPORT overrides + CapsTrace.
call :stage_mock "merge"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo OverrideFeatureLevel=12_0
echo OverrideTypedUavLoad=1
echo OverrideTiledResourcesTier=2
echo OverrideMinPrecision=10bit
echo CapsTrace=1
) > "%FIXTURE_ROOT%\mock\merge\d3d12_proxy.ini"
call :run_overlay_test "merge_options" "%FIXTURE_ROOT%\mock\merge" "merge_options" "off"
call :run_overlay_test "caps_trace" "%FIXTURE_ROOT%\mock\merge" "caps_trace" "off"
call :run_overlay_test "feature_level" "%FIXTURE_ROOT%\mock\merge" "feature_level" "off"

rem mock_formats: explicit format list (names, DXGI_FORMAT_ prefix, numbers).
call :stage_mock "formats"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo OverrideTypedUavLoad=1
echo OverrideTypedUavLoadFormats=R32G32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT, R16_FLOAT, 17, A8_UNORM
) > "%FIXTURE_ROOT%\mock\formats\d3d12_proxy.ini"
call :run_overlay_test "formats_list" "%FIXTURE_ROOT%\mock\formats" "formats_list" "off"

rem mock_invalid: invalid values warn and fall back safely.
call :stage_mock "invalid"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo OverrideFeatureLevel=bogus
echo OverrideTypedUavLoad=maybe
echo OverrideTypedUavLoadFormats=R16_FLOAT,R32G32_FLOAT
echo OverrideTiledResourcesTier=9
echo OverrideMinPrecision=weird
echo CapsTrace=maybe
echo PsoTrace=maybe
echo PsoDump=maybe
echo StructuredUavPair=maybe
) > "%FIXTURE_ROOT%\mock\invalid\d3d12_proxy.ini"
call :run_overlay_test "config_warnings" "%FIXTURE_ROOT%\mock\invalid" "config_warnings" "off"

rem mock_pso: opt-in trace-only PSO/device-removed hooks, no capability overrides.
call :stage_mock "pso"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo PsoTrace=1
) > "%FIXTURE_ROOT%\mock\pso\d3d12_proxy.ini"
call :run_overlay_test "pso_trace" "%FIXTURE_ROOT%\mock\pso" "pso_trace" "off"

rem mock_pso_dump: opt-in failing PSO/shader/root-signature dump with default dir.
call :stage_mock "pso_dump"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo PsoTrace=1
echo PsoDump=1
) > "%FIXTURE_ROOT%\mock\pso_dump\d3d12_proxy.ini"
call :run_overlay_test "pso_dump" "%FIXTURE_ROOT%\mock\pso_dump" "pso_dump" "off"

rem mock_pso_dump_disabled: PsoDump requires PsoTrace.
call :stage_mock "pso_dump_disabled"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo PsoTrace=0
echo PsoDump=1
) > "%FIXTURE_ROOT%\mock\pso_dump_disabled\d3d12_proxy.ini"
call :run_overlay_test "pso_dump_disabled" "%FIXTURE_ROOT%\mock\pso_dump_disabled" "pso_dump_disabled" "off"

rem mock_pso_dump_dir_fail: dump directory creation failure is non-disruptive.
call :stage_mock "pso_dump_dir_fail"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo PsoTrace=1
echo PsoDump=1
echo PsoDumpDir=blocker.txt\pso_dump
) > "%FIXTURE_ROOT%\mock\pso_dump_dir_fail\d3d12_proxy.ini"
> "%FIXTURE_ROOT%\mock\pso_dump_dir_fail\blocker.txt" echo blocked
call :run_overlay_test "pso_dump_dir_fail" "%FIXTURE_ROOT%\mock\pso_dump_dir_fail" "pso_dump_dir_fail" "off"

rem mock_structured_uav_pair: opt-in structured UAV pairing only.
call :stage_mock "structured_uav_pair"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo StructuredUavPair=1
) > "%FIXTURE_ROOT%\mock\structured_uav_pair\d3d12_proxy.ini"
call :run_overlay_test "structured_uav_pair" "%FIXTURE_ROOT%\mock\structured_uav_pair" "structured_uav_pair" "off"

rem mock_structured_uav_pair_trace: structured UAV pairing coexists with PsoTrace.
call :stage_mock "structured_uav_pair_trace"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
echo StructuredUavPair=1
echo PsoTrace=1
) > "%FIXTURE_ROOT%\mock\structured_uav_pair_trace\d3d12_proxy.ini"
call :run_overlay_test "structured_uav_pair_trace" "%FIXTURE_ROOT%\mock\structured_uav_pair_trace" "structured_uav_pair_trace" "off"

set "MOCK_RETURN_DEVICE="
set "MOCK_MAX_FEATURE_LEVEL="
echo.
exit /b 0

:stage_mock
set "M_FIX=%FIXTURE_ROOT%\mock\%~1"
if exist "%M_FIX%" rmdir /s /q "%M_FIX%"
mkdir "%M_FIX%" >nul 2>&1
copy /Y "%PROXY_DLL%" "%M_FIX%\d3d12.dll" >nul
copy /Y "%MOCK_DLL%" "%M_FIX%\d3d12_original.dll" >nul
exit /b 0

rem ===========================================================================
rem -- Phase: real-device proxy tests -----------------------------------------
rem ===========================================================================
:phase_real
echo == Phase: real device ==
set "MOCK_RETURN_DEVICE="
set "MOCK_MAX_FEATURE_LEVEL="
if exist "%FIXTURE_ROOT%\real" rmdir /s /q "%FIXTURE_ROOT%\real"

if not defined FILTER_PROFILE call :stage_real "unconfigured"
if defined FILTER_PROFILE if /I "%FILTER_PROFILE%"=="unconfigured" call :stage_real "unconfigured"
if exist "%FIXTURE_ROOT%\real\unconfigured\d3d12_proxy.ini" (
    call :run_overlay_test "real_transparent_debug_off" "%FIXTURE_ROOT%\real\unconfigured" "real_transparent" "off"
    call :run_overlay_test "real_transparent_debug_on" "%FIXTURE_ROOT%\real\unconfigured" "real_transparent" "on"
)

if not defined FILTER_PROFILE call :stage_real "pso_trace"
if defined FILTER_PROFILE if /I "%FILTER_PROFILE%"=="pso_trace" call :stage_real "pso_trace"
if exist "%FIXTURE_ROOT%\real\pso_trace\d3d12_proxy.ini" (
    call :run_overlay_test "real_pso_trace_debug_off" "%FIXTURE_ROOT%\real\pso_trace" "real_pso_trace" "off"
    call :run_overlay_test "real_pso_trace_debug_on" "%FIXTURE_ROOT%\real\pso_trace" "real_pso_trace" "on"
)

if not defined FILTER_PROFILE call :stage_real "pso_dump"
if defined FILTER_PROFILE if /I "%FILTER_PROFILE%"=="pso_dump" call :stage_real "pso_dump"
if exist "%FIXTURE_ROOT%\real\pso_dump\d3d12_proxy.ini" (
    call :run_overlay_test "real_pso_dump_debug_off" "%FIXTURE_ROOT%\real\pso_dump" "real_pso_dump" "off"
    call :run_overlay_test "real_pso_dump_debug_on" "%FIXTURE_ROOT%\real\pso_dump" "real_pso_dump" "on"
)

if not defined FILTER_PROFILE call :stage_real "fl12_typed_set"
if defined FILTER_PROFILE if /I "%FILTER_PROFILE%"=="fl12_typed_set" call :stage_real "fl12_typed_set"
if exist "%FIXTURE_ROOT%\real\fl12_typed_set\d3d12_proxy.ini" (
    call :run_overlay_test "real_com_debug_off" "%FIXTURE_ROOT%\real\fl12_typed_set" "real_com" "off"
    call :run_overlay_test "real_com_debug_on" "%FIXTURE_ROOT%\real\fl12_typed_set" "real_com" "on"
    call :run_overlay_test "real_getdevice_debug_off" "%FIXTURE_ROOT%\real\fl12_typed_set" "real_getdevice" "off"
    call :run_overlay_test "real_getdevice_debug_on" "%FIXTURE_ROOT%\real\fl12_typed_set" "real_getdevice" "on"
    call :run_overlay_test "real_overrides_debug_off" "%FIXTURE_ROOT%\real\fl12_typed_set" "real_overrides" "off"
    call :run_overlay_test "real_overrides_debug_on" "%FIXTURE_ROOT%\real\fl12_typed_set" "real_overrides" "on"
)

echo.
exit /b 0

:stage_real
set "R_NAME=%~1"
set "R_FIX=%FIXTURE_ROOT%\real\%R_NAME%"
if exist "%R_FIX%" rmdir /s /q "%R_FIX%"
mkdir "%R_FIX%" >nul 2>&1
copy /Y "%PROXY_DLL%" "%R_FIX%\d3d12.dll" >nul
if errorlevel 1 (
    echo [FAIL] stage_real_%R_NAME%: could not copy proxy DLL
    set /a TEST_FAIL+=1
    exit /b 0
)
copy /Y "%NATIVE_D3D12%" "%R_FIX%\d3d12_original.dll" >nul
if errorlevel 1 (
    echo [FAIL] stage_real_%R_NAME%: could not copy native d3d12.dll
    set /a TEST_FAIL+=1
    exit /b 0
)
if exist "%NATIVE_D3D12CORE%" copy /Y "%NATIVE_D3D12CORE%" "%R_FIX%\d3d12core.dll" >nul
call :write_profile_ini "%R_NAME%" "%R_FIX%\d3d12_proxy.ini"
exit /b 0

:write_profile_ini
set "P_NAME=%~1"
set "P_FILE=%~2"
(
echo [Proxy]
echo FeatureLevel=auto
echo LogEnabled=1
if /I "%P_NAME%"=="fl12_label" echo OverrideFeatureLevel=12_0
if /I "%P_NAME%"=="fl12_typed_set" echo OverrideFeatureLevel=12_0
if /I "%P_NAME%"=="fl12_typed_set" echo OverrideTypedUavLoad=1
if /I "%P_NAME%"=="fl12_typed_set" echo OverrideTypedUavLoadFormats=set
if /I "%P_NAME%"=="fl12_typed_set" echo OverrideTiledResourcesTier=2
if /I "%P_NAME%"=="fl12_typed_set" echo OverrideMinPrecision=16bit
if /I "%P_NAME%"=="pso_trace" echo PsoTrace=1
if /I "%P_NAME%"=="pso_dump" echo PsoTrace=1
if /I "%P_NAME%"=="pso_dump" echo PsoDump=1
if /I "%P_NAME%"=="pso_dump" echo PsoDumpDir=%FIXTURE_ROOT%\real\%P_NAME%\abs_dump
if /I "%P_NAME%"=="fl12_typed_32" echo OverrideFeatureLevel=12_0
if /I "%P_NAME%"=="fl12_typed_32" echo OverrideTypedUavLoad=1
if /I "%P_NAME%"=="fl12_typed_32" echo OverrideTypedUavLoadFormats=R32_FLOAT,R32_UINT,R32_SINT,R32G32_FLOAT,R32G32_UINT,R32G32_SINT,R32G32B32A32_FLOAT,R32G32B32A32_UINT,R32G32B32A32_SINT
if /I "%P_NAME%"=="fl12_typed_32" echo OverrideTiledResourcesTier=2
) > "%P_FILE%"
exit /b 0

:run_overlay_test
set "OT_LABEL=%~1"
set "OT_FIXTURE=%~2"
set "OT_TEST=%~3"
set "OT_DEBUG=%~4"
set "OT_OUT=%TESTS_DIR%\%OT_LABEL%.out"
"%OVERLAY_EXE%" --proxy-dir "%OT_FIXTURE%" --test "%OT_TEST%" --debug %OT_DEBUG% > "%OT_OUT%" 2>&1
set "OT_RC=%ERRORLEVEL%"
if "%OT_RC%"=="0" (
    echo [PASS] %OT_LABEL%
    set /a TEST_PASS+=1
    exit /b 0
)
echo [FAIL] %OT_LABEL% ^(exit %OT_RC%^)
type "%OT_OUT%"
set /a TEST_FAIL+=1
exit /b 0

rem ===========================================================================
rem -- Phase: caps_probe overlay matrix ---------------------------------------
rem ===========================================================================
:phase_matrix
echo == Phase: caps_probe overlay matrix ==
set "MOCK_RETURN_DEVICE="
set "MOCK_MAX_FEATURE_LEVEL="
if not defined FILTER_PROFILE call :ensure_real_profile "unconfigured"
if not defined FILTER_PROFILE call :ensure_real_profile "fl12_label"
if not defined FILTER_PROFILE call :ensure_real_profile "fl12_typed_set"
if not defined FILTER_PROFILE call :ensure_real_profile "fl12_typed_32"
if defined FILTER_PROFILE call :ensure_real_profile "%FILTER_PROFILE%"

if not defined FILTER_PROFILE call :run_matrix_profile "unconfigured"
if not defined FILTER_PROFILE call :run_matrix_profile "fl12_label"
if not defined FILTER_PROFILE call :run_matrix_profile "fl12_typed_set"
if not defined FILTER_PROFILE call :run_matrix_profile "fl12_typed_32"
if defined FILTER_PROFILE call :run_matrix_profile "%FILTER_PROFILE%"
echo.
exit /b 0

:ensure_real_profile
if exist "%FIXTURE_ROOT%\real\%~1\d3d12_proxy.ini" exit /b 0
call :stage_real "%~1"
exit /b 0

:run_matrix_profile
set "MP_NAME=%~1"
set "MP_EXTRA="
if /I "%MP_NAME%"=="fl12_typed_set" set "MP_EXTRA=--all-formats"
if /I "%MP_NAME%"=="fl12_typed_32" set "MP_EXTRA=--all-formats --typed-32"
call "%PROBE_DRIVER%" "%BIN_DIR%" --d3d12 proxy --proxy-dir "%FIXTURE_ROOT%\real\%MP_NAME%" --results "%RESULTS_ROOT%\%MP_NAME%" %ADAPTER_ARGS% %MP_EXTRA%
set "MP_RC=%ERRORLEVEL%"
if "%MP_RC%"=="0" (
    echo [PASS] matrix_%MP_NAME%
    set /a MATRIX_PASS+=1
    exit /b 0
)
echo [FAIL] matrix_%MP_NAME% ^(exit %MP_RC%^)
set /a MATRIX_FAIL+=1
exit /b 0
