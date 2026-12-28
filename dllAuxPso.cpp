#include "dllAuxPso.h"

#include "dllAuxCfg.h"

#include <dxgi.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <vector>

namespace
{
    /*ID3D12Device vtable layout: IUnknown(3) + ID3D12Object(4) + GetNodeCount
     *at slot 7. CreateGraphicsPipelineState/CreateComputePipelineState are
     *slots 10/11, CheckFeatureSupport is slot 13, GetDeviceRemovedReason is
     *slot 37. Derived ID3D12DeviceN interfaces share this prefix on the same
     *object. Everything else in this file is trace-only.*/
    const size_t kDeviceCreateGraphicsPipelineStateSlot = 10;
    const size_t kDeviceCreateComputePipelineStateSlot = 11;
    const size_t kDeviceGetDeviceRemovedReasonSlot = 37;

    const UINT32 kSfi0TypedUavAdditionalFormats = 0x800u;

    typedef HRESULT(STDMETHODCALLTYPE* CreateGraphicsPipelineStateFn)(
        void* self,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
        REFIID riid,
        void** ppPipelineState);

    typedef HRESULT(STDMETHODCALLTYPE* CreateComputePipelineStateFn)(
        void* self,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
        REFIID riid,
        void** ppPipelineState);

    typedef HRESULT(STDMETHODCALLTYPE* GetDeviceRemovedReasonFn)(void* self);

    struct PatchedSlot
    {
        void** vtable;
        size_t slot;
        void* original;
    };

    std::vector<PatchedSlot> g_patchedSlots;
    SRWLOCK g_hookLock = SRWLOCK_INIT;
    volatile LONG g_psoCallSequence = 0;
    volatile LONG g_deviceRemovedCallSequence = 0;

    void* FindOriginal(void** vtable, size_t slot)
    {
        if (vtable == nullptr)
        {
            return nullptr;
        }
        void* original = nullptr;
        AcquireSRWLockShared(&g_hookLock);
        for (const PatchedSlot& entry : g_patchedSlots)
        {
            if (entry.vtable == vtable && entry.slot == slot)
            {
                original = entry.original;
                break;
            }
        }
        ReleaseSRWLockShared(&g_hookLock);
        return original;
    }

    bool PatchSlot(void** vtable, size_t slot, void* replacement)
    {
        if (vtable == nullptr || replacement == nullptr)
        {
            return false;
        }

        AcquireSRWLockExclusive(&g_hookLock);
        for (const PatchedSlot& entry : g_patchedSlots)
        {
            if (entry.vtable == vtable && entry.slot == slot)
            {
                ReleaseSRWLockExclusive(&g_hookLock);
                return true;
            }
        }

        void* original = vtable[slot];
        if (original == nullptr)
        {
            ReleaseSRWLockExclusive(&g_hookLock);
            return false;
        }

        DWORD oldProtect = 0;
        if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            ReleaseSRWLockExclusive(&g_hookLock);
            return false;
        }

        PatchedSlot entry = {};
        entry.vtable = vtable;
        entry.slot = slot;
        entry.original = original;
        g_patchedSlots.push_back(entry);
        vtable[slot] = replacement;

