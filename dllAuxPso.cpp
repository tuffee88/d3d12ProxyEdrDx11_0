#include "dllAuxPso.h"

#include "dllAuxCfg.h"
#include "tests/generated/structured_uav_counterparts_generated.h"

#include <dxgi.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include <set>
#include <string>
#include <vector>

namespace
{
    /*ID3D12Device vtable layout: IUnknown(3) + ID3D12Object(4) + GetNodeCount
     *at slot 7. CreateGraphicsPipelineState/CreateComputePipelineState are
     *slots 10/11, CheckFeatureSupport is slot 13, CreateRootSignature is slot
     *16, CreateUnorderedAccessView is slot 19, GetDeviceRemovedReason is slot
     *37, GetAdapterLuid is slot 43. Derived ID3D12DeviceN interfaces share this
     *prefix on the same object. Slots 10/11/16/19/37 are patched only for the
     *opt-in trace/dump or structured-UAV POC modes; everything else in this
     *file is trace-only.*/
    const size_t kDeviceCreateGraphicsPipelineStateSlot = 10;
    const size_t kDeviceCreateComputePipelineStateSlot = 11;
    const size_t kDeviceCreateRootSignatureSlot = 16;
    const size_t kDeviceCreateUnorderedAccessViewSlot = 19;
    const size_t kDeviceGetDeviceRemovedReasonSlot = 37;
    const size_t kDeviceGetAdapterLuidSlot = 43;

    const UINT32 kSfi0TypedUavAdditionalFormats = 0x800u;

    const size_t kMaxDumpBytes = 16u * 1024u * 1024u;
    const size_t kMaxRootSigCaptures = 4096u;
    const size_t kMaxRootSigTotalBytes = 64u * 1024u * 1024u;
    const UINT32 kMaxSignatureElements = 64u;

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

    typedef HRESULT(STDMETHODCALLTYPE* CreateRootSignatureFn)(
        void* self,
        UINT nodeMask,
        const void* pBlobWithRootSignature,
        SIZE_T blobLengthInBytes,
        REFIID riid,
        void** ppvRootSignature);

    typedef void(STDMETHODCALLTYPE* CreateUnorderedAccessViewFn)(
        void* self,
        ID3D12Resource* pResource,
        ID3D12Resource* pCounterResource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor);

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
    volatile LONG g_structuredComputeCalls = 0;
    volatile LONG g_structuredComputeMatches = 0;
    volatile LONG g_structuredUavBufferViews = 0;
    volatile LONG g_structuredUavRewrites = 0;
    volatile LONG g_structuredUavNullDescs = 0;
    volatile LONG g_structuredUavSkippedMatches = 0;

    /*Deduplicated failed-PSO dump state. All fields are guarded by
     *g_dumpLock. Dumping is active only when PsoTrace=1 and PsoDump=1.*/
    struct RootSigCapture
    {
        void* pointer = nullptr;
        UINT nodeMask = 0;
        size_t bytes = 0;
        unsigned long long hash = 0;
        std::vector<BYTE> data;
    };

    struct ManifestEntry
    {
        LONG shapeId = 0;
        LONG firstCall = 0;
        LONG lastCall = 0;
        LONG calls = 0;
        LONG retries = 0;
        std::wstring firstTime;
        std::wstring lastTime;
        unsigned long firstHrBits = 0;
        unsigned long lastHrBits = 0;
        std::wstring firstHrName;
        std::wstring lastHrName;
        std::wstring key;
        std::wstring staticJson;
    };

    struct DumpState
    {
        bool initialized = false;
        bool enabled = false;
        std::wstring rootDir;
        std::wstring shadersDir;
        std::wstring rootsigsDir;
        std::wstring manifestPath;
        std::set<std::wstring> dumpedShaders;
        std::set<std::wstring> dumpedRootSigs;
        std::vector<RootSigCapture> rootSigs;
        std::vector<ManifestEntry> entries;
        LONG nextShapeId = 0;
        SIZE_T capturedRootSigBytes = 0;
    };

