/*
 * structured_uav_pair_probe.exe - isolated proof-of-concept for the paired
 * descriptor + shader rewrite ("structured pairing") of the shape-8 typed-UAV
 * bitonic sort.
 *
 * Shape 8 (vfx-bitonic-sort, 623 of 628 non-baseline uint2 PSO calls) has one
 * typed buffer UAV `RWBuffer<uint2> u0` (DXGI_FORMAT_R32G32_UINT), two typed
 * loads and two typed stores. On the K6000 the original typed shader is
 * rejected at PSO creation because R32G32_UINT typed UAV access requires
 * TypedUAVLoadAdditionalFormats. Shader-only lowering was closed by the
 * raw-lowering probe; the paired experiment changes BOTH sides:
 *
 *   descriptor: R32G32_UINT, NumElements=N, FirstElement=F, stride=0
 *            -> UNKNOWN, StructureByteStride=8, NumElements=N, FirstElement=F
 *   shader:     RWBuffer<uint2> u0
 *            -> RWStructuredBuffer<uint2> u0 (same element indices)
 *
 * The probe compiles two cs_5_0 shaders at run time with D3DCompile from
 * System32\D3DCompiler_47.dll (never links d3dcompiler.lib): a reconstruction
 * of the shape-8 bitonic sort using RWBuffer<uint2> and its structured
 * counterpart using RWStructuredBuffer<uint2>. The HLSL body follows the
 * dumped shape-8 disassembly (256 threads, 512-element groupshared bitonic
 * sort ascending by the second component, 512-element group clamp on job.w).
 *
 * It then runs these cases on one buffer of 1100 uint2 elements (three
 * dispatch groups, the last partial with 76 elements):
 *   0. typed-on-typed (full)            - original pairing control; K6000
 *                                         rejects it at PSO, typed-capable
 *                                         adapters must sort correctly.
 *   1. structured-on-structured (full)  - POC target; must create, dispatch,
 *                                         sort bit-exactly and emit zero debug
 *                                         messages on every adapter.
 *   2. structured-on-typed (full)       - shader-only negative control
 *                                         (observational, not gated).
 *   3. typed-on-structured (full)       - descriptor-only negative control
 *                                         (observational, not gated).
 *   4/5. the same original/paired pairing on a non-zero FirstElement view
 *        (FirstElement=16, NumElements=600, partial last group of 88) to
 *        check that paired descriptor math preserves the view offset and
 *        leaves sentinel elements outside the view untouched.
 *
 * The structured view keeps FirstElement and NumElements unchanged because
 * D3D12 structured buffer views index 8-byte elements, exactly like an
 * R32G32_UINT typed view. Structured UAVs require no SFI0 0x800 flag, so the
 * compiled structured shader must have no TypedUavLoadAdditionalFormats bit
 * and the PSO must not hit the K6000 typed-UAV capability gate.
 *
 * Deliberately does NOT link d3d12.lib, dxgi.lib or d3dcompiler.lib; D3D12
 * and DXGI exports are resolved with GetProcAddress, and D3DCompile/
 * D3DDisassemble come from System32\D3DCompiler_47.dll. Exports
 * D3D12SDKVersion/D3D12SDKPath so the fixture-local Agility D3D12Core.dll is
 * selected by the inbox d3d12.dll loader. Never loads the proxy DLL.
 *
 * Exit codes: 0 paired target and original controls matched expectations,
 * 1 shader/device/execution/expectation failure, 2 usage or setup error.
 * This is a standalone diagnostic fixture; it does not change proxy, game,
 * registry or runtime behavior.
 */

#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcommon.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <algorithm>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <string>
#include <vector>

#include "dxbc_strip.h"

extern "C"
{
    __declspec(dllexport) UINT D3D12SDKVersion = 608;
    __declspec(dllexport) const char* D3D12SDKPath = ".\\D3D12\\";
}

namespace
{
    using Microsoft::WRL::ComPtr;

    const UINT kElementCount = 1100;
    const UINT kElementDwords = 2;
    const UINT kElementBytes = kElementDwords * 4;
    const UINT kBufferBytes = kElementCount * kElementBytes;
    const UINT kGroupSize = 512;
    const UINT kFullGroups = (kElementCount + kGroupSize - 1) / kGroupSize;

    const UINT kOffsetFirstElement = 16;
    const UINT kOffsetCount = 600;
    const UINT kOffsetGroups = (kOffsetCount + kGroupSize - 1) / kGroupSize;

    const UINT kTypedIndex = 0;
    const UINT kStructuredIndex = 1;
    const UINT kTypedOffsetIndex = 2;
    const UINT kStructuredOffsetIndex = 3;
    const UINT kDescriptorCount = 4;

    const char* const kHlslPreambleTyped =
        "RWBuffer<uint2> g_PreSortOutput : register(u0);\n";
    const char* const kHlslPreambleStructured =
        "RWStructuredBuffer<uint2> g_PreSortOutput : register(u0);\n";
    const char* const kHlslBody =
        "cbuffer TriSortBitonicCBuffer : register(b5)\n"
        "{\n"
        "    int4 g_JobParams;\n"
        "};\n"
        "groupshared uint2 g_Shared[512];\n"
        "\n"
        "[numthreads(256, 1, 1)]\n"
        "void CSMain(uint3 groupId : SV_GroupID, uint3 tid3 : SV_GroupThreadID,\n"
        "    uint tid : SV_GroupIndex)\n"
        "{\n"
        "    uint base = groupId.x * 512u + tid;\n"
        "    uint count = clamp((uint)(g_JobParams.w - (int)(groupId.x * 512u)), 0u, 512u);\n"
        "    bool hasFirst = tid < count;\n"
        "    bool hasSecond = (tid + 256u) < count;\n"
        "    if (hasFirst) g_Shared[tid] = g_PreSortOutput[base];\n"
        "    if (hasSecond) g_Shared[tid + 256u] = g_PreSortOutput[base + 256u];\n"
        "    GroupMemoryBarrierWithGroupSync();\n"
        "    for (uint k = 2u; k <= 512u; k <<= 1)\n"
        "    {\n"
        "        for (uint j = k >> 1; j > 0u; j >>= 1)\n"
        "        {\n"
        "            uint t = (j - 1u) & tid;\n"
        "            uint u = (tid - t) << 1;\n"
        "            uint p1 = t + u;\n"
        "            uint p2 = (j == (k >> 1)) ? ((j << 1) + u - t - 1u) : (j + u + t);\n"
        "            if (p2 < count)\n"
        "            {\n"
        "                uint2 a = g_Shared[p1];\n"
        "                uint2 b = g_Shared[p2];\n"
        "                if (b.y < a.y)\n"
        "                {\n"
        "                    g_Shared[p1] = b;\n"
        "                    g_Shared[p2] = a;\n"
        "                }\n"
        "            }\n"
        "            GroupMemoryBarrierWithGroupSync();\n"
        "        }\n"
        "    }\n"
        "    if (hasFirst) g_PreSortOutput[base] = g_Shared[tid];\n"
        "    if (hasSecond) g_PreSortOutput[base + 256u] = g_Shared[tid + 256u];\n"
        "}\n";

