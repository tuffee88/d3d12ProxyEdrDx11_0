/*
 * typed_uav_raw_probe.exe - isolated capability probe for the typed-UAV
 * "raw lowering" shader patch idea (shape-8 bitonic sort family and other
 * typed *buffer* UAVs with 32-bit components).
 *
 * It answers one question on a real adapter:
 *   Can a shader that declares a RAW UAV (dcl_uav_raw / ld_uav_raw /
 *   store_uav_raw) be dispatched against a descriptor that the application
 *   created as a TYPED buffer UAV (DXGI_FORMAT_R32G32_UINT)?
 *
 * The probe compiles three tiny cs_5_0 shaders at run time with D3DCompile from
 * System32\D3DCompiler_47.dll (never links d3dcompiler.lib), stages none on
 * disk unless --shader-dir is given, and dispatches three fixed cases over an
 * 8-element (64-byte) uint2 buffer:
 *   1. raw-shader_on_raw-view    - control: byte-addressed raw shader + raw
 *                                  view (R32_TYPELESS, RAW flag)
 *   2. raw-shader_on_typed-view  - experiment: byte-addressed raw shader
 *                                  against a typed view (R32G32_UINT),
 *                                  exactly what a "raw lowering" shader patch
 *                                  would dispatch against the app's descriptor
 *   3. typed-shader_on_typed-view - control: typed shader (RWBuffer<uint2>,
 *                                  SFI0 0x800) against the typed view
 *
 * Each shader loads the two dwords of element i and stores (y, x + 1) back to
 * element i, so both load and store against the selected view type are
 * exercised and the readback is compared with the expected transformed data.
 * The raw shaders address elements by their spec byte offset (i * 8).
 *
 * Deliberately does NOT link d3d12.lib or dxgi.lib; D3D12CreateDevice,
 * D3D12GetDebugInterface, D3D12SerializeRootSignature and CreateDXGIFactory1
 * are resolved with GetProcAddress. Like pso_replay_host, the executable
 * exports D3D12SDKVersion/D3D12SDKPath so the inbox d3d12.dll loader picks
 * the fixture-local D3D12\D3D12Core.dll (Agility SDK) when run from a fixture
 * staged by run_typed_uav_raw_probe.bat. It never loads the proxy DLL.
 *
 * The probe is diagnostic: raw-shader-on-raw-view must be correct and free of
 * debug-layer errors for the harness controls to pass. The experiment verdict
 * (raw-shader-on-typed-view) may be supported, supported-with-debug-errors,
 * wrong-output, runtime-error or rejected-at-pso; it is reported, and
 * --expect-result can assert one of those labels for repeatable checks.
 *
 * --matrix mode (RunMatrix) is the deeper follow-up used to close the
 * shader-only raw-lowering investigation. It replaces the three cases with a
 * systematic scan of single-thread raw stores/loads (widths 1/2/4) against
 * raw, typed R32/R32G32/R32G32B32A32 and structured-8 views, with small and
 * large view coverage in a 1024-byte resource. Recorded results (K6000 and
 * Intel UHD 630, Agility 1.608.2, debug off/on, 1170 ops each):
 *   - raw access is byte-addressed; it is NOT element-scaled, and in-bounds
 *     stores DO modify memory (no blanket side-effect suppression);
 *   - OOB stores are silently dropped (no stray writes, no debug message, no
 *     device removal) and OOB loads return 0;
 *   - on K6000 a typed view's raw bound is NumElements BYTES (not
 *     NumElements*format_stride), so a 64-byte R32G32_UINT view (NumElements=8)
 *     can only touch bytes 0..7, i.e. element 0; this is why raw-lowered
 *     elementIndex*8 stores only transformed element 0;
 *   - on UHD 630 loads and width-1 stores cover the full view, while width-2/4
 *     stores require 4-byte alignment and are bounded by NumElements bytes;
 *   - splitting uint2 into two width-1 stores does not help K6000 because the
 *     same NumElements-byte bound applies to width 1.
 * Conclusion: there is no compensable address mapping or shader-side dword
 * split; raw lowering against an app-created typed descriptor is NOT a viable
 * correctness fix. See tests/pso_trace_findings.md "Raw-lowering capability
 * probe" / "Deeper matrix". Keep this mode as read-only evidence collection,
 * not as a proposed fix path.
 *
 * Exit codes: 0 probe completed and controls passed (and --expect-result, if
 * given, matched), 1 control/execution/expectation failure, 2 usage or setup
 * error.
 */

#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcommon.h>
#include <dxgi.h>
#include <wrl/client.h>

#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include <string>
#include <vector>

#include "dxbc_strip.h"

/* Same two exports as pso_replay_host and the game executable: the inbox
 * d3d12.dll loader reads them from the main module to opt into the
 * application-local D3D12Core.dll (Agility SDK). */
extern "C"
{
    __declspec(dllexport) UINT D3D12SDKVersion = 608;
    __declspec(dllexport) const char* D3D12SDKPath = ".\\D3D12\\";
}

namespace
{
    using Microsoft::WRL::ComPtr;

    const UINT kElementCount = 8;
    const UINT kElementDwords = 2;
    const UINT kElementBytes = kElementDwords * 4;
    const UINT kBufferBytes = kElementCount * kElementBytes;

    const char* const kRawHlsl =
        "RWByteAddressBuffer g_Out : register(u0);\n"
        "\n"
        "[numthreads(8, 1, 1)]\n"
        "void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID)\n"
        "{\n"
        "    uint byteOffset = dispatchThreadId.x * 8u;\n"
        "    uint2 v = g_Out.Load2(byteOffset);\n"
        "    g_Out.Store2(byteOffset, uint2(v.y, v.x + 1u));\n"
        "}\n";