    DumpState g_dump;
    SRWLOCK g_dumpLock = SRWLOCK_INIT;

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
        wchar_t sfi0Bits[512] = {};
        wchar_t signatures[768] = {};
    };

    UINT32 ReadU32(const BYTE* data)
    {
        UINT32 value = 0;
        memcpy(&value, data, sizeof(value));
        return value;
    }

    unsigned long long Fnv1a64(const BYTE* data, size_t size)
    {
        unsigned long long hash = 1469598103934665603ULL;
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= static_cast<unsigned long long>(data[i]);
            hash *= 1099511628211ULL;
        }
        return hash;
    }

    const structured_uav_counterparts::Entry* FindStructuredCounterpart(
        const D3D12_SHADER_BYTECODE& cs,
        unsigned long long* outHash)
    {
        if (outHash != nullptr)
        {
            *outHash = 0;
        }
        if (cs.pShaderBytecode == nullptr || cs.BytecodeLength == 0)
        {
            return nullptr;
        }

        const unsigned long long hash =
            Fnv1a64(static_cast<const BYTE*>(cs.pShaderBytecode), cs.BytecodeLength);
        if (outHash != nullptr)
        {
            *outHash = hash;
        }
        for (size_t i = 0; i < structured_uav_counterparts::kEntryCount; ++i)
        {
            const structured_uav_counterparts::Entry& entry = structured_uav_counterparts::kEntries[i];
            if (entry.originalHash == hash && entry.originalSize == cs.BytecodeLength)
            {
                return &entry;
            }
        }
        return nullptr;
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

    void AppendWideText(wchar_t* buffer, size_t count, const wchar_t* text)
    {
        if (buffer == nullptr || count == 0 || text == nullptr)
        {
            return;
        }
        wcsncat_s(buffer, count, text, _TRUNCATE);
    }

    bool IsSignatureChunk(const BYTE* fourcc, size_t* outElementSize, int* outFieldBase)
    {
        if (memcmp(fourcc, "ISGN", 4) == 0 || memcmp(fourcc, "OSGN", 4) == 0 ||
            memcmp(fourcc, "PCSG", 4) == 0)
        {
            *outElementSize = 24;
            *outFieldBase = 0;
            return true;
        }
        if (memcmp(fourcc, "OSG5", 4) == 0)
        {
            *outElementSize = 28;
            *outFieldBase = 4;
            return true;
        }
        if (memcmp(fourcc, "ISG1", 4) == 0 || memcmp(fourcc, "OSG1", 4) == 0 ||
            memcmp(fourcc, "PSG1", 4) == 0)
        {
            *outElementSize = 32;
            *outFieldBase = 4;
            return true;
        }
        return false;
    }

    void AppendSignatureChunk(
        wchar_t* buffer,
        size_t count,
        const BYTE* fourcc,
        const BYTE* payload,
        UINT32 payloadSize)
    {
        const size_t existing = wcslen(buffer);
        if (existing != 0)
        {
            AppendWideText(buffer, count, L";");
        }
        for (size_t i = 0; i < 4; ++i)
        {
            const BYTE value = fourcc[i];
            const wchar_t text[2] = { IsSafeFourccByte(value) ? static_cast<wchar_t>(value) : L'?', L'\0' };
            AppendWideText(buffer, count, text);
        }
        AppendWideText(buffer, count, L"=");

        size_t elementSize = 0;
        int fieldBase = 0;
        if (!IsSignatureChunk(fourcc, &elementSize, &fieldBase) || payload == nullptr || payloadSize < 8)
        {
            AppendWideText(buffer, count, L"invalid");
            return;
        }

        const UINT32 elementCount = ReadU32(payload);
        UINT32 elementOffset = ReadU32(payload + 4);
        if (elementOffset < 8 || elementOffset > payloadSize)
        {
            elementOffset = 8;
        }
        const unsigned long long elementsEnd =
            static_cast<unsigned long long>(elementOffset) +
            static_cast<unsigned long long>(elementCount) * elementSize;
        if (elementCount > kMaxSignatureElements || elementsEnd > payloadSize)
        {
            AppendWideText(buffer, count, L"invalid");
            return;
        }

        for (UINT32 i = 0; i < elementCount; ++i)
        {
            if (i != 0)
            {
                AppendWideText(buffer, count, L",");
            }
            const BYTE* record = payload + elementOffset + static_cast<size_t>(i) * elementSize;
            const UINT32 nameOffset = ReadU32(record + fieldBase);
            const UINT32 semanticIndex = ReadU32(record + fieldBase + 4);
            wchar_t name[64] = {};
            if (nameOffset < payloadSize)
            {
                const size_t maxLength = payloadSize - nameOffset;
                size_t length = 0;
                while (length < maxLength && length + 1 < _countof(name) && payload[nameOffset + length] != 0)
                {
                    const BYTE value = payload[nameOffset + length];
                    name[length] = (value >= 0x20 && value <= 0x7E && value != L',' && value != L';' &&
                        value != L'=' && value != L'%') ? static_cast<wchar_t>(value) : L'?';
                    ++length;
                }
                name[length] = L'\0';
            }
            if (name[0] == L'\0')
            {
                AppendWideText(buffer, count, L"?");
            }
            else
            {
                AppendWideText(buffer, count, name);
            }
            if (semanticIndex != 0)
            {
                wchar_t indexText[32] = {};
                _snwprintf_s(indexText, _countof(indexText), _TRUNCATE, L"%u", semanticIndex);
                AppendWideText(buffer, count, indexText);
            }
        }
    }

    void BuildSfi0Bits(UINT flags, wchar_t* buffer, size_t count)
    {
        struct Sfi0BitName
        {
            UINT bit;
            const wchar_t* name;
        };
        const Sfi0BitName kBits[] =
        {
            { 0x00000001u, L"Doubles" },
            { 0x00000002u, L"EarlyDepthStencil" },
            { 0x00000004u, L"UavsAtEveryStage" },
            { 0x00000008u, L"64Uavs" },
            { 0x00000010u, L"MinimumPrecision" },
            { 0x00000020u, L"DoubleExtensions11_1" },
            { 0x00000040u, L"ShaderExtensions11_1" },
            { 0x00000080u, L"Level9ComparisonFiltering" },
            { 0x00000100u, L"TiledResources" },
            { 0x00000200u, L"StencilRef" },
            { 0x00000400u, L"InnerCoverage" },
            { 0x00000800u, L"TypedUavLoadAdditionalFormats" },
            { 0x00001000u, L"Rovs" },
            { 0x00002000u, L"ViewportAndRtArrayIndexFromAnyShaderFeedingRasterizer" },
            { 0x00004000u, L"WaveOps" },
            { 0x00008000u, L"Int64Ops" },
            { 0x00010000u, L"ViewId" },
            { 0x00020000u, L"Barycentrics" },
            { 0x00040000u, L"Native16BitOps" },
            { 0x00080000u, L"ShadingRate" },
            { 0x00100000u, L"RaytracingTier1_1" },
            { 0x00200000u, L"SamplerFeedback" },
            { 0x00400000u, L"AtomicInt64OnTypedResource" },
            { 0x00800000u, L"AtomicInt64OnGroupShared" },
            { 0x01000000u, L"DerivativesInMeshAndAmplificationShaders" },
            { 0x02000000u, L"ResourceDescriptorHeapIndexing" },
            { 0x04000000u, L"SamplerDescriptorHeapIndexing" },
            { 0x08000000u, L"WaveMma" },
            { 0x10000000u, L"AtomicInt64OnDescriptorHeapResource" },
        };

        buffer[0] = L'\0';
        UINT knownBits = 0;
        for (const Sfi0BitName& entry : kBits)
        {
            if ((flags & entry.bit) != 0)
            {
                if (buffer[0] != L'\0')
                {
                    AppendWideText(buffer, count, L",");
                }
                AppendWideText(buffer, count, entry.name);
                knownBits |= entry.bit;
            }
        }
        if (flags == 0)
        {
            AppendWideText(buffer, count, L"none");
        }
        else if (knownBits != flags)
        {
            if (buffer[0] != L'\0')
            {
                AppendWideText(buffer, count, L",");
            }
            wchar_t unknown[48] = {};
            _snwprintf_s(unknown, _countof(unknown), _TRUNCATE, L"unknown_0x%08X", flags & ~knownBits);
            AppendWideText(buffer, count, unknown);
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
            info.hash = Fnv1a64(data, size);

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
                else if (memcmp(fourcc, "ISGN", 4) == 0 || memcmp(fourcc, "OSGN", 4) == 0 ||
                         memcmp(fourcc, "OSG5", 4) == 0 || memcmp(fourcc, "ISG1", 4) == 0 ||
                         memcmp(fourcc, "OSG1", 4) == 0 || memcmp(fourcc, "PSG1", 4) == 0 ||
                         memcmp(fourcc, "PCSG", 4) == 0)
                {
                    AppendSignatureChunk(info.signatures, _countof(info.signatures),
                        fourcc, data + offset + 8, chunkSize);
                }
            }
            BuildSfi0Bits(info.sfi0Flags, info.sfi0Bits, _countof(info.sfi0Bits));
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            info.fault = true;
            info.isDxbc = false;
            info.isDxil = false;
            info.hasSfi0 = false;
            info.sfi0Flags = 0;
            info.chunks[0] = L'\0';
            info.sfi0Bits[0] = L'\0';
            info.signatures[0] = L'\0';
        }
        if (info.sfi0Bits[0] == L'\0')
        {
            BuildSfi0Bits(info.sfi0Flags, info.sfi0Bits, _countof(info.sfi0Bits));
        }
        if (info.signatures[0] == L'\0')
        {
            AppendWideText(info.signatures, _countof(info.signatures), L"none");
        }
        return info;
    }

    void LogShaderStageInfo(LONG call, void* device, const wchar_t* api, const wchar_t* stage,
                            const ShaderBlobInfo& info)
    {
        if (!info.present)
        {
            return;
        }
        const wchar_t* container = info.isDxbc
            ? (info.isDxil ? L"DXBC+DXIL" : L"DXBC")
            : L"other";
        ProxyLog(
            L"INFO",
            L"[pso_trace] shader call=%ld device=%p api=%s stage=%s bytes=%zu hash=0x%016llX container=%s dxil=%d sfi0=%d sfi0_flags=0x%08X typed_uav_additional_sfi0=%d chunks=%s fault=%d sfi0_bits=%s signatures=%s",
            static_cast<long>(call),
            device,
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
            info.fault ? 1 : 0,
            info.sfi0Bits,
            info.signatures);
    }

    void LogShaderStage(LONG call, void* device, const wchar_t* api, const wchar_t* stage,
                        const D3D12_SHADER_BYTECODE& bytecode)
    {
        LogShaderStageInfo(call, device, api, stage, AnalyzeShaderBlob(bytecode));
    }

    struct ShaderStage
    {
        const wchar_t* name;
        const D3D12_SHADER_BYTECODE* bytecode;
    };

    struct StageRuntime
    {
        const wchar_t* name = nullptr;
        const D3D12_SHADER_BYTECODE* bytecode = nullptr;
        ShaderBlobInfo info;
    };

    void LogShaderStages(LONG call, void* device, const wchar_t* api, const ShaderStage* stages, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
        {
            LogShaderStage(call, device, api, stages[i].name, *stages[i].bytecode);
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

    /*------------------------------------------------------------------ dump helpers*/

    void AppendFormat(std::wstring& out, const wchar_t* format, ...)
    {
        wchar_t buffer[4096] = {};
        va_list args;
        va_start(args, format);
        _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, format, args);
        va_end(args);
        out += buffer;
    }

    std::wstring FormatHash(unsigned long long hash)
    {
        wchar_t buffer[32] = {};
        _snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"0x%016llX", hash);
        return buffer;
    }

    std::wstring FormatPointer(void* pointer)
    {
        wchar_t buffer[32] = {};
        _snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"0x%p", pointer);
        return buffer;
    }

    std::wstring FormatTimestamp(const SYSTEMTIME& st, bool filenameSafe)
    {
        wchar_t buffer[64] = {};
        if (filenameSafe)
        {
            _snwprintf_s(buffer, _countof(buffer), _TRUNCATE,
                L"%04u%02u%02u_%02u%02u%02u_%03u",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        }
        else
        {
            _snwprintf_s(buffer, _countof(buffer), _TRUNCATE,
                L"%04u-%02u-%02uT%02u:%02u:%02u.%03u",
                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        }
        return buffer;
    }

    std::wstring CurrentTimestamp(bool filenameSafe)
    {
        SYSTEMTIME st = {};
        GetLocalTime(&st);
        return FormatTimestamp(st, filenameSafe);
    }

    bool DirectoryExists(const std::wstring& path)
    {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    bool EnsureDirectoryRecursive(const std::wstring& path)
    {
        if (path.empty())
        {
            return false;
        }
        std::wstring normalized = path;
        for (wchar_t& character : normalized)
        {
            if (character == L'/')
            {
                character = L'\\';
            }
        }

        size_t position = 0;
        if (normalized.size() >= 2 && normalized[1] == L':')
        {
            position = 2;
        }
        while (position < normalized.size())
        {
            const size_t slash = normalized.find(L'\\', position);
            const std::wstring part = slash == std::wstring::npos
                ? normalized
                : normalized.substr(0, slash);
            if (!part.empty() && !(part.size() == 2 && part[1] == L':'))
            {
                if (DirectoryExists(part))
                {
                    /*already present*/
                }
                else if (!CreateDirectoryW(part.c_str(), nullptr))
                {
                    if (GetLastError() != ERROR_ALREADY_EXISTS || !DirectoryExists(part))
                    {
                        return false;
                    }
                }
            }
            if (slash == std::wstring::npos)
            {
                break;
            }
            position = slash + 1;
        }
        return true;
    }

    bool SafeMemcpy(void* destination, const void* source, size_t bytes)
    {
        if (destination == nullptr || source == nullptr || bytes == 0)
        {
            return false;
        }
        __try
        {
            memcpy(destination, source, bytes);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool CopyBytesSafe(const void* pointer, size_t size, std::vector<BYTE>& out)
    {
        out.clear();
        if (pointer == nullptr || size == 0 || size > kMaxDumpBytes)
        {
            return false;
        }
        out.resize(size);
        if (!SafeMemcpy(out.data(), pointer, size))
        {
            out.clear();
            return false;
        }
        return true;
    }

    bool HashBytesSafe(const void* pointer, size_t size, unsigned long long* outHash)
    {
        if (outHash == nullptr)
        {
            return false;
        }
        *outHash = 0;
        if (pointer == nullptr || size == 0 || size > kMaxDumpBytes)
        {
            return false;
        }
        __try
        {
            *outHash = Fnv1a64(static_cast<const BYTE*>(pointer), size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            *outHash = 0;
            return false;
        }
    }

    UINT32 FloatBits(float value)
    {
        UINT32 bits = 0;
        memcpy(&bits, &value, sizeof(bits));
        return bits;
    }

    std::vector<D3D12_SO_DECLARATION_ENTRY> CopySoDeclarationsSafe(const D3D12_STREAM_OUTPUT_DESC& so)
    {
        std::vector<D3D12_SO_DECLARATION_ENTRY> result;
        if (so.pSODeclaration == nullptr || so.NumEntries == 0 || so.NumEntries > 32)
        {
            return result;
        }
        result.resize(so.NumEntries);
        const size_t bytes = static_cast<size_t>(so.NumEntries) * sizeof(D3D12_SO_DECLARATION_ENTRY);
        if (!SafeMemcpy(result.data(), so.pSODeclaration, bytes))
        {
            result.clear();
        }
        return result;
    }

    std::vector<UINT> CopySoStridesSafe(const D3D12_STREAM_OUTPUT_DESC& so)
    {
        std::vector<UINT> result;
        if (so.pBufferStrides == nullptr || so.NumStrides == 0 || so.NumStrides > 16)
        {
            return result;
        }
        result.resize(so.NumStrides);
        const size_t bytes = static_cast<size_t>(so.NumStrides) * sizeof(UINT);
        if (!SafeMemcpy(result.data(), so.pBufferStrides, bytes))
        {
            result.clear();
        }
        return result;
    }

    std::vector<D3D12_INPUT_ELEMENT_DESC> CopyInputElementsSafe(const D3D12_INPUT_LAYOUT_DESC& layout)
    {
        std::vector<D3D12_INPUT_ELEMENT_DESC> result;
        if (layout.pInputElementDescs == nullptr || layout.NumElements == 0 || layout.NumElements > 64)
        {
            return result;
        }
        result.resize(layout.NumElements);
        const size_t bytes = static_cast<size_t>(layout.NumElements) * sizeof(D3D12_INPUT_ELEMENT_DESC);
        if (!SafeMemcpy(result.data(), layout.pInputElementDescs, bytes))
        {
            result.clear();
        }
        return result;
    }

    bool CopyFixedStringSafe(char* destination, size_t count, const char* source)
    {
        if (destination == nullptr || count == 0)
        {
            return false;
        }
        destination[0] = '\0';
        if (source == nullptr)
        {
            return false;
        }
        __try
        {
            for (size_t i = 0; i + 1 < count; ++i)
            {
                const char value = source[i];
                if (value == '\0')
                {
                    break;
                }
                destination[i] = value;
            }
            destination[count - 1] = '\0';
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            destination[0] = '\0';
            return false;
        }
    }

    std::wstring CopySemanticNameSafe(const char* pointer)
    {
        if (pointer == nullptr)
        {
            return L"";
        }
        char buffer[64] = {};
        CopyFixedStringSafe(buffer, _countof(buffer), pointer);
        std::wstring result;
        for (const char value : buffer)
        {
            if (value == '\0')
            {
                break;
            }
            const unsigned char byte = static_cast<unsigned char>(value);
            result += (byte >= 0x20 && byte <= 0x7E) ? static_cast<wchar_t>(byte) : L'?';
        }
        return result;
    }

    std::wstring JsonString(const std::wstring& value)
    {
        std::wstring out;
        out += L'"';
        for (const wchar_t character : value)
        {
            switch (character)
            {
            case L'"': out += L"\\\""; break;
            case L'\\': out += L"\\\\"; break;
            case L'\b': out += L"\\b"; break;
            case L'\f': out += L"\\f"; break;
            case L'\n': out += L"\\n"; break;
            case L'\r': out += L"\\r"; break;
            case L'\t': out += L"\\t"; break;
            default:
                if (character < 0x20)
                {
                    wchar_t escaped[16] = {};
                    _snwprintf_s(escaped, _countof(escaped), _TRUNCATE, L"\\u%04X",
                        static_cast<unsigned>(character));
                    out += escaped;
                }
                else
                {
                    out += character;
                }
                break;
            }
        }
        out += L'"';
        return out;
    }

    std::wstring JsonNullableString(const std::wstring& value)
    {
        return value.empty() ? std::wstring(L"null") : JsonString(value);
    }

    std::wstring JsonFloat(float value)
    {
        wchar_t buffer[64] = {};
        _snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"%.9g", static_cast<double>(value));
        for (size_t i = 0; buffer[i] != L'\0'; ++i)
        {
            if (buffer[i] == L',')
            {
                buffer[i] = L'.';
            }
        }
        return buffer;
    }

    bool WriteContentAddressedFile(
        const std::wstring& directory,
        const std::wstring& fileName,
        const std::vector<BYTE>& data,
        bool* outWritten,
        bool* outExisted)
    {
        if (outWritten != nullptr)
        {
            *outWritten = false;
        }
        if (outExisted != nullptr)
        {
            *outExisted = false;
        }
        if (directory.empty() || fileName.empty() || data.empty())
        {
            return false;
        }
        const std::wstring fullPath = directory + L"\\" + fileName;
        HANDLE file = CreateFileW(
            fullPath.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            if (GetLastError() == ERROR_FILE_EXISTS)
            {
                if (outExisted != nullptr)
                {
                    *outExisted = true;
                }
                return true;
            }
            return false;
        }

        DWORD bytesWritten = 0;
        const BOOL writeOk = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &bytesWritten, nullptr);
        BOOL flushOk = FALSE;
        if (writeOk && bytesWritten == data.size())
        {
            flushOk = FlushFileBuffers(file);
        }
        CloseHandle(file);
        if (!writeOk || bytesWritten != data.size() || !flushOk)
        {
            DeleteFileW(fullPath.c_str());
            return false;
        }
        if (outWritten != nullptr)
        {
            *outWritten = true;
        }
        return true;
    }

    struct DumpedArtifact
    {
        bool present = false;
        unsigned long long hash = 0;
        size_t bytes = 0;
        bool written = false;
        bool existed = false;
        std::wstring relativePath;
    };

    DumpedArtifact DumpShaderLocked(
        LONG call,
        void* device,
        const wchar_t* api,
        const wchar_t* stage,
        const D3D12_SHADER_BYTECODE& bytecode,
        const ShaderBlobInfo& info)
    {
        DumpedArtifact artifact;
        if (!info.present)
        {
            return artifact;
        }
        artifact.present = true;
        artifact.hash = info.hash;
        artifact.bytes = info.bytes;

        if (info.fault || info.bytes == 0 || info.bytes > kMaxDumpBytes)
        {
            ProxyLog(
                L"INFO",
                L"[pso_trace] dump shader skipped call=%ld api=%s stage=%s hash=0x%016llX bytes=%zu reason=%s",
                static_cast<long>(call),
                api,
                stage,
                info.hash,
                info.bytes,
                info.fault ? L"fault" : (info.bytes == 0 ? L"empty" : L"too_large"));
            return artifact;
        }

        std::vector<BYTE> data;
        if (!CopyBytesSafe(bytecode.pShaderBytecode, info.bytes, data))
        {
            ProxyLog(
                L"WARN",
                L"[pso_trace] dump shader failed call=%ld api=%s stage=%s hash=0x%016llX bytes=%zu reason=copy_fault",
                static_cast<long>(call),
                api,
                stage,
                info.hash,
                info.bytes);
            return artifact;
        }

        const wchar_t* extension = info.isDxbc ? L".dxbc" : L".bin";
        wchar_t fileName[128] = {};
        _snwprintf_s(fileName, _countof(fileName), _TRUNCATE,
            L"%016llX_%zu%s", info.hash, info.bytes, extension);
        artifact.relativePath = std::wstring(L"shaders/") + fileName;

        wchar_t key[160] = {};
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"%016llX:%zu", info.hash, info.bytes);
        if (g_dump.dumpedShaders.find(key) != g_dump.dumpedShaders.end())
        {
            artifact.existed = true;
            return artifact;
        }

        const bool ok = WriteContentAddressedFile(g_dump.shadersDir, fileName, data,
            &artifact.written, &artifact.existed);
        if (!ok)
        {
            ProxyLog(
                L"WARN",
                L"[pso_trace] dump shader failed call=%ld api=%s stage=%s hash=0x%016llX bytes=%zu file=shaders/%s error=%lu",
                static_cast<long>(call),
                api,
                stage,
                info.hash,
                info.bytes,
                fileName,
                GetLastError());
            return artifact;
        }
        g_dump.dumpedShaders.insert(key);
        ProxyLog(
            L"INFO",
            L"[pso_trace] dump shader call=%ld device=%p api=%s stage=%s hash=0x%016llX bytes=%zu file=shaders/%s written=%d exists=%d",
            static_cast<long>(call),
            device,
            api,
            stage,
            info.hash,
            info.bytes,
            fileName,
            artifact.written ? 1 : 0,
            artifact.existed ? 1 : 0);
        return artifact;
    }

    void RecordRootSignatureCapture(void* rootSignature, UINT nodeMask, const void* blob, SIZE_T blobLength)
    {
        if (rootSignature == nullptr || blob == nullptr || blobLength == 0 || blobLength > kMaxDumpBytes)
        {
            return;
        }

        std::vector<BYTE> data;
        if (!CopyBytesSafe(blob, blobLength, data))
        {
            ProxyLog(L"WARN", L"[pso_trace] rootsig capture failed ptr=%p bytes=%zu reason=copy_fault",
                rootSignature, static_cast<size_t>(blobLength));
            return;
        }
        RootSigCapture capture;
        capture.pointer = rootSignature;
        capture.nodeMask = nodeMask;
        capture.bytes = data.size();
        capture.hash = Fnv1a64(data.data(), data.size());
        capture.data.swap(data);

        bool accepted = false;
        AcquireSRWLockExclusive(&g_dumpLock);
        if (g_dump.enabled)
        {
            size_t existingIndex = static_cast<size_t>(-1);
            for (size_t i = 0; i < g_dump.rootSigs.size(); ++i)
            {
                if (g_dump.rootSigs[i].pointer == rootSignature)
                {
                    existingIndex = i;
                    break;
                }
            }
            const SIZE_T existingBytes = existingIndex != static_cast<size_t>(-1)
                ? g_dump.rootSigs[existingIndex].bytes
                : 0;
            if (g_dump.capturedRootSigBytes - existingBytes + capture.bytes <= kMaxRootSigTotalBytes &&
                (existingIndex != static_cast<size_t>(-1) || g_dump.rootSigs.size() < kMaxRootSigCaptures))
            {
                if (existingIndex != static_cast<size_t>(-1))
                {
                    g_dump.capturedRootSigBytes -= existingBytes;
                    g_dump.rootSigs[existingIndex] = capture;
                }
                else
                {
                    g_dump.rootSigs.push_back(capture);
                }
                g_dump.capturedRootSigBytes += capture.bytes;
                accepted = true;
            }
        }
        ReleaseSRWLockExclusive(&g_dumpLock);

        if (accepted)
        {
            ProxyLog(
                L"INFO",
                L"[pso_trace] rootsig captured ptr=%p node_mask=%u bytes=%zu hash=0x%016llX",
                rootSignature,
                static_cast<unsigned>(nodeMask),
                capture.bytes,
                capture.hash);
        }
    }

    DumpedArtifact DumpRootSignatureLocked(void* rootSignature, UINT* outNodeMask, bool* outCaptured)
    {
        DumpedArtifact artifact;
        if (outNodeMask != nullptr)
        {
            *outNodeMask = 0;
        }
        if (outCaptured != nullptr)
        {
            *outCaptured = false;
        }
        if (rootSignature == nullptr)
        {
            return artifact;
        }

        const RootSigCapture* capture = nullptr;
        for (size_t i = g_dump.rootSigs.size(); i > 0; --i)
        {
            if (g_dump.rootSigs[i - 1].pointer == rootSignature)
            {
                capture = &g_dump.rootSigs[i - 1];
                break;
            }
        }
        if (capture == nullptr)
        {
            return artifact;
        }
        if (outCaptured != nullptr)
        {
            *outCaptured = true;
        }
        if (outNodeMask != nullptr)
        {
            *outNodeMask = capture->nodeMask;
        }
        artifact.present = true;
        artifact.hash = capture->hash;
        artifact.bytes = capture->bytes;

        wchar_t fileName[128] = {};
        _snwprintf_s(fileName, _countof(fileName), _TRUNCATE, L"%016llX_%zu.bin",
            capture->hash, capture->bytes);
        artifact.relativePath = std::wstring(L"rootsigs/") + fileName;

        wchar_t key[160] = {};
        _snwprintf_s(key, _countof(key), _TRUNCATE, L"%016llX:%zu", capture->hash, capture->bytes);
        if (g_dump.dumpedRootSigs.find(key) != g_dump.dumpedRootSigs.end())
        {
            artifact.existed = true;
            return artifact;
        }

        const bool ok = WriteContentAddressedFile(g_dump.rootsigsDir, fileName, capture->data,
            &artifact.written, &artifact.existed);
        if (!ok)
        {
            ProxyLog(
                L"WARN",
                L"[pso_trace] dump rootsig failed ptr=%p hash=0x%016llX bytes=%zu file=rootsigs/%s error=%lu",
                rootSignature,
                capture->hash,
                capture->bytes,
                fileName,
                GetLastError());
            return artifact;
        }
        g_dump.dumpedRootSigs.insert(key);
        ProxyLog(
            L"INFO",
            L"[pso_trace] dump rootsig ptr=%p hash=0x%016llX bytes=%zu node_mask=%u file=rootsigs/%s written=%d exists=%d",
            rootSignature,
            capture->hash,
            capture->bytes,
            static_cast<unsigned>(capture->nodeMask),
            fileName,
            artifact.written ? 1 : 0,
            artifact.existed ? 1 : 0);
        return artifact;
    }

    void AppendRootSigJson(
        std::wstring& json,
        void* rootSignature,
        const DumpedArtifact& rootSigArtifact,
        UINT rootSigNodeMask,
        bool rootSigCaptured)
    {
        AppendFormat(json, L"\"root_sig\":%s,", JsonString(FormatPointer(rootSignature)).c_str());
        if (rootSigCaptured && rootSigArtifact.present)
        {
            AppendFormat(json, L"\"root_sig_node_mask\":%u,", static_cast<unsigned>(rootSigNodeMask));
            AppendFormat(json, L"\"root_sig_hash\":%s,", JsonString(FormatHash(rootSigArtifact.hash)).c_str());
            AppendFormat(json, L"\"root_sig_bytes\":%zu,", rootSigArtifact.bytes);
            AppendFormat(json, L"\"root_sig_file\":%s,",
                JsonNullableString(rootSigArtifact.relativePath).c_str());
        }
        else
        {
            json += L"\"root_sig_node_mask\":null,";
            json += L"\"root_sig_hash\":null,";
            json += L"\"root_sig_bytes\":null,";
            json += L"\"root_sig_file\":null,";
        }
    }

    void AppendShaderStagesJson(
        std::wstring& json,
        const StageRuntime* stages,
        const DumpedArtifact* artifacts,
        size_t count)
    {
        json += L"\"shader_stages\":[";
        bool first = true;
        for (size_t i = 0; i < count; ++i)
        {
            if (!stages[i].info.present)
            {
                continue;
            }
            if (!first)
            {
                json += L",";
            }
            first = false;
            const ShaderBlobInfo& info = stages[i].info;
            const wchar_t* container = info.isDxbc
                ? (info.isDxil ? L"DXBC+DXIL" : L"DXBC")
                : L"other";
            json += L"{";
            AppendFormat(json, L"\"stage\":%s,", JsonString(stages[i].name).c_str());
            AppendFormat(json, L"\"bytes\":%zu,", info.bytes);
            AppendFormat(json, L"\"hash\":%s,", JsonString(FormatHash(info.hash)).c_str());
            AppendFormat(json, L"\"container\":%s,", JsonString(container).c_str());
            AppendFormat(json, L"\"dxil\":%d,", info.isDxil ? 1 : 0);
            AppendFormat(json, L"\"sfi0\":%d,", info.hasSfi0 ? 1 : 0);
            AppendFormat(json, L"\"sfi0_flags\":%s,",
                JsonString(FormatHash(static_cast<unsigned long long>(info.sfi0Flags))).c_str());
            AppendFormat(json, L"\"sfi0_bits\":%s,", JsonString(info.sfi0Bits).c_str());
            AppendFormat(json, L"\"signatures\":%s,", JsonString(info.signatures).c_str());
            AppendFormat(json, L"\"fault\":%d,", info.fault ? 1 : 0);
            const bool hasFile = artifacts[i].present && !artifacts[i].relativePath.empty() &&
                (artifacts[i].written || artifacts[i].existed) &&
                !info.fault && info.bytes != 0 && info.bytes <= kMaxDumpBytes;
            AppendFormat(json, L"\"file\":%s", JsonNullableString(hasFile ? artifacts[i].relativePath : L"").c_str());
            json += L"}";
        }
        json += L"]";
    }

    std::wstring BuildStageKey(const StageRuntime* stages, size_t count)
    {
        std::wstring key;
        for (size_t i = 0; i < count; ++i)
        {
            if (i != 0)
            {
                key += L"|";
            }
            if (!stages[i].info.present)
            {
                key += L"-";
            }
            else
            {
                AppendFormat(key, L"%s:%016llX:%zu:%d",
                    stages[i].name,
                    stages[i].info.hash,
                    stages[i].info.bytes,
                    stages[i].info.fault ? 1 : 0);
            }
        }
        return key;
    }

    std::wstring BuildComputeShapeKey(void* device,
                                      const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
                                      const StageRuntime* stages, size_t stageCount,
                                      unsigned long long cachedHash)
    {
        std::wstring key;
        AppendFormat(key, L"C|dev=%p|root=%p|flags=%X|node=%u|cached=%zu:%016llX|",
            device,
            desc->pRootSignature,
            static_cast<unsigned>(desc->Flags),
            static_cast<unsigned>(desc->NodeMask),
            desc->CachedPSO.CachedBlobSizeInBytes,
            cachedHash);
        key += BuildStageKey(stages, stageCount);
        return key;
    }

    std::wstring BuildGraphicsShapeKey(void* device,
                                       const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
                                       const StageRuntime* stages, size_t stageCount,
                                       unsigned long long cachedHash)
    {
        std::wstring key;
        AppendFormat(key,
            L"G|dev=%p|root=%p|flags=%X|node=%u|cached=%zu:%016llX|"
            L"sample=%u:%u mask=%X|blend=%d:%d|",
            device,
            desc->pRootSignature,
            static_cast<unsigned>(desc->Flags),
            static_cast<unsigned>(desc->NodeMask),
            desc->CachedPSO.CachedBlobSizeInBytes,
            cachedHash,
            static_cast<unsigned>(desc->SampleDesc.Count),
            static_cast<unsigned>(desc->SampleDesc.Quality),
            static_cast<unsigned>(desc->SampleMask),
            desc->BlendState.AlphaToCoverageEnable ? 1 : 0,
            desc->BlendState.IndependentBlendEnable ? 1 : 0);
        for (size_t i = 0; i < 8; ++i)
        {
            const D3D12_RENDER_TARGET_BLEND_DESC& rt = desc->BlendState.RenderTarget[i];
            AppendFormat(key, L"%d:%d:%u:%u:%u:%u:%u:%u:%u:%u:%u;",
                rt.BlendEnable ? 1 : 0,
                rt.LogicOpEnable ? 1 : 0,
                static_cast<unsigned>(rt.SrcBlend),
                static_cast<unsigned>(rt.DestBlend),
                static_cast<unsigned>(rt.BlendOp),
                static_cast<unsigned>(rt.SrcBlendAlpha),
                static_cast<unsigned>(rt.DestBlendAlpha),
                static_cast<unsigned>(rt.BlendOpAlpha),
                static_cast<unsigned>(rt.LogicOp),
                static_cast<unsigned>(rt.RenderTargetWriteMask),
                static_cast<unsigned>(i));
        }
        AppendFormat(key, L"|rast=%u:%u:%d:%d:%08X:%08X:%d:%d:%d:%u:%u|",
            static_cast<unsigned>(desc->RasterizerState.FillMode),
            static_cast<unsigned>(desc->RasterizerState.CullMode),
            desc->RasterizerState.FrontCounterClockwise ? 1 : 0,
            desc->RasterizerState.DepthBias,
            FloatBits(desc->RasterizerState.DepthBiasClamp),
            FloatBits(desc->RasterizerState.SlopeScaledDepthBias),
            desc->RasterizerState.DepthClipEnable ? 1 : 0,
            desc->RasterizerState.MultisampleEnable ? 1 : 0,
            desc->RasterizerState.AntialiasedLineEnable ? 1 : 0,
            static_cast<unsigned>(desc->RasterizerState.ForcedSampleCount),
            static_cast<unsigned>(desc->RasterizerState.ConservativeRaster));
        const D3D12_DEPTH_STENCIL_DESC& dss = desc->DepthStencilState;
        AppendFormat(key, L"ds=%d:%u:%u:%d:%u:%u:%u:%u:%u:%u:%u:%u:%u:%u|",
            dss.DepthEnable ? 1 : 0,
            static_cast<unsigned>(dss.DepthWriteMask),
            static_cast<unsigned>(dss.DepthFunc),
            dss.StencilEnable ? 1 : 0,
            static_cast<unsigned>(dss.StencilReadMask),
            static_cast<unsigned>(dss.StencilWriteMask),
            static_cast<unsigned>(dss.FrontFace.StencilFailOp),
            static_cast<unsigned>(dss.FrontFace.StencilDepthFailOp),
            static_cast<unsigned>(dss.FrontFace.StencilPassOp),
            static_cast<unsigned>(dss.FrontFace.StencilFunc),
            static_cast<unsigned>(dss.BackFace.StencilFailOp),
            static_cast<unsigned>(dss.BackFace.StencilDepthFailOp),
            static_cast<unsigned>(dss.BackFace.StencilPassOp),
            static_cast<unsigned>(dss.BackFace.StencilFunc));
        AppendFormat(key, L"|cut=%u|top=%u|nrtv=%u|dsv=%u|",
            static_cast<unsigned>(desc->IBStripCutValue),
            static_cast<unsigned>(desc->PrimitiveTopologyType),
            static_cast<unsigned>(desc->NumRenderTargets),
            static_cast<unsigned>(desc->DSVFormat));
        for (size_t i = 0; i < 8; ++i)
        {
            AppendFormat(key, L"%u,", static_cast<unsigned>(desc->RTVFormats[i]));
        }
        AppendFormat(key, L"|so=%u:%u:%u|", desc->StreamOutput.NumEntries,
            desc->StreamOutput.NumStrides, desc->StreamOutput.RasterizedStream);
        const std::vector<D3D12_SO_DECLARATION_ENTRY> declarations =
            CopySoDeclarationsSafe(desc->StreamOutput);
        for (const D3D12_SO_DECLARATION_ENTRY& entry : declarations)
        {
            const std::wstring semantic = CopySemanticNameSafe(entry.SemanticName);
            AppendFormat(key, L"%s:%u:%u:%u:%u;",
                semantic.c_str(), entry.SemanticIndex, entry.StartComponent,
                entry.ComponentCount, entry.OutputSlot);
        }
        const std::vector<UINT> strides = CopySoStridesSafe(desc->StreamOutput);
        if (!strides.empty())
        {
            AppendFormat(key, L"|strides=%u:", static_cast<unsigned>(strides.size()));
            for (const UINT stride : strides)
            {
                AppendFormat(key, L"%u,", stride);
            }
        }
        AppendFormat(key, L"|il=%u:", static_cast<unsigned>(desc->InputLayout.NumElements));
        const std::vector<D3D12_INPUT_ELEMENT_DESC> inputElements =
            CopyInputElementsSafe(desc->InputLayout);
        for (const D3D12_INPUT_ELEMENT_DESC& element : inputElements)
        {
            const std::wstring semantic = CopySemanticNameSafe(element.SemanticName);
            AppendFormat(key, L"%s:%u:%u:%u:%u:%u:%u;",
                semantic.c_str(), element.SemanticIndex, static_cast<unsigned>(element.Format),
                element.InputSlot, element.AlignedByteOffset,
                static_cast<unsigned>(element.InputSlotClass), element.InstanceDataStepRate);
        }
        AppendFormat(key, L"|%s", BuildStageKey(stages, stageCount).c_str());
        return key;
    }

    std::wstring BuildComputeStaticJson(
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
        void* device,
        LONG call,
        const StageRuntime* stages,
        const DumpedArtifact* artifacts,
        size_t stageCount,
        const DumpedArtifact& rootSigArtifact,
        UINT rootSigNodeMask,
        bool rootSigCaptured,
        unsigned long long cachedHash)
    {
        std::wstring json;
        (void)call;
        AppendFormat(json, L"\"api\":%s,", JsonString(L"CreateComputePipelineState").c_str());
        AppendFormat(json, L"\"device\":%s,", JsonString(FormatPointer(device)).c_str());
        AppendRootSigJson(json, desc->pRootSignature, rootSigArtifact, rootSigNodeMask, rootSigCaptured);
        AppendFormat(json, L"\"flags\":\"0x%X\",", static_cast<unsigned>(desc->Flags));
        AppendFormat(json, L"\"node_mask\":%u,", static_cast<unsigned>(desc->NodeMask));
        AppendFormat(json, L"\"cached_pso_bytes\":%zu,", desc->CachedPSO.CachedBlobSizeInBytes);
        if (desc->CachedPSO.CachedBlobSizeInBytes != 0 && desc->CachedPSO.pCachedBlob != nullptr)
        {
            AppendFormat(json, L"\"cached_pso_hash\":%s,",
                JsonString(FormatHash(cachedHash)).c_str());
        }
        else
        {
            json += L"\"cached_pso_hash\":null,";
        }
        json += L"\"stages\":\"CS\",";
        AppendShaderStagesJson(json, stages, artifacts, stageCount);
        return json;
    }

    void AppendStreamOutputJson(std::wstring& json, const D3D12_STREAM_OUTPUT_DESC& so)
    {
        json += L"\"stream_output\":{";
        AppendFormat(json, L"\"num_entries\":%u,", so.NumEntries);
        AppendFormat(json, L"\"num_strides\":%u,", so.NumStrides);
        AppendFormat(json, L"\"rasterized_stream\":%u,", so.RasterizedStream);
        json += L"\"declaration\":[";
        const std::vector<D3D12_SO_DECLARATION_ENTRY> declarations = CopySoDeclarationsSafe(so);
        for (size_t i = 0; i < declarations.size(); ++i)
        {
            if (i != 0)
            {
                json += L",";
            }
            const D3D12_SO_DECLARATION_ENTRY& entry = declarations[i];
            json += L"{";
            AppendFormat(json, L"\"semantic_name\":%s,",
                JsonString(CopySemanticNameSafe(entry.SemanticName)).c_str());
            AppendFormat(json, L"\"semantic_index\":%u,", entry.SemanticIndex);
            AppendFormat(json, L"\"start_component\":%u,", entry.StartComponent);
            AppendFormat(json, L"\"component_count\":%u,", entry.ComponentCount);
            AppendFormat(json, L"\"output_slot\":%u", entry.OutputSlot);
            json += L"}";
        }
        json += L"],\"buffer_strides\":[";
        const std::vector<UINT> strides = CopySoStridesSafe(so);
        for (size_t i = 0; i < strides.size(); ++i)
        {
            if (i != 0)
            {
                json += L",";
            }
            AppendFormat(json, L"%u", strides[i]);
        }
        json += L"]},";
    }

    void AppendInputLayoutJson(std::wstring& json, const D3D12_INPUT_LAYOUT_DESC& layout)
    {
        const std::vector<D3D12_INPUT_ELEMENT_DESC> elements = CopyInputElementsSafe(layout);
        AppendFormat(json, L"\"input_layout\":{\"num_elements\":%u,\"elements\":[",
            static_cast<unsigned>(layout.NumElements));
        for (size_t i = 0; i < elements.size(); ++i)
        {
            if (i != 0)
            {
                json += L",";
            }
            const D3D12_INPUT_ELEMENT_DESC& element = elements[i];
            json += L"{";
            AppendFormat(json, L"\"semantic_name\":%s,",
                JsonString(CopySemanticNameSafe(element.SemanticName)).c_str());
            AppendFormat(json, L"\"semantic_index\":%u,", element.SemanticIndex);
            AppendFormat(json, L"\"format\":%u,", static_cast<unsigned>(element.Format));
            AppendFormat(json, L"\"input_slot\":%u,", element.InputSlot);
            AppendFormat(json, L"\"aligned_byte_offset\":%u,", element.AlignedByteOffset);
            AppendFormat(json, L"\"input_slot_class\":%u,",
                static_cast<unsigned>(element.InputSlotClass));
            AppendFormat(json, L"\"instance_data_step_rate\":%u", element.InstanceDataStepRate);
            json += L"}";
        }
        json += L"]},";
    }

    void AppendGraphicsDescriptorJson(std::wstring& json, const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc)
    {
        json += L"\"blend_state\":{";
        AppendFormat(json, L"\"alpha_to_coverage\":%d,",
            desc->BlendState.AlphaToCoverageEnable ? 1 : 0);
        AppendFormat(json, L"\"independent_blend\":%d,",
            desc->BlendState.IndependentBlendEnable ? 1 : 0);
        json += L"\"render_target\":[";
        for (size_t i = 0; i < 8; ++i)
        {
            if (i != 0)
            {
                json += L",";
            }
            const D3D12_RENDER_TARGET_BLEND_DESC& rt = desc->BlendState.RenderTarget[i];
            json += L"{";
            AppendFormat(json, L"\"blend_enable\":%d,", rt.BlendEnable ? 1 : 0);
            AppendFormat(json, L"\"logic_op_enable\":%d,", rt.LogicOpEnable ? 1 : 0);
            AppendFormat(json, L"\"src_blend\":%u,", static_cast<unsigned>(rt.SrcBlend));
            AppendFormat(json, L"\"dest_blend\":%u,", static_cast<unsigned>(rt.DestBlend));
            AppendFormat(json, L"\"blend_op\":%u,", static_cast<unsigned>(rt.BlendOp));
            AppendFormat(json, L"\"src_blend_alpha\":%u,", static_cast<unsigned>(rt.SrcBlendAlpha));
            AppendFormat(json, L"\"dest_blend_alpha\":%u,", static_cast<unsigned>(rt.DestBlendAlpha));
            AppendFormat(json, L"\"blend_op_alpha\":%u,", static_cast<unsigned>(rt.BlendOpAlpha));
            AppendFormat(json, L"\"logic_op\":%u,", static_cast<unsigned>(rt.LogicOp));
            AppendFormat(json, L"\"render_target_write_mask\":%u", static_cast<unsigned>(rt.RenderTargetWriteMask));
            json += L"}";
        }
        json += L"]},";

        const D3D12_RASTERIZER_DESC& raster = desc->RasterizerState;
        json += L"\"rasterizer_state\":{";
        AppendFormat(json, L"\"fill_mode\":%u,", static_cast<unsigned>(raster.FillMode));
        AppendFormat(json, L"\"cull_mode\":%u,", static_cast<unsigned>(raster.CullMode));
        AppendFormat(json, L"\"front_counter_clockwise\":%d,", raster.FrontCounterClockwise ? 1 : 0);
        AppendFormat(json, L"\"depth_bias\":%d,", raster.DepthBias);
        AppendFormat(json, L"\"depth_bias_clamp\":%s,", JsonFloat(raster.DepthBiasClamp).c_str());
        AppendFormat(json, L"\"slope_scaled_depth_bias\":%s,",
            JsonFloat(raster.SlopeScaledDepthBias).c_str());
        AppendFormat(json, L"\"depth_clip_enable\":%d,", raster.DepthClipEnable ? 1 : 0);
        AppendFormat(json, L"\"multisample_enable\":%d,", raster.MultisampleEnable ? 1 : 0);
        AppendFormat(json, L"\"antialiased_line_enable\":%d,", raster.AntialiasedLineEnable ? 1 : 0);
        AppendFormat(json, L"\"forced_sample_count\":%u,", static_cast<unsigned>(raster.ForcedSampleCount));
        AppendFormat(json, L"\"conservative_raster\":%u", static_cast<unsigned>(raster.ConservativeRaster));
        json += L"},";

        const D3D12_DEPTH_STENCIL_DESC& dss = desc->DepthStencilState;
        json += L"\"depth_stencil_state\":{";
        AppendFormat(json, L"\"depth_enable\":%d,", dss.DepthEnable ? 1 : 0);
        AppendFormat(json, L"\"depth_write_mask\":%u,", static_cast<unsigned>(dss.DepthWriteMask));
        AppendFormat(json, L"\"depth_func\":%u,", static_cast<unsigned>(dss.DepthFunc));
        AppendFormat(json, L"\"stencil_enable\":%d,", dss.StencilEnable ? 1 : 0);
        AppendFormat(json, L"\"stencil_read_mask\":%u,", static_cast<unsigned>(dss.StencilReadMask));
        AppendFormat(json, L"\"stencil_write_mask\":%u,", static_cast<unsigned>(dss.StencilWriteMask));
        json += L"\"front_face\":{";
        AppendFormat(json, L"\"stencil_fail_op\":%u,", static_cast<unsigned>(dss.FrontFace.StencilFailOp));
        AppendFormat(json, L"\"stencil_depth_fail_op\":%u,",
            static_cast<unsigned>(dss.FrontFace.StencilDepthFailOp));
        AppendFormat(json, L"\"stencil_pass_op\":%u,", static_cast<unsigned>(dss.FrontFace.StencilPassOp));
        AppendFormat(json, L"\"stencil_func\":%u", static_cast<unsigned>(dss.FrontFace.StencilFunc));
        json += L"},\"back_face\":{";
        AppendFormat(json, L"\"stencil_fail_op\":%u,", static_cast<unsigned>(dss.BackFace.StencilFailOp));
        AppendFormat(json, L"\"stencil_depth_fail_op\":%u,",
            static_cast<unsigned>(dss.BackFace.StencilDepthFailOp));
        AppendFormat(json, L"\"stencil_pass_op\":%u,", static_cast<unsigned>(dss.BackFace.StencilPassOp));
        AppendFormat(json, L"\"stencil_func\":%u", static_cast<unsigned>(dss.BackFace.StencilFunc));
        json += L"}},";

        AppendFormat(json, L"\"ib_strip_cut_value\":%u,",
            static_cast<unsigned>(desc->IBStripCutValue));
        AppendFormat(json, L"\"primitive_topology_type\":%u,",
            static_cast<unsigned>(desc->PrimitiveTopologyType));
        AppendFormat(json, L"\"num_render_targets\":%u,", static_cast<unsigned>(desc->NumRenderTargets));
        json += L"\"rtv_formats\":[";
        for (size_t i = 0; i < 8; ++i)
        {
            if (i != 0)
            {
                json += L",";
            }
            AppendFormat(json, L"%u", static_cast<unsigned>(desc->RTVFormats[i]));
        }
        json += L"],";
        AppendFormat(json, L"\"dsv_format\":%u,", static_cast<unsigned>(desc->DSVFormat));
        AppendFormat(json, L"\"sample_desc\":{\"count\":%u,\"quality\":%u},",
            static_cast<unsigned>(desc->SampleDesc.Count),
            static_cast<unsigned>(desc->SampleDesc.Quality));
        AppendFormat(json, L"\"sample_mask\":\"0x%X\",", static_cast<unsigned>(desc->SampleMask));
        AppendStreamOutputJson(json, desc->StreamOutput);
        AppendInputLayoutJson(json, desc->InputLayout);
    }

    std::wstring BuildGraphicsStaticJson(
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
        void* device,
        LONG call,
        const StageRuntime* stages,
        const DumpedArtifact* artifacts,
        size_t stageCount,
        const DumpedArtifact& rootSigArtifact,
        UINT rootSigNodeMask,
        bool rootSigCaptured,
        unsigned long long cachedHash,
        const wchar_t* stageSummary)
    {
        std::wstring json;
        (void)call;
        AppendFormat(json, L"\"api\":%s,", JsonString(L"CreateGraphicsPipelineState").c_str());
        AppendFormat(json, L"\"device\":%s,", JsonString(FormatPointer(device)).c_str());
        AppendRootSigJson(json, desc->pRootSignature, rootSigArtifact, rootSigNodeMask, rootSigCaptured);
        AppendFormat(json, L"\"flags\":\"0x%X\",", static_cast<unsigned>(desc->Flags));
        AppendFormat(json, L"\"node_mask\":%u,", static_cast<unsigned>(desc->NodeMask));
        AppendFormat(json, L"\"cached_pso_bytes\":%zu,", desc->CachedPSO.CachedBlobSizeInBytes);
        if (desc->CachedPSO.CachedBlobSizeInBytes != 0 && desc->CachedPSO.pCachedBlob != nullptr)
        {
            AppendFormat(json, L"\"cached_pso_hash\":%s,",
                JsonString(FormatHash(cachedHash)).c_str());
        }
        else
        {
            json += L"\"cached_pso_hash\":null,";
        }
        AppendFormat(json, L"\"stages\":%s,", JsonString(stageSummary).c_str());
        AppendGraphicsDescriptorJson(json, desc);
        AppendShaderStagesJson(json, stages, artifacts, stageCount);
        return json;
    }

    void WriteManifestLocked()
    {
        if (!g_dump.enabled || g_dump.manifestPath.empty() || g_dump.entries.empty())
        {
            return;
        }
        std::wstring json;
        json += L"{\n";
        json += L"  \"version\": 1,\n";
        AppendFormat(json, L"  \"pid\": %lu,\n", static_cast<unsigned long>(GetCurrentProcessId()));
        AppendFormat(json, L"  \"generated\": %s,\n",
            JsonString(CurrentTimestamp(false)).c_str());
        AppendFormat(json, L"  \"dump_dir\": %s,\n",
            JsonString(g_dump.rootDir).c_str());
        json += L"  \"failed_pso\": [\n";
        for (size_t i = 0; i < g_dump.entries.size(); ++i)
        {
            const ManifestEntry& entry = g_dump.entries[i];
            json += L"    {\n";
            AppendFormat(json, L"      \"shape_id\": %ld,\n", static_cast<long>(entry.shapeId));
            AppendFormat(json, L"      \"first_call\": %ld,\n", static_cast<long>(entry.firstCall));
            AppendFormat(json, L"      \"last_call\": %ld,\n", static_cast<long>(entry.lastCall));
            AppendFormat(json, L"      \"calls\": %ld,\n", static_cast<long>(entry.calls));
            AppendFormat(json, L"      \"retries\": %ld,\n", static_cast<long>(entry.retries));
            AppendFormat(json, L"      \"first_time\": %s,\n", JsonString(entry.firstTime).c_str());
            AppendFormat(json, L"      \"last_time\": %s,\n", JsonString(entry.lastTime).c_str());
            AppendFormat(json, L"      \"first_hr\": \"0x%08lX\",\n", entry.firstHrBits);
            AppendFormat(json, L"      \"first_hr_name\": %s,\n", JsonString(entry.firstHrName).c_str());
            AppendFormat(json, L"      \"last_hr\": \"0x%08lX\",\n", entry.lastHrBits);
            AppendFormat(json, L"      \"last_hr_name\": %s,\n", JsonString(entry.lastHrName).c_str());
            json += L"      ";
            json += entry.staticJson;
            json += L"\n    }";
            if (i + 1 < g_dump.entries.size())
            {
                json += L",";
            }
            json += L"\n";
        }
        json += L"  ]\n}\n";

        const int utf8Length = WideCharToMultiByte(CP_UTF8, 0, json.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (utf8Length <= 1)
        {
            return;
        }
        std::string utf8(static_cast<size_t>(utf8Length - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, json.c_str(), -1, &utf8[0], utf8Length, nullptr, nullptr);

        HANDLE file = CreateFileW(
            g_dump.manifestPath.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            ProxyLog(L"WARN", L"[pso_trace] dump manifest write failed path=%s error=%lu",
                g_dump.manifestPath.c_str(), GetLastError());
            return;
        }
        DWORD bytesWritten = 0;
        const BOOL ok = WriteFile(file, utf8.data(), static_cast<DWORD>(utf8.size()), &bytesWritten, nullptr);
        if (ok && bytesWritten == utf8.size())
        {
            FlushFileBuffers(file);
        }
        CloseHandle(file);
        if (!ok || bytesWritten != utf8.size())
        {
            ProxyLog(L"WARN", L"[pso_trace] dump manifest write failed path=%s error=%lu",
                g_dump.manifestPath.c_str(), GetLastError());
        }
    }

    void InitializeDumpLocked()
    {
        if (g_dump.initialized)
        {
            return;
        }
        g_dump.initialized = true;
        const CapsOverrideConfig& caps = ProxyGetConfig().caps;
        if (!caps.psoDump)
        {
            return;
        }
        g_dump.rootDir = caps.psoDumpDir;
        g_dump.shadersDir = g_dump.rootDir + L"\\shaders";
        g_dump.rootsigsDir = g_dump.rootDir + L"\\rootsigs";

        if (!EnsureDirectoryRecursive(g_dump.rootDir) ||
            !EnsureDirectoryRecursive(g_dump.shadersDir) ||
            !EnsureDirectoryRecursive(g_dump.rootsigsDir))
        {
            ProxyLog(
                L"WARN",
                L"Pso dump: could not create dump directory '%s' (GetLastError=%lu); dumping disabled",
                g_dump.rootDir.c_str(),
                GetLastError());
            g_dump.enabled = false;
            return;
        }

        const std::wstring timestamp = CurrentTimestamp(true);
        for (unsigned suffix = 1; suffix < 1000; ++suffix)
        {
            wchar_t fileName[128] = {};
            if (suffix == 1)
            {
                _snwprintf_s(fileName, _countof(fileName), _TRUNCATE,
                    L"failed_pso_%s.json", timestamp.c_str());
            }
            else
            {
                _snwprintf_s(fileName, _countof(fileName), _TRUNCATE,
                    L"failed_pso_%s_%u.json", timestamp.c_str(), suffix);
            }
            const std::wstring candidate = g_dump.rootDir + L"\\" + fileName;
            if (GetFileAttributesW(candidate.c_str()) == INVALID_FILE_ATTRIBUTES)
            {
                g_dump.manifestPath = candidate;
                break;
            }
        }
        if (g_dump.manifestPath.empty())
        {
            g_dump.manifestPath = g_dump.rootDir + L"\\failed_pso.json";
        }
        g_dump.enabled = true;
        ProxyLog(
            L"INFO",
            L"Pso dump: enabled dir='%s' manifest='%s'",
            g_dump.rootDir.c_str(),
            g_dump.manifestPath.c_str());
    }

    void ProcessFailedPsoGraphis(
        void* device,
        LONG call,
        HRESULT hr,
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
        const StageRuntime* stages,
        size_t stageCount,
        const wchar_t* stageSummary)
    {
        if (desc == nullptr || !ProxyGetConfig().caps.psoDump)
        {
            return;
        }
        unsigned long long cachedHash = 0;
        HashBytesSafe(desc->CachedPSO.pCachedBlob, desc->CachedPSO.CachedBlobSizeInBytes, &cachedHash);
        const std::wstring key = BuildGraphicsShapeKey(device, desc, stages, stageCount, cachedHash);
        const std::wstring now = CurrentTimestamp(false);
        const unsigned long hrBits = static_cast<unsigned long>(hr);
        const std::wstring hrName = HResultLabel(hr);

        AcquireSRWLockExclusive(&g_dumpLock);
        if (!g_dump.enabled)
        {
            ReleaseSRWLockExclusive(&g_dumpLock);
            return;
        }
        for (ManifestEntry& entry : g_dump.entries)
        {
            if (entry.key == key)
            {
                entry.calls += 1;
                entry.retries += 1;
                entry.lastCall = call;
                entry.lastTime = now;
                entry.lastHrBits = hrBits;
                entry.lastHrName = hrName;
                ReleaseSRWLockExclusive(&g_dumpLock);
                return;
            }
        }

        DumpedArtifact artifacts[5] = {};
        for (size_t i = 0; i < stageCount && i < 5; ++i)
        {
            artifacts[i] = DumpShaderLocked(call, device, L"CreateGraphicsPipelineState",
                stages[i].name, *stages[i].bytecode, stages[i].info);
        }
        UINT rootSigNodeMask = 0;
        bool rootSigCaptured = false;
        const DumpedArtifact rootSigArtifact =
            DumpRootSignatureLocked(desc->pRootSignature, &rootSigNodeMask, &rootSigCaptured);
        const std::wstring staticJson = BuildGraphicsStaticJson(desc, device, call, stages, artifacts,
            stageCount, rootSigArtifact, rootSigNodeMask, rootSigCaptured, cachedHash, stageSummary);

        ManifestEntry entry;
        entry.shapeId = ++g_dump.nextShapeId;
        entry.firstCall = call;
        entry.lastCall = call;
        entry.calls = 1;
        entry.retries = 0;
        entry.firstTime = now;
        entry.lastTime = now;
        entry.firstHrBits = hrBits;
        entry.lastHrBits = hrBits;
        entry.firstHrName = hrName;
        entry.lastHrName = hrName;
        entry.key = key;
        entry.staticJson = staticJson;
        g_dump.entries.push_back(entry);
        WriteManifestLocked();
        ProxyLog(
            L"INFO",
            L"[pso_trace] dump_failed_pso api=CreateGraphicsPipelineState call=%ld shape_id=%ld manifest=%s",
            static_cast<long>(call),
            static_cast<long>(entry.shapeId),
            g_dump.manifestPath.c_str());
        ReleaseSRWLockExclusive(&g_dumpLock);
    }

    void ProcessFailedPsoCompute(
        void* device,
        LONG call,
        HRESULT hr,
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* desc,
        const StageRuntime* stages,
        size_t stageCount)
    {
        if (desc == nullptr || !ProxyGetConfig().caps.psoDump)
        {
            return;
        }
        unsigned long long cachedHash = 0;
        HashBytesSafe(desc->CachedPSO.pCachedBlob, desc->CachedPSO.CachedBlobSizeInBytes, &cachedHash);
        const std::wstring key = BuildComputeShapeKey(device, desc, stages, stageCount, cachedHash);
        const std::wstring now = CurrentTimestamp(false);
        const unsigned long hrBits = static_cast<unsigned long>(hr);
        const std::wstring hrName = HResultLabel(hr);

        AcquireSRWLockExclusive(&g_dumpLock);
        if (!g_dump.enabled)
        {
            ReleaseSRWLockExclusive(&g_dumpLock);
            return;
        }
        for (ManifestEntry& entry : g_dump.entries)
        {
            if (entry.key == key)
            {
                entry.calls += 1;
                entry.retries += 1;
                entry.lastCall = call;
                entry.lastTime = now;
                entry.lastHrBits = hrBits;
                entry.lastHrName = hrName;
                ReleaseSRWLockExclusive(&g_dumpLock);
                return;
            }
        }

        DumpedArtifact artifacts[1] = {};
        artifacts[0] = DumpShaderLocked(call, device, L"CreateComputePipelineState",
            stages[0].name, *stages[0].bytecode, stages[0].info);
        UINT rootSigNodeMask = 0;
        bool rootSigCaptured = false;
        const DumpedArtifact rootSigArtifact =
            DumpRootSignatureLocked(desc->pRootSignature, &rootSigNodeMask, &rootSigCaptured);
        const std::wstring staticJson = BuildComputeStaticJson(desc, device, call, stages, artifacts,
            stageCount, rootSigArtifact, rootSigNodeMask, rootSigCaptured, cachedHash);

        ManifestEntry entry;
        entry.shapeId = ++g_dump.nextShapeId;
        entry.firstCall = call;
        entry.lastCall = call;
        entry.calls = 1;
        entry.retries = 0;
        entry.firstTime = now;
        entry.lastTime = now;
        entry.firstHrBits = hrBits;
        entry.lastHrBits = hrBits;
        entry.firstHrName = hrName;
        entry.lastHrName = hrName;
        entry.key = key;
        entry.staticJson = staticJson;
        g_dump.entries.push_back(entry);
        WriteManifestLocked();
        ProxyLog(
            L"INFO",
            L"[pso_trace] dump_failed_pso api=CreateComputePipelineState call=%ld shape_id=%ld manifest=%s",
            static_cast<long>(call),
            static_cast<long>(entry.shapeId),
            g_dump.manifestPath.c_str());
        ReleaseSRWLockExclusive(&g_dumpLock);
    }

    /*------------------------------------------------------------------ hooks*/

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
                L"[pso_trace] api=CreateGraphicsPipelineState call=%ld device=%p hr=0x%08lX hr_name=%s pso=%p desc=null",
                static_cast<long>(call),
                self,
                hrBits,
                HResultLabel(hr),
                pso);
            return hr;
        }

        wchar_t stageSummary[64] = {};
        const ShaderStage stageDefinitions[] =
        {
            { L"VS", &desc->VS },
            { L"PS", &desc->PS },
            { L"DS", &desc->DS },
            { L"HS", &desc->HS },
            { L"GS", &desc->GS },
        };
        StageRuntime stages[5] = {};
        const size_t stageCount = _countof(stageDefinitions);
        for (size_t i = 0; i < stageCount; ++i)
        {
            stages[i].name = stageDefinitions[i].name;
            stages[i].bytecode = stageDefinitions[i].bytecode;
            stages[i].info = AnalyzeShaderBlob(*stageDefinitions[i].bytecode);
            if (stages[i].info.present)
            {
                AppendStageName(stageSummary, _countof(stageSummary), stages[i].name);
            }
        }
        if (stageSummary[0] == L'\0')
        {
            wcsncat_s(stageSummary, _countof(stageSummary), L"none", _TRUNCATE);
        }

        ProxyLog(
            L"INFO",
            L"[pso_trace] api=CreateGraphicsPipelineState call=%ld device=%p hr=0x%08lX hr_name=%s pso=%p root_sig=%p flags=0x%X node_mask=%u cached_pso_bytes=%zu sample_count=%u sample_quality=%u sample_mask=0x%X alpha_to_coverage=%d independent_blend=%d fill=%u cull=%u conservative=%u front_ccw=%d depth_clip=%d multisample=%d antialiased_line=%d forced_sample_count=%u depth_enable=%d depth_write=%u depth_func=%u stencil_enable=%d ib_strip_cut=%u topology=%u num_rtv=%u rtv0=%u(%s) dsv=%u(%s) stages=%s",
            static_cast<long>(call),
            self,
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
            desc->RasterizerState.ForcedSampleCount,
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

        for (size_t i = 0; i < stageCount; ++i)
        {
            LogShaderStageInfo(call, self, L"CreateGraphicsPipelineState", stages[i].name, stages[i].info);
        }

        if (FAILED(hr))
        {
            ProcessFailedPsoGraphis(self, call, hr, desc, stages, stageCount, stageSummary);
        }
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

        const CapsOverrideConfig& caps = ProxyGetConfig().caps;
        const D3D12_COMPUTE_PIPELINE_STATE_DESC* effectiveDesc = desc;
        D3D12_COMPUTE_PIPELINE_STATE_DESC substitutedDesc = {};
        const structured_uav_counterparts::Entry* structuredMatch = nullptr;
        unsigned long long originalCsHash = 0;

        if (desc != nullptr && caps.structuredUavPair)
        {
            InterlockedIncrement(&g_structuredComputeCalls);
            structuredMatch = FindStructuredCounterpart(desc->CS, &originalCsHash);
            if (structuredMatch != nullptr)
            {
                substitutedDesc = *desc;
                substitutedDesc.CS.pShaderBytecode = structuredMatch->replacement;
                substitutedDesc.CS.BytecodeLength = structuredMatch->replacementSize;
                effectiveDesc = &substitutedDesc;
                const LONG matchCount = InterlockedIncrement(&g_structuredComputeMatches);
                ProxyLog(
                    L"INFO",
                    L"[structured_uav_pair] compute PSO substitute n=%ld hash=0x%016llX orig_bytes=%zu repl_bytes=%zu family=%s source=%s",
                    static_cast<long>(matchCount),
                    originalCsHash,
                    desc->CS.BytecodeLength,
                    structuredMatch->replacementSize,
                    structuredMatch->name,
                    structuredMatch->source);
            }
        }

        const HRESULT hr = original(self, effectiveDesc, riid, ppPipelineState);
        if (structuredMatch != nullptr)
        {
            void* replacedPso = SUCCEEDED(hr) && ppPipelineState != nullptr ? *ppPipelineState : nullptr;
            ProxyLog(
                SUCCEEDED(hr) ? L"INFO" : L"WARN",
                L"[structured_uav_pair] compute PSO result hash=0x%016llX hr=0x%08lX hr_name=%s pso=%p",
                originalCsHash,
                static_cast<unsigned long>(hr),
                HResultLabel(hr),
                replacedPso);
        }

        if (!caps.psoTrace)
        {
            return hr;
        }

        const LONG call = static_cast<LONG>(InterlockedIncrement(&g_psoCallSequence));
        void* pso = SUCCEEDED(hr) && ppPipelineState != nullptr ? *ppPipelineState : nullptr;
        const unsigned long hrBits = static_cast<unsigned long>(hr);

        if (desc == nullptr)
        {
            ProxyLog(
                L"INFO",
                L"[pso_trace] api=CreateComputePipelineState call=%ld device=%p hr=0x%08lX hr_name=%s pso=%p desc=null",
                static_cast<long>(call),
                self,
                hrBits,
                HResultLabel(hr),
                pso);
            return hr;
        }

        const ShaderStage stageDefinitions[] =
        {
            { L"CS", &desc->CS },
        };
        StageRuntime stages[1] = {};
        stages[0].name = stageDefinitions[0].name;
        stages[0].bytecode = stageDefinitions[0].bytecode;
        stages[0].info = AnalyzeShaderBlob(*stageDefinitions[0].bytecode);
        const bool hasCs = stages[0].info.present;

        ProxyLog(
            L"INFO",
            L"[pso_trace] api=CreateComputePipelineState call=%ld device=%p hr=0x%08lX hr_name=%s pso=%p root_sig=%p flags=0x%X node_mask=%u cached_pso_bytes=%zu stages=%s",
            static_cast<long>(call),
            self,
            hrBits,
            HResultLabel(hr),
            pso,
            desc->pRootSignature,
            static_cast<unsigned>(desc->Flags),
            static_cast<unsigned>(desc->NodeMask),
            desc->CachedPSO.CachedBlobSizeInBytes,
            hasCs ? L"CS" : L"none");

        LogShaderStageInfo(call, self, L"CreateComputePipelineState", stages[0].name, stages[0].info);

        if (FAILED(hr))
        {
            ProcessFailedPsoCompute(self, call, hr, desc, stages, 1);
        }
        return hr;
    }

    HRESULT STDMETHODCALLTYPE Hook_CreateRootSignature(
        void* self,
        UINT nodeMask,
        const void* pBlobWithRootSignature,
        SIZE_T blobLengthInBytes,
        REFIID riid,
        void** ppvRootSignature)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateRootSignatureFn original = vtable != nullptr
            ? reinterpret_cast<CreateRootSignatureFn>(
                FindOriginal(vtable, kDeviceCreateRootSignatureSlot))
            : nullptr;
        if (original == nullptr)
        {
            return E_FAIL;
        }

        const HRESULT hr = original(self, nodeMask, pBlobWithRootSignature, blobLengthInBytes,
            riid, ppvRootSignature);
        if (SUCCEEDED(hr) && ppvRootSignature != nullptr && *ppvRootSignature != nullptr &&
            ProxyGetConfig().caps.psoDump)
        {
            RecordRootSignatureCapture(*ppvRootSignature, nodeMask,
                pBlobWithRootSignature, blobLengthInBytes);
        }
        return hr;
    }

    void STDMETHODCALLTYPE Hook_CreateUnorderedAccessView(
        void* self,
        ID3D12Resource* pResource,
        ID3D12Resource* pCounterResource,
        const D3D12_UNORDERED_ACCESS_VIEW_DESC* pDesc,
        D3D12_CPU_DESCRIPTOR_HANDLE DestDescriptor)
    {
        void** vtable = self != nullptr ? *reinterpret_cast<void***>(self) : nullptr;
        CreateUnorderedAccessViewFn original = vtable != nullptr
            ? reinterpret_cast<CreateUnorderedAccessViewFn>(
                FindOriginal(vtable, kDeviceCreateUnorderedAccessViewSlot))
            : nullptr;
        if (original == nullptr)
        {
            return;
        }

        const D3D12_UNORDERED_ACCESS_VIEW_DESC* effectiveDesc = pDesc;
        D3D12_UNORDERED_ACCESS_VIEW_DESC rewrittenDesc = {};

        if (ProxyGetConfig().caps.structuredUavPair)
        {
            if (pDesc == nullptr)
            {
                const LONG count = InterlockedIncrement(&g_structuredUavNullDescs);
                if (count <= 8)
                {
                    ProxyLog(
                        L"INFO",
                        L"[structured_uav_pair] CreateUnorderedAccessView pDesc=null n=%ld (forwarded unchanged)",
                        static_cast<long>(count));
                }
            }
            else if (pDesc->ViewDimension == D3D12_UAV_DIMENSION_BUFFER)
            {
                InterlockedIncrement(&g_structuredUavBufferViews);
                if (pDesc->Format == DXGI_FORMAT_R32G32_UINT &&
                    pDesc->Buffer.Flags == D3D12_BUFFER_UAV_FLAG_NONE &&
                    pDesc->Buffer.StructureByteStride == 0)
                {
                    rewrittenDesc = *pDesc;
                    rewrittenDesc.Format = DXGI_FORMAT_UNKNOWN;
                    rewrittenDesc.Buffer.StructureByteStride = 8;
                    effectiveDesc = &rewrittenDesc;
                    const LONG count = InterlockedIncrement(&g_structuredUavRewrites);
                    ProxyLog(
                        L"INFO",
                        L"[structured_uav_pair] CreateUnorderedAccessView rewrite n=%ld resource=%p format=R32G32_UINT->UNKNOWN stride=0->8 first=%u count=%u",
                        static_cast<long>(count),
                        pResource,
                        pDesc->Buffer.FirstElement,
                        pDesc->Buffer.NumElements);
                }
                else if (pDesc->Format == DXGI_FORMAT_R32G32_UINT)
                {
                    const LONG count = InterlockedIncrement(&g_structuredUavSkippedMatches);
                    if (count <= 8)
                    {
                        ProxyLog(
                            L"WARN",
                            L"[structured_uav_pair] CreateUnorderedAccessView skipped n=%ld format=R32G32_UINT stride=%u flags=0x%X (forwarded unchanged)",
                            static_cast<long>(count),
                            pDesc->Buffer.StructureByteStride,
                            static_cast<unsigned>(pDesc->Buffer.Flags));
                    }
                }
            }
        }

        original(self, pResource, pCounterResource, effectiveDesc, DestDescriptor);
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
            L"[pso_trace] api=GetDeviceRemovedReason call=%ld hr=0x%08lX hr_name=%s device=%p",
            static_cast<long>(call),
            static_cast<unsigned long>(hr),
            HResultLabel(hr),
            self);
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

    const CapsOverrideConfig& caps = ProxyGetConfig().caps;
    const bool gfxOk = caps.psoTrace
        ? PatchSlot(vtable, kDeviceCreateGraphicsPipelineStateSlot,
            reinterpret_cast<void*>(&Hook_CreateGraphicsPipelineState))
        : true;
    const bool computeOk = (caps.psoTrace || caps.structuredUavPair)
        ? PatchSlot(vtable, kDeviceCreateComputePipelineStateSlot,
            reinterpret_cast<void*>(&Hook_CreateComputePipelineState))
        : true;
    const bool removedReasonOk = caps.psoTrace
        ? PatchSlot(vtable, kDeviceGetDeviceRemovedReasonSlot,
            reinterpret_cast<void*>(&Hook_GetDeviceRemovedReason))
        : true;
    const bool uavOk = caps.structuredUavPair
        ? PatchSlot(vtable, kDeviceCreateUnorderedAccessViewSlot,
            reinterpret_cast<void*>(&Hook_CreateUnorderedAccessView))
        : true;
    const bool rootSigOk = caps.psoDump
        ? PatchSlot(vtable, kDeviceCreateRootSignatureSlot,
            reinterpret_cast<void*>(&Hook_CreateRootSignature))
        : true;

    if (!(gfxOk && computeOk && removedReasonOk && uavOk && rootSigOk))
    {
        return false;
    }

    LUID adapterLuid = {};
    UINT nodeCount = 0;
    __try
    {
        ID3D12Device* d3dDevice = reinterpret_cast<ID3D12Device*>(device);
        adapterLuid = d3dDevice->GetAdapterLuid();
        nodeCount = d3dDevice->GetNodeCount();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        adapterLuid = {};
        nodeCount = 0;
    }
    ProxyLog(
        L"INFO",
        L"[pso_trace] device=%p adapter_luid=0x%08lX%08lX nodes=%u root_sig_hook=%d compute_hook=%d uav_hook=%d structured_uav_pair=%d",
        device,
        static_cast<unsigned long>(adapterLuid.HighPart),
        static_cast<unsigned long>(adapterLuid.LowPart),
        nodeCount,
        caps.psoDump ? 1 : 0,
        (caps.psoTrace || caps.structuredUavPair) ? 1 : 0,
        caps.structuredUavPair ? 1 : 0,
        caps.structuredUavPair ? 1 : 0);

    if (caps.psoDump)
    {
        AcquireSRWLockExclusive(&g_dumpLock);
        InitializeDumpLocked();
        ReleaseSRWLockExclusive(&g_dumpLock);
    }
    return true;
}

void ProxyPsoUninstallAll()
{
    if (ProxyGetConfig().caps.structuredUavPair)
    {
        ProxyLog(
            L"INFO",
            L"Structured-UAV pairing summary: compute_calls=%ld compute_matches=%ld uav_buffer_views=%ld uav_rewrites=%ld uav_null_descs=%ld uav_skipped=%ld",
            static_cast<long>(g_structuredComputeCalls),
            static_cast<long>(g_structuredComputeMatches),
            static_cast<long>(g_structuredUavBufferViews),
            static_cast<long>(g_structuredUavRewrites),
            static_cast<long>(g_structuredUavNullDescs),
            static_cast<long>(g_structuredUavSkippedMatches));
    }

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

    AcquireSRWLockExclusive(&g_dumpLock);
    if (g_dump.enabled && !g_dump.entries.empty())
    {
        WriteManifestLocked();
    }
    g_dump.enabled = false;
    g_dump.rootSigs.clear();
    g_dump.dumpedShaders.clear();
    g_dump.dumpedRootSigs.clear();
    g_dump.capturedRootSigBytes = 0;
    ReleaseSRWLockExclusive(&g_dumpLock);
}
