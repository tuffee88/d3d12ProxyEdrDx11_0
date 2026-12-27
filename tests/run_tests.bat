@echo off
setlocal EnableExtensions

rem Usage: run_tests.bat [build-dir] [--native]
rem   build-dir  Directory containing d3d12.dll, d3d12_original.dll and proxy_test.exe
rem              (default: ..\build\bin\Release relative to this script)
rem   --native   Use the real system32 d3d12.dll as d3d12_original.dll instead of
rem              the mock DLL. Requires a real DX12-capable adapter. Trace checks
rem              are skipped; HRESULT and proxy log checks are still performed.

set "SCRIPT_DIR=%~dp0"
set "USE_NATIVE=0"
set "BIN_DIR="

:parse_args
if "%~1"=="" goto :args_done
if /I "%~1"=="--native" (
    set "USE_NATIVE=1"
    shift
    goto :parse_args
)
if /I "%~1"=="native" (
    set "USE_NATIVE=1"
    shift
    goto :parse_args
)
if not defined BIN_DIR set "BIN_DIR=%~1"
shift
goto :parse_args

:args_done
if not defined BIN_DIR set "BIN_DIR=%SCRIPT_DIR%..\build\bin\Release"
for %%I in ("%BIN_DIR%") do set "BIN_DIR=%%~fI"

set "PROXY_DLL=%BIN_DIR%\d3d12.dll"
set "MOCK_DLL=%BIN_DIR%\d3d12_original.dll"
set "TEST_EXE=%BIN_DIR%\proxy_test.exe"

if not exist "%PROXY_DLL%" (
    echo ERROR: proxy DLL not found: "%PROXY_DLL%"
    exit /b 1
)
if "%USE_NATIVE%"=="0" if not exist "%MOCK_DLL%" (
    echo ERROR: mock original DLL not found: "%MOCK_DLL%"
    exit /b 1
)
if not exist "%TEST_EXE%" (
    echo ERROR: test program not found: "%TEST_EXE%"
    exit /b 1
)

set "NATIVE_D3D12=%SystemRoot%\System32\d3d12.dll"
set "NATIVE_D3D12CORE=%SystemRoot%\System32\d3d12core.dll"
if "%USE_NATIVE%"=="1" if not exist "%NATIVE_D3D12%" (
    echo ERROR: native system d3d12.dll not found: "%NATIVE_D3D12%"
    exit /b 1
)

set "TEST_ROOT=%TEMP%\d3d12_proxy_tests_%RANDOM%_%RANDOM%"
mkdir "%TEST_ROOT%" >nul 2>&1
if not exist "%TEST_ROOT%" (
    echo ERROR: could not create temporary test directory "%TEST_ROOT%"
    exit /b 1
)

echo Running d3d12 proxy tests
echo Binary directory: "%BIN_DIR%"
echo Fixture root:     "%TEST_ROOT%"
if "%USE_NATIVE%"=="1" (
    echo Test mode:      native system d3d12.dll
) else (
    echo Test mode:      mock d3d12_original.dll
)
echo.

set /a PASS_COUNT=0
set /a FAIL_COUNT=0

if "%USE_NATIVE%"=="1" goto :native_tests

rem name requested expect_hr expected_trace mock_max ini_featurelevel ini_logenabled log_check
call :run_case default_auto 12_0 S_OK "probe:12_0,probe:11_1,probe:11_0,create:11_0" 11_0 - - --expect-log
call :run_case auto_gpu_11_1 12_0 S_OK "probe:12_0,probe:11_1,create:11_1" 11_1 - - --expect-log
call :run_case auto_gpu_12_0 12_0 S_OK "probe:12_0,create:12_0" 12_0 - - --expect-log
call :run_case auto_no_probe_above_requested 11_0 S_OK "probe:11_0,create:11_0" 12_0 - - --expect-log
call :run_case pinned_11_0 12_0 S_OK "create:11_0" 11_0 11_0 - --expect-log
call :run_case pinned_failure 12_0 E_INVALIDARG "create:12_0" 11_0 12_0 - --expect-log
call :run_case invalid_ini_value 12_0 S_OK "probe:12_0,probe:11_1,probe:11_0,create:11_0" 11_0 garbage - --expect-log
call :run_case log_disabled 12_0 S_OK "probe:12_0,probe:11_1,probe:11_0,create:11_0" 11_0 - 0 --expect-no-log
call :run_case log_contents 12_0 S_OK "probe:12_0,probe:11_1,probe:11_0,create:11_0" 11_0 - - --expect-log
call :run_case no_supported_level 12_0 E_INVALIDARG "probe:12_0,probe:11_1,probe:11_0,create:11_0" none - - --expect-log
goto :tests_done

