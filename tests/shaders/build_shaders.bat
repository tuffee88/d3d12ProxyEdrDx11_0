@echo off
rem Regenerates ..\generated\shaders_generated.h from the HLSL sources in this folder.
rem Dev-time only: caps_probe.exe uses the checked-in blobs and needs no shader compiler.
rem Override FXC_OVERRIDE / DXC_OVERRIDE to force a specific compiler path.
setlocal EnableExtensions

set "SCRIPT_DIR=%~dp0"
set "OUT_DIR=%SCRIPT_DIR%..\generated"
set "HEADER=%OUT_DIR%\shaders_generated.h"

set "FXC="
set "DXC="
if defined FXC_OVERRIDE set "FXC=%FXC_OVERRIDE%"
if defined DXC_OVERRIDE set "DXC=%DXC_OVERRIDE%"

set "SDKROOT=%ProgramFiles(x86)%\Windows Kits\10\bin"
for /f "delims=" %%D in ('dir /b /ad /o-n "%SDKROOT%" 2^>nul') do (
    if not defined FXC if exist "%SDKROOT%\%%D\x64\fxc.exe" set "FXC=%SDKROOT%\%%D\x64\fxc.exe"
    if not defined DXC if exist "%SDKROOT%\%%D\x64\dxc.exe" set "DXC=%SDKROOT%\%%D\x64\dxc.exe"
)
if not defined DXC if defined VULKAN_SDK if exist "%VULKAN_SDK%\bin\dxc.exe" set "DXC=%VULKAN_SDK%\bin\dxc.exe"

if not defined FXC (
    echo ERROR: fxc.exe not found
    exit /b 1
)
if not defined DXC (
    echo ERROR: dxc.exe not found
    exit /b 1
)
echo fxc: "%FXC%"
echo dxc: "%DXC%"

set "TMPH=%TEMP%\caps_shaders_%RANDOM%_%RANDOM%"
mkdir "%TMPH%" >nul 2>&1
if not exist "%TMPH%" (
    echo ERROR: could not create temporary directory "%TMPH%"
    exit /b 1
)
mkdir "%OUT_DIR%" >nul 2>&1

