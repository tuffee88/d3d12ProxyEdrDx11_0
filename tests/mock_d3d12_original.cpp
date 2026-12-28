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

    bool GetMockReturnDevice()
    {
        wchar_t buffer[32] = {};
        const DWORD length = GetEnvironmentVariableW(L"MOCK_RETURN_DEVICE", buffer, _countof(buffer));
        if (length == 0 || length >= _countof(buffer))
        {
            return false;
        }
        return _wcsicmp(buffer, L"1") == 0 || _wcsicmp(buffer, L"true") == 0 || _wcsicmp(buffer, L"on") == 0;
    }

    /*Fake ID3D12Device used by pure-logic overlay tests. Its vtable is a writable,
     *per-instance copy so the proxy's in-place slot patch does not require touching
     *shared read-only data. Only IUnknown/GetNodeCount/CheckFeatureSupport are
     *implemented; everything else is a stub returning E_NOTIMPL. The fixed answers
     *mirror a conservative 11_0 card so overrides/merge behavior is observable.*/
    struct FakeDevice
    {
        void** vtable;
        LONG refCount;
    };

    const size_t kFakeVtableSlots = 64;
    const size_t kCheckFeatureSupportSlot = 13;
    const size_t kCreateRootSignatureSlot = 16;
    const size_t kGetAdapterLuidSlot = 43;

    INT_PTR __stdcall FakeStub(void*)
    {
        return static_cast<INT_PTR>(E_NOTIMPL);
    }

    struct FakeRootSignature
    {
        void** vtable;
        LONG refCount;
    };

    HRESULT STDMETHODCALLTYPE FakeRootSignature_QueryInterface(FakeRootSignature* self, REFIID riid, void** ppv)
    {
        if (ppv == nullptr)
        {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12RootSignature))
        {
            *ppv = self;
            InterlockedIncrement(&self->refCount);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE FakeRootSignature_AddRef(FakeRootSignature* self)
    {
        return static_cast<ULONG>(InterlockedIncrement(&self->refCount));
    }

    ULONG STDMETHODCALLTYPE FakeRootSignature_Release(FakeRootSignature* self)
    {
        const LONG count = InterlockedDecrement(&self->refCount);
        if (count == 0)
        {
            delete[] self->vtable;
            delete self;
        }
        return static_cast<ULONG>(count);
    }

    FakeRootSignature* CreateFakeRootSignature()
    {
        FakeRootSignature* rootSignature = new FakeRootSignature();
        rootSignature->refCount = 1;
        rootSignature->vtable = new void*[3];
        rootSignature->vtable[0] = reinterpret_cast<void*>(&FakeRootSignature_QueryInterface);
        rootSignature->vtable[1] = reinterpret_cast<void*>(&FakeRootSignature_AddRef);
        rootSignature->vtable[2] = reinterpret_cast<void*>(&FakeRootSignature_Release);
        return rootSignature;
    }

    HRESULT STDMETHODCALLTYPE Fake_CreateRootSignature(
        FakeDevice*,
        UINT,
        const void* pBlobWithRootSignature,
        SIZE_T blobLengthInBytes,
        REFIID riid,
        void** ppvRootSignature)
    {
        (void)pBlobWithRootSignature;
        (void)blobLengthInBytes;
        if (ppvRootSignature == nullptr)
        {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12RootSignature))
        {
            *ppvRootSignature = CreateFakeRootSignature();
            return S_OK;
        }
        *ppvRootSignature = nullptr;
        return E_NOINTERFACE;
    }

    LUID STDMETHODCALLTYPE Fake_GetAdapterLuid(FakeDevice*)
    {
        LUID luid = {};
        luid.LowPart = 0x103A;
        luid.HighPart = 0;
        return luid;
    }

    HRESULT STDMETHODCALLTYPE Fake_QueryInterface(FakeDevice* self, REFIID riid, void** ppv)
    {
        if (ppv == nullptr)
        {
            return E_POINTER;
        }
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Device))
        {
            *ppv = self;
            InterlockedIncrement(&self->refCount);
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE Fake_AddRef(FakeDevice* self)
    {
        return static_cast<ULONG>(InterlockedIncrement(&self->refCount));
    }

    ULONG STDMETHODCALLTYPE Fake_Release(FakeDevice* self)
    {
        const LONG count = InterlockedDecrement(&self->refCount);
        if (count == 0)
        {
            delete[] self->vtable;
            delete self;
        }
        return static_cast<ULONG>(count);
    }

    UINT STDMETHODCALLTYPE Fake_GetNodeCount(FakeDevice*)
    {
        return 1;
    }

    bool IsFakeBufferFormat(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_A8_UNORM:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
            return false;
        default:
            return true;
        }
    }

    HRESULT STDMETHODCALLTYPE Fake_CheckFeatureSupport(
        FakeDevice*,
        D3D12_FEATURE feature,
        void* data,
        UINT dataSize)
    {
        switch (feature)
        {
        case D3D12_FEATURE_FEATURE_LEVELS:
        {
            if (data == nullptr || dataSize < sizeof(D3D12_FEATURE_DATA_FEATURE_LEVELS))
            {
                return E_INVALIDARG;
            }
            D3D12_FEATURE_DATA_FEATURE_LEVELS* levels = static_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS*>(data);
            D3D_FEATURE_LEVEL result = D3D_FEATURE_LEVEL_11_0;
            if (levels->pFeatureLevelsRequested != nullptr && levels->NumFeatureLevels > 0)
            {
                bool found = false;
                for (UINT i = 0; i < levels->NumFeatureLevels; ++i)
                {
                    const D3D_FEATURE_LEVEL candidate = levels->pFeatureLevelsRequested[i];
                    if (candidate <= D3D_FEATURE_LEVEL_11_0 && (!found || candidate > result))
                    {
                        result = candidate;
                        found = true;
                    }
                }
            }
            levels->MaxSupportedFeatureLevel = result;
            return S_OK;
        }
        case D3D12_FEATURE_SHADER_MODEL:
        {
            if (data == nullptr || dataSize < sizeof(D3D12_FEATURE_DATA_SHADER_MODEL))
            {
                return E_INVALIDARG;
            }
            D3D12_FEATURE_DATA_SHADER_MODEL* sm = static_cast<D3D12_FEATURE_DATA_SHADER_MODEL*>(data);
            if (sm->HighestShaderModel >= D3D_SHADER_MODEL_6_5)
            {
                sm->HighestShaderModel = D3D_SHADER_MODEL_6_5;
                return S_OK;
            }
            return E_INVALIDARG;
        }
        case D3D12_FEATURE_D3D12_OPTIONS:
        {
            if (data == nullptr || dataSize < sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS))
            {
                return E_INVALIDARG;
            }
            D3D12_FEATURE_DATA_D3D12_OPTIONS* options = static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS*>(data);
            options->DoublePrecisionFloatShaderOps = TRUE;
            options->OutputMergerLogicOp = TRUE;
            options->MinPrecisionSupport = D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT;
            options->TiledResourcesTier = D3D12_TILED_RESOURCES_TIER_1;
            options->ResourceBindingTier = D3D12_RESOURCE_BINDING_TIER_2;
            options->PSSpecifiedStencilRefSupported = FALSE;
            options->TypedUAVLoadAdditionalFormats = FALSE;
            options->ROVsSupported = FALSE;
            options->ConservativeRasterizationTier = D3D12_CONSERVATIVE_RASTERIZATION_TIER_NOT_SUPPORTED;
            options->MaxGPUVirtualAddressBitsPerResource = 40;
            options->StandardSwizzle64KBSupported = FALSE;
            options->CrossNodeSharingTier = D3D12_CROSS_NODE_SHARING_TIER_NOT_SUPPORTED;
            options->CrossAdapterRowMajorTextureSupported = FALSE;
            options->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation = FALSE;
            options->ResourceHeapTier = D3D12_RESOURCE_HEAP_TIER_1;
            return S_OK;
        }
        case D3D12_FEATURE_FORMAT_SUPPORT:
        {
            if (data == nullptr || dataSize < sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT))
            {
                return E_INVALIDARG;
            }
            D3D12_FEATURE_DATA_FORMAT_SUPPORT* fs = static_cast<D3D12_FEATURE_DATA_FORMAT_SUPPORT*>(data);
            if (IsFakeBufferFormat(fs->Format))
            {
                fs->Support1 = static_cast<D3D12_FORMAT_SUPPORT1>(D3D12_FORMAT_SUPPORT1_BUFFER);
                fs->Support2 = static_cast<D3D12_FORMAT_SUPPORT2>(D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
            }
            else
            {
                fs->Support1 = static_cast<D3D12_FORMAT_SUPPORT1>(0);
                fs->Support2 = static_cast<D3D12_FORMAT_SUPPORT2>(0);
            }
            return S_OK;
        }
        default:
            return E_NOTIMPL;
        }
    }

    FakeDevice* CreateFakeDevice()
    {
        FakeDevice* device = new FakeDevice();
        device->refCount = 1;
        device->vtable = new void*[kFakeVtableSlots];
        for (size_t i = 0; i < kFakeVtableSlots; ++i)
        {
            device->vtable[i] = reinterpret_cast<void*>(&FakeStub);
        }
        device->vtable[0] = reinterpret_cast<void*>(&Fake_QueryInterface);
        device->vtable[1] = reinterpret_cast<void*>(&Fake_AddRef);
        device->vtable[2] = reinterpret_cast<void*>(&Fake_Release);
        device->vtable[7] = reinterpret_cast<void*>(&Fake_GetNodeCount);
        device->vtable[kCheckFeatureSupportSlot] = reinterpret_cast<void*>(&Fake_CheckFeatureSupport);
        device->vtable[kCreateRootSignatureSlot] = reinterpret_cast<void*>(&Fake_CreateRootSignature);
        device->vtable[kGetAdapterLuidSlot] = reinterpret_cast<void*>(&Fake_GetAdapterLuid);
        return device;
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

    if (GetMockReturnDevice())
    {
        *ppDevice = CreateFakeDevice();
    }
    else
    {
        *ppDevice = nullptr; /* No real device needed; proxy_test only inspects the proxy logic. */
    }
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
