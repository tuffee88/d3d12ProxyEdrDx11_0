#include "dllAuxCaps.h"

#include "dllAuxCfg.h"

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>
#include <vector>

namespace
{
    /*ID3D12Device vtable layout: IUnknown(3) + ID3D12Object(4) +
     *GetNodeCount, CreateCommandQueue, CreateCommandAllocator,
     *CreateGraphicsPipelineState, CreateComputePipelineState, CreateCommandList,
     *CheckFeatureSupport = slot 13. Derived ID3D12DeviceN interfaces share this
     *prefix on the same object.*/
    const size_t kCheckFeatureSupportSlot = 13;

    typedef HRESULT(STDMETHODCALLTYPE* CheckFeatureSupportFn)(
        void* self,
        D3D12_FEATURE feature,
        void* data,
        UINT dataSize);

    struct PatchedVtable
    {
        void** vtable;
        CheckFeatureSupportFn original;
    };

    std::vector<PatchedVtable> g_patchedVtables;
    SRWLOCK g_hookLock = SRWLOCK_INIT;

    const wchar_t* FeatureName(D3D12_FEATURE feature)
    {
        switch (feature)
        {
        case D3D12_FEATURE_D3D12_OPTIONS: return L"D3D12_OPTIONS";
        case D3D12_FEATURE_ARCHITECTURE: return L"ARCHITECTURE";
        case D3D12_FEATURE_FEATURE_LEVELS: return L"FEATURE_LEVELS";
        case D3D12_FEATURE_FORMAT_SUPPORT: return L"FORMAT_SUPPORT";
        case D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS: return L"MULTISAMPLE_QUALITY_LEVELS";
        case D3D12_FEATURE_FORMAT_INFO: return L"FORMAT_INFO";
        case D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT: return L"GPU_VIRTUAL_ADDRESS_SUPPORT";
        case D3D12_FEATURE_SHADER_MODEL: return L"SHADER_MODEL";
        case D3D12_FEATURE_D3D12_OPTIONS1: return L"D3D12_OPTIONS1";
        case D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT: return L"PROTECTED_RESOURCE_SESSION_SUPPORT";
        case D3D12_FEATURE_ROOT_SIGNATURE: return L"ROOT_SIGNATURE";
        case D3D12_FEATURE_ARCHITECTURE1: return L"ARCHITECTURE1";
        case D3D12_FEATURE_D3D12_OPTIONS2: return L"D3D12_OPTIONS2";
        case D3D12_FEATURE_SHADER_CACHE: return L"SHADER_CACHE";
        case D3D12_FEATURE_COMMAND_QUEUE_PRIORITY: return L"COMMAND_QUEUE_PRIORITY";
        case D3D12_FEATURE_D3D12_OPTIONS3: return L"D3D12_OPTIONS3";
        case D3D12_FEATURE_EXISTING_HEAPS: return L"EXISTING_HEAPS";
        case D3D12_FEATURE_D3D12_OPTIONS4: return L"D3D12_OPTIONS4";
        case D3D12_FEATURE_SERIALIZATION: return L"SERIALIZATION";
        case D3D12_FEATURE_CROSS_NODE: return L"CROSS_NODE";
        case D3D12_FEATURE_D3D12_OPTIONS5: return L"D3D12_OPTIONS5";
        case D3D12_FEATURE_DISPLAYABLE: return L"DISPLAYABLE";
        case D3D12_FEATURE_D3D12_OPTIONS6: return L"D3D12_OPTIONS6";
        case D3D12_FEATURE_QUERY_META_COMMAND: return L"QUERY_META_COMMAND";
        case D3D12_FEATURE_D3D12_OPTIONS7: return L"D3D12_OPTIONS7";
        case D3D12_FEATURE_D3D12_OPTIONS8: return L"D3D12_OPTIONS8";
        case D3D12_FEATURE_D3D12_OPTIONS9: return L"D3D12_OPTIONS9";
        case D3D12_FEATURE_D3D12_OPTIONS10: return L"D3D12_OPTIONS10";
        case D3D12_FEATURE_D3D12_OPTIONS11: return L"D3D12_OPTIONS11";
        case D3D12_FEATURE_D3D12_OPTIONS12: return L"D3D12_OPTIONS12";
        case D3D12_FEATURE_D3D12_OPTIONS13: return L"D3D12_OPTIONS13";
        default: return L"UNKNOWN";
        }
    }