call :fxc g_sh_typed_store_f1 cs_5_0 store_f1.h typed_store.hlsl /D "K_F1=1"
call :fxc g_sh_typed_store_f2 cs_5_0 store_f2.h typed_store.hlsl /D "K_F2=1"
call :fxc g_sh_typed_store_f3 cs_5_0 store_f3.h typed_store.hlsl /D "K_F3=1"
call :fxc g_sh_typed_store_f4 cs_5_0 store_f4.h typed_store.hlsl /D "K_F4=1"
call :fxc g_sh_typed_store_u1 cs_5_0 store_u1.h typed_store.hlsl /D "K_U1=1"
call :fxc g_sh_typed_store_u2 cs_5_0 store_u2.h typed_store.hlsl /D "K_U2=1"
call :fxc g_sh_typed_store_u4 cs_5_0 store_u4.h typed_store.hlsl /D "K_U4=1"
call :fxc g_sh_typed_store_i1 cs_5_0 store_i1.h typed_store.hlsl /D "K_I1=1"
call :fxc g_sh_typed_store_i2 cs_5_0 store_i2.h typed_store.hlsl /D "K_I2=1"
call :fxc g_sh_typed_store_i4 cs_5_0 store_i4.h typed_store.hlsl /D "K_I4=1"
call :fxc g_sh_typed_load_f1 cs_5_0 load_f1.h typed_load.hlsl /D "K_F1=1"
call :fxc g_sh_typed_load_f2 cs_5_0 load_f2.h typed_load.hlsl /D "K_F2=1"
call :fxc g_sh_typed_load_f3 cs_5_0 load_f3.h typed_load.hlsl /D "K_F3=1"
call :fxc g_sh_typed_load_f4 cs_5_0 load_f4.h typed_load.hlsl /D "K_F4=1"
call :fxc g_sh_typed_load_u1 cs_5_0 load_u1.h typed_load.hlsl /D "K_U1=1"
call :fxc g_sh_typed_load_u2 cs_5_0 load_u2.h typed_load.hlsl /D "K_U2=1"
call :fxc g_sh_typed_load_u4 cs_5_0 load_u4.h typed_load.hlsl /D "K_U4=1"
call :fxc g_sh_typed_load_i1 cs_5_0 load_i1.h typed_load.hlsl /D "K_I1=1"
call :fxc g_sh_typed_load_i2 cs_5_0 load_i2.h typed_load.hlsl /D "K_I2=1"
call :fxc g_sh_typed_load_i4 cs_5_0 load_i4.h typed_load.hlsl /D "K_I4=1"
call :fxc g_sh_hoist_f2 cs_5_0 hoist_f2.h typed_load_r32.hlsl /D "K_F2=1"
call :fxc g_sh_hoist_f4 cs_5_0 hoist_f4.h typed_load_r32.hlsl /D "K_F4=1"
call :fxc g_sh_hoist_u2 cs_5_0 hoist_u2.h typed_load_r32.hlsl /D "K_U2=1"
call :fxc g_sh_hoist_u4 cs_5_0 hoist_u4.h typed_load_r32.hlsl /D "K_U4=1"
call :fxc g_sh_hoist_i2 cs_5_0 hoist_i2.h typed_load_r32.hlsl /D "K_I2=1"
call :fxc g_sh_hoist_i4 cs_5_0 hoist_i4.h typed_load_r32.hlsl /D "K_I4=1"
call :fxc g_sh_hoist_fl12_r16g16b16a16_f cs_5_0 hoist_fl12_r16g16b16a16_f.h typed_load_fl12.hlsl /D "K_R16G16B16A16_FLOAT=1"
call :fxc g_sh_hoist_fl12_r16g16b16a16_u cs_5_0 hoist_fl12_r16g16b16a16_u.h typed_load_fl12.hlsl /D "K_R16G16B16A16_UINT=1"
call :fxc g_sh_hoist_fl12_r16g16b16a16_i cs_5_0 hoist_fl12_r16g16b16a16_i.h typed_load_fl12.hlsl /D "K_R16G16B16A16_SINT=1"
call :fxc g_sh_hoist_fl12_r8g8b8a8_unorm cs_5_0 hoist_fl12_r8g8b8a8_unorm.h typed_load_fl12.hlsl /D "K_R8G8B8A8_UNORM=1"
call :fxc g_sh_hoist_fl12_r8g8b8a8_u cs_5_0 hoist_fl12_r8g8b8a8_u.h typed_load_fl12.hlsl /D "K_R8G8B8A8_UINT=1"
call :fxc g_sh_hoist_fl12_r8g8b8a8_i cs_5_0 hoist_fl12_r8g8b8a8_i.h typed_load_fl12.hlsl /D "K_R8G8B8A8_SINT=1"
call :fxc g_sh_hoist_fl12_r16_f cs_5_0 hoist_fl12_r16_f.h typed_load_fl12.hlsl /D "K_R16_FLOAT=1"
call :fxc g_sh_hoist_fl12_r16_u cs_5_0 hoist_fl12_r16_u.h typed_load_fl12.hlsl /D "K_R16_UINT=1"
call :fxc g_sh_hoist_fl12_r16_i cs_5_0 hoist_fl12_r16_i.h typed_load_fl12.hlsl /D "K_R16_SINT=1"
call :fxc g_sh_hoist_fl12_r8_unorm cs_5_0 hoist_fl12_r8_unorm.h typed_load_fl12.hlsl /D "K_R8_UNORM=1"
call :fxc g_sh_hoist_fl12_r8_u cs_5_0 hoist_fl12_r8_u.h typed_load_fl12.hlsl /D "K_R8_UINT=1"
call :fxc g_sh_hoist_fl12_r8_i cs_5_0 hoist_fl12_r8_i.h typed_load_fl12.hlsl /D "K_R8_SINT=1"
call :fxc g_sh_tri_orig_vs vs_5_0 tri_orig_vs.h triangle.hlsl /D "K_VECTOR=1"
call :fxc g_sh_tri_hoist_vs vs_5_0 tri_hoist_vs.h triangle.hlsl /D "K_HOIST=1"
call :fxc g_sh_tri_ps ps_5_0 tri_ps.h triangle.hlsl /D "K_PS=1"
call :fxc g_sh_minprec cs_5_0 minprec.h minprec.hlsl
call :fxc g_sh_unbounded cs_5_1 unbounded.h unbounded.hlsl /enable_unbounded_descriptor_tables
call :fxc g_sh_uav_slots_8 cs_5_0 uav_slots_8.h uav_slots.hlsl /D "UINPUTS=7"
call :fxc g_sh_uav_slots_9 cs_5_0 uav_slots_9.h uav_slots.hlsl /D "UINPUTS=8"
call :fxc g_sh_uav_slots_64 cs_5_1 uav_slots_64.h uav_slots.hlsl /D "UINPUTS=63"
call :fxc g_sh_uav_slots_65 cs_5_1 uav_slots_65.h uav_slots.hlsl /D "UINPUTS=64"
call :fxc g_sh_tiled_sample cs_5_0 zz_tiled_sample.h tiled_sample.hlsl
call :fxc g_sh_tiled_sample_array cs_5_0 zz_tiled_sample_array.h tiled_sample_array.hlsl
call :fxc g_sh_tiled_sample_plain cs_5_0 zz_tiled_sample_plain.h tiled_sample_plain.hlsl
call :fxc g_sh_tiled_load_mip cs_5_0 zz_tiled_load_mip.h tiled_load_mip.hlsl
call :fxc g_sh_tiled_sample_array_plain cs_5_0 zz_tiled_sample_array_plain.h tiled_sample_array_plain.hlsl
call :fxc g_sh_tiled_write cs_5_0 zz_tiled_write.h tiled_write.hlsl
call :fxc g_sh_tiled_fullscreen_vs vs_5_0 zz_tiled_fullscreen_vs.h tiled_fullscreen_vs.hlsl
call :fxc g_sh_tiled_clamp_status_ps ps_5_0 zz_tiled_clamp_status_ps.h tiled_clamp_status_ps.hlsl
call :fxc g_sh_tiled_plain_ps ps_5_0 zz_tiled_plain_ps.h tiled_plain_ps.hlsl
call :fxc g_sh_fl12_raster_vs vs_5_0 zz_fl12_raster_vs.h fl12_raster_vs.hlsl
call :fxc g_sh_fl12_tir_ps ps_5_0 zz_fl12_tir_ps.h fl12_tir_ps.hlsl
call :fxc g_sh_fl12_uav_samples_ps ps_5_0 zz_fl12_uav_samples_ps.h fl12_uav_samples_ps.hlsl

