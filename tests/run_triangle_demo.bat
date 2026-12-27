@echo off
rem Headless evidence driver for triangle_demo.exe (see tests\triangle_demo_design.md).
rem
rem Runs the three typed-UAV-load triangle modes with the debug layer off and on,
rem one process per (mode, debug), saving one BMP and one full stdout log per run
rem under <results>\cases and appending the RESULT lines to <results>\ledger.txt.
rem
rem Usage: run_triangle_demo.bat [bin-dir] [options]
rem   bin-dir           directory containing triangle_demo.exe (default ..\build\bin\Release)
rem   --vendor <0x....> adapter vendor id filter
rem   --device <0x....> adapter device id filter
rem   --mode <1|2|3>    run only this mode (default: all three)
rem   --results <dir>   results root (default <bin-dir>\..\..\caps_triangle_results)
rem   --timeout-ms <n>  per-GPU-wait timeout passed to the demo (default 5000)
rem
rem Modes:
rem   1 original vector typed load (K6000: PSO rejected E_INVALIDARG, debug 622)
rem   2 SFI0 strip+rehash          (K6000: accepted, red-only corruption)
rem   3 hoisted scalar R32         (patched: correct RGB triangle)
rem
rem Exit code: 0 all scheduled runs completed even if mode 1's PSO was rejected
rem (a rejected PSO is a documented outcome), 1 a process exited non-zero or did
rem not emit a RESULT line, 2 setup error.

setlocal EnableExtensions EnableDelayedExpansion

rem Always set for consistency with the probe driver.
set "D3D12_PROXY_DISABLE_PIX=1"

set "SCRIPT_DIR=%~dp0"
set "BIN_DIR="
set "ADAPTER_ARGS="
set "MODE_FILTER="
set "RESULTS_DIR="
set "TIMEOUT_ARGS="

:parse_args
if "%~1"=="" goto :args_done
set "ARG=%~1"
if /I "%ARG%"=="--vendor" (
    if "%~2"=="" goto :bad_args
    set "ADAPTER_ARGS=%ADAPTER_ARGS% --vendor %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--device" (
    if "%~2"=="" goto :bad_args
    set "ADAPTER_ARGS=%ADAPTER_ARGS% --device %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--mode" (
    if "%~2"=="" goto :bad_args
    set "MODE_FILTER=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--results" (
    if "%~2"=="" goto :bad_args
    set "RESULTS_DIR=%~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--timeout-ms" (
    if "%~2"=="" goto :bad_args
    set "TIMEOUT_ARGS=--timeout-ms %~2"
    shift
    shift
    goto :parse_args
)
if /I "%ARG%"=="--help" goto :usage
if /I "%ARG%"=="-h" goto :usage
if "%BIN_DIR%"=="" (
    set "BIN_DIR=%~1"
    shift
    goto :parse_args
)
echo ERROR: unknown argument: %~1
goto :bad_args

:usage
echo Usage: run_triangle_demo.bat [bin-dir] [--vendor 0x....] [--device 0x....]
echo                            [--mode 1^|2^|3] [--results dir] [--timeout-ms n]
exit /b 0

:bad_args
echo Usage: run_triangle_demo.bat [bin-dir] [--vendor 0x....] [--device 0x....]
echo                            [--mode 1^|2^|3] [--results dir] [--timeout-ms n]
exit /b 2

:args_done
if "%BIN_DIR%"=="" set "BIN_DIR=%SCRIPT_DIR%..\build\bin\Release"
if not exist "%BIN_DIR%\triangle_demo.exe" (
    echo ERROR: triangle_demo.exe not found in "%BIN_DIR%"
    exit /b 2
)
if "%RESULTS_DIR%"=="" set "RESULTS_DIR=%BIN_DIR%\..\..\caps_triangle_results"
set "CASES_DIR=%RESULTS_DIR%\cases"
if not exist "%RESULTS_DIR%" mkdir "%RESULTS_DIR%" >nul 2>&1
if not exist "%CASES_DIR%" mkdir "%CASES_DIR%" >nul 2>&1
if not exist "%RESULTS_DIR%" (
    echo ERROR: could not create results directory "%RESULTS_DIR%"
    exit /b 2
)

set "EXE=%BIN_DIR%\triangle_demo.exe"
set "LEDGER=%RESULTS_DIR%\ledger.txt"
set "RUN_COUNT=0"
set "FAIL_COUNT=0"

echo Running triangle_demo
echo Demo:    "%EXE%"
echo Results: "%RESULTS_DIR%"
echo Ledger:  "%LEDGER%"

if "%MODE_FILTER%"=="" (
    call :run_mode 1
    call :run_mode 2
    call :run_mode 3
) else (
    call :run_mode %MODE_FILTER%
)

echo.
echo Runs: %RUN_COUNT%  Failed: %FAIL_COUNT%
echo Ledger: "%LEDGER%"
if not "%FAIL_COUNT%"=="0" exit /b 1
exit /b 0

:run_mode
set "MODE=%~1"
if not "%MODE%"=="1" if not "%MODE%"=="2" if not "%MODE%"=="3" (
    echo ERROR: --mode must be 1, 2 or 3
    set /a FAIL_COUNT+=1
    exit /b 1
)
call :run_one %MODE% off
call :run_one %MODE% on
exit /b 0

:run_one
set "MODE=%~1"
set "DBG=%~2"
set "KEY=mode%MODE%_debug_%DBG%"
set "LOG=%CASES_DIR%\%KEY%.txt"
set "BMP=%CASES_DIR%\%KEY%.bmp"
set "DBG_ARG="
if /I "%DBG%"=="on" set "DBG_ARG=--debug"
"%EXE%" %ADAPTER_ARGS% --mode %MODE% %DBG_ARG% --headless --dump "%BMP%" %TIMEOUT_ARGS% >"%LOG%" 2>&1
set "RC=!ERRORLEVEL!"
set /a RUN_COUNT+=1
if not "!RC!"=="0" (
    echo [FAIL] %KEY% rc=!RC!
    >>"%LEDGER%" echo RESULT^|%KEY%^|FAIL^|HARNESS_ERROR^|triangle_demo exit code !RC!
    set /a FAIL_COUNT+=1
    exit /b 1
)
set "RESULT_LINE="
for /f "usebackq delims=" %%L in ("%LOG%") do (
    set "LINE=%%L"
    if "!RESULT_LINE!"=="" if "!LINE:~0,7!"=="RESULT|" set "RESULT_LINE=!LINE!"
)
if "!RESULT_LINE!"=="" (
    echo [FAIL] %KEY% rc=0 but no RESULT line in "%LOG%"
    >>"%LEDGER%" echo RESULT^|%KEY%^|FAIL^|HARNESS_ERROR^|missing RESULT line
    set /a FAIL_COUNT+=1
    exit /b 1
)
>>"%LEDGER%" echo !RESULT_LINE!
for /f "tokens=8,20,21,22,23,25 delims=|" %%A in ("!RESULT_LINE!") do (
    echo [OK] %KEY% %%A %%B %%C %%D %%E %%F
)
exit /b 0