    CheckFeatureSupportFn FindOriginalForVtable(void** vtable)
    {
        CheckFeatureSupportFn original = nullptr;
        AcquireSRWLockShared(&g_hookLock);
        for (const PatchedVtable& entry : g_patchedVtables)
        {
            if (entry.vtable == vtable)
            {
                original = entry.original;
                break;
            }
        }
        ReleaseSRWLockShared(&g_hookLock);
        return original;
    }

    bool FormatListContains(const std::vector<DXGI_FORMAT>& formats, DXGI_FORMAT format)
    {
        for (const DXGI_FORMAT candidate : formats)
        {
            if (candidate == format)
            {
                return true;
            }
        }
        return false;
    }

    const wchar_t* FormatLabel(DXGI_FORMAT format)
    {
        const wchar_t* name = ProxyDxgiFormatName(format);
        return name != nullptr ? name : L"unknown";
    }

    bool TryGetRequestedMaxFeatureLevel(
        const D3D12_FEATURE_DATA_FEATURE_LEVELS& levels,
        D3D_FEATURE_LEVEL ceiling,
        D3D_FEATURE_LEVEL* outLevel)
    {
        if (levels.pFeatureLevelsRequested == nullptr || levels.NumFeatureLevels == 0)
        {
            return false;
        }
        bool found = false;
        D3D_FEATURE_LEVEL best = static_cast<D3D_FEATURE_LEVEL>(0);
        for (UINT i = 0; i < levels.NumFeatureLevels; ++i)
        {
            const D3D_FEATURE_LEVEL candidate = levels.pFeatureLevelsRequested[i];
            if (candidate <= ceiling && (!found || candidate > best))
            {
                best = candidate;
                found = true;
            }
        }
        if (found)
        {
            *outLevel = best;
        }
        return found;
    }

    HRESULT STDMETHODCALLTYPE Hook_CheckFeatureSupport(
        void* self,
        D3D12_FEATURE feature,
        void* data,
        UINT dataSize)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CheckFeatureSupportFn original = vtable != nullptr ? FindOriginalForVtable(vtable) : nullptr;
        if (original == nullptr)
        {
            return E_FAIL;
        }

        const HRESULT hr = original(self, feature, data, dataSize);
        const CapsOverrideConfig& caps = ProxyGetConfig().caps;
        const bool logTrace = caps.capsTrace || caps.tiledTrace;
        const unsigned long hrBits = static_cast<unsigned long>(hr);

        switch (feature)
        {
        case D3D12_FEATURE_FEATURE_LEVELS:
        {
            D3D12_FEATURE_DATA_FEATURE_LEVELS* levels =
                data != nullptr && dataSize >= sizeof(D3D12_FEATURE_DATA_FEATURE_LEVELS)
                    ? static_cast<D3D12_FEATURE_DATA_FEATURE_LEVELS*>(data)
                    : nullptr;

            D3D_FEATURE_LEVEL before = levels != nullptr ? levels->MaxSupportedFeatureLevel : static_cast<D3D_FEATURE_LEVEL>(0);
            bool applied = false;
            if (SUCCEEDED(hr) && levels != nullptr && caps.featureLevelOverrideEnabled)
            {
                D3D_FEATURE_LEVEL candidate = static_cast<D3D_FEATURE_LEVEL>(0);
                if (TryGetRequestedMaxFeatureLevel(*levels, caps.featureLevelOverride, &candidate))
                {
                    if (levels->MaxSupportedFeatureLevel != candidate)
                    {
                        levels->MaxSupportedFeatureLevel = candidate;
                        applied = true;
                    }
                }
            }
            D3D_FEATURE_LEVEL after = levels != nullptr ? levels->MaxSupportedFeatureLevel : static_cast<D3D_FEATURE_LEVEL>(0);
            if (logTrace)
            {
                ProxyLog(
                    L"INFO",
                    L"[caps_trace] CheckFeatureSupport(FEATURE_LEVELS feature=%d) size=%u hr=0x%08lX max_before=%s max_after=%s applied=%d",
                    static_cast<int>(feature),
                    dataSize,
                    hrBits,
                    ProxyFeatureLevelName(before),
                    ProxyFeatureLevelName(after),
                    applied ? 1 : 0);
            }
            break;
        }
        case D3D12_FEATURE_D3D12_OPTIONS:
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS* options =
                data != nullptr && dataSize >= sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS)
                    ? static_cast<D3D12_FEATURE_DATA_D3D12_OPTIONS*>(data)
                    : nullptr;

