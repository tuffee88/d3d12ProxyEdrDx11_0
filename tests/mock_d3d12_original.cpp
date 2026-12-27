/*
 * Mock implementation of the "original" d3d12.dll used by the proxy tests.
 *
 * Environment variables:
 *   MOCK_MAX_FEATURE_LEVEL - highest feature level the mock adapter supports
 *                            (11_0, 11_1, 12_0, 12_1, 12_2, or "none").
 *                            Defaults to 11_0 when unset/invalid.
 *   MOCK_TRACE_FILE        - optional path where each call is appended as
 *                            "probe:<level>" or "create:<level>" lines.
 *
 * D3D12CreateDevice semantics mirrored here:
 *   ppDevice == nullptr -> capability probe; returns S_FALSE when supported,
 *                          E_INVALIDARG otherwise.
 *   ppDevice != nullptr -> creates a device; returns S_OK when supported,
 *                          E_INVALIDARG otherwise.
 */

#include <Windows.h>
#include <d3d12.h>
#include <d3dcommon.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace
{
    struct FeatureLevelNameEntry
    {
        const wchar_t* name;
        D3D_FEATURE_LEVEL level;
    };

    const FeatureLevelNameEntry kFeatureLevelNames[] =
    {
        { L"11_0", D3D_FEATURE_LEVEL_11_0 },
        { L"11_1", D3D_FEATURE_LEVEL_11_1 },
        { L"12_0", D3D_FEATURE_LEVEL_12_0 },
        { L"12_1", D3D_FEATURE_LEVEL_12_1 },
        { L"12_2", D3D_FEATURE_LEVEL_12_2 },
    };

    const wchar_t* LevelName(D3D_FEATURE_LEVEL level)
    {
        for (const FeatureLevelNameEntry& entry : kFeatureLevelNames)
        {
            if (entry.level == level)
            {
                return entry.name;
            }
        }
        return L"unknown";
    }

    D3D_FEATURE_LEVEL ParseLevel(const wchar_t* name, D3D_FEATURE_LEVEL fallback)
    {
        if (name == nullptr || name[0] == L'\0')
        {
            return fallback;
        }
        if (_wcsicmp(name, L"none") == 0)
        {
            return static_cast<D3D_FEATURE_LEVEL>(0);
        }
        for (const FeatureLevelNameEntry& entry : kFeatureLevelNames)
        {
            if (_wcsicmp(name, entry.name) == 0)
            {
                return entry.level;
            }
        }
        return fallback;
    }

    D3D_FEATURE_LEVEL GetMockMaxFeatureLevel()
    {
        wchar_t buffer[64] = {};
        const DWORD length = GetEnvironmentVariableW(L"MOCK_MAX_FEATURE_LEVEL", buffer, _countof(buffer));
        if (length == 0 || length >= _countof(buffer))
        {
            return D3D_FEATURE_LEVEL_11_0;
        }
        return ParseLevel(buffer, D3D_FEATURE_LEVEL_11_0);
    }

    void AppendTrace(const char* kind, D3D_FEATURE_LEVEL level)
    {
        wchar_t tracePath[1024] = {};
        const DWORD pathLength = GetEnvironmentVariableW(L"MOCK_TRACE_FILE", tracePath, _countof(tracePath));
        if (pathLength == 0 || pathLength >= _countof(tracePath))
        {
            return;
        }

        char levelName[32] = {};
        WideCharToMultiByte(CP_UTF8, 0, LevelName(level), -1, levelName, _countof(levelName), nullptr, nullptr);

        char line[128] = {};
        _snprintf_s(line, _countof(line), _TRUNCATE, "%s:%s\r\n", kind, levelName);

        HANDLE traceFile = CreateFileW(
            tracePath,
            FILE_APPEND_DATA,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (traceFile == INVALID_HANDLE_VALUE)
        {
            return;
        }

        SetFilePointer(traceFile, 0, nullptr, FILE_END);
        DWORD bytesWritten = 0;
        WriteFile(traceFile, line, static_cast<DWORD>(strlen(line)), &bytesWritten, nullptr);
        CloseHandle(traceFile);
    }
}

extern "C" HRESULT WINAPI Mock_D3D12CreateDevice(
    IUnknown* pAdapter,
    D3D_FEATURE_LEVEL MinimumFeatureLevel,
    REFIID riid,
    void** ppDevice)
{
    (void)pAdapter;
    (void)riid;

    const D3D_FEATURE_LEVEL maxSupportedLevel = GetMockMaxFeatureLevel();
    const bool supported = maxSupportedLevel != static_cast<D3D_FEATURE_LEVEL>(0) && MinimumFeatureLevel <= maxSupportedLevel;

    if (ppDevice == nullptr)
    {
        AppendTrace("probe", MinimumFeatureLevel);
        return supported ? S_FALSE : E_INVALIDARG;
    }

    AppendTrace("create", MinimumFeatureLevel);
    if (!supported)
    {
        return E_INVALIDARG;
    }

    *ppDevice = nullptr; /* No real device needed; tests only inspect the proxy logic. */
    return S_OK;
}

/* Minimal stubs for all other exports so the proxy's GetProcAddress lookups succeed. */
extern "C" HRESULT WINAPI Mock_D3D12CoreCreateLayeredDevice() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12CoreGetLayeredDeviceSize() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12CoreRegisterLayers() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12CreateRootSignatureDeserializer() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12CreateVersionedRootSignatureDeserializer() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12DeviceRemovedExtendedData() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12EnableExperimentalFeatures() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12GetDebugInterface() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12GetInterface() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12PIXEventsReplaceBlock() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12PIXGetThreadInfo() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12PIXNotifyWakeFromFenceSignal() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12PIXReportCounter() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12SerializeRootSignature() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_D3D12SerializeVersionedRootSignature() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_GetBehaviorValue() { return E_NOTIMPL; }
extern "C" HRESULT WINAPI Mock_SetAppCompatStringPointer() { return E_NOTIMPL; }