:native_tests
rem Native mode: no mock trace is produced, so expected_trace stays empty.
call :run_case native_auto_request_12_0 12_0 S_OK "" 11_0 - - "--expect-log --native"
call :run_case native_auto_request_11_0 11_0 S_OK "" 11_0 - - "--expect-log --native"
call :run_case native_pinned_11_0 12_0 S_OK "" 11_0 11_0 - "--expect-log --native"

:tests_done
echo.
echo Passed: %PASS_COUNT%  Failed: %FAIL_COUNT%

if defined KEEP_TEST_FILES (
    echo Kept fixtures in "%TEST_ROOT%"
) else (
    rmdir /s /q "%TEST_ROOT%" >nul 2>&1
)

if %FAIL_COUNT% gtr 0 exit /b 1
exit /b 0

:run_case
set "CASE_NAME=%~1"
set "CASE_REQUESTED=%~2"
set "CASE_EXPECT_HR=%~3"
set "CASE_EXPECT_TRACE=%~4"
set "CASE_MOCK_MAX=%~5"
set "CASE_INI_FL=%~6"
set "CASE_INI_LOG=%~7"
set "CASE_LOG_CHECK=%~8"

set "FIXTURE_DIR=%TEST_ROOT%\%CASE_NAME%"
mkdir "%FIXTURE_DIR%" >nul 2>&1

copy /Y "%PROXY_DLL%" "%FIXTURE_DIR%\d3d12.dll" >nul
if errorlevel 1 (
    echo [FAIL] %CASE_NAME%: could not copy proxy DLL into fixture
    set /a FAIL_COUNT+=1
    exit /b 0
)

if "%USE_NATIVE%"=="1" (
    copy /Y "%NATIVE_D3D12%" "%FIXTURE_DIR%\d3d12_original.dll" >nul
    if errorlevel 1 (
        echo [FAIL] %CASE_NAME%: could not copy native d3d12.dll into fixture
        set /a FAIL_COUNT+=1
        exit /b 0
    )
    if exist "%NATIVE_D3D12CORE%" copy /Y "%NATIVE_D3D12CORE%" "%FIXTURE_DIR%\d3d12core.dll" >nul
) else (
    copy /Y "%MOCK_DLL%" "%FIXTURE_DIR%\d3d12_original.dll" >nul
    if errorlevel 1 (
        echo [FAIL] %CASE_NAME%: could not copy mock DLL into fixture
        set /a FAIL_COUNT+=1
        exit /b 0
    )
)

if "%CASE_INI_FL%"=="-" if "%CASE_INI_LOG%"=="-" goto :ini_done
>>"%FIXTURE_DIR%\d3d12_proxy.ini" echo [Proxy]
if not "%CASE_INI_FL%"=="-" >>"%FIXTURE_DIR%\d3d12_proxy.ini" echo FeatureLevel=%CASE_INI_FL%
if not "%CASE_INI_LOG%"=="-" >>"%FIXTURE_DIR%\d3d12_proxy.ini" echo LogEnabled=%CASE_INI_LOG%
:ini_done

pushd "%FIXTURE_DIR%"
set "MOCK_MAX_FEATURE_LEVEL=%CASE_MOCK_MAX%"
set "MOCK_TRACE_FILE=mock_trace.txt"
set "D3D12_PROXY_DISABLE_PIX=1"
del /Q mock_trace.txt >nul 2>&1

if "%CASE_EXPECT_TRACE%"=="" (
    "%TEST_EXE%" --requested %CASE_REQUESTED% --expect-hr %CASE_EXPECT_HR% %CASE_LOG_CHECK% > test_output.txt 2>&1
) else (
    "%TEST_EXE%" --requested %CASE_REQUESTED% --expect-hr %CASE_EXPECT_HR% --expect-trace "%CASE_EXPECT_TRACE%" %CASE_LOG_CHECK% > test_output.txt 2>&1
)
set "TEST_RC=%ERRORLEVEL%"

if "%TEST_RC%"=="0" (
    echo [PASS] %CASE_NAME%
    set /a PASS_COUNT+=1
) else (
    echo [FAIL] %CASE_NAME% ^(exit code %TEST_RC%^)
    type test_output.txt
    set /a FAIL_COUNT+=1
)

popd
set "MOCK_MAX_FEATURE_LEVEL="
set "MOCK_TRACE_FILE="
set "D3D12_PROXY_DISABLE_PIX="
exit /b 0