    struct Options
    {
        bool debug = false;
        bool haveVendor = false;
        UINT vendor = 0;
        bool haveDevice = false;
        UINT device = 0;
        bool haveLuid = false;
        LUID luid = {};
        UINT sdkVersion = 608;
        std::wstring exeDir;
        std::wstring d3d12Path;
        std::wstring shaderDir;
    };

    struct D3D12Api
    {
        HMODULE module = nullptr;
        HRESULT(WINAPI* createDevice)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**) = nullptr;
        HRESULT(WINAPI* getDebugInterface)(REFIID, void**) = nullptr;
        HRESULT(WINAPI* serializeRootSignature)(const D3D12_ROOT_SIGNATURE_DESC*,
            D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**) = nullptr;
    };

    struct CompilerApi
    {
        HMODULE module = nullptr;
        HRESULT(WINAPI* compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
            ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**) = nullptr;
        HRESULT(WINAPI* disassemble)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**) = nullptr;
    };

    struct DebugMessageSummary
    {
        unsigned long long total = 0;
        unsigned long long errors = 0;
        unsigned long long warnings = 0;
    };

    struct Pair
    {
        uint32_t x;
        uint32_t y;
    };

    struct CaseSpec
    {
        const wchar_t* name;
        int shaderIndex; // 0 typed, 1 structured
        UINT descriptorIndex;
        UINT jobCount;
        UINT groups;
        const std::vector<uint32_t>* expected;
        bool pairedTarget;
        bool typedOriginal;
    };

    struct CaseOutcome
    {
        const wchar_t* verdict = L"unknown";
        bool outputMatch = false;
        bool readbackOk = false;
        unsigned long long debugTotal = 0;
        unsigned long long debugErrors = 0;
        unsigned long long debugWarnings = 0;
        bool gateOk = true;
        std::wstring gateDescription;
    };

    void Print(const wchar_t* fmt, ...)
    {
        wchar_t buffer[4096] = {};
        va_list args;
        va_start(args, fmt);
        _vsnwprintf_s(buffer, _countof(buffer), _TRUNCATE, fmt, args);
        va_end(args);
        fputws(buffer, stdout);
    }

    void PrintUsage()
    {
        fwprintf(stderr,
            L"usage: structured_uav_pair_probe [options]\n"
            L"  --debug on|off               enable the D3D12 debug layer (default off)\n"
            L"  --vendor <hex>               select DXGI adapter by vendor id\n"
            L"  --device <hex>               select DXGI adapter by device id\n"
            L"  --luid <hex>                 select DXGI adapter by 64-bit adapter LUID\n"
            L"  --d3d12 <path>               d3d12.dll to load (default: <exe dir>\\d3d12.dll,\n"
            L"                               else System32\\d3d12.dll)\n"
            L"  --sdk-version <n>            D3D12SDKVersion export value (default 608)\n"
            L"  --shader-dir <dir>           write typed_cs.dxbc/structured_cs.dxbc here\n");
    }

    bool ParseHex(const wchar_t* text, unsigned long long* out)
    {
        if (text == nullptr || out == nullptr)
        {
            return false;
        }
        if (text[0] == L'0' && (text[1] == L'x' || text[1] == L'X'))
        {
            text += 2;
        }
        if (*text == L'\0')
        {
            return false;
        }
        errno = 0;
        wchar_t* end = nullptr;
        const unsigned long long value = wcstoull(text, &end, 16);
        if (errno != 0 || end == text || *end != L'\0')
        {
            return false;
        }
        *out = value;
        return true;
    }

    bool ParseDecimal(const wchar_t* text, unsigned long long* out)
    {
        if (text == nullptr || out == nullptr || *text == L'\0')
        {
            return false;
        }
        errno = 0;
        wchar_t* end = nullptr;
        const unsigned long long value = wcstoull(text, &end, 10);
        if (errno != 0 || end == text || *end != L'\0')
        {
            return false;
        }
        *out = value;
        return true;
    }

    std::wstring ExeDirectory()
    {
        wchar_t path[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameW(nullptr, path, _countof(path));
        std::wstring result(path, length);
        const size_t slash = result.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
        {
            result.resize(slash);
        }
        return result;
    }

    std::wstring SystemDirectory()
    {
        wchar_t path[MAX_PATH] = {};
        const UINT length = GetSystemDirectoryW(path, _countof(path));
        return std::wstring(path, length);
    }

    bool FileExists(const std::wstring& path)
    {
        const DWORD attributes = GetFileAttributesW(path.c_str());
        return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }

    bool EnsureDirectory(const std::wstring& path)
    {
        if (path.empty())
        {
            return true;
        }
        if (CreateDirectoryW(path.c_str(), nullptr))
        {
            return true;
        }
        return GetLastError() == ERROR_ALREADY_EXISTS;
    }

    bool WriteAllBytes(const std::wstring& path, const void* data, size_t size)
    {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            Print(L"harness: could not create %ls (GetLastError=%lu)\n", path.c_str(), GetLastError());
            return false;
        }
        DWORD written = 0;
        const BOOL ok = size == 0
            ? TRUE
            : WriteFile(file, data, static_cast<DWORD>(size), &written, nullptr);
        CloseHandle(file);
        if (!ok || written != size)
        {
            Print(L"harness: could not write %ls (GetLastError=%lu)\n", path.c_str(), GetLastError());
            return false;
        }
        return true;
    }

    const wchar_t* HrName(HRESULT hr)
    {
        if (hr == S_OK) return L"S_OK";
        if (hr == E_INVALIDARG) return L"E_INVALIDARG";
        if (hr == E_OUTOFMEMORY) return L"E_OUTOFMEMORY";
        if (hr == E_FAIL) return L"E_FAIL";
        if (hr == E_NOINTERFACE) return L"E_NOINTERFACE";
        if (hr == DXGI_ERROR_DEVICE_REMOVED) return L"DXGI_ERROR_DEVICE_REMOVED";
        if (hr == DXGI_ERROR_DEVICE_HUNG) return L"DXGI_ERROR_DEVICE_HUNG";
        if (hr == DXGI_ERROR_DEVICE_RESET) return L"DXGI_ERROR_DEVICE_RESET";
        if (hr == DXGI_ERROR_UNSUPPORTED) return L"DXGI_ERROR_UNSUPPORTED";
        return L"other";
    }

    bool LoadD3D12(const Options& options, D3D12Api& api)
    {
        std::wstring path = options.d3d12Path;
        if (path.empty())
        {
            const std::wstring local = options.exeDir + L"\\d3d12.dll";
            path = FileExists(local) ? local : SystemDirectory() + L"\\d3d12.dll";
        }
        api.module = LoadLibraryW(path.c_str());
        if (api.module == nullptr)
        {
            Print(L"harness: could not load %ls (GetLastError=%lu)\n", path.c_str(), GetLastError());
            return false;
        }
        api.createDevice = reinterpret_cast<HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**)>(
            GetProcAddress(api.module, "D3D12CreateDevice"));
        api.getDebugInterface = reinterpret_cast<HRESULT(WINAPI*)(REFIID, void**)>(
            GetProcAddress(api.module, "D3D12GetDebugInterface"));
        api.serializeRootSignature = reinterpret_cast<HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*,
            D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**)>(
            GetProcAddress(api.module, "D3D12SerializeRootSignature"));
        if (api.createDevice == nullptr || api.serializeRootSignature == nullptr)
        {
            Print(L"harness: D3D12CreateDevice or D3D12SerializeRootSignature missing from %ls\n", path.c_str());
            return false;
        }
        Print(L"d3d12: %ls\n", path.c_str());
        return true;
    }

    bool LoadCompiler(CompilerApi& api)
    {
        const std::wstring path = SystemDirectory() + L"\\D3DCompiler_47.dll";
        api.module = LoadLibraryW(path.c_str());
        if (api.module == nullptr)
        {
            Print(L"harness: could not load %ls (GetLastError=%lu)\n", path.c_str(), GetLastError());
            return false;
        }
        api.compile = reinterpret_cast<HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
            ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**)>(
            GetProcAddress(api.module, "D3DCompile"));
        api.disassemble = reinterpret_cast<HRESULT(WINAPI*)(LPCVOID, SIZE_T, UINT, LPCSTR, ID3DBlob**)>(
            GetProcAddress(api.module, "D3DDisassemble"));
        if (api.compile == nullptr || api.disassemble == nullptr)
        {
            Print(L"harness: D3DCompile/D3DDisassemble missing from %ls\n", path.c_str());
            return false;
        }
        return true;
    }

    bool FindAdapter(const Options& options, ComPtr<IUnknown>& adapter)
    {
        if (!options.haveLuid && !options.haveVendor && !options.haveDevice)
        {
            Print(L"adapter: default (no filter)\n");
            return true;
        }
        HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
        if (dxgi == nullptr)
        {
            Print(L"harness: could not load dxgi.dll (GetLastError=%lu)\n", GetLastError());
            return false;
        }
        typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
        const auto createFactory1 = reinterpret_cast<PFN_CreateDXGIFactory1>(
            GetProcAddress(dxgi, "CreateDXGIFactory1"));
        if (createFactory1 == nullptr)
        {
            Print(L"harness: CreateDXGIFactory1 missing from dxgi.dll\n");
            return false;
        }
        ComPtr<IDXGIFactory1> factory;
        const HRESULT factoryHr = createFactory1(__uuidof(IDXGIFactory1),
            reinterpret_cast<void**>(factory.GetAddressOf()));
        if (FAILED(factoryHr) || factory == nullptr)
        {
            Print(L"harness: CreateDXGIFactory1 failed: 0x%08lX\n", static_cast<unsigned long>(factoryHr));
            return false;
        }
        for (UINT index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> candidate;
            const HRESULT enumHr = factory->EnumAdapters1(index, candidate.GetAddressOf());
            if (enumHr == DXGI_ERROR_NOT_FOUND)
            {
                break;
            }
            if (FAILED(enumHr) || candidate == nullptr)
            {
                break;
            }
            DXGI_ADAPTER_DESC1 desc = {};
            if (FAILED(candidate->GetDesc1(&desc)))
            {
                continue;
            }
            bool matches = true;
            if (options.haveLuid)
            {
                matches = matches &&
                    desc.AdapterLuid.LowPart == options.luid.LowPart &&
                    desc.AdapterLuid.HighPart == options.luid.HighPart;
            }
            if (options.haveVendor)
            {
                matches = matches && desc.VendorId == options.vendor;
            }
            if (options.haveDevice)
            {
                matches = matches && desc.DeviceId == options.device;
            }
            if (matches)
            {
                Print(L"adapter: [%u] %ls vendor=0x%04X device=0x%04X luid=0x%08lX%08lX\n",
                    index, desc.Description, desc.VendorId, desc.DeviceId,
                    static_cast<unsigned long>(desc.AdapterLuid.HighPart),
                    static_cast<unsigned long>(desc.AdapterLuid.LowPart));
                adapter = candidate;
                return true;
            }
        }
        Print(L"harness: no DXGI adapter matched the requested filter\n");
        return false;
    }

    const wchar_t* SeverityName(D3D12_MESSAGE_SEVERITY severity)
    {
        switch (severity)
        {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION: return L"CORRUPTION";
        case D3D12_MESSAGE_SEVERITY_ERROR: return L"ERROR";
        case D3D12_MESSAGE_SEVERITY_WARNING: return L"WARNING";
        case D3D12_MESSAGE_SEVERITY_INFO: return L"INFO";
        case D3D12_MESSAGE_SEVERITY_MESSAGE: return L"MESSAGE";
        default: return L"UNKNOWN";
        }
    }

    std::wstring CollapseWhitespace(const std::string& text)
    {
        std::wstring result;
        result.reserve(text.size());
        for (const char character : text)
        {
            const unsigned char byte = static_cast<unsigned char>(character);
            if (byte == '\r' || byte == '\n' || byte == '\t')
            {
                result.push_back(L' ');
            }
            else
            {
                result.push_back(byte < 0x80 ? static_cast<wchar_t>(byte) : L'?');
            }
        }
        return result;
    }

    DebugMessageSummary DrainDebugMessages(ID3D12InfoQueue* queue, const wchar_t* prefix)
    {
        DebugMessageSummary summary;
        if (queue == nullptr)
        {
            return summary;
        }
        const UINT64 count = queue->GetNumStoredMessages();
        summary.total = count;
        const UINT64 printLimit = count < 24 ? count : 24;
        for (UINT64 i = 0; i < count; ++i)
        {
            SIZE_T messageLength = 0;
            if (FAILED(queue->GetMessage(i, nullptr, &messageLength)) || messageLength == 0)
            {
                continue;
            }
            std::vector<BYTE> storage(messageLength);
            D3D12_MESSAGE* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            if (FAILED(queue->GetMessage(i, message, &messageLength)) || message == nullptr)
            {
                continue;
            }
            if (message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION ||
                message->Severity == D3D12_MESSAGE_SEVERITY_ERROR)
            {
                ++summary.errors;
            }
            else if (message->Severity == D3D12_MESSAGE_SEVERITY_WARNING)
            {
                ++summary.warnings;
            }
            if (i < printLimit)
            {
                const std::string description = message->pDescription != nullptr
                    ? std::string(message->pDescription)
                    : std::string();
                const std::wstring collapsed = CollapseWhitespace(description);
                Print(L"%s[debug] id=%d severity=%ls desc=%ls\n", prefix,
                    static_cast<int>(message->ID), SeverityName(message->Severity),
                    collapsed.c_str());
            }
        }
        if (count > printLimit)
        {
            Print(L"%s[debug] ... %llu additional message(s) not printed\n", prefix,
                static_cast<unsigned long long>(count - printLimit));
        }
        return summary;
    }

    bool CompileShader(const CompilerApi& compiler, const std::string& source, const wchar_t* name,
        std::vector<BYTE>& bytes)
    {
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compiler.compile(source.c_str(), source.size(),
            "structured_uav_pair_probe.hlsl", nullptr, nullptr, "CSMain", "cs_5_0", 0, 0,
            code.GetAddressOf(), errors.GetAddressOf());
        if (errors != nullptr && errors->GetBufferSize() > 0)
        {
            const char* text = static_cast<const char*>(errors->GetBufferPointer());
            Print(L"shader %ls: compiler message: %hs\n", name, text);
        }
        if (FAILED(hr) || code == nullptr || code->GetBufferPointer() == nullptr)
        {
            Print(L"shader %ls: D3DCompile failed hr=0x%08lX (%ls)\n", name,
                static_cast<unsigned long>(hr), HrName(hr));
            return false;
        }
        const BYTE* begin = static_cast<const BYTE*>(code->GetBufferPointer());
        bytes.assign(begin, begin + code->GetBufferSize());
        return true;
    }

    size_t CountOccurrences(const std::string& text, const char* needle)
    {
        const size_t needleLength = strlen(needle);
        if (needleLength == 0)
        {
            return 0;
        }
        size_t count = 0;
        size_t position = 0;
        while ((position = text.find(needle, position)) != std::string::npos)
        {
            ++count;
            position += needleLength;
        }
        return count;
    }

    void ReportShader(const CompilerApi& compiler, const wchar_t* name,
        const std::vector<BYTE>& bytes, const std::wstring& shaderDir, const wchar_t* dumpName)
    {
        const dxbc::Sfi0Info sfi0 = dxbc::ReadSfi0Info(bytes.data(), bytes.size());
        if (sfi0.present)
        {
            Print(L"shader %ls: bytes=%llu checksum_valid=%d sfi0=0x%08lX typed_uav_additional=%d\n",
                name, static_cast<unsigned long long>(bytes.size()),
                sfi0.checksumValid ? 1 : 0, static_cast<unsigned long>(sfi0.flags),
                (sfi0.flags & dxbc::kSfi0TypedUavAdditionalFormats) != 0 ? 1 : 0);
        }
        else
        {
            Print(L"shader %ls: bytes=%llu checksum_valid=%d sfi0=absent\n",
                name, static_cast<unsigned long long>(bytes.size()),
                sfi0.checksumValid ? 1 : 0);
        }

        ComPtr<ID3DBlob> disassembly;
        const HRESULT hr = compiler.disassemble(bytes.data(), bytes.size(), 0,
            nullptr, disassembly.GetAddressOf());
        if (SUCCEEDED(hr) && disassembly != nullptr && disassembly->GetBufferPointer() != nullptr)
        {
            const std::string text(static_cast<const char*>(disassembly->GetBufferPointer()),
                disassembly->GetBufferSize());
            Print(L"shader %ls: disasm dcl_uav_typed_buffer=%llu ld_uav_typed_indexable=%llu "
                L"store_uav_typed=%llu dcl_uav_structured=%llu ld_structured_indexable=%llu "
                L"store_structured=%llu\n", name,
                static_cast<unsigned long long>(CountOccurrences(text, "dcl_uav_typed_buffer")),
                static_cast<unsigned long long>(CountOccurrences(text, "ld_uav_typed_indexable")),
                static_cast<unsigned long long>(CountOccurrences(text, "store_uav_typed")),
                static_cast<unsigned long long>(CountOccurrences(text, "dcl_uav_structured")),
                static_cast<unsigned long long>(CountOccurrences(text, "ld_structured_indexable")),
                static_cast<unsigned long long>(CountOccurrences(text, "store_structured")));
        }
        else
        {
            Print(L"shader %ls: disassembly unavailable hr=0x%08lX\n", name,
                static_cast<unsigned long>(hr));
        }

        if (!shaderDir.empty())
        {
            const std::wstring path = shaderDir + L"\\" + dumpName;
            if (WriteAllBytes(path, bytes.data(), bytes.size()))
            {
                Print(L"shader %ls: wrote %ls\n", name, path.c_str());
            }
        }
    }

    std::vector<uint32_t> BuildExpectedDwords(const std::vector<uint32_t>& initial,
        UINT firstElement, UINT elementCount)
    {
        // The shape-8 shader sorts each dispatch group's 512-element window
        // independently (groupId.x * 512 + tid); a partial trailing window is
        // clamped by job.w. Elements outside the view stay untouched.
        std::vector<uint32_t> expected = initial;
        for (UINT groupBase = 0; groupBase < elementCount; groupBase += kGroupSize)
        {
            const UINT groupCount = (elementCount - groupBase) < kGroupSize
                ? (elementCount - groupBase) : kGroupSize;
            std::vector<Pair> slice(groupCount);
            for (UINT i = 0; i < groupCount; ++i)
            {
                const UINT index = firstElement + groupBase + i;
                slice[i].x = initial[index * kElementDwords + 0];
                slice[i].y = initial[index * kElementDwords + 1];
            }
            std::sort(slice.begin(), slice.end(),
                [](const Pair& a, const Pair& b) { return a.y < b.y; });
            for (UINT i = 0; i < groupCount; ++i)
            {
                const UINT index = firstElement + groupBase + i;
                expected[index * kElementDwords + 0] = slice[i].x;
                expected[index * kElementDwords + 1] = slice[i].y;
            }
        }
        return expected;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE DescriptorHandle(D3D12_CPU_DESCRIPTOR_HANDLE base,
        UINT increment, UINT index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = base;
        handle.ptr += static_cast<SIZE_T>(increment) * index;
        return handle;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE DescriptorHandle(D3D12_GPU_DESCRIPTOR_HANDLE base,
        UINT increment, UINT index)
    {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = base;
        handle.ptr += static_cast<UINT64>(increment) * index;
        return handle;
    }

    int RunProbe(const Options& options)
    {
        D3D12SDKVersion = options.sdkVersion;

        D3D12Api d3d12;
        if (!LoadD3D12(options, d3d12))
        {
            return 2;
        }
        CompilerApi compiler;
        if (!LoadCompiler(compiler))
        {
            return 2;
        }

        std::vector<BYTE> shaderBytes[2];
        const std::string typedSource = std::string(kHlslPreambleTyped) + kHlslBody;
        const std::string structuredSource = std::string(kHlslPreambleStructured) + kHlslBody;
        if (!CompileShader(compiler, typedSource, L"typed", shaderBytes[0]))
        {
            return 1;
        }
        if (!CompileShader(compiler, structuredSource, L"structured", shaderBytes[1]))
        {
            return 1;
        }
        if (!options.shaderDir.empty() && !EnsureDirectory(options.shaderDir))
        {
            Print(L"harness: could not create shader directory %ls (GetLastError=%lu)\n",
                options.shaderDir.c_str(), GetLastError());
            return 2;
        }
        ReportShader(compiler, L"typed", shaderBytes[0], options.shaderDir, L"typed_cs.dxbc");
        ReportShader(compiler, L"structured", shaderBytes[1], options.shaderDir,
            L"structured_cs.dxbc");

        const dxbc::Sfi0Info typedSfi0 = dxbc::ReadSfi0Info(shaderBytes[0].data(), shaderBytes[0].size());
        const dxbc::Sfi0Info structuredSfi0 =
            dxbc::ReadSfi0Info(shaderBytes[1].data(), shaderBytes[1].size());
        const bool typedHasFlag = typedSfi0.present &&
            (typedSfi0.flags & dxbc::kSfi0TypedUavAdditionalFormats) != 0;
        const bool structuredHasFlag = structuredSfi0.present &&
            (structuredSfi0.flags & dxbc::kSfi0TypedUavAdditionalFormats) != 0;
        if (!typedHasFlag)
        {
            Print(L"shader check: FAIL (typed shape-8 shader lacks SFI0 0x800)\n");
            return 1;
        }
        if (structuredHasFlag)
        {
            Print(L"shader check: FAIL (structured counterpart still carries SFI0 0x800)\n");
            return 1;
        }
        Print(L"shader check: PASS (typed carries SFI0 0x800, structured does not)\n");

        if (options.debug)
        {
            if (d3d12.getDebugInterface == nullptr)
            {
                Print(L"harness: D3D12GetDebugInterface missing from d3d12.dll\n");
                return 2;
            }
            ComPtr<ID3D12Debug> debugController;
            const HRESULT debugHr = d3d12.getDebugInterface(__uuidof(ID3D12Debug),
                reinterpret_cast<void**>(debugController.GetAddressOf()));
            if (FAILED(debugHr) || debugController == nullptr)
            {
                Print(L"harness: D3D12GetDebugInterface failed hr=0x%08lX (%ls)\n",
                    static_cast<unsigned long>(debugHr), HrName(debugHr));
                return 1;
            }
            debugController->EnableDebugLayer();
        }

        ComPtr<IUnknown> adapter;
        if (!FindAdapter(options, adapter))
        {
            return 2;
        }

        ComPtr<ID3D12Device> device;
        const HRESULT deviceHr = d3d12.createDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
            __uuidof(ID3D12Device), reinterpret_cast<void**>(device.GetAddressOf()));
        Print(L"device: create_hr=0x%08lX (%ls)\n", static_cast<unsigned long>(deviceHr), HrName(deviceHr));
        if (FAILED(deviceHr) || device == nullptr)
        {
            return 1;
        }

        ComPtr<ID3D12InfoQueue> infoQueue;
        const HRESULT queueHr = device->QueryInterface(__uuidof(ID3D12InfoQueue),
            reinterpret_cast<void**>(infoQueue.GetAddressOf()));
        const bool debugLayerActive = SUCCEEDED(queueHr) && infoQueue != nullptr;
        Print(L"debug_layer: requested=%d active=%d\n", options.debug ? 1 : 0, debugLayerActive ? 1 : 0);
        if (options.debug && !debugLayerActive)
        {
            Print(L"harness: debug layer was requested but ID3D12InfoQueue is unavailable\n");
            return 1;
        }
        if (!options.debug)
        {
            infoQueue.Reset();
        }

        {
            wchar_t corePath[MAX_PATH] = {};
            const HMODULE core = GetModuleHandleW(L"D3D12Core.dll");
            if (core != nullptr)
            {
                GetModuleFileNameW(core, corePath, _countof(corePath));
            }
            Print(L"runtime: D3D12Core=%ls sdk_version_export=%u\n",
                core != nullptr ? corePath : L"<not loaded>", D3D12SDKVersion);
        }

        D3D12_FEATURE_DATA_D3D12_OPTIONS optionsData = {};
        const HRESULT optionsHr = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS,
            &optionsData, sizeof(optionsData));
        const bool typedUavCapable = optionsData.TypedUAVLoadAdditionalFormats != FALSE;
        Print(L"caps: options_hr=0x%08lX TypedUAVLoadAdditionalFormats=%d\n",
            static_cast<unsigned long>(optionsHr), typedUavCapable ? 1 : 0);

        D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = {};
        formatSupport.Format = DXGI_FORMAT_R32G32_UINT;
        const HRESULT formatHr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
            &formatSupport, sizeof(formatSupport));
        Print(L"caps: R32G32_UINT format_support_hr=0x%08lX typed_load=%d typed_store=%d\n",
            static_cast<unsigned long>(formatHr),
            (formatSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0 ? 1 : 0,
            (formatSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0 ? 1 : 0);

        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER parameters[2] = {};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[0].Constants.ShaderRegister = 5;
        parameters[0].Constants.RegisterSpace = 0;
        parameters[0].Constants.Num32BitValues = 4;
        parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[1].DescriptorTable.NumDescriptorRanges = 1;
        parameters[1].DescriptorTable.pDescriptorRanges = &range;
        parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 2;
        rootDesc.pParameters = parameters;
        rootDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        ComPtr<ID3DBlob> rootBlob;
        ComPtr<ID3DBlob> rootErrors;
        const HRESULT serializeHr = d3d12.serializeRootSignature(&rootDesc,
            D3D_ROOT_SIGNATURE_VERSION_1, rootBlob.GetAddressOf(), rootErrors.GetAddressOf());
        if (rootErrors != nullptr && rootErrors->GetBufferSize() > 0)
        {
            Print(L"harness: root signature message: %hs\n",
                static_cast<const char*>(rootErrors->GetBufferPointer()));
        }
        if (FAILED(serializeHr) || rootBlob == nullptr)
        {
            Print(L"harness: D3D12SerializeRootSignature failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(serializeHr), HrName(serializeHr));
            return 1;
        }

        ComPtr<ID3D12RootSignature> rootSignature;
        HRESULT hr = device->CreateRootSignature(0, rootBlob->GetBufferPointer(),
            rootBlob->GetBufferSize(), __uuidof(ID3D12RootSignature),
            reinterpret_cast<void**>(rootSignature.GetAddressOf()));
        if (FAILED(hr) || rootSignature == nullptr)
        {
            Print(L"harness: CreateRootSignature failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }

        D3D12_HEAP_PROPERTIES defaultHeap = {};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES uploadHeap = {};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_HEAP_PROPERTIES readbackHeap = {};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC resourceDesc = {};
        resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        resourceDesc.Width = kBufferBytes;
        resourceDesc.Height = 1;
        resourceDesc.DepthOrArraySize = 1;
        resourceDesc.MipLevels = 1;
        resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
        resourceDesc.SampleDesc.Count = 1;
        resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        resourceDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> resource;
        hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
            &resourceDesc, D3D12_RESOURCE_STATE_COMMON, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(resource.GetAddressOf()));
        if (FAILED(hr) || resource == nullptr)
        {
            Print(L"harness: CreateCommittedResource(default) failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }

        D3D12_RESOURCE_DESC stagingDesc = resourceDesc;
        stagingDesc.Flags = D3D12_RESOURCE_FLAG_NONE;

        ComPtr<ID3D12Resource> upload;
        hr = device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE,
            &stagingDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(upload.GetAddressOf()));
        if (FAILED(hr) || upload == nullptr)
        {
            Print(L"harness: CreateCommittedResource(upload) failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }

        ComPtr<ID3D12Resource> readback;
        hr = device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE,
            &stagingDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
            __uuidof(ID3D12Resource), reinterpret_cast<void**>(readback.GetAddressOf()));
        if (FAILED(hr) || readback == nullptr)
        {
            Print(L"harness: CreateCommittedResource(readback) failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }

        std::vector<uint32_t> initial(kElementCount * kElementDwords);
        for (UINT i = 0; i < kElementCount; ++i)
        {
            initial[i * kElementDwords + 0] = 0x50000000u + i;
            initial[i * kElementDwords + 1] = (i * 2654435761u) ^ 0x9E3779B9u;
        }
        const std::vector<uint32_t> expectedFull = BuildExpectedDwords(initial, 0, kElementCount);
        const std::vector<uint32_t> expectedOffset =
            BuildExpectedDwords(initial, kOffsetFirstElement, kOffsetCount);

        {
            void* uploadPtr = nullptr;
            hr = upload->Map(0, nullptr, &uploadPtr);
            if (FAILED(hr) || uploadPtr == nullptr)
            {
                Print(L"harness: upload Map failed hr=0x%08lX (%ls)\n",
                    static_cast<unsigned long>(hr), HrName(hr));
                return 1;
            }
            memcpy(uploadPtr, initial.data(), kBufferBytes);
            upload->Unmap(0, nullptr);
        }

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = kDescriptorCount;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ComPtr<ID3D12DescriptorHeap> descriptorHeap;
        hr = device->CreateDescriptorHeap(&heapDesc, __uuidof(ID3D12DescriptorHeap),
            reinterpret_cast<void**>(descriptorHeap.GetAddressOf()));
        if (FAILED(hr) || descriptorHeap == nullptr)
        {
            Print(L"harness: CreateDescriptorHeap failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }
        const UINT descriptorIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = descriptorHeap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = descriptorHeap->GetGPUDescriptorHandleForHeapStart();

        auto createView = [&](UINT descriptorIndex, bool structured, UINT firstElement, UINT count)
        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC view = {};
            view.Format = structured ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32G32_UINT;
            view.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            view.Buffer.FirstElement = firstElement;
            view.Buffer.NumElements = count;
            view.Buffer.StructureByteStride = structured ? 8 : 0;
            view.Buffer.CounterOffsetInBytes = 0;
            view.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
            device->CreateUnorderedAccessView(resource.Get(), nullptr, &view,
                DescriptorHandle(cpuBase, descriptorIncrement, descriptorIndex));
        };
        createView(kTypedIndex, false, 0, kElementCount);
        createView(kStructuredIndex, true, 0, kElementCount);
        createView(kTypedOffsetIndex, false, kOffsetFirstElement, kOffsetCount);
        createView(kStructuredOffsetIndex, true, kOffsetFirstElement, kOffsetCount);

        D3D12_COMMAND_QUEUE_DESC queueDesc = {};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> commandQueue;
        hr = device->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(commandQueue.GetAddressOf()));
        if (FAILED(hr) || commandQueue == nullptr)
        {
            Print(L"harness: CreateCommandQueue failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }
        ComPtr<ID3D12CommandAllocator> allocator;
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(allocator.GetAddressOf()));
        if (FAILED(hr) || allocator == nullptr)
        {
            Print(L"harness: CreateCommandAllocator failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }
        ComPtr<ID3D12GraphicsCommandList> commandList;
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(commandList.GetAddressOf()));
        if (FAILED(hr) || commandList == nullptr)
        {
            Print(L"harness: CreateCommandList failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }
        commandList->Close();
        ComPtr<ID3D12Fence> fence;
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
            reinterpret_cast<void**>(fence.GetAddressOf()));
        if (FAILED(hr) || fence == nullptr)
        {
            Print(L"harness: CreateFence failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }
        HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fenceEvent == nullptr)
        {
            Print(L"harness: CreateEventW failed (GetLastError=%lu)\n", GetLastError());
            return 1;
        }

        const CaseSpec cases[] = {
            { L"typed-on-typed(full)", 0, kTypedIndex, kElementCount, kFullGroups,
                &expectedFull, false, true },
            { L"structured-on-structured(full)", 1, kStructuredIndex, kElementCount, kFullGroups,
                &expectedFull, true, false },
            { L"structured-on-typed(full)", 1, kTypedIndex, kElementCount, kFullGroups,
                &expectedFull, false, false },
            { L"typed-on-structured(full)", 0, kStructuredIndex, kElementCount, kFullGroups,
                &expectedFull, false, false },
            { L"typed-on-typed(offset16)", 0, kTypedOffsetIndex, kOffsetCount, kOffsetGroups,
                &expectedOffset, false, true },
            { L"structured-on-structured(offset16)", 1, kStructuredOffsetIndex, kOffsetCount,
                kOffsetGroups, &expectedOffset, true, false },
        };
        const size_t caseCount = sizeof(cases) / sizeof(cases[0]);
        std::vector<CaseOutcome> outcomes(caseCount);

        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        UINT64 fenceValue = 0;

        for (size_t caseIndex = 0; caseIndex < caseCount; ++caseIndex)
        {
            const CaseSpec& spec = cases[caseIndex];
            CaseOutcome& outcome = outcomes[caseIndex];
            Print(L"\ncase[%u] %ls:\n", static_cast<unsigned>(caseIndex), spec.name);
            Print(L"  shader=%ls view=%ls first_element=%u num_elements=%u stride=%u\n",
                spec.shaderIndex == 0 ? L"RWBuffer<uint2> typed" : L"RWStructuredBuffer<uint2>",
                spec.descriptorIndex == kTypedIndex || spec.descriptorIndex == kTypedOffsetIndex
                    ? L"R32G32_UINT typed" : L"UNKNOWN structured stride 8",
                spec.descriptorIndex == kTypedOffsetIndex || spec.descriptorIndex == kStructuredOffsetIndex
                    ? kOffsetFirstElement : 0u,
                spec.jobCount, spec.descriptorIndex == kTypedIndex || spec.descriptorIndex == kTypedOffsetIndex
                    ? 0u : 8u);
            Print(L"  dispatch: groups=%u job_w=%u\n", spec.groups, spec.jobCount);

            if (infoQueue != nullptr)
            {
                infoQueue->ClearStoredMessages();
            }

            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
            psoDesc.pRootSignature = rootSignature.Get();
            psoDesc.CS.pShaderBytecode = shaderBytes[spec.shaderIndex].data();
            psoDesc.CS.BytecodeLength = shaderBytes[spec.shaderIndex].size();
            ComPtr<ID3D12PipelineState> pipelineState;
            const HRESULT psoHr = device->CreateComputePipelineState(&psoDesc,
                __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(pipelineState.GetAddressOf()));
            Print(L"  pso_hr=0x%08lX (%ls)\n", static_cast<unsigned long>(psoHr), HrName(psoHr));

            bool stateExecuted = false;
            bool executionOk = false;
            HRESULT removedHr = device->GetDeviceRemovedReason();
            if (SUCCEEDED(psoHr) && pipelineState != nullptr)
            {
                HRESULT recordHr = allocator->Reset();
                if (SUCCEEDED(recordHr))
                {
                    recordHr = commandList->Reset(allocator.Get(), pipelineState.Get());
                }
                if (SUCCEEDED(recordHr))
                {
                    auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
                    {
                        D3D12_RESOURCE_BARRIER barrier = {};
                        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                        barrier.Transition.pResource = resource.Get();
                        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                        barrier.Transition.StateBefore = before;
                        barrier.Transition.StateAfter = after;
                        commandList->ResourceBarrier(1, &barrier);
                    };
                    if (currentState != D3D12_RESOURCE_STATE_COPY_DEST)
                    {
                        transition(currentState, D3D12_RESOURCE_STATE_COPY_DEST);
                        currentState = D3D12_RESOURCE_STATE_COPY_DEST;
                    }
                    commandList->CopyBufferRegion(resource.Get(), 0, upload.Get(), 0, kBufferBytes);
                    transition(D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    ID3D12DescriptorHeap* heaps[] = { descriptorHeap.Get() };
                    commandList->SetDescriptorHeaps(1, heaps);
                    commandList->SetComputeRootSignature(rootSignature.Get());
                    const INT constants[4] = { 0, 0, 0, static_cast<INT>(spec.jobCount) };
                    commandList->SetComputeRoot32BitConstants(0, 4, constants, 0);
                    commandList->SetComputeRootDescriptorTable(1,
                        DescriptorHandle(gpuBase, descriptorIncrement, spec.descriptorIndex));
                    commandList->Dispatch(spec.groups, 1, 1);
                    transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    commandList->CopyBufferRegion(readback.Get(), 0, resource.Get(), 0, kBufferBytes);
                    transition(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                    currentState = D3D12_RESOURCE_STATE_COPY_DEST;
                    recordHr = commandList->Close();
                }
                Print(L"  record_hr=0x%08lX (%ls)\n",
                    static_cast<unsigned long>(recordHr), HrName(recordHr));
                if (SUCCEEDED(recordHr))
                {
                    ID3D12CommandList* lists[] = { commandList.Get() };
                    commandQueue->ExecuteCommandLists(1, lists);
                    stateExecuted = true;
                    ++fenceValue;
                    const HRESULT signalHr = commandQueue->Signal(fence.Get(), fenceValue);
                    const HRESULT eventHr = SUCCEEDED(signalHr)
                        ? fence->SetEventOnCompletion(fenceValue, fenceEvent)
                        : signalHr;
                    DWORD waitResult = WAIT_FAILED;
                    if (SUCCEEDED(eventHr))
                    {
                        waitResult = WaitForSingleObject(fenceEvent, 30000);
                    }
                    removedHr = device->GetDeviceRemovedReason();
                    Print(L"  signal_hr=0x%08lX (%ls) wait=%ls removed_hr=0x%08lX (%ls)\n",
                        static_cast<unsigned long>(signalHr), HrName(signalHr),
                        waitResult == WAIT_OBJECT_0 ? L"signaled"
                            : (waitResult == WAIT_TIMEOUT ? L"timeout" : L"failed"),
                        static_cast<unsigned long>(removedHr), HrName(removedHr));
                    if (waitResult == WAIT_OBJECT_0)
                    {
                        std::vector<uint32_t> actual(kElementCount * kElementDwords);
                        const D3D12_RANGE readRange = { 0, kBufferBytes };
                        void* readPtr = nullptr;
                        const HRESULT mapReadHr = readback->Map(0, &readRange, &readPtr);
                        if (SUCCEEDED(mapReadHr) && readPtr != nullptr)
                        {
                            memcpy(actual.data(), readPtr, kBufferBytes);
                            const D3D12_RANGE writtenRange = { 0, 0 };
                            readback->Unmap(0, &writtenRange);
                            outcome.readbackOk = true;
                            outcome.outputMatch = memcmp(actual.data(), spec.expected->data(),
                                kBufferBytes) == 0;
                            if (outcome.outputMatch)
                            {
                                const UINT first = 0;
                                const UINT last = kElementCount - 1;
                                Print(L"  readback: output_match=yes first=(%08X,%08X) last=(%08X,%08X)\n",
                                    actual[first * kElementDwords + 0],
                                    actual[first * kElementDwords + 1],
                                    actual[last * kElementDwords + 0],
                                    actual[last * kElementDwords + 1]);
                            }
                            else
                            {
                                UINT mismatch = 0;
                                while (mismatch < kElementCount * kElementDwords &&
                                    actual[mismatch] == (*spec.expected)[mismatch])
                                {
                                    ++mismatch;
                                }
                                const UINT mismatchElement = mismatch / kElementDwords;
                                Print(L"  readback: output_match=no first_mismatch_dword=%u element=%u "
                                    L"actual=(%08X,%08X) expected=(%08X,%08X)\n",
                                    mismatch, mismatchElement,
                                    actual[mismatchElement * kElementDwords + 0],
                                    actual[mismatchElement * kElementDwords + 1],
                                    (*spec.expected)[mismatchElement * kElementDwords + 0],
                                    (*spec.expected)[mismatchElement * kElementDwords + 1]);
                            }
                        }
                        executionOk = SUCCEEDED(signalHr) && SUCCEEDED(eventHr) &&
                            waitResult == WAIT_OBJECT_0 && removedHr == S_OK && outcome.readbackOk;
                    }
                }
            }
            else
            {
                Print(L"  dispatch: skipped (PSO creation failed)\n");
            }

            const DebugMessageSummary debug = DrainDebugMessages(infoQueue.Get(), L"  ");
            outcome.debugTotal = debug.total;
            outcome.debugErrors = debug.errors;
            outcome.debugWarnings = debug.warnings;
            if (infoQueue != nullptr)
            {
                Print(L"  [debug] stored messages after case: %llu (errors=%llu warnings=%llu)\n",
                    debug.total, debug.errors, debug.warnings);
            }
            else
            {
                Print(L"  [debug] debug layer off; no message capture\n");
            }

            if (FAILED(psoHr) || pipelineState == nullptr)
            {
                outcome.verdict = L"rejected-at-pso";
            }
            else if (!stateExecuted || !executionOk || removedHr != S_OK)
            {
                outcome.verdict = L"runtime-error";
            }
            else if (!outcome.outputMatch)
            {
                outcome.verdict = L"wrong-output";
            }
            else if (debug.errors > 0)
            {
                outcome.verdict = L"supported-with-debug-errors";
            }
            else
            {
                outcome.verdict = L"supported";
            }
            Print(L"  verdict: %ls (output_match=%ls debug_messages=%llu)\n",
                outcome.verdict, outcome.outputMatch ? L"yes" : L"no", debug.total);
        }

        bool allRequiredOk = true;
        for (size_t caseIndex = 0; caseIndex < caseCount; ++caseIndex)
        {
            const CaseSpec& spec = cases[caseIndex];
            CaseOutcome& outcome = outcomes[caseIndex];
            if (spec.pairedTarget)
            {
                const bool ok = wcscmp(outcome.verdict, L"supported") == 0 &&
                    outcome.outputMatch && outcome.debugTotal == 0;
                outcome.gateOk = ok;
                outcome.gateDescription = L"expected=supported+output_match+0_debug_messages";
                allRequiredOk = allRequiredOk && ok;
            }
            else if (spec.typedOriginal)
            {
                const wchar_t* expectedVerdict = typedUavCapable
                    ? L"supported" : L"rejected-at-pso";
                const bool ok = wcscmp(outcome.verdict, expectedVerdict) == 0 &&
                    (!typedUavCapable ||
                        (outcome.outputMatch && outcome.debugTotal == 0));
                outcome.gateOk = ok;
                outcome.gateDescription = std::wstring(L"expected=") + expectedVerdict +
                    (typedUavCapable ? L"+output_match+0_debug_messages" : L"");
                allRequiredOk = allRequiredOk && ok;
            }
            else
            {
                outcome.gateDescription = L"observational";
            }
        }

        Print(L"\nsummary:\n");
        for (size_t caseIndex = 0; caseIndex < caseCount; ++caseIndex)
        {
            const CaseSpec& spec = cases[caseIndex];
            const CaseOutcome& outcome = outcomes[caseIndex];
            if (spec.pairedTarget || spec.typedOriginal)
            {
                Print(L"  %ls: verdict=%ls debug_messages=%llu output_match=%ls %ls (%ls)\n",
                    spec.name, outcome.verdict, outcome.debugTotal,
                    outcome.outputMatch ? L"yes" : L"no",
                    outcome.gateOk ? L"PASS" : L"FAIL",
                    outcome.gateDescription.c_str());
            }
            else
            {
                Print(L"  %ls: verdict=%ls debug_messages=%llu output_match=%ls "
                    L"NEGATIVE-CONTROL-OBSERVATIONAL\n",
                    spec.name, outcome.verdict, outcome.debugTotal,
                    outcome.outputMatch ? L"yes" : L"no");
            }
        }

        CloseHandle(fenceEvent);

        if (!allRequiredOk)
        {
            Print(L"RESULT: FAIL (paired target or original pairing control did not match expectations)\n");
            return 1;
        }
        Print(L"RESULT: PASS (structured pairing supported; original typed control matched capability)\n");
        return 0;
    }
}

int wmain(int argc, wchar_t** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    Options options;
    options.exeDir = ExeDirectory();

    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg(argv[i]);
        if (arg == L"--help" || arg == L"-h" || arg == L"/?")
        {
            PrintUsage();
            return 0;
        }
        if (arg == L"--debug" && i + 1 < argc)
        {
            const std::wstring value(argv[++i]);
            if (value == L"on")
            {
                options.debug = true;
            }
            else if (value == L"off")
            {
                options.debug = false;
            }
            else
            {
                fwprintf(stderr, L"structured_uav_pair_probe: --debug expects on|off\n");
                return 2;
            }
        }
        else if (arg == L"--vendor" && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseHex(argv[++i], &value) || value > 0xFFFFULL)
            {
                fwprintf(stderr, L"structured_uav_pair_probe: --vendor expects a 16-bit hex id\n");
                return 2;
            }
            options.vendor = static_cast<UINT>(value);
            options.haveVendor = true;
        }
        else if (arg == L"--device" && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseHex(argv[++i], &value) || value > 0xFFFFULL)
            {
                fwprintf(stderr, L"structured_uav_pair_probe: --device expects a 16-bit hex id\n");
                return 2;
            }
            options.device = static_cast<UINT>(value);
            options.haveDevice = true;
        }
        else if (arg == L"--luid" && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseHex(argv[++i], &value))
            {
                fwprintf(stderr, L"structured_uav_pair_probe: --luid expects a 64-bit hex LUID\n");
                return 2;
            }
            options.luid.LowPart = static_cast<DWORD>(value & 0xFFFFFFFFULL);
            options.luid.HighPart = static_cast<LONG>(value >> 32);
            options.haveLuid = true;
        }
        else if (arg == L"--d3d12" && i + 1 < argc)
        {
            options.d3d12Path = argv[++i];
        }
        else if (arg == L"--sdk-version" && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseDecimal(argv[++i], &value) || value == 0 || value > 0xFFFFULL)
            {
                fwprintf(stderr, L"structured_uav_pair_probe: --sdk-version expects 1..65535\n");
                return 2;
            }
            options.sdkVersion = static_cast<UINT>(value);
        }
        else if (arg == L"--shader-dir" && i + 1 < argc)
        {
            options.shaderDir = argv[++i];
        }
        else
        {
            fwprintf(stderr, L"structured_uav_pair_probe: unknown or incomplete option %ls\n", arg.c_str());
            PrintUsage();
            return 2;
        }
    }

    return RunProbe(options);
}