call :dxc g_sh_sm60_wave cs_6_0 sm60_wave.h sm60_wave.hlsl
call :dxc g_sh_sm60_int64 cs_6_0 sm60_int64.h sm60_int64.hlsl

if defined BUILD_FAILED goto :fail

> "%HEADER%" echo #pragma once
>>"%HEADER%" echo // Generated by tests\shaders\build_shaders.bat -- do not edit by hand.
>>"%HEADER%" echo // Precompiled shader blobs consumed by tests\caps_probe.cpp.
for %%F in ("%TMPH%\*.h") do type "%%F" >> "%HEADER%"

echo Wrote "%HEADER%"
rmdir /s /q "%TMPH%" >nul 2>&1
exit /b 0

:fail
rmdir /s /q "%TMPH%" >nul 2>&1
exit /b 1

rem %1=vn %2=profile %3=outfile %4..=extra compiler args
:fxc
set "VN=%~1"
set "PROF=%~2"
set "OUTF=%TMPH%\%~3"
set "SRC=%~4"
shift
shift
shift
shift
"%FXC%" /nologo /T %PROF% /E main /Fh "%OUTF%" /Vn %VN% "%SCRIPT_DIR%%SRC%" %1 %2 %3 %4 %5 >nul
if errorlevel 1 (
    echo ERROR: fxc failed for %VN%
    set "BUILD_FAILED=1"
    exit /b 1
)
exit /b 0

rem %1=vn %2=profile %3=outfile %4=source
:dxc
set "VN=%~1"
set "PROF=%~2"
set "OUTF=%TMPH%\%~3"
"%DXC%" -nologo -T %PROF% -E main -Fh "%OUTF%" -Vn %VN% "%SCRIPT_DIR%%~4" >nul
if errorlevel 1 (
    echo ERROR: dxc failed for %VN%
    set "BUILD_FAILED=1"
    exit /b 1
)
exit /b 0