            if (SUCCEEDED(hr) && options != nullptr)
            {
                bool applied = false;
                if (caps.typedUavLoad != CapsTriState::Auto)
                {
                    const BOOL value = caps.typedUavLoad == CapsTriState::On ? TRUE : FALSE;
                    if (options->TypedUAVLoadAdditionalFormats != value)
                    {
                        options->TypedUAVLoadAdditionalFormats = value;
                        applied = true;
                    }
                }
                if (caps.tiledResourcesTierSet && options->TiledResourcesTier != caps.tiledResourcesTier)
                {
                    options->TiledResourcesTier = caps.tiledResourcesTier;
                    applied = true;
                }
                if (caps.minPrecisionSet && options->MinPrecisionSupport != caps.minPrecision)
                {
                    options->MinPrecisionSupport = caps.minPrecision;
                    applied = true;
                }
                if (logTrace && applied)
                {
                    ProxyLog(
                        L"INFO",
                        L"[caps_trace] CheckFeatureSupport(D3D12_OPTIONS feature=%d) applied: TypedUAVLoadAdditionalFormats=%d TiledResourcesTier=%u MinPrecisionSupport=%u",
                        static_cast<int>(feature),
                        options->TypedUAVLoadAdditionalFormats ? 1 : 0,
                        static_cast<unsigned>(options->TiledResourcesTier),
                        static_cast<unsigned>(options->MinPrecisionSupport));
                }
            }
            if (logTrace)
            {
                ProxyLog(
                    L"INFO",
                    L"[caps_trace] CheckFeatureSupport(D3D12_OPTIONS feature=%d) size=%u hr=0x%08lX typed_uav_additional=%d tiled_tier=%u min_precision=%u double_precision=%d output_merger_logic=%d resource_binding_tier=%u ps_stencil_ref=%d rovs=%d conservative_tier=%u max_gpu_va_bits=%u standard_swizzle_64k=%d cross_node_sharing_tier=%u cross_adapter_row_major=%d vp_rt_array_index_no_gs=%d resource_heap_tier=%u",
                    static_cast<int>(feature),
                    dataSize,
                    hrBits,
                    options != nullptr ? (options->TypedUAVLoadAdditionalFormats ? 1 : 0) : -1,
                    options != nullptr ? static_cast<unsigned>(options->TiledResourcesTier) : 0u,
                    options != nullptr ? static_cast<unsigned>(options->MinPrecisionSupport) : 0u,
                    options != nullptr ? (options->DoublePrecisionFloatShaderOps ? 1 : 0) : -1,
                    options != nullptr ? (options->OutputMergerLogicOp ? 1 : 0) : -1,
                    options != nullptr ? static_cast<unsigned>(options->ResourceBindingTier) : 0u,
                    options != nullptr ? (options->PSSpecifiedStencilRefSupported ? 1 : 0) : -1,
                    options != nullptr ? (options->ROVsSupported ? 1 : 0) : -1,
                    options != nullptr ? static_cast<unsigned>(options->ConservativeRasterizationTier) : 0u,
                    options != nullptr ? static_cast<unsigned>(options->MaxGPUVirtualAddressBitsPerResource) : 0u,
                    options != nullptr ? (options->StandardSwizzle64KBSupported ? 1 : 0) : -1,
                    options != nullptr ? static_cast<unsigned>(options->CrossNodeSharingTier) : 0u,
                    options != nullptr ? (options->CrossAdapterRowMajorTextureSupported ? 1 : 0) : -1,
                    options != nullptr ? (options->VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation ? 1 : 0) : -1,
                    options != nullptr ? static_cast<unsigned>(options->ResourceHeapTier) : 0u);
            }
            break;
        }
        case D3D12_FEATURE_FORMAT_SUPPORT:
        {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT* fs =
                data != nullptr && dataSize >= sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT)
                    ? static_cast<D3D12_FEATURE_DATA_FORMAT_SUPPORT*>(data)
                    : nullptr;

            const UINT64 beforeSupport2 = fs != nullptr ? static_cast<UINT64>(fs->Support2) : 0;
            const UINT64 beforeSupport1 = fs != nullptr ? static_cast<UINT64>(fs->Support1) : 0;
            bool applied = false;
            if (SUCCEEDED(hr) && fs != nullptr && !caps.typedUavLoadFormats.empty() &&
                FormatListContains(caps.typedUavLoadFormats, fs->Format) &&
                (fs->Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) != 0)
            {
                const UINT64 value = static_cast<UINT64>(fs->Support2) |
                    static_cast<UINT64>(D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD);
                if (static_cast<UINT64>(fs->Support2) != value)
                {
                    fs->Support2 = static_cast<D3D12_FORMAT_SUPPORT2>(value);
                    applied = true;
                }
            }
            const UINT64 afterSupport2 = fs != nullptr ? static_cast<UINT64>(fs->Support2) : 0;
            if (logTrace)
            {
                ProxyLog(
                    L"INFO",
                    L"[caps_trace] CheckFeatureSupport(FORMAT_SUPPORT feature=%d) size=%u hr=0x%08lX format=%u(%s) support1=0x%llX support2_before=0x%llX support2_after=0x%llX applied=%d",
                    static_cast<int>(feature),
                    dataSize,
                    hrBits,
                    fs != nullptr ? static_cast<unsigned>(fs->Format) : 0u,
                    fs != nullptr ? FormatLabel(fs->Format) : L"n/a",
                    static_cast<unsigned long long>(beforeSupport1),
                    static_cast<unsigned long long>(beforeSupport2),
                    static_cast<unsigned long long>(afterSupport2),
                    applied ? 1 : 0);
            }
            break;
        }
        default:
            if (logTrace)
            {
                ProxyLog(
                    L"INFO",
                    L"[caps_trace] CheckFeatureSupport(feature=%d(%s)) size=%u hr=0x%08lX passthrough",
                    static_cast<int>(feature),
                    FeatureName(feature),
                    dataSize,
                    hrBits);
            }
            break;
        }
        return hr;
    }
}