    const char* const kTypedHlsl =
        "RWBuffer<uint2> g_Out : register(u0);\n"
        "\n"
        "[numthreads(8, 1, 1)]\n"
        "void CSMain(uint3 dispatchThreadId : SV_DispatchThreadID)\n"
        "{\n"
        "    uint i = dispatchThreadId.x;\n"
        "    uint2 v = g_Out[i];\n"
        "    g_Out[i] = uint2(v.y, v.x + 1u);\n"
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
        std::wstring expectResult = L"any";
        bool matrix = false;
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
            L"usage: typed_uav_raw_probe [options]\n"
            L"  --debug on|off                 enable the D3D12 debug layer (default off)\n"
            L"  --vendor <hex>                 select DXGI adapter by vendor id\n"
            L"  --device <hex>                 select DXGI adapter by device id\n"
            L"  --luid <hex>                   select DXGI adapter by 64-bit adapter LUID\n"
            L"  --d3d12 <path>                 d3d12.dll to load (default: <exe dir>\\d3d12.dll,\n"
            L"                                 else System32\\d3d12.dll)\n"
            L"  --sdk-version <n>              D3D12SDKVersion export value (default 608)\n"
            L"  --shader-dir <dir>             write compiled raw_cs.dxbc/typed_cs.dxbc here\n"
            L"  --expect-result <label|any>    expected raw-shader-on-typed-view verdict:\n"
            L"                                 any, supported, supported-with-debug-errors,\n"
            L"                                 wrong-output, runtime-error, rejected-at-pso\n"
            L"  --matrix                       run the raw-store/load address/flags matrix\n"
            L"                                 (single-thread ops, width 1/2/4, raw/R32/\n"
            L"                                 R32G32/R32G32B32A32/structured-8 views,\n"
            L"                                 small/large view bounds) instead of the\n"
            L"                                 three-case probe\n");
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
        if (api.compile == nullptr)
        {
            Print(L"harness: D3DCompile missing from %ls\n", path.c_str());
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

    bool CompileShader(const CompilerApi& compiler, const char* source, const wchar_t* name,
        std::vector<BYTE>& bytes)
    {
        ComPtr<ID3DBlob> code;
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compiler.compile(source, strlen(source), "typed_uav_raw_probe.hlsl",
            nullptr, nullptr, "CSMain", "cs_5_0", 0, 0,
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
            Print(L"shader %ls: bytes=%llu sfi0=absent\n", name,
                static_cast<unsigned long long>(bytes.size()));
        }
        if (compiler.disassemble != nullptr)
        {
            ComPtr<ID3DBlob> disassembly;
            const HRESULT hr = compiler.disassemble(bytes.data(), bytes.size(), 0,
                nullptr, disassembly.GetAddressOf());
            if (SUCCEEDED(hr) && disassembly != nullptr && disassembly->GetBufferPointer() != nullptr)
            {
                const char* raw = static_cast<const char*>(disassembly->GetBufferPointer());
                const size_t size = disassembly->GetBufferSize();
                std::wstring text;
                for (size_t i = 0; i < size; ++i)
                {
                    const unsigned char byte = static_cast<unsigned char>(raw[i]);
                    text.push_back(byte == '\r' ? L'\n' : (byte < 0x80 ? static_cast<wchar_t>(byte) : L'?'));
                }
                Print(L"shader %ls: disassembly:\n", name);
                size_t start = 0;
                while (start <= text.size())
                {
                    const size_t end = text.find(L'\n', start);
                    const std::wstring line = text.substr(start,
                        end == std::wstring::npos ? std::wstring::npos : end - start);
                    if (!line.empty())
                    {
                        Print(L"    %ls\n", line.c_str());
                    }
                    if (end == std::wstring::npos)
                    {
                        break;
                    }
                    start = end + 1;
                }
            }
            else
            {
                Print(L"shader %ls: disassembly unavailable hr=0x%08lX\n", name,
                    static_cast<unsigned long>(hr));
            }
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

    /*
     * Deep matrix mode - closed investigation record for the shape-8
     * typed-UAV "raw lowering" idea.
     *
     * Experiment: a raw-declared shader (RWByteAddressBuffer -> raw ops) is
     * dispatched against a u0 descriptor whose view format varies, while u1 is
     * always a raw 1024-byte dump view. Every test is one (1,1,1) dispatch of
     * a single-thread shader, with b0 = { addr, marker }. Resource dwords are
     * reset to 0x10000000 + dwordIndex before each test; store tests print
     * every changed dword in the whole 1024-byte resource, load tests print the
     * dwords read from u0 (zero means dropped/OOB). The matrix deliberately
     * includes unaligned addresses, view boundaries and widths 1/2/4 so that
     * address scaling, dword splitting and stray writes can be distinguished.
     *
     * Recorded semantics (K6000 0x10DE:0x103A and Intel UHD 630 0x8086:0x3E98,
     * Agility 1.608.2, debug off and on, identical results off vs on):
     *   - Raw access uses plain byte addressing at every view format: byte
     *     offset addr touches dword addr/4. The format element stride is never
     *     applied, so there is no hidden mapping to compensate.
     *   - In-bounds side effects are never suppressed; OOB stores are silently
     *     dropped (no writes anywhere in the 1024-byte resource, no debug-layer
     *     message, GetDeviceRemovedReason()==S_OK); OOB loads return 0.
     *   - raw R32_TYPELESS+RAW and structured UNKNOWN stride-8 views expose the
     *     full declared view size for all widths on both vendors.
     *   - K6000 typed views (any R32*_UINT format): effective bound is
     *     NumElements BYTES = viewBytes / formatStride for all ops/widths.
     *     Hence a 64-byte R32G32_UINT view (NumElements=8) stops after byte 8:
     *     the spec byte offsets 0,8,...,56 for elements 0..7 only let element 0
     *     through. Large R32G32_UINT (NumElements=128) stops at byte 128
     *     (16 of 128 elements). This is an OOB drop, not address scaling.
     *   - UHD 630 typed views: loads and width-1 stores cover the full view
     *     size; width-2/4 stores are 4-byte-aligned-only and bounded by
     *     NumElements bytes. K6000 width-1 stores round down to a full dword
     *     write at addr & ~3 (bound checked as addr+4); UHD 630 width-1 stores
     *     are byte-granular.
     *   - Therefore splitting uint2 into two width-1 stores does not extend
     *     K6000's NumElements-byte bound; there is no shader-only workaround.
     * This mode is kept for regression/re-verification only - do not treat it
     * as a fix candidate.
     */
    struct MatrixViewSpec
    {
        const wchar_t* name;
        int kind; // 0 raw, 1 R32_UINT, 2 R32G32_UINT, 3 R32G32B32A32_UINT, 4 structured stride 8
    };

    int RunMatrix(ID3D12Device* device, const D3D12Api& d3d12,
        const CompilerApi& compiler, ID3D12InfoQueue* infoQueue, const Options& options)
    {
        const char* const shaderSources[6] = {
            // 0: store 1 dword
            "RWByteAddressBuffer g_Out : register(u0);\n"
            "cbuffer Params : register(b0) { uint g_Addr; uint g_Val; };\n"
            "[numthreads(1, 1, 1)]\n"
            "void CSMain() { g_Out.Store(g_Addr, g_Val); }\n",
            // 1: store 2 dwords
            "RWByteAddressBuffer g_Out : register(u0);\n"
            "cbuffer Params : register(b0) { uint g_Addr; uint g_Val; };\n"
            "[numthreads(1, 1, 1)]\n"
            "void CSMain() { g_Out.Store2(g_Addr, uint2(g_Val, g_Val + 1u)); }\n",
            // 2: store 4 dwords
            "RWByteAddressBuffer g_Out : register(u0);\n"
            "cbuffer Params : register(b0) { uint g_Addr; uint g_Val; };\n"
            "[numthreads(1, 1, 1)]\n"
            "void CSMain() { g_Out.Store4(g_Addr, uint4(g_Val, g_Val + 1u, g_Val + 2u, g_Val + 3u)); }\n",
            // 3: load 1 dword and dump to raw view u1
            "RWByteAddressBuffer g_In : register(u0);\n"
            "RWByteAddressBuffer g_Dump : register(u1);\n"
            "cbuffer Params : register(b0) { uint g_Addr; uint g_Val; };\n"
            "[numthreads(1, 1, 1)]\n"
            "void CSMain() { g_Dump.Store(0u, g_In.Load(g_Addr)); }\n",
            // 4: load 2 dwords and dump to raw view u1
            "RWByteAddressBuffer g_In : register(u0);\n"
            "RWByteAddressBuffer g_Dump : register(u1);\n"
            "cbuffer Params : register(b0) { uint g_Addr; uint g_Val; };\n"
            "[numthreads(1, 1, 1)]\n"
            "void CSMain() { uint2 v = g_In.Load2(g_Addr); g_Dump.Store2(0u, v); }\n",
            // 5: load 4 dwords and dump to raw view u1
            "RWByteAddressBuffer g_In : register(u0);\n"
            "RWByteAddressBuffer g_Dump : register(u1);\n"
            "cbuffer Params : register(b0) { uint g_Addr; uint g_Val; };\n"
            "[numthreads(1, 1, 1)]\n"
            "void CSMain() { uint4 v = g_In.Load4(g_Addr); g_Dump.Store4(0u, v); }\n",
        };
        const wchar_t* const shaderNames[6] = {
            L"matrix-store1", L"matrix-store2", L"matrix-store4",
            L"matrix-load1", L"matrix-load2", L"matrix-load4",
        };

        std::vector<BYTE> shaderBytes[6];
        for (int i = 0; i < 6; ++i)
        {
            if (!CompileShader(compiler, shaderSources[i], shaderNames[i], shaderBytes[i]))
            {
                return 1;
            }
            const dxbc::Sfi0Info sfi0 = dxbc::ReadSfi0Info(shaderBytes[i].data(), shaderBytes[i].size());
            Print(L"matrix shader %ls: bytes=%llu sfi0=0x%08lX\n", shaderNames[i],
                static_cast<unsigned long long>(shaderBytes[i].size()),
                sfi0.present ? static_cast<unsigned long>(sfi0.flags) : 0ul);
        }

        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 2;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER parameters[2] = {};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[0].Constants.ShaderRegister = 0;
        parameters[0].Constants.RegisterSpace = 0;
        parameters[0].Constants.Num32BitValues = 2;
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
            Print(L"matrix: root signature message: %hs\n",
                static_cast<const char*>(rootErrors->GetBufferPointer()));
        }
        if (FAILED(serializeHr) || rootBlob == nullptr)
        {
            Print(L"matrix: D3D12SerializeRootSignature failed hr=0x%08lX\n",
                static_cast<unsigned long>(serializeHr));
            return 1;
        }

        ComPtr<ID3D12RootSignature> rootSignature;
        HRESULT hr = device->CreateRootSignature(0, rootBlob->GetBufferPointer(),
            rootBlob->GetBufferSize(), __uuidof(ID3D12RootSignature),
            reinterpret_cast<void**>(rootSignature.GetAddressOf()));
        if (FAILED(hr) || rootSignature == nullptr)
        {
            Print(L"matrix: CreateRootSignature failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
            return 1;
        }

        ComPtr<ID3D12PipelineState> pipelines[6];
        for (int i = 0; i < 6; ++i)
        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
            psoDesc.pRootSignature = rootSignature.Get();
            psoDesc.CS.pShaderBytecode = shaderBytes[i].data();
            psoDesc.CS.BytecodeLength = shaderBytes[i].size();
            hr = device->CreateComputePipelineState(&psoDesc, __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(pipelines[i].GetAddressOf()));
            if (FAILED(hr) || pipelines[i] == nullptr)
            {
                Print(L"matrix: CreateComputePipelineState %ls failed hr=0x%08lX\n",
                    shaderNames[i], static_cast<unsigned long>(hr));
                return 1;
            }
        }

        const UINT kMatrixBytes = 1024;
        const UINT kMatrixDwords = kMatrixBytes / 4;

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = 2;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        ComPtr<ID3D12DescriptorHeap> descriptorHeap;
        hr = device->CreateDescriptorHeap(&heapDesc, __uuidof(ID3D12DescriptorHeap),
            reinterpret_cast<void**>(descriptorHeap.GetAddressOf()));
        if (FAILED(hr) || descriptorHeap == nullptr)
        {
            Print(L"matrix: CreateDescriptorHeap failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
            return 1;
        }
        const UINT descriptorIncrement = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu0 = descriptorHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE cpu1 = cpu0;
        cpu1.ptr += descriptorIncrement;
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuTable = descriptorHeap->GetGPUDescriptorHandleForHeapStart();

        D3D12_HEAP_PROPERTIES defaultHeap = {};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_HEAP_PROPERTIES uploadHeap = {};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_HEAP_PROPERTIES readbackHeap = {};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC bufferDesc = {};
        bufferDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufferDesc.Width = kMatrixBytes;
        bufferDesc.Height = 1;
        bufferDesc.DepthOrArraySize = 1;
        bufferDesc.MipLevels = 1;
        bufferDesc.Format = DXGI_FORMAT_UNKNOWN;
        bufferDesc.SampleDesc.Count = 1;
        bufferDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        D3D12_RESOURCE_DESC uavBufferDesc = bufferDesc;
        uavBufferDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        auto createBuffer = [&](const D3D12_HEAP_PROPERTIES& heap, D3D12_RESOURCE_STATES initialState,
            const D3D12_RESOURCE_DESC& desc, ComPtr<ID3D12Resource>& out) -> bool
        {
            const HRESULT createHr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
                &desc, initialState, nullptr, __uuidof(ID3D12Resource),
                reinterpret_cast<void**>(out.GetAddressOf()));
            if (FAILED(createHr) || out == nullptr)
            {
                Print(L"matrix: CreateCommittedResource failed hr=0x%08lX\n",
                    static_cast<unsigned long>(createHr));
                return false;
            }
            return true;
        };

        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Resource> dumpResource;
        ComPtr<ID3D12Resource> upload;
        ComPtr<ID3D12Resource> dumpUpload;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12Resource> dumpReadback;
        if (!createBuffer(defaultHeap, D3D12_RESOURCE_STATE_COMMON, uavBufferDesc, resource) ||
            !createBuffer(defaultHeap, D3D12_RESOURCE_STATE_COMMON, uavBufferDesc, dumpResource) ||
            !createBuffer(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, bufferDesc, upload) ||
            !createBuffer(uploadHeap, D3D12_RESOURCE_STATE_GENERIC_READ, bufferDesc, dumpUpload) ||
            !createBuffer(readbackHeap, D3D12_RESOURCE_STATE_COPY_DEST, bufferDesc, readback) ||
            !createBuffer(readbackHeap, D3D12_RESOURCE_STATE_COPY_DEST, bufferDesc, dumpReadback))
        {
            return 1;
        }

        uint32_t initial[kMatrixDwords] = {};
        for (UINT d = 0; d < kMatrixDwords; ++d)
        {
            initial[d] = 0x10000000u + d;
        }
        const uint32_t zeros[kMatrixDwords] = {};
        {
            void* uploadPtr = nullptr;
            hr = upload->Map(0, nullptr, &uploadPtr);
            if (FAILED(hr) || uploadPtr == nullptr)
            {
                Print(L"matrix: upload Map failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
                return 1;
            }
            memcpy(uploadPtr, initial, sizeof(initial));
            upload->Unmap(0, nullptr);
            hr = dumpUpload->Map(0, nullptr, &uploadPtr);
            if (FAILED(hr) || uploadPtr == nullptr)
            {
                Print(L"matrix: dumpUpload Map failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
                return 1;
            }
            memcpy(uploadPtr, zeros, sizeof(zeros));
            dumpUpload->Unmap(0, nullptr);
        }

        D3D12_UNORDERED_ACCESS_VIEW_DESC dumpView = {};
        dumpView.Format = DXGI_FORMAT_R32_TYPELESS;
        dumpView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        dumpView.Buffer.FirstElement = 0;
        dumpView.Buffer.NumElements = kMatrixDwords;
        dumpView.Buffer.StructureByteStride = 0;
        dumpView.Buffer.CounterOffsetInBytes = 0;
        dumpView.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(dumpResource.Get(), nullptr, &dumpView, cpu1);

        D3D12_COMMAND_QUEUE_DESC queueDesc = {};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> commandQueue;
        hr = device->CreateCommandQueue(&queueDesc, __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(commandQueue.GetAddressOf()));
        if (FAILED(hr) || commandQueue == nullptr)
        {
            Print(L"matrix: CreateCommandQueue failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
            return 1;
        }
        ComPtr<ID3D12CommandAllocator> allocator;
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            __uuidof(ID3D12CommandAllocator), reinterpret_cast<void**>(allocator.GetAddressOf()));
        if (FAILED(hr) || allocator == nullptr)
        {
            Print(L"matrix: CreateCommandAllocator failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
            return 1;
        }
        ComPtr<ID3D12GraphicsCommandList> commandList;
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
            __uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(commandList.GetAddressOf()));
        if (FAILED(hr) || commandList == nullptr)
        {
            Print(L"matrix: CreateCommandList failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
            return 1;
        }
        commandList->Close();
        ComPtr<ID3D12Fence> fence;
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
            reinterpret_cast<void**>(fence.GetAddressOf()));
        if (FAILED(hr) || fence == nullptr)
        {
            Print(L"matrix: CreateFence failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
            return 1;
        }
        HANDLE fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fenceEvent == nullptr)
        {
            Print(L"matrix: CreateEventW failed (GetLastError=%lu)\n", GetLastError());
            return 1;
        }

        const MatrixViewSpec views[] = {
            { L"raw_R32_TYPELESS", 0 },
            { L"R32_UINT", 1 },
            { L"R32G32_UINT", 2 },
            { L"R32G32B32A32_UINT", 3 },
            { L"structured_8", 4 },
        };
        // 64-byte views put NumElements equal to 64/4, 64/8, 64/16 or 64/8, so
        // the NumElements-byte bounds (16, 8, 4, 8 bytes) are easy to see;
        // 1024-byte views show the same rule at the full resource scale.
        const UINT coverages[] = { 64, kMatrixBytes };
        const wchar_t* const coverageNames[] = { L"small", L"large" };
        // Unaligned addresses check alignment/granularity rules; 60 is stored
        // but not loaded because a 4-dword load at 60 in the small view reads
        // past byte 64 and is dropped, while stores at 60 show boundary
        // clipping.
        const UINT storeAddrs[] = {
            0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 24, 32, 48, 56, 60, 64, 128, 256, 512,
        };
        const UINT loadAddrs[] = {
            0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 24, 32, 48, 56, 64, 128, 256, 512,
        };
        const wchar_t* const opNames[2] = { L"store", L"load" };
        const wchar_t* const viewDescriptions[] = {
            L"format=R32_TYPELESS RAW",
            L"format=R32_UINT flags=NONE",
            L"format=R32G32_UINT flags=NONE",
            L"format=R32G32B32A32_UINT flags=NONE",
            L"format=UNKNOWN stride=8 flags=NONE",
        };

        UINT64 fenceValue = 0;
        UINT testSeq = 0;
        D3D12_RESOURCE_STATES mainState = D3D12_RESOURCE_STATE_COMMON;
        D3D12_RESOURCE_STATES dumpState = D3D12_RESOURCE_STATE_COMMON;

        Print(L"matrix: resource_bytes=%u initial_dword(k)=0x%08lX+k\n", kMatrixBytes, 0x10000000u);

        for (const MatrixViewSpec& view : views)
        {
            for (int covIndex = 0; covIndex < 2; ++covIndex)
            {
                const UINT viewBytes = coverages[covIndex];
                D3D12_UNORDERED_ACCESS_VIEW_DESC typedView = {};
                typedView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                typedView.Buffer.FirstElement = 0;
                typedView.Buffer.CounterOffsetInBytes = 0;
                typedView.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
                switch (view.kind)
                {
                case 0:
                    typedView.Format = DXGI_FORMAT_R32_TYPELESS;
                    typedView.Buffer.NumElements = viewBytes / 4;
                    typedView.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
                    break;
                case 1:
                    typedView.Format = DXGI_FORMAT_R32_UINT;
                    typedView.Buffer.NumElements = viewBytes / 4;
                    break;
                case 2:
                    typedView.Format = DXGI_FORMAT_R32G32_UINT;
                    typedView.Buffer.NumElements = viewBytes / 8;
                    break;
                case 3:
                    typedView.Format = DXGI_FORMAT_R32G32B32A32_UINT;
                    typedView.Buffer.NumElements = viewBytes / 16;
                    break;
                default:
                    typedView.Format = DXGI_FORMAT_UNKNOWN;
                    typedView.Buffer.NumElements = viewBytes / 8;
                    typedView.Buffer.StructureByteStride = 8;
                    break;
                }
                device->CreateUnorderedAccessView(resource.Get(), nullptr, &typedView, cpu0);

                Print(L"\nmatrix: view=%ls cov=%ls view_bytes=%u num_elements=%u %ls\n",
                    view.name, coverageNames[covIndex], viewBytes, typedView.Buffer.NumElements,
                    viewDescriptions[view.kind]);

                for (int widthIndex = 0; widthIndex < 3; ++widthIndex)
                {
                    const UINT width = widthIndex == 0 ? 1 : (widthIndex == 1 ? 2 : 4);
                    for (int opIndex = 0; opIndex < 2; ++opIndex)
                    {
                        const bool isLoad = opIndex == 1;
                        const int psoIndex = opIndex * 3 + widthIndex;
                        const UINT* const addrs = isLoad ? loadAddrs : storeAddrs;
                        const size_t addrCount = isLoad
                            ? sizeof(loadAddrs) / sizeof(loadAddrs[0])
                            : sizeof(storeAddrs) / sizeof(storeAddrs[0]);
                        for (size_t addrIndex = 0; addrIndex < addrCount; ++addrIndex)
                        {
                            const UINT addr = addrs[addrIndex];
                            const uint32_t marker = 0xD0000000u | ((testSeq++ & 0xFFFFu) << 4);
                            const UINT constants[2] = { addr, marker };

                            hr = allocator->Reset();
                            if (SUCCEEDED(hr))
                            {
                                hr = commandList->Reset(allocator.Get(), pipelines[psoIndex].Get());
                            }
                            if (FAILED(hr))
                            {
                                Print(L"matrix: command list reset failed hr=0x%08lX\n",
                                    static_cast<unsigned long>(hr));
                                CloseHandle(fenceEvent);
                                return 1;
                            }

                            auto transition = [&](ID3D12Resource* target,
                                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
                            {
                                D3D12_RESOURCE_BARRIER barrier = {};
                                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                barrier.Transition.pResource = target;
                                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                barrier.Transition.StateBefore = before;
                                barrier.Transition.StateAfter = after;
                                commandList->ResourceBarrier(1, &barrier);
                            };

                            if (mainState != D3D12_RESOURCE_STATE_COPY_DEST)
                            {
                                transition(resource.Get(), mainState, D3D12_RESOURCE_STATE_COPY_DEST);
                                mainState = D3D12_RESOURCE_STATE_COPY_DEST;
                            }
                            commandList->CopyBufferRegion(resource.Get(), 0, upload.Get(), 0, kMatrixBytes);
                            transition(resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                            if (dumpState != D3D12_RESOURCE_STATE_COPY_DEST)
                            {
                                transition(dumpResource.Get(), dumpState, D3D12_RESOURCE_STATE_COPY_DEST);
                                dumpState = D3D12_RESOURCE_STATE_COPY_DEST;
                            }
                            commandList->CopyBufferRegion(dumpResource.Get(), 0, dumpUpload.Get(), 0, kMatrixBytes);
                            transition(dumpResource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                            ID3D12DescriptorHeap* heaps[] = { descriptorHeap.Get() };
                            commandList->SetDescriptorHeaps(1, heaps);
                            commandList->SetComputeRootSignature(rootSignature.Get());
                            commandList->SetComputeRoot32BitConstants(0, 2, constants, 0);
                            commandList->SetComputeRootDescriptorTable(1, gpuTable);
                            commandList->Dispatch(1, 1, 1);

                            transition(resource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                D3D12_RESOURCE_STATE_COPY_SOURCE);
                            commandList->CopyBufferRegion(readback.Get(), 0, resource.Get(), 0, kMatrixBytes);
                            transition(resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                D3D12_RESOURCE_STATE_COPY_DEST);
                            mainState = D3D12_RESOURCE_STATE_COPY_DEST;
                            transition(dumpResource.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                D3D12_RESOURCE_STATE_COPY_SOURCE);
                            commandList->CopyBufferRegion(dumpReadback.Get(), 0, dumpResource.Get(), 0, kMatrixBytes);
                            transition(dumpResource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                                D3D12_RESOURCE_STATE_COPY_DEST);
                            dumpState = D3D12_RESOURCE_STATE_COPY_DEST;

                            hr = commandList->Close();
                            if (FAILED(hr))
                            {
                                Print(L"matrix: Close failed hr=0x%08lX\n", static_cast<unsigned long>(hr));
                                CloseHandle(fenceEvent);
                                return 1;
                            }
                            ID3D12CommandList* lists[] = { commandList.Get() };
                            commandQueue->ExecuteCommandLists(1, lists);
                            ++fenceValue;
                            const HRESULT signalHr = commandQueue->Signal(fence.Get(), fenceValue);
                            if (FAILED(signalHr))
                            {
                                Print(L"matrix: Signal failed hr=0x%08lX\n",
                                    static_cast<unsigned long>(signalHr));
                                CloseHandle(fenceEvent);
                                return 1;
                            }
                            const HRESULT eventHr = fence->SetEventOnCompletion(fenceValue, fenceEvent);
                            const DWORD waitResult = SUCCEEDED(eventHr)
                                ? WaitForSingleObject(fenceEvent, 30000)
                                : WAIT_FAILED;
                            const HRESULT removedHr = device->GetDeviceRemovedReason();
                            if (waitResult != WAIT_OBJECT_0 || removedHr != S_OK)
                            {
                                Print(L"matrix: execution failed view=%ls cov=%ls op=%ls w=%u addr=%u "
                                    L"wait=%s removed_hr=0x%08lX\n",
                                    view.name, coverageNames[covIndex], opNames[opIndex], width, addr,
                                    waitResult == WAIT_OBJECT_0 ? L"signaled"
                                        : (waitResult == WAIT_TIMEOUT ? L"timeout" : L"failed"),
                                    static_cast<unsigned long>(removedHr));
                                if (infoQueue != nullptr)
                                {
                                    DrainDebugMessages(infoQueue, L"  ");
                                }
                                CloseHandle(fenceEvent);
                                return 1;
                            }

                            uint32_t actual[kMatrixDwords] = {};
                            uint32_t dumpActual[4] = {};
                            const D3D12_RANGE readRange = { 0, kMatrixBytes };
                            void* readPtr = nullptr;
                            hr = readback->Map(0, &readRange, &readPtr);
                            if (FAILED(hr) || readPtr == nullptr)
                            {
                                Print(L"matrix: readback Map failed hr=0x%08lX\n",
                                    static_cast<unsigned long>(hr));
                                CloseHandle(fenceEvent);
                                return 1;
                            }
                            memcpy(actual, readPtr, sizeof(actual));
                            const D3D12_RANGE noWrite = { 0, 0 };
                            readback->Unmap(0, &noWrite);
                            void* dumpPtr = nullptr;
                            hr = dumpReadback->Map(0, &readRange, &dumpPtr);
                            if (FAILED(hr) || dumpPtr == nullptr)
                            {
                                Print(L"matrix: dumpReadback Map failed hr=0x%08lX\n",
                                    static_cast<unsigned long>(hr));
                                CloseHandle(fenceEvent);
                                return 1;
                            }
                            memcpy(dumpActual, dumpPtr, sizeof(dumpActual));
                            dumpReadback->Unmap(0, &noWrite);

                            // Output contract: stores list changed resource
                            // dwords as [index]=value, or "none" when the op
                            // was dropped/OOB (never a stray write); loads
                            // print the loaded dwords, with 00000000 meaning
                            // the access was OOB/dropped.
                            Print(L"matrix: view=%ls cov=%ls op=%ls w=%u addr=%u ->",
                                view.name, coverageNames[covIndex], opNames[opIndex], width, addr);
                            if (isLoad)
                            {
                                Print(L" (");
                                for (UINT k = 0; k < width; ++k)
                                {
                                    Print(L"%ls%08X", k == 0 ? L"" : L",", dumpActual[k]);
                                }
                                Print(L")\n");
                            }
                            else
                            {
                                UINT changes = 0;
                                for (UINT d = 0; d < kMatrixDwords; ++d)
                                {
                                    if (actual[d] != initial[d])
                                    {
                                        ++changes;
                                        if (changes <= 8)
                                        {
                                            Print(L" [%u]=%08X", d, actual[d]);
                                        }
                                    }
                                }
                                if (changes == 0)
                                {
                                    Print(L" none");
                                }
                                else if (changes > 8)
                                {
                                    Print(L" (+%u more)", changes - 8);
                                }
                                Print(L"\n");
                            }
                        }
                    }
                }

                if (infoQueue != nullptr)
                {
                    const DebugMessageSummary summary = DrainDebugMessages(infoQueue, L"  ");
                    Print(L"matrix: view=%ls cov=%ls debug_messages=%llu errors=%llu warnings=%llu\n",
                        view.name, coverageNames[covIndex], summary.total, summary.errors,
                        summary.warnings);
                    infoQueue->ClearStoredMessages();
                }
            }
        }

        CloseHandle(fenceEvent);
        // The matrix is an observation sweep: the probe does not assert the
        // observed semantics here, it only guarantees every op executed
        // without device removal. Compare the "view=... ->" lines between
        // adapters/debug settings and against the semantics summary above.
        Print(L"\nmatrix: complete tests=%u\n", testSeq);
        Print(L"RESULT: PASS (matrix completed)\n");
        return 0;
    }

    struct CaseSpec
    {
        const wchar_t* name;
        int shaderIndex; // 0 = raw shader, 1 = typed shader
        D3D12_GPU_DESCRIPTOR_HANDLE gpuView;
        const wchar_t* viewDescription;
    };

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

        std::vector<BYTE> rawBytes;
        std::vector<BYTE> typedBytes;
        if (!CompileShader(compiler, kRawHlsl, L"raw", rawBytes))
        {
            return 1;
        }
        if (!CompileShader(compiler, kTypedHlsl, L"typed", typedBytes))
        {
            return 1;
        }
        if (!options.shaderDir.empty() && !EnsureDirectory(options.shaderDir))
        {
            Print(L"harness: could not create shader directory %ls (GetLastError=%lu)\n",
                options.shaderDir.c_str(), GetLastError());
            return 2;
        }
        ReportShader(compiler, L"raw", rawBytes, options.shaderDir, L"raw_cs.dxbc");
        ReportShader(compiler, L"typed", typedBytes, options.shaderDir, L"typed_cs.dxbc");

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
        Print(L"caps: options_hr=0x%08lX TypedUAVLoadAdditionalFormats=%d\n",
            static_cast<unsigned long>(optionsHr),
            optionsData.TypedUAVLoadAdditionalFormats ? 1 : 0);

        D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = {};
        formatSupport.Format = DXGI_FORMAT_R32G32_UINT;
        const HRESULT formatHr = device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,
            &formatSupport, sizeof(formatSupport));
        Print(L"caps: R32G32_UINT format_support_hr=0x%08lX typed_load=%d typed_store=%d\n",
            static_cast<unsigned long>(formatHr),
            (formatSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0 ? 1 : 0,
            (formatSupport.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0 ? 1 : 0);

        if (options.matrix)
        {
            return RunMatrix(device.Get(), d3d12, compiler, infoQueue.Get(), options);
        }

        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;

        D3D12_ROOT_PARAMETER parameter = {};
        parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameter.DescriptorTable.NumDescriptorRanges = 1;
        parameter.DescriptorTable.pDescriptorRanges = &range;
        parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC rootDesc = {};
        rootDesc.NumParameters = 1;
        rootDesc.pParameters = &parameter;
        rootDesc.NumStaticSamplers = 0;
        rootDesc.pStaticSamplers = nullptr;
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
        const HRESULT rootSigHr = device->CreateRootSignature(0,
            rootBlob->GetBufferPointer(), rootBlob->GetBufferSize(),
            __uuidof(ID3D12RootSignature), reinterpret_cast<void**>(rootSignature.GetAddressOf()));
        if (FAILED(rootSigHr) || rootSignature == nullptr)
        {
            Print(L"harness: CreateRootSignature failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(rootSigHr), HrName(rootSigHr));
            return 1;
        }

        D3D12_HEAP_PROPERTIES defaultHeap = {};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        D3D12_RESOURCE_DESC resourceDesc = {};
        resourceDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        resourceDesc.Alignment = 0;
        resourceDesc.Width = kBufferBytes;
        resourceDesc.Height = 1;
        resourceDesc.DepthOrArraySize = 1;
        resourceDesc.MipLevels = 1;
        resourceDesc.Format = DXGI_FORMAT_UNKNOWN;
        resourceDesc.SampleDesc.Count = 1;
        resourceDesc.SampleDesc.Quality = 0;
        resourceDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        resourceDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        ComPtr<ID3D12Resource> resource;
        HRESULT hr = device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE,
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

        D3D12_HEAP_PROPERTIES uploadHeap = {};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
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

        D3D12_HEAP_PROPERTIES readbackHeap = {};
        readbackHeap.Type = D3D12_HEAP_TYPE_READBACK;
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

        D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
        heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        heapDesc.NumDescriptors = 2;
        heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        heapDesc.NodeMask = 0;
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
        const D3D12_CPU_DESCRIPTOR_HANDLE cpuRaw = descriptorHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE cpuTyped = cpuRaw;
        cpuTyped.ptr += descriptorIncrement;
        const D3D12_GPU_DESCRIPTOR_HANDLE gpuRaw = descriptorHeap->GetGPUDescriptorHandleForHeapStart();
        D3D12_GPU_DESCRIPTOR_HANDLE gpuTyped = gpuRaw;
        gpuTyped.ptr += descriptorIncrement;

        D3D12_UNORDERED_ACCESS_VIEW_DESC rawView = {};
        rawView.Format = DXGI_FORMAT_R32_TYPELESS;
        rawView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        rawView.Buffer.FirstElement = 0;
        rawView.Buffer.NumElements = kBufferBytes / 4; // raw views count 32-bit values
        rawView.Buffer.StructureByteStride = 0;
        rawView.Buffer.CounterOffsetInBytes = 0;
        rawView.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(resource.Get(), nullptr, &rawView, cpuRaw);

        D3D12_UNORDERED_ACCESS_VIEW_DESC typedView = {};
        typedView.Format = DXGI_FORMAT_R32G32_UINT;
        typedView.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        typedView.Buffer.FirstElement = 0;
        typedView.Buffer.NumElements = kElementCount;
        typedView.Buffer.StructureByteStride = 0;
        typedView.Buffer.CounterOffsetInBytes = 0;
        typedView.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
        device->CreateUnorderedAccessView(resource.Get(), nullptr, &typedView, cpuTyped);

        D3D12_COMMAND_QUEUE_DESC commandQueueDesc = {};
        commandQueueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        commandQueueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        commandQueueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        commandQueueDesc.NodeMask = 0;
        ComPtr<ID3D12CommandQueue> commandQueue;
        hr = device->CreateCommandQueue(&commandQueueDesc, __uuidof(ID3D12CommandQueue),
            reinterpret_cast<void**>(commandQueue.GetAddressOf()));
        if (FAILED(hr) || commandQueue == nullptr)
        {
            Print(L"harness: CreateCommandQueue failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }

        ComPtr<ID3D12CommandAllocator> commandAllocator;
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            __uuidof(ID3D12CommandAllocator),
            reinterpret_cast<void**>(commandAllocator.GetAddressOf()));
        if (FAILED(hr) || commandAllocator == nullptr)
        {
            Print(L"harness: CreateCommandAllocator failed hr=0x%08lX (%ls)\n",
                static_cast<unsigned long>(hr), HrName(hr));
            return 1;
        }

        ComPtr<ID3D12GraphicsCommandList> commandList;
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            commandAllocator.Get(), nullptr, __uuidof(ID3D12GraphicsCommandList),
            reinterpret_cast<void**>(commandList.GetAddressOf()));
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
        UINT64 fenceValue = 0;

        uint32_t initial[kElementCount * kElementDwords] = {};
        uint32_t expected[kElementCount * kElementDwords] = {};
        for (UINT i = 0; i < kElementCount; ++i)
        {
            const uint32_t x = 0x1000u + i;
            const uint32_t y = 0x2000u + i * 3u;
            initial[i * kElementDwords + 0] = x;
            initial[i * kElementDwords + 1] = y;
            expected[i * kElementDwords + 0] = y;
            expected[i * kElementDwords + 1] = x + 1u;
        }

        const void* shaderData[2] = { rawBytes.data(), typedBytes.data() };
        const SIZE_T shaderSizes[2] = { rawBytes.size(), typedBytes.size() };
        const CaseSpec cases[3] = {
            { L"raw-shader_on_raw-view", 0, gpuRaw,
              L"format=R32_TYPELESS flags=RAW num_elements=16 stride=0" },
            { L"raw-shader_on_typed-view", 0, gpuTyped,
              L"format=R32G32_UINT flags=NONE num_elements=8 stride=0" },
            { L"typed-shader_on_typed-view", 1, gpuTyped,
              L"format=R32G32_UINT flags=NONE num_elements=8 stride=0" },
        };

        D3D12_RESOURCE_STATES currentState = D3D12_RESOURCE_STATE_COMMON;
        bool rawControlOk = false;
        std::wstring experimentVerdict;

        for (int caseIndex = 0; caseIndex < 3; ++caseIndex)
        {
            const CaseSpec& spec = cases[caseIndex];
            Print(L"\ncase[%d] %ls:\n", caseIndex, spec.name);
            Print(L"  view: %ls\n", spec.viewDescription);
            if (infoQueue != nullptr)
            {
                infoQueue->ClearStoredMessages();
            }

            D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc = {};
            psoDesc.pRootSignature = rootSignature.Get();
            psoDesc.CS.pShaderBytecode = shaderData[spec.shaderIndex];
            psoDesc.CS.BytecodeLength = shaderSizes[spec.shaderIndex];
            psoDesc.NodeMask = 0;
            psoDesc.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;

            ComPtr<ID3D12PipelineState> pipelineState;
            const HRESULT psoHr = device->CreateComputePipelineState(&psoDesc,
                __uuidof(ID3D12PipelineState),
                reinterpret_cast<void**>(pipelineState.GetAddressOf()));
            Print(L"  pso_hr=0x%08lX (%ls)\n", static_cast<unsigned long>(psoHr), HrName(psoHr));

            bool stateExecuted = false;
            bool executionOk = false;
            bool readbackOk = false;
            bool outputMatch = false;
            uint32_t actual[kElementCount * kElementDwords] = {};
            HRESULT removedHr = device->GetDeviceRemovedReason();

            if (SUCCEEDED(psoHr) && pipelineState != nullptr)
            {
                void* uploadPtr = nullptr;
                const HRESULT mapUploadHr = upload->Map(0, nullptr, &uploadPtr);
                bool recordOk = false;
                if (SUCCEEDED(mapUploadHr) && uploadPtr != nullptr)
                {
                    memcpy(uploadPtr, initial, sizeof(initial));
                    upload->Unmap(0, nullptr);

                    HRESULT recordHr = commandAllocator->Reset();
                    if (SUCCEEDED(recordHr))
                    {
                        recordHr = commandList->Reset(commandAllocator.Get(), pipelineState.Get());
                    }
                    if (SUCCEEDED(recordHr))
                    {
                        auto transition = [&](D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
                        {
                            D3D12_RESOURCE_BARRIER barrier = {};
                            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                            barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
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
                        commandList->SetPipelineState(pipelineState.Get());
                        commandList->SetComputeRootDescriptorTable(0, spec.gpuView);
                        commandList->Dispatch(1, 1, 1);
                        transition(D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                        commandList->CopyBufferRegion(readback.Get(), 0, resource.Get(), 0, kBufferBytes);
                        transition(D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
                        currentState = D3D12_RESOURCE_STATE_COPY_DEST;
                        recordHr = commandList->Close();
                    }
                    else
                    {
                        // Reset/Reset failed before recording; close is not required.
                    }
                    recordOk = SUCCEEDED(recordHr);
                    Print(L"  record_hr=0x%08lX (%ls)\n", static_cast<unsigned long>(recordHr), HrName(recordHr));
                }
                else
                {
                    Print(L"  record_hr=0x%08lX (upload Map failed: 0x%08lX)\n",
                        static_cast<unsigned long>(mapUploadHr), static_cast<unsigned long>(mapUploadHr));
                }

                if (recordOk)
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
                        const D3D12_RANGE readRange = { 0, kBufferBytes };
                        void* readPtr = nullptr;
                        const HRESULT mapReadHr = readback->Map(0, &readRange, &readPtr);
                        if (SUCCEEDED(mapReadHr) && readPtr != nullptr)
                        {
                            memcpy(actual, readPtr, sizeof(actual));
                            const D3D12_RANGE writtenRange = { 0, 0 };
                            readback->Unmap(0, &writtenRange);
                            readbackOk = true;
                        }
                        executionOk = SUCCEEDED(signalHr) && SUCCEEDED(eventHr) &&
                            waitResult == WAIT_OBJECT_0 && removedHr == S_OK && readbackOk;
                    }
                }
            }
            else
            {
                Print(L"  dispatch: skipped (PSO creation failed)\n");
            }

            if (stateExecuted && readbackOk)
            {
                outputMatch = memcmp(actual, expected, sizeof(expected)) == 0;
                Print(L"  readback:");
                for (UINT i = 0; i < kElementCount; ++i)
                {
                    Print(L" [%u]=(%08X,%08X)", i,
                        actual[i * kElementDwords + 0], actual[i * kElementDwords + 1]);
                }
                Print(L"\n");
                Print(L"  expected:");
                for (UINT i = 0; i < kElementCount; ++i)
                {
                    Print(L" [%u]=(%08X,%08X)", i,
                        expected[i * kElementDwords + 0], expected[i * kElementDwords + 1]);
                }
                Print(L"\n");
                Print(L"  output_match=%ls\n", outputMatch ? L"yes" : L"no");
            }

            const DebugMessageSummary debug = DrainDebugMessages(infoQueue.Get(), L"  ");
            if (infoQueue != nullptr)
            {
                Print(L"  [debug] stored messages after case: %llu (errors=%llu warnings=%llu)\n",
                    debug.total, debug.errors, debug.warnings);
            }
            else
            {
                Print(L"  [debug] debug layer off; no message capture\n");
            }

            const wchar_t* verdict = L"unknown";
            if (FAILED(psoHr) || pipelineState == nullptr)
            {
                verdict = L"rejected-at-pso";
            }
            else if (!executionOk || removedHr != S_OK)
            {
                verdict = L"runtime-error";
            }
            else if (!outputMatch)
            {
                verdict = L"wrong-output";
            }
            else if (debug.errors > 0)
            {
                verdict = L"supported-with-debug-errors";
            }
            else
            {
                verdict = L"supported";
            }
            Print(L"  verdict: %ls\n", verdict);

            if (caseIndex == 0)
            {
                rawControlOk = wcscmp(verdict, L"supported") == 0;
            }
            else if (caseIndex == 1)
            {
                experimentVerdict = verdict;
            }
        }

        const std::wstring byteVerdict = experimentVerdict.empty() ? L"<not-run>" : experimentVerdict;
        Print(L"\ncontrol raw-shader_on_raw-view: %ls\n",
            rawControlOk ? L"PASS (correct output, no debug errors)" : L"FAIL");
        Print(L"experiment raw-shader_on_typed-view: %ls\n", byteVerdict.c_str());

        bool expectationMismatch = false;
        if (options.expectResult != L"any")
        {
            const bool mismatch = options.expectResult != experimentVerdict;
            expectationMismatch = expectationMismatch || mismatch;
            Print(L"expectation: expected=%ls actual=%ls %ls\n",
                options.expectResult.c_str(), byteVerdict.c_str(), mismatch ? L"MISMATCH" : L"MATCH");
        }

        CloseHandle(fenceEvent);

        if (!rawControlOk)
        {
            Print(L"RESULT: FAIL (raw-on-raw control did not produce correct output without debug errors)\n");
            return 1;
        }
        if (expectationMismatch)
        {
            Print(L"RESULT: FAIL (experiment verdict did not match --expect-result)\n");
            return 1;
        }
        Print(L"RESULT: PASS (probe completed; raw-shader_on_typed-view=%ls)\n", byteVerdict.c_str());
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
                fwprintf(stderr, L"typed_uav_raw_probe: --debug expects on|off\n");
                return 2;
            }
        }
        else if (arg == L"--vendor" && i + 1 < argc)
        {
            unsigned long long value = 0;
            if (!ParseHex(argv[++i], &value) || value > 0xFFFFULL)
            {
                fwprintf(stderr, L"typed_uav_raw_probe: --vendor expects a 16-bit hex id\n");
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
                fwprintf(stderr, L"typed_uav_raw_probe: --device expects a 16-bit hex id\n");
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
                fwprintf(stderr, L"typed_uav_raw_probe: --luid expects a 64-bit hex LUID\n");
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
                fwprintf(stderr, L"typed_uav_raw_probe: --sdk-version expects 1..65535\n");
                return 2;
            }
            options.sdkVersion = static_cast<UINT>(value);
        }
        else if (arg == L"--shader-dir" && i + 1 < argc)
        {
            options.shaderDir = argv[++i];
        }
        else if (arg == L"--matrix")
        {
            options.matrix = true;
        }
        else if (arg == L"--expect-result" && i + 1 < argc)
        {
            const std::wstring value(argv[++i]);
            if (value != L"any" &&
                value != L"supported" &&
                value != L"supported-with-debug-errors" &&
                value != L"wrong-output" &&
                value != L"runtime-error" &&
                value != L"rejected-at-pso")
            {
                fwprintf(stderr, L"typed_uav_raw_probe: invalid --expect-result label\n");
                return 2;
            }
            options.expectResult = value;
        }
        else
        {
            fwprintf(stderr, L"typed_uav_raw_probe: unknown or incomplete option %ls\n", arg.c_str());
            PrintUsage();
            return 2;
        }
    }

    return RunProbe(options);
}