        DWORD restoreProtect = 0;
        VirtualProtect(&vtable[slot], sizeof(void*), oldProtect, &restoreProtect);
        ReleaseSRWLockExclusive(&g_hookLock);
        return true;
    }

    const wchar_t* HResultLabel(HRESULT hr)
    {
        switch (hr)
        {
        case S_OK: return L"S_OK";
        case S_FALSE: return L"S_FALSE";
        case E_INVALIDARG: return L"E_INVALIDARG";
        case E_FAIL: return L"E_FAIL";
        case E_OUTOFMEMORY: return L"E_OUTOFMEMORY";
        case E_NOTIMPL: return L"E_NOTIMPL";
        case E_NOINTERFACE: return L"E_NOINTERFACE";
        case DXGI_ERROR_UNSUPPORTED: return L"DXGI_ERROR_UNSUPPORTED";
        case DXGI_ERROR_DEVICE_REMOVED: return L"DXGI_ERROR_DEVICE_REMOVED";
        case DXGI_ERROR_DEVICE_RESET: return L"DXGI_ERROR_DEVICE_RESET";
        case DXGI_ERROR_DEVICE_HUNG: return L"DXGI_ERROR_DEVICE_HUNG";
        case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return L"DXGI_ERROR_DRIVER_INTERNAL_ERROR";
#ifdef D3D12_ERROR_ADAPTER_NOT_FOUND
        case D3D12_ERROR_ADAPTER_NOT_FOUND: return L"D3D12_ERROR_ADAPTER_NOT_FOUND";
#endif
#ifdef D3D12_ERROR_DRIVER_VERSION_MISMATCH
        case D3D12_ERROR_DRIVER_VERSION_MISMATCH: return L"D3D12_ERROR_DRIVER_VERSION_MISMATCH";
#endif
        default: return L"unknown";
        }
    }

    bool HasShader(const D3D12_SHADER_BYTECODE& bytecode)
    {
        return bytecode.pShaderBytecode != nullptr && bytecode.BytecodeLength != 0;
    }

    struct ShaderBlobInfo
    {
        bool present = false;
        size_t bytes = 0;
        unsigned long long hash = 0;
        bool isDxbc = false;
        bool isDxil = false;
        bool hasSfi0 = false;
        bool fault = false;
        UINT sfi0Flags = 0;
        wchar_t chunks[160] = {};
    };

    UINT32 ReadU32(const BYTE* data)
    {
        UINT32 value = 0;
        memcpy(&value, data, sizeof(value));
        return value;
    }

    bool IsSafeFourccByte(BYTE value)
    {
        return (value >= 0x20 && value <= 0x7E && value != ',' && value != '%');
    }

    void AppendChunkName(wchar_t* buffer, size_t count, const BYTE* fourcc)
    {
        const size_t existing = wcslen(buffer);
        if (existing != 0 && existing + 1 < count)
        {
            buffer[existing] = L',';
            buffer[existing + 1] = L'\0';
        }
        for (size_t i = 0; i < 4; ++i)
        {
            const size_t position = wcslen(buffer);
            if (position + 1 >= count)
            {
                break;
            }
            const BYTE value = fourcc[i];
            buffer[position] = IsSafeFourccByte(value) ? static_cast<wchar_t>(value) : L'?';
            buffer[position + 1] = L'\0';
        }
    }

    ShaderBlobInfo AnalyzeShaderBlob(const D3D12_SHADER_BYTECODE& bytecode)
    {
        ShaderBlobInfo info;
        if (!HasShader(bytecode))
        {
            return info;
        }

        const BYTE* data = static_cast<const BYTE*>(bytecode.pShaderBytecode);
        const size_t size = bytecode.BytecodeLength;
        info.present = true;
        info.bytes = bytecode.BytecodeLength;

        /*Trace-only robustness: a malformed/failed desc can carry a bogus
         *bytecode pointer or length. Never let the logger fault; skip blob
         *details instead.*/
        __try
        {
            /*FNV-1a 64-bit hash of the shader blob for deduping PSO lines.*/
            unsigned long long hash = 1469598103934665603ULL;
            for (size_t i = 0; i < size; ++i)
            {
                hash ^= static_cast<unsigned long long>(data[i]);
                hash *= 1099511628211ULL;
            }
            info.hash = hash;

            if (size < 32 || memcmp(data, "DXBC", 4) != 0)
            {
                return info;
            }
            info.isDxbc = true;

            const UINT32 total = ReadU32(data + 24);
            const UINT32 chunkCount = ReadU32(data + 28);
            if (total < 32 || total > size || chunkCount > 64 ||
                32u + 4u * chunkCount > total)
            {
                return info;
            }

            for (UINT32 i = 0; i < chunkCount; ++i)
            {
                const UINT32 offset = ReadU32(data + 32 + 4 * i);
                if (offset < 32u + 4u * chunkCount || offset > total ||
                    total - offset < 8u)
                {
                    continue;
                }
                const UINT32 chunkSize = ReadU32(data + offset + 4);
                if (static_cast<unsigned long long>(offset) + 8ull + chunkSize > total)
                {
                    continue;
                }
                const BYTE* fourcc = data + offset;
                AppendChunkName(info.chunks, _countof(info.chunks), fourcc);
                if (memcmp(fourcc, "DXIL", 4) == 0)
                {
                    info.isDxil = true;
                }
                else if (memcmp(fourcc, "SFI0", 4) == 0)
                {
                    info.hasSfi0 = true;
                    /*Same location as tests/dxbc_strip.h ReadSfi0Info: first DWORD
                     *of the SFI0 payload (chunk header + 8 bytes).*/
                    if (chunkSize >= 8)
                    {
                        info.sfi0Flags = ReadU32(data + offset + 8);
                    }
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            info.fault = true;
            info.isDxbc = false;
            info.isDxil = false;
            info.hasSfi0 = false;
            info.sfi0Flags = 0;
            info.chunks[0] = L'\0';
        }
        return info;
    }

    void LogShaderStage(LONG call, const wchar_t* api, const wchar_t* stage,
                        const D3D12_SHADER_BYTECODE& bytecode)
    {
        const ShaderBlobInfo info = AnalyzeShaderBlob(bytecode);
        if (!info.present)
        {
            return;
        }
        const wchar_t* container = info.isDxbc
            ? (info.isDxil ? L"DXBC+DXIL" : L"DXBC")
            : L"other";
        ProxyLog(
            L"INFO",
            L"[pso_trace] shader call=%ld api=%s stage=%s bytes=%zu hash=0x%016llX container=%s dxil=%d sfi0=%d sfi0_flags=0x%08X typed_uav_additional_sfi0=%d chunks=%s fault=%d",
            static_cast<long>(call),
            api,
            stage,
            info.bytes,
            info.hash,
            container,
            info.isDxil ? 1 : 0,
            info.hasSfi0 ? 1 : 0,
            info.sfi0Flags,
            (info.sfi0Flags & kSfi0TypedUavAdditionalFormats) != 0 ? 1 : 0,
            info.chunks,
            info.fault ? 1 : 0);
    }

    struct ShaderStage
    {
        const wchar_t* name;
        const D3D12_SHADER_BYTECODE* bytecode;
    };

    void LogShaderStages(LONG call, const wchar_t* api, const ShaderStage* stages, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
        {
            LogShaderStage(call, api, stages[i].name, *stages[i].bytecode);
        }
    }

    void AppendStageName(wchar_t* summary, size_t count, const wchar_t* name)
    {
        if (summary[0] != L'\0')
        {
            wcsncat_s(summary, count, L"|", _TRUNCATE);
        }
        wcsncat_s(summary, count, name, _TRUNCATE);
    }

    const wchar_t* FormatNameOrUnknown(DXGI_FORMAT format)
    {
        const wchar_t* name = ProxyDxgiFormatName(format);
        return name != nullptr ? name : L"unknown";
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateGraphicsPipelineState(
        void* self,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
        REFIID riid,
        void** ppPipelineState)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateGraphicsPipelineStateFn original = vtable != nullptr
            ? reinterpret_cast<CreateGraphicsPipelineStateFn>(
                FindOriginal(vtable, kDeviceCreateGraphicsPipelineStateSlot))
            : nullptr;
        if (original == nullptr)
        {
            return E_FAIL;
        }

        const HRESULT hr = original(self, desc, riid, ppPipelineState);
        const LONG call = static_cast<LONG>(InterlockedIncrement(&g_psoCallSequence));
        void* pso = SUCCEEDED(hr) && ppPipelineState != nullptr ? *ppPipelineState : nullptr;
        const unsigned long hrBits = static_cast<unsigned long>(hr);

        if (desc == nullptr)
        {
            ProxyLog(
                L"INFO",
                L"[pso_trace] api=CreateGraphicsPipelineState call=%ld hr=0x%08lX hr_name=%s pso=%p desc=null",
                static_cast<long>(call),
                hrBits,
                HResultLabel(hr),
                pso);
            return hr;
        }

        wchar_t stageSummary[64] = {};
        const ShaderStage stages[] =
        {
            { L"VS", &desc->VS },
            { L"PS", &desc->PS },
            { L"DS", &desc->DS },
            { L"HS", &desc->HS },
            { L"GS", &desc->GS },
        };
        for (const ShaderStage& stage : stages)
        {
            if (HasShader(*stage.bytecode))
            {
                AppendStageName(stageSummary, _countof(stageSummary), stage.name);
            }
        }
        if (stageSummary[0] == L'\0')
        {
            wcsncat_s(stageSummary, _countof(stageSummary), L"none", _TRUNCATE);
        }

        ProxyLog(
            L"INFO",
            L"[pso_trace] api=CreateGraphicsPipelineState call=%ld hr=0x%08lX hr_name=%s pso=%p root_sig=%p flags=0x%X node_mask=%u cached_pso_bytes=%zu sample_count=%u sample_quality=%u sample_mask=0x%X alpha_to_coverage=%d independent_blend=%d fill=%u cull=%u conservative=%u front_ccw=%d depth_clip=%d multisample=%d antialiased_line=%d forced_sample_count=%u depth_enable=%d depth_write=%u depth_func=%u stencil_enable=%d ib_strip_cut=%u topology=%u num_rtv=%u rtv0=%u(%s) dsv=%u(%s) stages=%s",
            static_cast<long>(call),
            hrBits,
            HResultLabel(hr),
            pso,
            desc->pRootSignature,
            static_cast<unsigned>(desc->Flags),
            static_cast<unsigned>(desc->NodeMask),
            desc->CachedPSO.CachedBlobSizeInBytes,
            static_cast<unsigned>(desc->SampleDesc.Count),
            static_cast<unsigned>(desc->SampleDesc.Quality),
            static_cast<unsigned>(desc->SampleMask),
            desc->BlendState.AlphaToCoverageEnable ? 1 : 0,
            desc->BlendState.IndependentBlendEnable ? 1 : 0,
            static_cast<unsigned>(desc->RasterizerState.FillMode),
            static_cast<unsigned>(desc->RasterizerState.CullMode),
            static_cast<unsigned>(desc->RasterizerState.ConservativeRaster),
            desc->RasterizerState.FrontCounterClockwise ? 1 : 0,
            desc->RasterizerState.DepthClipEnable ? 1 : 0,
            desc->RasterizerState.MultisampleEnable ? 1 : 0,
            desc->RasterizerState.AntialiasedLineEnable ? 1 : 0,
            static_cast<unsigned>(desc->RasterizerState.ForcedSampleCount),
            desc->DepthStencilState.DepthEnable ? 1 : 0,
            static_cast<unsigned>(desc->DepthStencilState.DepthWriteMask),
            static_cast<unsigned>(desc->DepthStencilState.DepthFunc),
            desc->DepthStencilState.StencilEnable ? 1 : 0,
            static_cast<unsigned>(desc->IBStripCutValue),
            static_cast<unsigned>(desc->PrimitiveTopologyType),
            static_cast<unsigned>(desc->NumRenderTargets),
            static_cast<unsigned>(desc->RTVFormats[0]),
            FormatNameOrUnknown(desc->RTVFormats[0]),
            static_cast<unsigned>(desc->DSVFormat),
            FormatNameOrUnknown(desc->DSVFormat),
            stageSummary);

        LogShaderStages(call, L"CreateGraphicsPipelineState", stages, _countof(stages));
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateComputePipelineState(
        void* self,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
        REFIID riid,
        void** ppPipelineState)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateComputePipelineStateFn original = vtable != nullptr
            ? reinterpret_cast<CreateComputePipelineStateFn>(
                FindOriginal(vtable, kDeviceCreateComputePipelineStateSlot))
            : nullptr;
        if (original == nullptr)
        {
            return E_FAIL;
        }

        const HRESULT hr = original(self, desc, riid, ppPipelineState);
        const LONG call = static_cast<LONG>(InterlockedIncrement(&g_psoCallSequence));
        void* pso = SUCCEEDED(hr) && ppPipelineState != nullptr ? *ppPipelineState : nullptr;
        const unsigned long hrBits = static_cast<unsigned long>(hr);

        if (desc == nullptr)
        {
            ProxyLog(
                L"INFO",
                L"[pso_trace] api=CreateComputePipelineState call=%ld hr=0x%08lX hr_name=%s pso=%p desc=null",
                static_cast<long>(call),
                hrBits,
                HResultLabel(hr),
                pso);
            return hr;
        }

        const bool hasCs = HasShader(desc->CS);
        const ShaderStage stages[] =
        {
            { L"CS", &desc->CS },
        };
        ProxyLog(
            L"INFO",
            L"[pso_trace] api=CreateComputePipelineState call=%ld hr=0x%08lX hr_name=%s pso=%p root_sig=%p flags=0x%X node_mask=%u cached_pso_bytes=%zu stages=%s",
            static_cast<long>(call),
            hrBits,
            HResultLabel(hr),
            pso,
            desc->pRootSignature,
            static_cast<unsigned>(desc->Flags),
            static_cast<unsigned>(desc->NodeMask),
            desc->CachedPSO.CachedBlobSizeInBytes,
            hasCs ? L"CS" : L"none");

        LogShaderStages(call, L"CreateComputePipelineState", stages, _countof(stages));
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_GetDeviceRemovedReason(void* self)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        GetDeviceRemovedReasonFn original = vtable != nullptr
            ? reinterpret_cast<GetDeviceRemovedReasonFn>(
                FindOriginal(vtable, kDeviceGetDeviceRemovedReasonSlot))
            : nullptr;
        if (original == nullptr)
        {
            return E_FAIL;
        }

        const HRESULT hr = original(self);
        const LONG call = static_cast<LONG>(InterlockedIncrement(&g_deviceRemovedCallSequence));
        ProxyLog(
            L"INFO",
            L"[pso_trace] api=GetDeviceRemovedReason call=%ld hr=0x%08lX hr_name=%s",
            static_cast<long>(call),
            static_cast<unsigned long>(hr),
            HResultLabel(hr));
        return hr;
    }
}

bool ProxyPsoInstallDeviceHook(void* device)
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

    const bool gfxOk = PatchSlot(vtable, kDeviceCreateGraphicsPipelineStateSlot,
        reinterpret_cast<void*>(&Hook_CreateGraphicsPipelineState));
    const bool computeOk = PatchSlot(vtable, kDeviceCreateComputePipelineStateSlot,
        reinterpret_cast<void*>(&Hook_CreateComputePipelineState));
    const bool removedReasonOk = PatchSlot(vtable, kDeviceGetDeviceRemovedReasonSlot,
        reinterpret_cast<void*>(&Hook_GetDeviceRemovedReason));
    return gfxOk && computeOk && removedReasonOk;
}

void ProxyPsoUninstallAll()
{
    AcquireSRWLockExclusive(&g_hookLock);
    for (const PatchedSlot& entry : g_patchedSlots)
    {
        DWORD oldProtect = 0;
        if (VirtualProtect(&entry.vtable[entry.slot], sizeof(void*), PAGE_READWRITE, &oldProtect))
        {
            entry.vtable[entry.slot] = entry.original;
            DWORD restoreProtect = 0;
            VirtualProtect(&entry.vtable[entry.slot], sizeof(void*), oldProtect, &restoreProtect);
        }
    }
    g_patchedSlots.clear();
    ReleaseSRWLockExclusive(&g_hookLock);
}