bool ProxyCapsInstallDeviceHook(void* device)
{
    if (device == nullptr)
    {
        return false;
    }

    void** vtable = *reinterpret_cast<void***>(device);
    if (vtable == nullptr)
    {
        return false;
    }

    AcquireSRWLockExclusive(&g_hookLock);
    for (const PatchedVtable& entry : g_patchedVtables)
    {
        if (entry.vtable == vtable)
        {
            ReleaseSRWLockExclusive(&g_hookLock);
            return true;
        }
    }

    CheckFeatureSupportFn original = reinterpret_cast<CheckFeatureSupportFn>(vtable[kCheckFeatureSupportSlot]);
    if (original == nullptr)
    {
        ReleaseSRWLockExclusive(&g_hookLock);
        return false;
    }

    DWORD oldProtect = 0;
    if (!VirtualProtect(&vtable[kCheckFeatureSupportSlot], sizeof(void*), PAGE_READWRITE, &oldProtect))
    {
        ReleaseSRWLockExclusive(&g_hookLock);
        return false;
    }

    PatchedVtable entry = {};
    entry.vtable = vtable;
    entry.original = original;
    g_patchedVtables.push_back(entry);
    vtable[kCheckFeatureSupportSlot] = reinterpret_cast<void*>(&Hook_CheckFeatureSupport);

    DWORD restoreProtect = 0;
    VirtualProtect(&vtable[kCheckFeatureSupportSlot], sizeof(void*), oldProtect, &restoreProtect);
    ReleaseSRWLockExclusive(&g_hookLock);
    return true;
}

void ProxyCapsUninstallAll()
{
    AcquireSRWLockExclusive(&g_hookLock);
    for (const PatchedVtable& entry : g_patchedVtables)
    {
        DWORD oldProtect = 0;
        if (VirtualProtect(&entry.vtable[kCheckFeatureSupportSlot], sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            entry.vtable[kCheckFeatureSupportSlot] = reinterpret_cast<void*>(entry.original);
            DWORD restoreProtect = 0;
            VirtualProtect(&entry.vtable[kCheckFeatureSupportSlot], sizeof(void*), oldProtect, &restoreProtect);
        }
    }
    g_patchedVtables.clear();
    ReleaseSRWLockExclusive(&g_hookLock);
}
