/*
 * caps_probe.exe - E1 capability hoist probes for D3D12 feature level 11_0 cards.
 *
 * See tests/caps_probe_design.md for the case catalogue, expectation table,
 * classification/verdict vocabulary and crash-resilience rules.
 *
 * Deliberately does NOT link d3d12.lib / dxgi.lib / d3dcompiler.lib. All exports
 * are resolved at runtime so the same executable can load the real system
 * d3d12.dll ("--d3d12 system") or a fixture-local proxy d3d12.dll ("--d3d12 proxy").
 *
 * Exit codes: 0 = probe completed (verdict PASS/CONTRADICTS_REPORT/TDR),
 *             1 = harness error, 2 = skipped.
 */

#include <Windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3d12shader.h>
#include <d3dcommon.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <float.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "generated/shaders_generated.h"

using Microsoft::WRL::ComPtr;

namespace
{
    // ------------------------------------------------------------------
    // String / HRESULT helpers
    // ------------------------------------------------------------------

    std::string WideToUtf8(const wchar_t* text)
    {
        if (text == nullptr)
        {
            return std::string();
        }
        const int len = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (len <= 1)
        {
            return std::string();
        }
        std::string out(static_cast<size_t>(len - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text, -1, &out[0], len, nullptr, nullptr);
        return out;
    }

    std::wstring Utf8ToWide(const std::string& text)
    {
        if (text.empty())
        {
            return std::wstring();
        }
        const int len = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
        if (len <= 1)
        {
            return std::wstring();
        }
        std::wstring out(static_cast<size_t>(len - 1), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, &out[0], len);
        return out;
    }

    std::string Narrow(const wchar_t* text)
    {
        if (text == nullptr)
        {
            return std::string();
        }
        const int len = WideCharToMultiByte(CP_ACP, 0, text, -1, nullptr, 0, nullptr, nullptr);
        if (len <= 1)
        {
            return std::string();
        }
        std::string out(static_cast<size_t>(len - 1), '\0');
        WideCharToMultiByte(CP_ACP, 0, text, -1, &out[0], len, nullptr, nullptr);
        return out;
    }

    std::string FormatString(const char* fmt, ...)
    {
        char buffer[1024] = {};
        va_list args;
        va_start(args, fmt);
        vsnprintf_s(buffer, _countof(buffer), _TRUNCATE, fmt, args);
        va_end(args);
        return std::string(buffer);
    }

    std::string HexHr(HRESULT hr)
    {
        return FormatString("0x%08lX", static_cast<unsigned long>(hr));
    }

    std::string HexU64(unsigned long long value)
    {
        return FormatString("0x%llX", value);
    }

    std::string HexBytes(const BYTE* data, size_t count)
    {
        static const char kDigits[] = "0123456789abcdef";
        std::string out;
        out.reserve(count * 2);
        for (size_t i = 0; i < count; ++i)
        {
            out += kDigits[(data[i] >> 4) & 0xF];
            out += kDigits[data[i] & 0xF];
        }
        return out;
    }

    std::string SanitizeLine(const std::string& text)
    {
        std::string out = text;
        for (char& c : out)
        {
            if (c == '\r' || c == '\n' || c == '|' || c == '!')
            {
                c = ' ';
            }
        }
        return out;
    }

    std::string SanitizeKey(const std::wstring& text)
    {
        std::string out = WideToUtf8(text.c_str());
        for (char& c : out)
        {
            const unsigned char u = static_cast<unsigned char>(c);
            const bool ok = (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') ||
                            (u >= '0' && u <= '9') || c == '_' || c == '-' || c == '.';
            if (!ok)
            {
                c = '_';
            }
        }
        return out.empty() ? std::string("case") : out;
    }

    bool EqualsNoCase(const std::wstring& a, const wchar_t* b)
    {
        return _wcsicmp(a.c_str(), b) == 0;
    }

    bool ContainsNoCase(const std::wstring& haystack, const std::wstring& needle)
    {
        if (needle.empty())
        {
            return true;
        }
        std::wstring h = haystack;
        std::wstring n = needle;
        for (wchar_t& c : h) c = static_cast<wchar_t>(towlower(c));
        for (wchar_t& c : n) c = static_cast<wchar_t>(towlower(c));
        return h.find(n) != std::wstring::npos;
    }

    std::wstring ExeDirectory()
    {
        wchar_t path[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, path, _countof(path));
        std::wstring s(path);
        const size_t pos = s.find_last_of(L"\\/");
        return pos == std::wstring::npos ? std::wstring(L".") : s.substr(0, pos);
    }

    std::wstring SystemDirectory()
    {
        wchar_t path[MAX_PATH] = {};
        GetSystemDirectoryW(path, _countof(path));
        return std::wstring(path);
    }

    bool FileExists(const std::wstring& path)
    {
        const DWORD attr = GetFileAttributesW(path.c_str());
        return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    }

    bool DirectoryExists(const std::wstring& path)
    {
        const DWORD attr = GetFileAttributesW(path.c_str());
        return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    }

    void EnsureDirectory(const std::wstring& path)
    {
        if (!DirectoryExists(path))
        {
            CreateDirectoryW(path.c_str(), nullptr);
        }
    }

    // ------------------------------------------------------------------
    // CLI options
    // ------------------------------------------------------------------

    struct Options
    {
        std::wstring caseName;
        std::wstring key;
        std::wstring param;
        std::wstring resultsDir;
        std::wstring adapterSpec = L"auto";
        bool haveAdapterSpec = false;
        UINT vendor = 0;
        UINT device = 0;
        bool haveVendor = false;
        bool haveDevice = false;
        bool listAdapters = false;
        bool useProxy = false;
        std::wstring proxyDir;
        bool debug = false;
        bool gpuValidation = false;
        bool allFormats = false;
        std::wstring formatsMode = L"set";
        bool verify = false;
        bool retryCrashed = false;
        UINT timeoutMs = 5000;
        std::wstring sfi0Mode = L"strip";
    };

    bool IsKnownSfi0Mode(const std::wstring& mode)
    {
        return EqualsNoCase(mode, L"baseline") || EqualsNoCase(mode, L"strip") ||
               EqualsNoCase(mode, L"strip_rehash") || EqualsNoCase(mode, L"zero_rehash") ||
               EqualsNoCase(mode, L"drop_rehash") || EqualsNoCase(mode, L"bad_hash");
    }

    // ------------------------------------------------------------------
    // Dynamic D3D12 / DXGI API
    // ------------------------------------------------------------------

    typedef HRESULT(WINAPI* PFN_D3D12CreateDevice)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
    typedef HRESULT(WINAPI* PFN_D3D12GetDebugInterface)(REFIID, void**);
    typedef HRESULT(WINAPI* PFN_D3D12SerializeVersionedRootSignature)(
        const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
    typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);

    struct D3D12Api
    {
        HMODULE module = nullptr;
        std::wstring modulePath;
        PFN_D3D12CreateDevice createDevice = nullptr;
        PFN_D3D12GetDebugInterface getDebugInterface = nullptr;
        PFN_D3D12SerializeVersionedRootSignature serializeVersionedRootSignature = nullptr;
        PFN_CreateDXGIFactory1 createDxgiFactory1 = nullptr;
        HMODULE dxgiModule = nullptr;
    };

    bool LoadD3D12Api(const Options& opts, D3D12Api& api, std::string& err)
    {
        std::wstring path;
        if (opts.useProxy)
        {
            const std::wstring dir = opts.proxyDir.empty() ? ExeDirectory() : opts.proxyDir;
            path = dir + L"\\d3d12.dll";
        }
        else
        {
            path = SystemDirectory() + L"\\d3d12.dll";
        }
        if (!FileExists(path))
        {
            err = "d3d12 module not found: " + WideToUtf8(path.c_str());
            return false;
        }
        api.module = LoadLibraryW(path.c_str());
        if (api.module == nullptr)
        {
            err = FormatString("LoadLibrary failed for %s (error %lu)", WideToUtf8(path.c_str()).c_str(), GetLastError());
            return false;
        }
        api.modulePath = path;
        api.createDevice = reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(api.module, "D3D12CreateDevice"));
        api.getDebugInterface = reinterpret_cast<PFN_D3D12GetDebugInterface>(GetProcAddress(api.module, "D3D12GetDebugInterface"));
        api.serializeVersionedRootSignature = reinterpret_cast<PFN_D3D12SerializeVersionedRootSignature>(
            GetProcAddress(api.module, "D3D12SerializeVersionedRootSignature"));
        if (api.createDevice == nullptr || api.serializeVersionedRootSignature == nullptr)
        {
            err = "d3d12 module is missing required exports";
            return false;
        }

        const std::wstring dxgiPath = SystemDirectory() + L"\\dxgi.dll";
        api.dxgiModule = LoadLibraryW(dxgiPath.c_str());
        if (api.dxgiModule != nullptr)
        {
            api.createDxgiFactory1 = reinterpret_cast<PFN_CreateDXGIFactory1>(GetProcAddress(api.dxgiModule, "CreateDXGIFactory1"));
        }
        if (api.createDxgiFactory1 == nullptr)
        {
            err = "could not resolve CreateDXGIFactory1 from dxgi.dll";
            return false;
        }
        return true;
    }

    // ------------------------------------------------------------------
    // Adapters
    // ------------------------------------------------------------------

    struct AdapterEntry
    {
        ComPtr<IDXGIAdapter1> adapter;
        DXGI_ADAPTER_DESC1 desc = {};
        bool isSoftware = false;
        bool d3d12Supported = false;
        D3D_FEATURE_LEVEL maxLevel = static_cast<D3D_FEATURE_LEVEL>(0);
        std::wstring umdVersion;
    };

    struct FeatureLevelName
    {
        D3D_FEATURE_LEVEL level;
        const wchar_t* name;
    };

    const FeatureLevelName kFeatureLevelNames[] =
    {
        { D3D_FEATURE_LEVEL_11_0, L"11_0" },
        { D3D_FEATURE_LEVEL_11_1, L"11_1" },
        { D3D_FEATURE_LEVEL_12_0, L"12_0" },
        { D3D_FEATURE_LEVEL_12_1, L"12_1" },
        { D3D_FEATURE_LEVEL_12_2, L"12_2" },
    };

    std::wstring FeatureLevelToName(D3D_FEATURE_LEVEL level)
    {
        for (const FeatureLevelName& e : kFeatureLevelNames)
        {
            if (e.level == level)
            {
                return e.name;
            }
        }
        return L"unknown";
    }

    D3D_FEATURE_LEVEL NextFeatureLevel(D3D_FEATURE_LEVEL level)
    {
        switch (level)
        {
        case D3D_FEATURE_LEVEL_11_0: return D3D_FEATURE_LEVEL_11_1;
        case D3D_FEATURE_LEVEL_11_1: return D3D_FEATURE_LEVEL_12_0;
        case D3D_FEATURE_LEVEL_12_0: return D3D_FEATURE_LEVEL_12_1;
        case D3D_FEATURE_LEVEL_12_1: return D3D_FEATURE_LEVEL_12_2;
        default: return static_cast<D3D_FEATURE_LEVEL>(0);
        }
    }

    D3D_FEATURE_LEVEL HighestFeatureLevelBelow(D3D_FEATURE_LEVEL level)
    {
        switch (level)
        {
        case D3D_FEATURE_LEVEL_12_2: return D3D_FEATURE_LEVEL_12_1;
        case D3D_FEATURE_LEVEL_12_1: return D3D_FEATURE_LEVEL_12_0;
        case D3D_FEATURE_LEVEL_12_0: return D3D_FEATURE_LEVEL_11_1;
        case D3D_FEATURE_LEVEL_11_1: return D3D_FEATURE_LEVEL_11_0;
        default: return static_cast<D3D_FEATURE_LEVEL>(0);
        }
    }

    D3D_FEATURE_LEVEL ProbeMaxFeatureLevel(const D3D12Api& api, IUnknown* adapter)
    {
        const D3D_FEATURE_LEVEL levels[] =
        {
            D3D_FEATURE_LEVEL_12_2,
            D3D_FEATURE_LEVEL_12_1,
            D3D_FEATURE_LEVEL_12_0,
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };
        for (D3D_FEATURE_LEVEL level : levels)
        {
            const HRESULT hr = api.createDevice(adapter, level, __uuidof(ID3D12Device), nullptr);
            if (hr == S_FALSE || hr == S_OK)
            {
                return level;
            }
        }
        return static_cast<D3D_FEATURE_LEVEL>(0);
    }

    bool EnumerateAdapters(const D3D12Api& api, std::vector<AdapterEntry>& out, std::string& err)
    {
        ComPtr<IDXGIFactory1> factory;
        HRESULT hr = api.createDxgiFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(hr))
        {
            err = "CreateDXGIFactory1 failed: " + HexHr(hr);
            return false;
        }
        for (UINT index = 0;; ++index)
        {
            ComPtr<IDXGIAdapter1> adapter;
            hr = factory->EnumAdapters1(index, &adapter);
            if (hr == DXGI_ERROR_NOT_FOUND)
            {
                break;
            }
            if (FAILED(hr))
            {
                err = "EnumAdapters1 failed: " + HexHr(hr);
                return false;
            }
            AdapterEntry entry;
            entry.adapter = adapter;
            hr = adapter->GetDesc1(&entry.desc);
            if (FAILED(hr))
            {
                err = "IDXGIAdapter1::GetDesc1 failed: " + HexHr(hr);
                return false;
            }
            entry.isSoftware = (entry.desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0;
            entry.maxLevel = ProbeMaxFeatureLevel(api, adapter.Get());
            entry.d3d12Supported = entry.maxLevel != static_cast<D3D_FEATURE_LEVEL>(0);
            LARGE_INTEGER umd = {};
            if (SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
            {
                entry.umdVersion = Utf8ToWide(FormatString("%u.%u.%u.%u",
                    static_cast<unsigned>((umd.HighPart >> 16) & 0xFFFF),
                    static_cast<unsigned>(umd.HighPart & 0xFFFF),
                    static_cast<unsigned>((umd.LowPart >> 16) & 0xFFFF),
                    static_cast<unsigned>(umd.LowPart & 0xFFFF)).c_str());
            }
            out.push_back(entry);
        }
        return true;
    }

    bool SelectAdapter(const D3D12Api& api, const Options& opts, std::vector<AdapterEntry>& entries,
                       size_t& selectedIndex, std::string& err)
    {
        entries.clear();
        if (!EnumerateAdapters(api, entries, err))
        {
            return false;
        }
        if (entries.empty())
        {
            err = "no DXGI adapters found";
            return false;
        }

        auto matchesFilters = [&](size_t i) -> bool
        {
            const AdapterEntry& e = entries[i];
            if (opts.haveVendor && e.desc.VendorId != opts.vendor) return false;
            if (opts.haveDevice && e.desc.DeviceId != opts.device) return false;
            return true;
        };

        if (opts.haveAdapterSpec && !EqualsNoCase(opts.adapterSpec, L"auto"))
        {
            // Numeric index?
            wchar_t* end = nullptr;
            const unsigned long idx = wcstoul(opts.adapterSpec.c_str(), &end, 0);
            if (end != opts.adapterSpec.c_str() && *end == L'\0')
            {
                if (idx >= entries.size())
                {
                    err = FormatString("adapter index %lu out of range (%zu adapters)", idx, entries.size());
                    return false;
                }
                if (!entries[idx].d3d12Supported)
                {
                    err = FormatString("adapter index %lu does not support D3D12", idx);
                    return false;
                }
                selectedIndex = idx;
                return true;
            }
            for (size_t i = 0; i < entries.size(); ++i)
            {
                if (matchesFilters(i) &&
                    ContainsNoCase(std::wstring(entries[i].desc.Description), opts.adapterSpec))
                {
                    if (!entries[i].d3d12Supported)
                    {
                        err = "matched adapter does not support D3D12: " + WideToUtf8(entries[i].desc.Description);
                        return false;
                    }
                    selectedIndex = i;
                    return true;
                }
            }
            err = "no adapter matched substring '" + WideToUtf8(opts.adapterSpec.c_str()) + "'";
            return false;
        }

        // auto: skip software, keep D3D12 >= 11_0, pick lowest reported max level.
        bool found = false;
        for (size_t i = 0; i < entries.size(); ++i)
        {
            const AdapterEntry& e = entries[i];
            if (e.isSoftware || !e.d3d12Supported || !matchesFilters(i))
            {
                continue;
            }
            if (!found || e.maxLevel < entries[selectedIndex].maxLevel)
            {
                selectedIndex = i;
                found = true;
            }
        }
        if (!found)
        {
            err = "no hardware adapter supporting D3D12 >= 11_0 matched";
            return false;
        }
        return true;
    }

    std::string OsVersionString()
    {
        typedef LONG(WINAPI* PFN_RtlGetVersion)(PRTL_OSVERSIONINFOW);
        HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
        if (ntdll != nullptr)
        {
            auto fn = reinterpret_cast<PFN_RtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"));
            if (fn != nullptr)
            {
                RTL_OSVERSIONINFOW info = {};
                info.dwOSVersionInfoSize = sizeof(info);
                if (fn(&info) == 0)
                {
                    return FormatString("%lu.%lu.%lu",
                        info.dwMajorVersion, info.dwMinorVersion, info.dwBuildNumber);
                }
            }
        }
        return "unknown";
    }

    // ------------------------------------------------------------------
    // Durable result / ledger writer
    // ------------------------------------------------------------------

    bool WriteFileBytesFlushed(const std::wstring& path, const std::string& content, bool append)
    {
        const HANDLE file = CreateFileW(path.c_str(),
            append ? FILE_APPEND_DATA : GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
            append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            return false;
        }
        bool ok = true;
        if (append)
        {
            SetFilePointer(file, 0, nullptr, FILE_END);
        }
        if (!content.empty())
        {
            DWORD written = 0;
            ok = WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) != 0 &&
                 written == content.size();
        }
        FlushFileBuffers(file);
        CloseHandle(file);
        return ok;
    }

    void AppendProgress(const std::wstring& resultsDir, const std::string& line)
    {
        EnsureDirectory(resultsDir);
        WriteFileBytesFlushed(resultsDir + L"\\in_progress.txt", line + "\r\n", true);
    }

    struct ResultLog
    {
        std::wstring resultsDir;
        std::wstring key;
        std::vector<std::string> lines;
        std::string classification = "HARNESS_ERROR";
        std::string verdict = "HARNESS_ERROR";
        std::string detail;

        void kv(const std::string& k, const std::string& v)
        {
            lines.push_back(SanitizeLine(k) + "=" + SanitizeLine(v));
        }
        void kv(const std::string& k, long long v)
        {
            kv(k, FormatString("%lld", v));
        }
        void kv(const std::string& k, unsigned long long v)
        {
            kv(k, FormatString("%llu", v));
        }
        void kvHex(const std::string& k, unsigned long long v)
        {
            kv(k, HexU64(v));
        }
        void kvHr(const std::string& k, HRESULT hr)
        {
            kv(k, HexHr(hr));
        }
        void kvBool(const std::string& k, bool v)
        {
            kv(k, v ? "1" : "0");
        }
        void kv(const std::string& k, const std::wstring& v)
        {
            kv(k, WideToUtf8(v.c_str()));
        }
        void harness(const std::string& msg)
        {
            classification = "HARNESS_ERROR";
            verdict = "HARNESS_ERROR";
            detail = msg;
        }
        void set(const std::string& c, const std::string& v, const std::string& d)
        {
            classification = c;
            verdict = v;
            detail = d;
        }
    };

    int FinishCase(ResultLog& log)
    {
        const std::string keyUtf8 = SanitizeKey(log.key);
        const std::wstring casesDir = log.resultsDir + L"\\cases";
        EnsureDirectory(log.resultsDir);
        EnsureDirectory(casesDir);

        std::string body;
        body.reserve(4096);
        for (const std::string& line : log.lines)
        {
            body += line;
            body += "\r\n";
        }
        body += "classification=" + SanitizeLine(log.classification) + "\r\n";
        body += "verdict=" + SanitizeLine(log.verdict) + "\r\n";
        body += "detail=" + SanitizeLine(log.detail) + "\r\n";

        const std::wstring casePath = casesDir + L"\\" + Utf8ToWide(keyUtf8) + L".txt";
        WriteFileBytesFlushed(casePath, body, false);

        const std::string ledgerLine = "RESULT|" + keyUtf8 + "|" + SanitizeLine(log.verdict) + "|" +
            SanitizeLine(log.classification) + "|" + SanitizeLine(log.detail);
        WriteFileBytesFlushed(log.resultsDir + L"\\ledger.txt", ledgerLine + "\r\n", true);
        AppendProgress(log.resultsDir, "DONE " + keyUtf8);

        printf("[caps_probe] key=%s verdict=%s classification=%s detail=%s\n",
            keyUtf8.c_str(), log.verdict.c_str(), log.classification.c_str(), SanitizeLine(log.detail).c_str());
        fflush(stdout);

        if (log.verdict == "HARNESS_ERROR")
        {
            return 1;
        }
        if (log.verdict == "SKIP")
        {
            return 2;
        }
        return 0;
    }

    // ------------------------------------------------------------------
    // Capabilities
    // ------------------------------------------------------------------

    struct Caps
    {
        D3D_FEATURE_LEVEL maxFeatureLevel = static_cast<D3D_FEATURE_LEVEL>(0);
        D3D_SHADER_MODEL highestShaderModel = static_cast<D3D_SHADER_MODEL>(0);
        D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS2 options2 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 options3 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS4 options4 = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
        HRESULT hrOptions = E_FAIL;
        HRESULT hrOptions1 = E_FAIL;
        HRESULT hrOptions2 = E_FAIL;
        HRESULT hrOptions3 = E_FAIL;
        HRESULT hrOptions4 = E_FAIL;
        HRESULT hrOptions5 = E_FAIL;
    };

    std::string ShaderModelString(D3D_SHADER_MODEL model)
    {
        const unsigned v = static_cast<unsigned>(model);
        return FormatString("%u.%u", (v >> 4) & 0xF, v & 0xF);
    }

    bool QueryCaps(ID3D12Device* device, Caps& caps, std::string& err)
    {
        const D3D_FEATURE_LEVEL requested[] =
        {
            D3D_FEATURE_LEVEL_12_2,
            D3D_FEATURE_LEVEL_12_1,
            D3D_FEATURE_LEVEL_12_0,
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };
        D3D12_FEATURE_DATA_FEATURE_LEVELS levels = {};
        levels.NumFeatureLevels = _countof(requested);
        levels.pFeatureLevelsRequested = requested;
        HRESULT hr = device->CheckFeatureSupport(D3D12_FEATURE_FEATURE_LEVELS, &levels, sizeof(levels));
        if (FAILED(hr))
        {
            err = "CheckFeatureSupport(FEATURE_LEVELS) failed: " + HexHr(hr);
            return false;
        }
        caps.maxFeatureLevel = levels.MaxSupportedFeatureLevel;

        caps.highestShaderModel = static_cast<D3D_SHADER_MODEL>(0);
        for (unsigned candidate = 0x69; candidate >= 0x50; --candidate)
        {
            D3D12_FEATURE_DATA_SHADER_MODEL sm = {};
            sm.HighestShaderModel = static_cast<D3D_SHADER_MODEL>(candidate);
            hr = device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm));
            if (SUCCEEDED(hr))
            {
                caps.highestShaderModel = sm.HighestShaderModel;
                break;
            }
        }
        if (static_cast<unsigned>(caps.highestShaderModel) == 0)
        {
            err = "could not determine highest shader model";
            return false;
        }

        caps.options = {};
        caps.hrOptions = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &caps.options, sizeof(caps.options));
        caps.options1 = {};
        caps.hrOptions1 = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &caps.options1, sizeof(caps.options1));
        caps.options2 = {};
        caps.hrOptions2 = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &caps.options2, sizeof(caps.options2));
        caps.options3 = {};
        caps.hrOptions3 = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &caps.options3, sizeof(caps.options3));
        caps.options4 = {};
        caps.hrOptions4 = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4, &caps.options4, sizeof(caps.options4));
        caps.options5 = {};
        caps.hrOptions5 = device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &caps.options5, sizeof(caps.options5));
        if (FAILED(caps.hrOptions))
        {
            err = "CheckFeatureSupport(D3D12_OPTIONS) failed: " + HexHr(caps.hrOptions);
            return false;
        }
        return true;
    }

    std::vector<std::pair<std::string, std::string>> BuildCapsFields(
        const Caps& caps, const AdapterEntry& adapter, size_t adapterIndex, const D3D12Api& api, const Options& opts)
    {
        std::vector<std::pair<std::string, std::string>> f;
        auto add = [&](const std::string& k, const std::string& v)
        {
            f.emplace_back(k, SanitizeLine(v));
        };
        auto addBool = [&](const std::string& k, bool v)
        {
            f.emplace_back(k, v ? "1" : "0");
        };
        add("os_version", OsVersionString());
        add("d3d12_mode", opts.useProxy ? "proxy" : "system");
        add("d3d12_module", WideToUtf8(api.modulePath.c_str()));
        addBool("debug_requested", opts.debug);
        addBool("gpu_validation_requested", opts.gpuValidation);
        add("adapter_index", FormatString("%zu", adapterIndex));
        add("adapter_description", WideToUtf8(adapter.desc.Description));
        add("adapter_vendor_id", FormatString("0x%04X", adapter.desc.VendorId));
        add("adapter_device_id", FormatString("0x%04X", adapter.desc.DeviceId));
        add("adapter_subsys_id", FormatString("0x%08X", adapter.desc.SubSysId));
        add("adapter_revision", FormatString("%u", adapter.desc.Revision));
        add("adapter_dedicated_video_memory_mb", FormatString("%llu",
            static_cast<unsigned long long>(adapter.desc.DedicatedVideoMemory / (1024ull * 1024ull))));
        add("adapter_luid", FormatString("0x%08lX%08lX",
            static_cast<unsigned long>(adapter.desc.AdapterLuid.HighPart),
            static_cast<unsigned long>(adapter.desc.AdapterLuid.LowPart)));
        add("adapter_umd_version", WideToUtf8(adapter.umdVersion.c_str()));
        add("adapter_probed_max_feature_level", WideToUtf8(FeatureLevelToName(adapter.maxLevel).c_str()));

        add("max_feature_level", WideToUtf8(FeatureLevelToName(caps.maxFeatureLevel).c_str()));
        add("highest_shader_model", ShaderModelString(caps.highestShaderModel));
        add("highest_shader_model_hex", FormatString("0x%X", static_cast<unsigned>(caps.highestShaderModel)));

        add("hr_options", HexHr(caps.hrOptions));
        add("hr_options1", HexHr(caps.hrOptions1));
        add("hr_options2", HexHr(caps.hrOptions2));
        add("hr_options3", HexHr(caps.hrOptions3));
        add("hr_options4", HexHr(caps.hrOptions4));
        add("hr_options5", HexHr(caps.hrOptions5));

        addBool("double_precision_float_shader_ops", caps.options.DoublePrecisionFloatShaderOps != FALSE);
        addBool("output_merger_logic_op", caps.options.OutputMergerLogicOp != FALSE);
        add("min_precision_support_hex", FormatString("0x%X", static_cast<unsigned>(caps.options.MinPrecisionSupport)));
        add("min_precision_support", FormatString("%u", static_cast<unsigned>(caps.options.MinPrecisionSupport)));
        add("tiled_resources_tier", FormatString("%u", static_cast<unsigned>(caps.options.TiledResourcesTier)));
        add("resource_binding_tier", FormatString("%u", static_cast<unsigned>(caps.options.ResourceBindingTier)));
        addBool("ps_specified_stencil_ref_supported", caps.options.PSSpecifiedStencilRefSupported != FALSE);
        addBool("typed_uav_load_additional_formats", caps.options.TypedUAVLoadAdditionalFormats != FALSE);
        addBool("rovs_supported", caps.options.ROVsSupported != FALSE);
        add("conservative_rasterization_tier", FormatString("%u", static_cast<unsigned>(caps.options.ConservativeRasterizationTier)));
        add("max_gpu_va_bits_per_resource", FormatString("%u", caps.options.MaxGPUVirtualAddressBitsPerResource));
        addBool("standard_swizzle_64kb_supported", caps.options.StandardSwizzle64KBSupported != FALSE);
        add("cross_node_sharing_tier", FormatString("%u", static_cast<unsigned>(caps.options.CrossNodeSharingTier)));
        addBool("cross_adapter_row_major_texture_supported", caps.options.CrossAdapterRowMajorTextureSupported != FALSE);
        addBool("vp_rt_array_index_without_gs_supported",
            caps.options.VPAndRTArrayIndexFromAnyShaderFeedingRasterizerSupportedWithoutGSEmulation != FALSE);
        add("resource_heap_tier", FormatString("%u", static_cast<unsigned>(caps.options.ResourceHeapTier)));

        addBool("wave_ops", caps.options1.WaveOps != FALSE);
        add("wave_lane_count_min", FormatString("%u", caps.options1.WaveLaneCountMin));
        add("wave_lane_count_max", FormatString("%u", caps.options1.WaveLaneCountMax));
        add("wave_total_lane_count", FormatString("%u", caps.options1.TotalLaneCount));
        addBool("expanded_compute_resource_states", caps.options1.ExpandedComputeResourceStates != FALSE);
        addBool("int64_shader_ops", caps.options1.Int64ShaderOps != FALSE);

        addBool("depth_bounds_test_supported", caps.options2.DepthBoundsTestSupported != FALSE);
        add("programmable_sample_positions_tier", FormatString("%u", static_cast<unsigned>(caps.options2.ProgrammableSamplePositionsTier)));

        addBool("copy_queue_timestamp_queries_supported", caps.options3.CopyQueueTimestampQueriesSupported != FALSE);
        addBool("casting_fully_typed_format_supported", caps.options3.CastingFullyTypedFormatSupported != FALSE);
        add("write_buffer_immediate_support_flags_hex", FormatString("0x%X",
            static_cast<unsigned>(caps.options3.WriteBufferImmediateSupportFlags)));
        add("view_instancing_tier", FormatString("%u", static_cast<unsigned>(caps.options3.ViewInstancingTier)));
        addBool("barycentrics_supported", caps.options3.BarycentricsSupported != FALSE);

        addBool("msaa64kb_aligned_texture_supported", caps.options4.MSAA64KBAlignedTextureSupported != FALSE);
        add("shared_resource_compatibility_tier", FormatString("%u", static_cast<unsigned>(caps.options4.SharedResourceCompatibilityTier)));
        addBool("native_16bit_shader_ops_supported", caps.options4.Native16BitShaderOpsSupported != FALSE);

        addBool("srv_only_tiled_resource_tier3", caps.options5.SRVOnlyTiledResourceTier3 != FALSE);
        add("render_passes_tier", FormatString("%u", static_cast<unsigned>(caps.options5.RenderPassesTier)));
        add("raytracing_tier", FormatString("%u", static_cast<unsigned>(caps.options5.RaytracingTier)));
        return f;
    }

    // ------------------------------------------------------------------
    // Format table, value encoder/decoder helpers
    // ------------------------------------------------------------------

    enum class FmtFamily { Float, Unorm, Snorm, Uint, Sint };
    enum class PackKind { F32, F16, R11G11B10, Bits };

    struct FormatInfo
    {
        DXGI_FORMAT format;
        const char* name;
        FmtFamily family;
        PackKind pack;
        UINT components;
        UINT bytes;
        UINT bits[4];
        UINT shifts[4];
        int group; // 0 = baseline, 1 = supported-as-a-set, 2 = optional/individual
    };

    FormatInfo MakeF32(const char* name, DXGI_FORMAT fmt, UINT comps, int group)
    {
        FormatInfo fi = {};
        fi.format = fmt; fi.name = name; fi.family = FmtFamily::Float; fi.pack = PackKind::F32;
        fi.components = comps; fi.bytes = 4 * comps; fi.group = group;
        return fi;
    }
    FormatInfo MakeF16(const char* name, DXGI_FORMAT fmt, UINT comps, int group)
    {
        FormatInfo fi = {};
        fi.format = fmt; fi.name = name; fi.family = FmtFamily::Float; fi.pack = PackKind::F16;
        fi.components = comps; fi.bytes = 2 * comps; fi.group = group;
        return fi;
    }
    FormatInfo MakeR11(const char* name, DXGI_FORMAT fmt, int group)
    {
        FormatInfo fi = {};
        fi.format = fmt; fi.name = name; fi.family = FmtFamily::Float; fi.pack = PackKind::R11G11B10;
        fi.components = 3; fi.bytes = 4; fi.group = group;
        return fi;
    }
    FormatInfo MakeBits(const char* name, DXGI_FORMAT fmt, FmtFamily fam, UINT comps, UINT bytes,
                        UINT b0, UINT s0, UINT b1, UINT s1, UINT b2, UINT s2, UINT b3, UINT s3, int group)
    {
        FormatInfo fi = {};
        fi.format = fmt; fi.name = name; fi.family = fam; fi.pack = PackKind::Bits;
        fi.components = comps; fi.bytes = bytes; fi.group = group;
        fi.bits[0] = b0; fi.shifts[0] = s0;
        fi.bits[1] = b1; fi.shifts[1] = s1;
        fi.bits[2] = b2; fi.shifts[2] = s2;
        fi.bits[3] = b3; fi.shifts[3] = s3;
        return fi;
    }

    std::vector<FormatInfo> BuildFormatTable()
    {
        std::vector<FormatInfo> t;
        const FmtFamily F = FmtFamily::Float, U = FmtFamily::Unorm, SN = FmtFamily::Snorm,
                         UI = FmtFamily::Uint, SI = FmtFamily::Sint;

        // Baseline (always supported).
        t.push_back(MakeBits("R32_FLOAT", DXGI_FORMAT_R32_FLOAT, F, 1, 4, 32, 0, 0, 0, 0, 0, 0, 0, 0));
        t.push_back(MakeBits("R32_UINT", DXGI_FORMAT_R32_UINT, UI, 1, 4, 32, 0, 0, 0, 0, 0, 0, 0, 0));
        t.push_back(MakeBits("R32_SINT", DXGI_FORMAT_R32_SINT, SI, 1, 4, 32, 0, 0, 0, 0, 0, 0, 0, 0));

        // Supported as a set (15 formats).
        t.push_back(MakeF32("R32G32B32A32_FLOAT", DXGI_FORMAT_R32G32B32A32_FLOAT, 4, 1));
        t.push_back(MakeBits("R32G32B32A32_UINT", DXGI_FORMAT_R32G32B32A32_UINT, UI, 4, 16, 32, 0, 32, 32, 32, 64, 32, 96, 1));
        t.push_back(MakeBits("R32G32B32A32_SINT", DXGI_FORMAT_R32G32B32A32_SINT, SI, 4, 16, 32, 0, 32, 32, 32, 64, 32, 96, 1));
        t.push_back(MakeF16("R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT, 4, 1));
        t.push_back(MakeBits("R16G16B16A16_UINT", DXGI_FORMAT_R16G16B16A16_UINT, UI, 4, 8, 16, 0, 16, 16, 16, 32, 16, 48, 1));
        t.push_back(MakeBits("R16G16B16A16_SINT", DXGI_FORMAT_R16G16B16A16_SINT, SI, 4, 8, 16, 0, 16, 16, 16, 32, 16, 48, 1));
        t.push_back(MakeBits("R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM, U, 4, 4, 8, 0, 8, 8, 8, 16, 8, 24, 1));
        t.push_back(MakeBits("R8G8B8A8_UINT", DXGI_FORMAT_R8G8B8A8_UINT, UI, 4, 4, 8, 0, 8, 8, 8, 16, 8, 24, 1));
        t.push_back(MakeBits("R8G8B8A8_SINT", DXGI_FORMAT_R8G8B8A8_SINT, SI, 4, 4, 8, 0, 8, 8, 8, 16, 8, 24, 1));
        t.push_back(MakeF16("R16_FLOAT", DXGI_FORMAT_R16_FLOAT, 1, 1));
        t.push_back(MakeBits("R16_UINT", DXGI_FORMAT_R16_UINT, UI, 1, 2, 16, 0, 0, 0, 0, 0, 0, 0, 1));
        t.push_back(MakeBits("R16_SINT", DXGI_FORMAT_R16_SINT, SI, 1, 2, 16, 0, 0, 0, 0, 0, 0, 0, 1));
        t.push_back(MakeBits("R8_UNORM", DXGI_FORMAT_R8_UNORM, U, 1, 1, 8, 0, 0, 0, 0, 0, 0, 0, 1));
        t.push_back(MakeBits("R8_UINT", DXGI_FORMAT_R8_UINT, UI, 1, 1, 8, 0, 0, 0, 0, 0, 0, 0, 1));
        t.push_back(MakeBits("R8_SINT", DXGI_FORMAT_R8_SINT, SI, 1, 1, 8, 0, 0, 0, 0, 0, 0, 0, 1));

        // Optionally and individually supported formats.
        t.push_back(MakeBits("R16G16B16A16_UNORM", DXGI_FORMAT_R16G16B16A16_UNORM, U, 4, 8, 16, 0, 16, 16, 16, 32, 16, 48, 2));
        t.push_back(MakeBits("R16G16B16A16_SNORM", DXGI_FORMAT_R16G16B16A16_SNORM, SN, 4, 8, 16, 0, 16, 16, 16, 32, 16, 48, 2));
        t.push_back(MakeF32("R32G32_FLOAT", DXGI_FORMAT_R32G32_FLOAT, 2, 2));
        t.push_back(MakeBits("R32G32_UINT", DXGI_FORMAT_R32G32_UINT, UI, 2, 8, 32, 0, 32, 32, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R32G32_SINT", DXGI_FORMAT_R32G32_SINT, SI, 2, 8, 32, 0, 32, 32, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R10G10B10A2_UNORM", DXGI_FORMAT_R10G10B10A2_UNORM, U, 4, 4, 10, 0, 10, 10, 10, 20, 2, 30, 2));
        t.push_back(MakeBits("R10G10B10A2_UINT", DXGI_FORMAT_R10G10B10A2_UINT, UI, 4, 4, 10, 0, 10, 10, 10, 20, 2, 30, 2));
        t.push_back(MakeR11("R11G11B10_FLOAT", DXGI_FORMAT_R11G11B10_FLOAT, 2));
        t.push_back(MakeBits("R8G8B8A8_SNORM", DXGI_FORMAT_R8G8B8A8_SNORM, SN, 4, 4, 8, 0, 8, 8, 8, 16, 8, 24, 2));
        t.push_back(MakeF16("R16G16_FLOAT", DXGI_FORMAT_R16G16_FLOAT, 2, 2));
        t.push_back(MakeBits("R16G16_UNORM", DXGI_FORMAT_R16G16_UNORM, U, 2, 4, 16, 0, 16, 16, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R16G16_UINT", DXGI_FORMAT_R16G16_UINT, UI, 2, 4, 16, 0, 16, 16, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R16G16_SNORM", DXGI_FORMAT_R16G16_SNORM, SN, 2, 4, 16, 0, 16, 16, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R16G16_SINT", DXGI_FORMAT_R16G16_SINT, SI, 2, 4, 16, 0, 16, 16, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R8G8_UNORM", DXGI_FORMAT_R8G8_UNORM, U, 2, 2, 8, 0, 8, 8, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R8G8_UINT", DXGI_FORMAT_R8G8_UINT, UI, 2, 2, 8, 0, 8, 8, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R8G8_SNORM", DXGI_FORMAT_R8G8_SNORM, SN, 2, 2, 8, 0, 8, 8, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R8G8_SINT", DXGI_FORMAT_R8G8_SINT, SI, 2, 2, 8, 0, 8, 8, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R16_UNORM", DXGI_FORMAT_R16_UNORM, U, 1, 2, 16, 0, 0, 0, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R16_SNORM", DXGI_FORMAT_R16_SNORM, SN, 1, 2, 16, 0, 0, 0, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("R8_SNORM", DXGI_FORMAT_R8_SNORM, SN, 1, 1, 8, 0, 0, 0, 0, 0, 0, 0, 2));
        t.push_back(MakeBits("A8_UNORM", DXGI_FORMAT_A8_UNORM, U, 1, 1, 8, 0, 0, 0, 0, 0, 0, 0, 2));
        // Packed BGR formats put R in the low bits, G next, B next, A highest;
        // shader components are still R,G,B[,A].
        t.push_back(MakeBits("B5G6R5_UNORM", DXGI_FORMAT_B5G6R5_UNORM, U, 3, 2, 5, 0, 6, 5, 5, 11, 0, 0, 2));
        t.push_back(MakeBits("B5G5R5A1_UNORM", DXGI_FORMAT_B5G5R5A1_UNORM, U, 4, 2, 5, 0, 5, 5, 5, 10, 1, 15, 2));
        t.push_back(MakeBits("B4G4R4A4_UNORM", DXGI_FORMAT_B4G4R4A4_UNORM, U, 4, 2, 4, 0, 4, 4, 4, 8, 4, 12, 2));
        return t;
    }

    const std::vector<FormatInfo>& FormatTable()
    {
        static const std::vector<FormatInfo> table = BuildFormatTable();
        return table;
    }

    const FormatInfo* FindFormat(const std::wstring& name)
    {
        std::string n = WideToUtf8(name.c_str());
        for (const FormatInfo& fi : FormatTable())
        {
            if (_stricmp(fi.name, n.c_str()) == 0)
            {
                return &fi;
            }
        }
        return nullptr;
    }

    float MakeFloatValue(UINT i, UINT c)
    {
        return 0.25f * static_cast<float>((i + c) % 5u);
    }

    UINT16 FloatToHalf(float f)
    {
        UINT32 bits = 0;
        memcpy(&bits, &f, 4);
        const UINT32 sign = (bits >> 16) & 0x8000u;
        if ((bits & 0x7FFFFFFFu) == 0)
        {
            return static_cast<UINT16>(sign);
        }
        int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
        UINT32 mant = bits & 0x7FFFFFu;
        if (exp <= 0)
        {
            if (exp < -10)
            {
                return static_cast<UINT16>(sign);
            }
            mant |= 0x800000u;
            const UINT32 m = mant >> (14 - exp);
            return static_cast<UINT16>(sign | m);
        }
        if (exp >= 31)
        {
            return static_cast<UINT16>(sign | 0x7C00u);
        }
        UINT32 m = mant >> 13;
        const UINT32 rem = mant & 0x1FFFu;
        if (rem > 0x1000u || (rem == 0x1000u && (m & 1u)))
        {
            ++m;
            if (m == 0x400u)
            {
                m = 0;
                ++exp;
            }
        }
        return static_cast<UINT16>(sign | (static_cast<UINT32>(exp) << 10) | m);
    }

    UINT32 PackUnsignedFloat(float f, int mantBits)
    {
        if (f == 0.0f)
        {
            return 0;
        }
        UINT32 bits = 0;
        memcpy(&bits, &f, 4);
        const int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
        const UINT32 mant = bits & 0x7FFFFFu;
        return (static_cast<UINT32>(exp) << mantBits) | (mant >> (23 - mantBits));
    }

    UINT64 BitMask(UINT bits)
    {
        return bits >= 64 ? ~0ull : ((1ull << bits) - 1ull);
    }

    void EncodeElem(const FormatInfo& fi, UINT i, BYTE* out)
    {
        memset(out, 0, fi.bytes);
        float fv[4] = {};
        UINT32 uv[4] = {};
        INT32 sv[4] = {};
        for (UINT c = 0; c < fi.components && c < 4; ++c)
        {
            fv[c] = MakeFloatValue(i, c);
            uv[c] = i * 3u + c * 7u + 1u;
            sv[c] = static_cast<INT32>(i) * 3 - 20 + static_cast<INT32>(c) * 5;
        }
        switch (fi.pack)
        {
        case PackKind::F32:
            for (UINT c = 0; c < fi.components; ++c)
            {
                memcpy(out + 4 * c, &fv[c], 4);
            }
            break;
        case PackKind::F16:
            for (UINT c = 0; c < fi.components; ++c)
            {
                const UINT16 h = FloatToHalf(fv[c]);
                memcpy(out + 2 * c, &h, 2);
            }
            break;
        case PackKind::R11G11B10:
        {
            const UINT32 p = PackUnsignedFloat(fv[0], 6) |
                (PackUnsignedFloat(fv[1], 6) << 11) |
                (PackUnsignedFloat(fv[2], 5) << 22);
            memcpy(out, &p, 4);
            break;
        }
        case PackKind::Bits:
        {
            // Up to 16 bytes per element; accumulate in two 64-bit words so shifts
            // of 64/96 (4x32-bit UINT/SINT) never hit undefined 64-bit shift counts.
            UINT64 lo = 0;
            UINT64 hi = 0;
            for (UINT c = 0; c < fi.components; ++c)
            {
                const UINT bits = fi.bits[c];
                UINT64 q = 0;
                if (fi.family == FmtFamily::Float)
                {
                    // R32_FLOAT is stored via the packed-bits path as a single 32-bit field.
                    UINT32 fb = 0;
                    memcpy(&fb, &fv[c], 4);
                    q = static_cast<UINT64>(fb) & BitMask(bits);
                }
                else if (fi.family == FmtFamily::Uint)
                {
                    q = static_cast<UINT64>(uv[c]) & BitMask(bits);
                }
                else if (fi.family == FmtFamily::Sint)
                {
                    q = static_cast<UINT64>(static_cast<UINT32>(sv[c])) & BitMask(bits);
                }
                else if (fi.family == FmtFamily::Unorm)
                {
                    const UINT64 maxv = BitMask(bits);
                    q = static_cast<UINT64>(floorf(fv[c] * static_cast<float>(maxv) + 0.5f)) & maxv;
                }
                else // Snorm
                {
                    const UINT64 maxv = BitMask(bits - 1);
                    q = static_cast<UINT64>(floorf(fv[c] * static_cast<float>(maxv) + 0.5f)) & BitMask(bits);
                }
                const UINT shift = fi.shifts[c];
                if (shift < 64)
                {
                    lo |= q << shift;
                }
                else
                {
                    hi |= q << (shift - 64);
                }
            }
            for (UINT b = 0; b < fi.bytes; ++b)
            {
                const UINT64 word = b < 8 ? lo : hi;
                out[b] = static_cast<BYTE>((word >> (8 * (b & 7))) & 0xFF);
            }
            break;
        }
        }
    }

    bool CompareLoadLane(const FormatInfo& fi, UINT i, UINT c, UINT32 actualBits, std::string& why)
    {
        if (fi.family == FmtFamily::Float)
        {
            const float expected = MakeFloatValue(i, c);
            float actual = 0.0f;
            memcpy(&actual, &actualBits, 4);
            if (isnan(actual) || actual != expected)
            {
                why = FormatString("elem %u comp %u: expected %.9g got %.9g", i, c, expected, actual);
                return false;
            }
            return true;
        }
        if (fi.family == FmtFamily::Uint)
        {
            const UINT32 expected = (i * 3u + c * 7u + 1u) & static_cast<UINT32>(BitMask(fi.bits[c]));
            if (actualBits != expected)
            {
                why = FormatString("elem %u comp %u: expected %u got %u", i, c, expected, actualBits);
                return false;
            }
            return true;
        }
        if (fi.family == FmtFamily::Sint)
        {
            const UINT32 mask = static_cast<UINT32>(BitMask(fi.bits[c]));
            UINT32 raw = actualBits & mask;
            const UINT signBit = 1u << (fi.bits[c] - 1);
            if (raw & signBit)
            {
                raw |= ~mask;
            }
            const INT32 actual = static_cast<INT32>(raw);
            const INT32 expected = static_cast<INT32>(i) * 3 - 20 + static_cast<INT32>(c) * 5;
            if (actual != expected)
            {
                why = FormatString("elem %u comp %u: expected %d got %d", i, c, expected, actual);
                return false;
            }
            return true;
        }
        // Unorm / Snorm
        const float expected = MakeFloatValue(i, c);
        float actual = 0.0f;
        memcpy(&actual, &actualBits, 4);
        const UINT bits = fi.bits[c];
        const float maxv = fi.family == FmtFamily::Unorm
            ? static_cast<float>((1u << bits) - 1u)
            : static_cast<float>((1u << (bits - 1)) - 1u);
        const float tolerance = 1.0f / maxv + 1e-6f;
        if (isnan(actual) || fabsf(actual - expected) > tolerance)
        {
            why = FormatString("elem %u comp %u: expected %.9g got %.9g (tol %.9g)", i, c, expected, actual, tolerance);
            return false;
        }
        return true;
    }

    // ------------------------------------------------------------------
    // Shader blobs
    // ------------------------------------------------------------------

    struct ShaderBlob
    {
        const char* name;
        const unsigned char* data;
        size_t size;
    };

    const ShaderBlob kTypedStoreBlobs[] =
    {
        { "f1", g_sh_typed_store_f1, sizeof(g_sh_typed_store_f1) },
        { "f2", g_sh_typed_store_f2, sizeof(g_sh_typed_store_f2) },
        { "f3", g_sh_typed_store_f3, sizeof(g_sh_typed_store_f3) },
        { "f4", g_sh_typed_store_f4, sizeof(g_sh_typed_store_f4) },
        { "u1", g_sh_typed_store_u1, sizeof(g_sh_typed_store_u1) },
        { "u2", g_sh_typed_store_u2, sizeof(g_sh_typed_store_u2) },
        { "u4", g_sh_typed_store_u4, sizeof(g_sh_typed_store_u4) },
        { "i1", g_sh_typed_store_i1, sizeof(g_sh_typed_store_i1) },
        { "i2", g_sh_typed_store_i2, sizeof(g_sh_typed_store_i2) },
        { "i4", g_sh_typed_store_i4, sizeof(g_sh_typed_store_i4) },
    };

    const ShaderBlob kTypedLoadBlobs[] =
    {
        { "f1", g_sh_typed_load_f1, sizeof(g_sh_typed_load_f1) },
        { "f2", g_sh_typed_load_f2, sizeof(g_sh_typed_load_f2) },
        { "f3", g_sh_typed_load_f3, sizeof(g_sh_typed_load_f3) },
        { "f4", g_sh_typed_load_f4, sizeof(g_sh_typed_load_f4) },
        { "u1", g_sh_typed_load_u1, sizeof(g_sh_typed_load_u1) },
        { "u2", g_sh_typed_load_u2, sizeof(g_sh_typed_load_u2) },
        { "u4", g_sh_typed_load_u4, sizeof(g_sh_typed_load_u4) },
        { "i1", g_sh_typed_load_i1, sizeof(g_sh_typed_load_i1) },
        { "i2", g_sh_typed_load_i2, sizeof(g_sh_typed_load_i2) },
        { "i4", g_sh_typed_load_i4, sizeof(g_sh_typed_load_i4) },
    };

    const ShaderBlob kHoistBlobs[] =
    {
        { "hoist_f2", g_sh_hoist_f2, sizeof(g_sh_hoist_f2) },
        { "hoist_f4", g_sh_hoist_f4, sizeof(g_sh_hoist_f4) },
        { "hoist_u2", g_sh_hoist_u2, sizeof(g_sh_hoist_u2) },
        { "hoist_u4", g_sh_hoist_u4, sizeof(g_sh_hoist_u4) },
        { "hoist_i2", g_sh_hoist_i2, sizeof(g_sh_hoist_i2) },
        { "hoist_i4", g_sh_hoist_i4, sizeof(g_sh_hoist_i4) },
    };

    const ShaderBlob* FindHoistBlob(char fam, UINT components)
    {
        char name[16] = {};
        _snprintf_s(name, _countof(name), _TRUNCATE, "hoist_%c%u", fam, components);
        for (const ShaderBlob& b : kHoistBlobs)
        {
            if (strcmp(b.name, name) == 0)
            {
                return &b;
            }
        }
        return nullptr;
    }

    // FL 12_0 mandatory sub-32-bit formats: lowered to raw R32_UINT loads plus
    // shader-side unpack/decode. Names match the g_sh_hoist_fl12_* blobs.
    const ShaderBlob kHoistFl12Blobs[] =
    {
        { "fl12_r16g16b16a16_f", g_sh_hoist_fl12_r16g16b16a16_f, sizeof(g_sh_hoist_fl12_r16g16b16a16_f) },
        { "fl12_r16g16b16a16_u", g_sh_hoist_fl12_r16g16b16a16_u, sizeof(g_sh_hoist_fl12_r16g16b16a16_u) },
        { "fl12_r16g16b16a16_i", g_sh_hoist_fl12_r16g16b16a16_i, sizeof(g_sh_hoist_fl12_r16g16b16a16_i) },
        { "fl12_r8g8b8a8_unorm", g_sh_hoist_fl12_r8g8b8a8_unorm, sizeof(g_sh_hoist_fl12_r8g8b8a8_unorm) },
        { "fl12_r8g8b8a8_u", g_sh_hoist_fl12_r8g8b8a8_u, sizeof(g_sh_hoist_fl12_r8g8b8a8_u) },
        { "fl12_r8g8b8a8_i", g_sh_hoist_fl12_r8g8b8a8_i, sizeof(g_sh_hoist_fl12_r8g8b8a8_i) },
        { "fl12_r16_f", g_sh_hoist_fl12_r16_f, sizeof(g_sh_hoist_fl12_r16_f) },
        { "fl12_r16_u", g_sh_hoist_fl12_r16_u, sizeof(g_sh_hoist_fl12_r16_u) },
        { "fl12_r16_i", g_sh_hoist_fl12_r16_i, sizeof(g_sh_hoist_fl12_r16_i) },
        { "fl12_r8_unorm", g_sh_hoist_fl12_r8_unorm, sizeof(g_sh_hoist_fl12_r8_unorm) },
        { "fl12_r8_u", g_sh_hoist_fl12_r8_u, sizeof(g_sh_hoist_fl12_r8_u) },
        { "fl12_r8_i", g_sh_hoist_fl12_r8_i, sizeof(g_sh_hoist_fl12_r8_i) },
    };

    const ShaderBlob* FindHoistFl12Blob(DXGI_FORMAT format)
    {
        const ShaderBlob* match = nullptr;
        switch (format)
        {
        case DXGI_FORMAT_R16G16B16A16_FLOAT: match = &kHoistFl12Blobs[0]; break;
        case DXGI_FORMAT_R16G16B16A16_UINT: match = &kHoistFl12Blobs[1]; break;
        case DXGI_FORMAT_R16G16B16A16_SINT: match = &kHoistFl12Blobs[2]; break;
        case DXGI_FORMAT_R8G8B8A8_UNORM: match = &kHoistFl12Blobs[3]; break;
        case DXGI_FORMAT_R8G8B8A8_UINT: match = &kHoistFl12Blobs[4]; break;
        case DXGI_FORMAT_R8G8B8A8_SINT: match = &kHoistFl12Blobs[5]; break;
        case DXGI_FORMAT_R16_FLOAT: match = &kHoistFl12Blobs[6]; break;
        case DXGI_FORMAT_R16_UINT: match = &kHoistFl12Blobs[7]; break;
        case DXGI_FORMAT_R16_SINT: match = &kHoistFl12Blobs[8]; break;
        case DXGI_FORMAT_R8_UNORM: match = &kHoistFl12Blobs[9]; break;
        case DXGI_FORMAT_R8_UINT: match = &kHoistFl12Blobs[10]; break;
        case DXGI_FORMAT_R8_SINT: match = &kHoistFl12Blobs[11]; break;
        default: return nullptr;
        }
        return match;
    }

    const ShaderBlob* SelectTypedBlob(const ShaderBlob* blobs, size_t count, const FormatInfo& fi)
    {
        char fam = 'f';
        switch (fi.family)
        {
        case FmtFamily::Float: case FmtFamily::Unorm: case FmtFamily::Snorm: fam = 'f'; break;
        case FmtFamily::Uint: fam = 'u'; break;
        case FmtFamily::Sint: fam = 'i'; break;
        }
        char name[8] = {};
        _snprintf_s(name, _countof(name), _TRUNCATE, "%c%u", fam, fi.components);
        for (size_t i = 0; i < count; ++i)
        {
            if (strcmp(blobs[i].name, name) == 0)
            {
                return &blobs[i];
            }
        }
        return nullptr;
    }

    const ShaderBlob* FindUavSlotsBlob(UINT slots)
    {
        static const ShaderBlob blobs[] =
        {
            { "8", g_sh_uav_slots_8, sizeof(g_sh_uav_slots_8) },
            { "9", g_sh_uav_slots_9, sizeof(g_sh_uav_slots_9) },
            { "64", g_sh_uav_slots_64, sizeof(g_sh_uav_slots_64) },
            { "65", g_sh_uav_slots_65, sizeof(g_sh_uav_slots_65) },
        };
        for (const ShaderBlob& b : blobs)
        {
            if (static_cast<UINT>(atoi(b.name)) == slots)
            {
                return &b;
            }
        }
        return nullptr;
    }

    // ------------------------------------------------------------------
    // DXBC container helpers (SFI0-strip experiment)
    // ------------------------------------------------------------------

    struct DxbcChunk
    {
        char fourcc[5];
        UINT offset; // offset of the 8-byte chunk header (FourCC + size)
        UINT size;   // payload size, excluding the 8-byte header
    };

    bool ParseDxbcChunks(const BYTE* data, size_t size, std::vector<DxbcChunk>& chunks, std::string& err)
    {
        chunks.clear();
        if (size < 32)
        {
            err = "blob smaller than DXBC header";
            return false;
        }
        if (memcmp(data, "DXBC", 4) != 0)
        {
            err = "missing DXBC magic";
            return false;
        }
        UINT total = 0;
        UINT count = 0;
        memcpy(&total, data + 24, 4);
        memcpy(&count, data + 28, 4);
        if (total < 32 || total > size)
        {
            err = FormatString("DXBC total size %u inconsistent with blob size %zu", total, size);
            return false;
        }
        if (count > 64 || 32u + 4u * count > total)
        {
            err = FormatString("DXBC chunk count %u invalid for total size %u", count, total);
            return false;
        }
        for (UINT i = 0; i < count; ++i)
        {
            UINT off = 0;
            memcpy(&off, data + 32 + 4 * i, 4);
            if (off < 32 + 4 * count || off + 8 > total)
            {
                err = FormatString("DXBC chunk %u offset 0x%X out of range", i, off);
                return false;
            }
            UINT sz = 0;
            memcpy(&sz, data + off + 4, 4);
            if (static_cast<UINT64>(off) + 8 + sz > total)
            {
                err = FormatString("DXBC chunk %u (offset 0x%X) size %u out of range", i, off, sz);
                return false;
            }
            DxbcChunk c = {};
            memcpy(c.fourcc, data + off, 4);
            c.fourcc[4] = '\0';
            c.offset = off;
            c.size = sz;
            chunks.push_back(c);
        }
        return true;
    }

    // Minimal streaming MD5 (RFC 1321) used for the DXBC container checksum.
    struct Md5
    {
        UINT32 state[4];
        UINT64 byteCount;
        BYTE buffer[64];
        UINT buffered;

        static UINT32 RotateLeft(UINT32 x, UINT32 n)
        {
            return (x << n) | (x >> (32 - n));
        }

        void Init()
        {
            state[0] = 0x67452301u;
            state[1] = 0xEFCDAB89u;
            state[2] = 0x98BADCFEu;
            state[3] = 0x10325476u;
            byteCount = 0;
            buffered = 0;
        }

        void Transform(const BYTE block[64])
        {
            static const UINT32 k[64] =
            {
                0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
                0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
                0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
                0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
                0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
                0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
                0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
                0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
                0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
                0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
                0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
                0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
                0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
                0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
                0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
                0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u
            };
            static const UINT32 s[64] =
            {
                7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21
            };
            UINT32 m[16];
            for (int i = 0; i < 16; ++i)
            {
                memcpy(&m[i], block + 4 * i, 4);
            }
            UINT32 a = state[0], b = state[1], c = state[2], d = state[3];
            for (UINT i = 0; i < 64; ++i)
            {
                UINT32 f = 0;
                UINT g = 0;
                if (i < 16)
                {
                    f = (b & c) | (~b & d);
                    g = i;
                }
                else if (i < 32)
                {
                    f = (d & b) | (~d & c);
                    g = (5 * i + 1) & 15;
                }
                else if (i < 48)
                {
                    f = b ^ c ^ d;
                    g = (3 * i + 5) & 15;
                }
                else
                {
                    f = c ^ (b | ~d);
                    g = (7 * i) & 15;
                }
                const UINT32 tmp = d;
                d = c;
                c = b;
                b = b + RotateLeft(a + f + k[i] + m[g], s[i]);
                a = tmp;
            }
            state[0] += a;
            state[1] += b;
            state[2] += c;
            state[3] += d;
        }

        void Update(const void* data, size_t len)
        {
            const BYTE* p = static_cast<const BYTE*>(data);
            byteCount += len;
            if (buffered > 0)
            {
                const size_t take = (64 - buffered) < len ? (64 - buffered) : len;
                memcpy(buffer + buffered, p, take);
                buffered += static_cast<UINT>(take);
                p += take;
                len -= take;
                if (buffered == 64)
                {
                    Transform(buffer);
                    buffered = 0;
                }
            }
            while (len >= 64)
            {
                Transform(p);
                p += 64;
                len -= 64;
            }
            if (len > 0)
            {
                memcpy(buffer, p, len);
                buffered = static_cast<UINT>(len);
            }
        }

        // The DXBC checksum supplies its own quirky padding to a block boundary,
        // so this serializes the chaining state without adding MD5's padding.
        void DigestState(BYTE out[16]) const
        {
            for (int i = 0; i < 4; ++i)
            {
                out[4 * i + 0] = static_cast<BYTE>(state[i] & 0xFF);
                out[4 * i + 1] = static_cast<BYTE>((state[i] >> 8) & 0xFF);
                out[4 * i + 2] = static_cast<BYTE>((state[i] >> 16) & 0xFF);
                out[4 * i + 3] = static_cast<BYTE>((state[i] >> 24) & 0xFF);
            }
        }
    };

    // DXBC container checksum (same quirky MD5 padding as vkd3d_compute_dxbc_checksum):
    // hash bytes [20, size) with num_bits = length*8 and num_bits2 = (num_bits >> 2) | 1.
    void DxbcChecksum(const BYTE* dxbc, size_t size, BYTE out[16])
    {
        const size_t payloadOffset = 20;
        if (size <= payloadOffset)
        {
            memset(out, 0, 16);
            return;
        }
        const size_t length = size - payloadOffset;
        const UINT32 numBits = static_cast<UINT32>(length * 8);
        const UINT32 numBits2 = (numBits >> 2) | 1u;
        const size_t leftover = length % 64;

        Md5 md5;
        md5.Init();
        md5.Update(dxbc + payloadOffset, length - leftover);
        const BYTE* rest = dxbc + payloadOffset + length - leftover;
        if (leftover >= 56)
        {
            md5.Update(rest, leftover);
            BYTE block[64] = {};
            block[0] = 0x80;
            md5.Update(block, 64 - leftover);
            memset(block, 0, sizeof(block));
            memcpy(block, &numBits, 4);
            memcpy(block + 60, &numBits2, 4);
            md5.Update(block, 64);
        }
        else
        {
            md5.Update(&numBits, 4);
            if (leftover > 0)
            {
                md5.Update(rest, leftover);
            }
            const size_t paddingBytes = 64 - leftover - 4;
            BYTE block[64] = {};
            block[0] = 0x80;
            memcpy(block + paddingBytes - 4, &numBits2, 4);
            md5.Update(block, paddingBytes);
        }
        md5.DigestState(out);
    }

    // Rebuilds the DXBC container without one chunk and recomputes the checksum.
    bool AssembleDxbcWithoutChunk(const BYTE* data, size_t size, const std::vector<DxbcChunk>& chunks,
                                  const char* dropFourcc, std::vector<BYTE>& out, std::string& err)
    {
        std::vector<const DxbcChunk*> kept;
        for (const DxbcChunk& c : chunks)
        {
            if (_stricmp(c.fourcc, dropFourcc) != 0)
            {
                kept.push_back(&c);
            }
        }
        if (kept.empty())
        {
            err = "no chunks remain after dropping chunk";
            return false;
        }
        const UINT count = static_cast<UINT>(kept.size());
        const UINT headerSize = 32u + 4u * count;
        UINT total = headerSize;
        std::vector<UINT> offsets;
        offsets.reserve(count);
        for (const DxbcChunk* c : kept)
        {
            offsets.push_back(total);
            total += 8u + ((c->size + 3u) & ~3u);
        }
        out.assign(total, 0);
        memcpy(out.data(), "DXBC", 4);
        memcpy(out.data() + 20, data + 20, 4); // version
        memcpy(out.data() + 24, &total, 4);
        memcpy(out.data() + 28, &count, 4);
        for (UINT i = 0; i < count; ++i)
        {
            memcpy(out.data() + 32 + 4 * i, &offsets[i], 4);
        }
        for (UINT i = 0; i < count; ++i)
        {
            const DxbcChunk* c = kept[i];
            memcpy(out.data() + offsets[i], data + c->offset, 8 + c->size);
        }
        BYTE checksum[16] = {};
        DxbcChecksum(out.data(), out.size(), checksum);
        memcpy(out.data() + 4, checksum, 16);
        return true;
    }

    struct Sfi0Patch
    {
        bool skip = false;
        std::string skipClass;
        std::string skipDetail;
        bool ok = false;
        std::string err;
        std::vector<BYTE> bytes;
        bool sfi0Present = false;
        UINT sfi0Offset = 0;
        UINT sfi0Size = 0;
        UINT flagsOffset = 0;
        UINT32 origFlags = 0;
        UINT32 patchedFlags = 0;
        bool checksumRecomputed = false;
        bool patchedChecksumValid = false;
        bool origChecksumValid = false;
        bool sfi0Dropped = false;
        std::string origChecksum;
        std::string patchedChecksum;
        long long patchByteOffset = -1;
        long long patchByteCount = 0;
    };

    Sfi0Patch PrepareSfi0Blob(const BYTE* data, size_t size, const std::string& mode)
    {
        Sfi0Patch r;
        std::vector<DxbcChunk> chunks;
        std::string err;
        if (!ParseDxbcChunks(data, size, chunks, err))
        {
            r.err = err;
            return r;
        }

        r.origChecksum = HexBytes(data + 4, 16);
        BYTE calcOrig[16] = {};
        DxbcChecksum(data, size, calcOrig);
        r.origChecksumValid = memcmp(calcOrig, data + 4, 16) == 0;

        const DxbcChunk* sfi0 = nullptr;
        for (const DxbcChunk& c : chunks)
        {
            if (strcmp(c.fourcc, "SFI0") == 0)
            {
                sfi0 = &c;
                break;
            }
        }
        if (sfi0 == nullptr)
        {
            r.skip = true;
            r.skipClass = "SKIPPED_SFI0_ABSENT";
            r.skipDetail = "shader blob has no SFI0 chunk";
            return r;
        }
        if (sfi0->size < 8)
        {
            r.err = FormatString("SFI0 chunk payload too small: %u", sfi0->size);
            return r;
        }

        r.sfi0Present = true;
        r.sfi0Offset = sfi0->offset;
        r.sfi0Size = sfi0->size;
        r.flagsOffset = sfi0->offset + 8;
        memcpy(&r.origFlags, data + r.flagsOffset, 4);
        r.patchedFlags = r.origFlags;
        r.bytes.assign(data, data + size);

        const bool bit800Set = (r.origFlags & 0x800u) != 0;
        if ((mode == "strip" || mode == "strip_rehash") && !bit800Set)
        {
            r.skip = true;
            r.skipClass = "SKIPPED_SFI0_BIT_ABSENT";
            r.skipDetail = FormatString("SFI0 flags=%s do not carry 0x800",
                HexU64(r.origFlags).c_str());
            return r;
        }

        if (mode == "baseline")
        {
            // unmodified control
        }
        else if (mode == "bad_hash")
        {
            r.bytes[4] ^= 0xFF;
            r.patchByteOffset = 4;
            r.patchByteCount = 1;
        }
        else if (mode == "strip" || mode == "strip_rehash")
        {
            r.patchedFlags = r.origFlags & ~0x800u;
            memcpy(r.bytes.data() + r.flagsOffset, &r.patchedFlags, 4);
            r.patchByteOffset = r.flagsOffset;
            r.patchByteCount = 4;
            if (mode == "strip_rehash")
            {
                r.checksumRecomputed = true;
            }
        }
        else if (mode == "zero_rehash")
        {
            r.patchedFlags = 0;
            memcpy(r.bytes.data() + r.flagsOffset, &r.patchedFlags, 4);
            r.patchByteOffset = r.flagsOffset;
            r.patchByteCount = 4;
            r.checksumRecomputed = true;
        }
        else if (mode == "drop_rehash")
        {
            std::vector<BYTE> rebuilt;
            if (!AssembleDxbcWithoutChunk(data, size, chunks, "SFI0", rebuilt, err))
            {
                r.err = err;
                return r;
            }
            r.bytes.swap(rebuilt);
            r.patchedFlags = 0;
            r.sfi0Dropped = true;
            r.checksumRecomputed = true;
        }
        else
        {
            r.err = "unknown sfi0 mode: " + mode;
            return r;
        }

        if (r.checksumRecomputed)
        {
            BYTE checksum[16] = {};
            DxbcChecksum(r.bytes.data(), r.bytes.size(), checksum);
            memcpy(r.bytes.data() + 4, checksum, 16);
        }

        BYTE calcPatched[16] = {};
        DxbcChecksum(r.bytes.data(), r.bytes.size(), calcPatched);
        r.patchedChecksumValid = memcmp(calcPatched, r.bytes.data() + 4, 16) == 0;
        r.patchedChecksum = HexBytes(r.bytes.data() + 4, 16);
        r.ok = true;
        return r;
    }

    // ------------------------------------------------------------------
    // R32 hoist-patcher (POC; see tests/caps_probe_hoist_design.md)
    // ------------------------------------------------------------------
    //
    // Stands in for a future DXBC/DXIL lowering pass plus view remap: maps a
    // typed vector buffer format to scalar R32 with NumElements multiplied by
    // the component count, and pairs it with the precompiled scalar-R32 shader
    // that issues one load per component. Scalar R32 inputs are identity.

    bool ReadDxbcSfi0Info(const BYTE* data, size_t size, bool& present, UINT32& flags,
                          bool& checksumValid, std::string& err)
    {
        std::vector<DxbcChunk> chunks;
        if (!ParseDxbcChunks(data, size, chunks, err))
        {
            return false;
        }
        present = false;
        flags = 0;
        for (const DxbcChunk& c : chunks)
        {
            if (strcmp(c.fourcc, "SFI0") == 0)
            {
                present = true;
                if (c.size >= 8)
                {
                    memcpy(&flags, data + c.offset + 8, 4);
                }
                break;
            }
        }
        BYTE calc[16] = {};
        DxbcChecksum(data, size, calc);
        checksumValid = memcmp(calc, data + 4, 16) == 0;
        return true;
    }

    struct HoistPatchInput
    {
        const FormatInfo* format = nullptr;
        const ShaderBlob* originalShader = nullptr;
        D3D12_UNORDERED_ACCESS_VIEW_DESC sourceViewDesc = {};
        UINT logicalElementCount = 0;
    };

    struct HoistPatchResult
    {
        bool ok = false;
        bool patchNeeded = false;
        bool unsupported = false;
        std::string err;
        std::string summary;
        char family = 'f';
        const unsigned char* shaderData = nullptr;
        size_t shaderSize = 0;
        const ShaderBlob* patchedBlob = nullptr;
        D3D12_UNORDERED_ACCESS_VIEW_DESC patchedViewDesc = {};
        DXGI_FORMAT patchedFormat = DXGI_FORMAT_UNKNOWN;
        UINT patchedNumElements = 0;
        UINT64 patchedFirstElement = 0;
        bool originalSfi0Present = false;
        UINT32 originalSfi0Flags = 0;
        bool originalChecksumValid = false;
        bool patchedSfi0Present = false;
        UINT32 patchedSfi0Flags = 0;
        bool patchedChecksumValid = false;
        UINT64 bytesSpanBefore = 0;
        UINT64 bytesSpanAfter = 0;
    };

    bool IsHoistSupportedFormat(const FormatInfo& fi)
    {
        const bool familyOk = fi.family == FmtFamily::Float || fi.family == FmtFamily::Uint ||
                              fi.family == FmtFamily::Sint;
        const bool compsOk = fi.components == 1 || fi.components == 2 || fi.components == 4;
        return familyOk && compsOk && fi.bytes == 4u * fi.components;
    }

    DXGI_FORMAT HoistR32FormatForFamily(FmtFamily family)
    {
        if (family == FmtFamily::Float) return DXGI_FORMAT_R32_FLOAT;
        if (family == FmtFamily::Uint) return DXGI_FORMAT_R32_UINT;
        return DXGI_FORMAT_R32_SINT;
    }

    const char* HoistR32Name(DXGI_FORMAT format)
    {
        switch (format)
        {
        case DXGI_FORMAT_R32_FLOAT: return "R32_FLOAT";
        case DXGI_FORMAT_R32_UINT: return "R32_UINT";
        case DXGI_FORMAT_R32_SINT: return "R32_SINT";
        default: return "?";
        }
    }

    HoistPatchResult HoistPatchR32(const HoistPatchInput& in)
    {
        HoistPatchResult r;
        if (in.format == nullptr || in.originalShader == nullptr)
        {
            r.err = "missing patch input";
            return r;
        }
        const FormatInfo& fi = *in.format;
        if (!IsHoistSupportedFormat(fi))
        {
            r.unsupported = true;
            r.err = std::string("format is not scalar R32 or a 32-bit typed vector format: ") + fi.name;
            return r;
        }
        if (fi.family == FmtFamily::Float) r.family = 'f';
        else if (fi.family == FmtFamily::Uint) r.family = 'u';
        else r.family = 'i';

        std::string err;
        if (!ReadDxbcSfi0Info(in.originalShader->data, in.originalShader->size,
                r.originalSfi0Present, r.originalSfi0Flags, r.originalChecksumValid, err))
        {
            r.err = "original blob: " + err;
            return r;
        }

        const D3D12_UNORDERED_ACCESS_VIEW_DESC& vd = in.sourceViewDesc;
        if (vd.ViewDimension != D3D12_UAV_DIMENSION_BUFFER || vd.Buffer.NumElements == 0 ||
            (in.logicalElementCount != 0 && in.logicalElementCount != vd.Buffer.NumElements))
        {
            r.err = "unsupported source view descriptor for hoist patch";
            return r;
        }

        r.patchedViewDesc = vd;
        r.patchedFormat = vd.Format;
        r.patchedNumElements = vd.Buffer.NumElements;
        r.patchedFirstElement = vd.Buffer.FirstElement;
        r.bytesSpanBefore = static_cast<UINT64>(vd.Buffer.NumElements) * fi.bytes;

        if (fi.components == 1)
        {
            r.patchNeeded = false;
            r.shaderData = in.originalShader->data;
            r.shaderSize = in.originalShader->size;
            r.patchedBlob = in.originalShader;
            r.patchedFormat = fi.format;
            r.patchedSfi0Present = r.originalSfi0Present;
            r.patchedSfi0Flags = r.originalSfi0Flags;
            r.patchedChecksumValid = r.originalChecksumValid;
            r.bytesSpanAfter = r.bytesSpanBefore;
            r.summary = FormatString("identity %s (scalar R32, no patch)", fi.name);
            r.ok = true;
            return r;
        }

        const DXGI_FORMAT newFormat = HoistR32FormatForFamily(fi.family);
        const ShaderBlob* lowered = FindHoistBlob(r.family, fi.components);
        if (lowered == nullptr)
        {
            r.err = FormatString("no lowered hoist blob for %s", fi.name);
            return r;
        }

        bool loweredSfi0Present = false;
        UINT32 loweredSfi0Flags = 0;
        bool loweredChecksumValid = false;
        if (!ReadDxbcSfi0Info(lowered->data, lowered->size, loweredSfi0Present, loweredSfi0Flags,
                loweredChecksumValid, err))
        {
            r.err = "lowered blob: " + err;
            return r;
        }
        if (!loweredChecksumValid)
        {
            r.err = std::string("lowered blob ") + lowered->name + " has invalid DXBC checksum";
            return r;
        }
        if (loweredSfi0Present && (loweredSfi0Flags & 0x800u) != 0)
        {
            r.err = std::string("lowered blob ") + lowered->name + " still sets SFI0 0x800";
            return r;
        }

        r.patchNeeded = true;
        r.shaderData = lowered->data;
        r.shaderSize = lowered->size;
        r.patchedBlob = lowered;
        r.patchedFormat = newFormat;
        r.patchedNumElements = vd.Buffer.NumElements * fi.components;
        r.patchedFirstElement = vd.Buffer.FirstElement * fi.components;
        // (FirstElement is 64-bit in D3D12_UNORDERED_ACCESS_VIEW_DESC.)
        r.patchedViewDesc.Format = newFormat;
        r.patchedViewDesc.Buffer.NumElements = r.patchedNumElements;
        r.patchedViewDesc.Buffer.FirstElement = r.patchedFirstElement;
        r.patchedViewDesc.Buffer.StructureByteStride = 0;
        r.bytesSpanAfter = static_cast<UINT64>(r.patchedNumElements) * 4u;
        if (r.bytesSpanAfter != r.bytesSpanBefore)
        {
            r.err = FormatString("patched byte span %llu differs from original %llu",
                static_cast<unsigned long long>(r.bytesSpanAfter),
                static_cast<unsigned long long>(r.bytesSpanBefore));
            return r;
        }
        r.patchedSfi0Present = loweredSfi0Present;
        r.patchedSfi0Flags = loweredSfi0Flags;
        r.patchedChecksumValid = loweredChecksumValid;
        r.summary = FormatString("view %s[%u] -> %s[%u] shader %s -> %s",
            fi.name, vd.Buffer.NumElements, HoistR32Name(newFormat), r.patchedNumElements,
            in.originalShader->name, lowered->name);
        r.ok = true;
        return r;
    }

    bool IsHoistFl12SupportedFormat(const FormatInfo& fi)
    {
        return FindHoistFl12Blob(fi.format) != nullptr;
    }

    // FL 12_0 mandatory sub-32-bit POC patcher: remaps the source view to a raw
    // R32_UINT view over the same byte span and selects the precompiled shader
    // that unpacks/decodes the 16/8-bit components in-shader.
    HoistPatchResult HoistPatchFl12(const HoistPatchInput& in)
    {
        HoistPatchResult r;
        if (in.format == nullptr || in.originalShader == nullptr)
        {
            r.err = "missing patch input";
            return r;
        }
        const FormatInfo& fi = *in.format;
        const ShaderBlob* lowered = FindHoistFl12Blob(fi.format);
        if (lowered == nullptr)
        {
            r.unsupported = true;
            r.err = std::string("format is not an FL 12_0 mandatory sub-32-bit format: ") + fi.name;
            return r;
        }

        std::string err;
        if (!ReadDxbcSfi0Info(in.originalShader->data, in.originalShader->size,
                r.originalSfi0Present, r.originalSfi0Flags, r.originalChecksumValid, err))
        {
            r.err = "original blob: " + err;
            return r;
        }

        const D3D12_UNORDERED_ACCESS_VIEW_DESC& vd = in.sourceViewDesc;
        if (vd.ViewDimension != D3D12_UAV_DIMENSION_BUFFER || vd.Buffer.NumElements == 0 ||
            (in.logicalElementCount != 0 && in.logicalElementCount != vd.Buffer.NumElements))
        {
            r.err = "unsupported source view descriptor for FL12 hoist patch";
            return r;
        }
        if (vd.Format != fi.format)
        {
            r.err = "source view format does not match selected format";
            return r;
        }

        bool loweredSfi0Present = false;
        UINT32 loweredSfi0Flags = 0;
        bool loweredChecksumValid = false;
        if (!ReadDxbcSfi0Info(lowered->data, lowered->size, loweredSfi0Present, loweredSfi0Flags,
                loweredChecksumValid, err))
        {
            r.err = "lowered blob: " + err;
            return r;
        }
        if (!loweredChecksumValid)
        {
            r.err = std::string("lowered blob ") + lowered->name + " has invalid DXBC checksum";
            return r;
        }
        if (loweredSfi0Present && (loweredSfi0Flags & 0x800u) != 0)
        {
            r.err = std::string("lowered blob ") + lowered->name + " still sets SFI0 0x800";
            return r;
        }

        const UINT64 oldBytes = static_cast<UINT64>(vd.Buffer.NumElements) * fi.bytes;
        const UINT64 oldFirstBytes = vd.Buffer.FirstElement * fi.bytes;
        if ((oldBytes % 4u) != 0 || oldBytes == 0)
        {
            r.err = FormatString("source byte span %llu is not a nonzero multiple of 4",
                static_cast<unsigned long long>(oldBytes));
            return r;
        }
        if ((oldFirstBytes % 4u) != 0)
        {
            r.err = FormatString("source byte offset %llu is not 4-byte aligned for R32_UINT",
                static_cast<unsigned long long>(oldFirstBytes));
            return r;
        }
        const UINT64 newNum64 = oldBytes / 4u;
        if (newNum64 > 0xFFFFFFFFull)
        {
            r.err = "remapped R32_UINT NumElements exceeds UINT range";
            return r;
        }

        r.patchNeeded = true;
        r.shaderData = lowered->data;
        r.shaderSize = lowered->size;
        r.patchedBlob = lowered;
        r.patchedFormat = DXGI_FORMAT_R32_UINT;
        r.patchedNumElements = static_cast<UINT>(newNum64);
        r.patchedFirstElement = oldFirstBytes / 4u;
        r.patchedViewDesc = vd;
        r.patchedViewDesc.Format = DXGI_FORMAT_R32_UINT;
        r.patchedViewDesc.Buffer.FirstElement = r.patchedFirstElement;
        r.patchedViewDesc.Buffer.NumElements = r.patchedNumElements;
        r.patchedViewDesc.Buffer.StructureByteStride = 0;
        r.bytesSpanBefore = oldBytes;
        r.bytesSpanAfter = newNum64 * 4u;
        if (r.bytesSpanAfter != r.bytesSpanBefore)
        {
            r.err = "patched R32_UINT byte span differs from original";
            return r;
        }
        r.patchedSfi0Present = loweredSfi0Present;
        r.patchedSfi0Flags = loweredSfi0Flags;
        r.patchedChecksumValid = loweredChecksumValid;
        r.summary = FormatString("view %s[%u] -> R32_UINT[%u] shader %s -> %s",
            fi.name, vd.Buffer.NumElements, r.patchedNumElements,
            in.originalShader->name, lowered->name);
        r.ok = true;
        return r;
    }

    // ------------------------------------------------------------------
    // Device + debug layer context
    // ------------------------------------------------------------------

    struct DeviceContext
    {
        ComPtr<ID3D12Device> device;
        ComPtr<ID3D12InfoQueue> infoQueue;
        ComPtr<ID3D12Debug> debugController;
        bool debugActive = false;
    };

    // Returns false if the requested debug layer is unavailable (caller skips).
    bool EnableDebugLayer(const D3D12Api& api, const Options& opts, DeviceContext& ctx, ResultLog& log)
    {
        ctx.debugActive = false;
        if (!opts.debug)
        {
            return true;
        }
        if (api.getDebugInterface == nullptr)
        {
            log.kv("hr_debug_interface", "0x80070002");
            log.set("SKIPPED_DEBUG_UNAVAILABLE", "SKIP", "D3D12GetDebugInterface export missing");
            return false;
        }
        HRESULT hr = api.getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(ctx.debugController.GetAddressOf()));
        log.kvHr("hr_debug_interface", hr);
        if (FAILED(hr) || ctx.debugController == nullptr)
        {
            log.set("SKIPPED_DEBUG_UNAVAILABLE", "SKIP", "D3D12GetDebugInterface failed: " + HexHr(hr));
            return false;
        }
        ctx.debugController->EnableDebugLayer();
        ctx.debugActive = true;
        log.kvBool("debug_layer_enabled", true);
        if (opts.gpuValidation)
        {
            ComPtr<ID3D12Debug1> debug1;
            if (SUCCEEDED(ctx.debugController.As(&debug1)))
            {
                debug1->SetEnableGPUBasedValidation(TRUE);
                log.kvBool("gpu_based_validation_enabled", true);
            }
            else
            {
                log.kvBool("gpu_based_validation_enabled", false);
                log.set("SKIPPED_GPU_VALIDATION_UNAVAILABLE", "SKIP", "GPU-based validation requested but ID3D12Debug1 unavailable");
                return false;
            }
        }
        return true;
    }

    HRESULT CreateDeviceOnAdapter(const D3D12Api& api, IDXGIAdapter* adapter, D3D_FEATURE_LEVEL level,
                                  DeviceContext& ctx, bool attachInfoQueue)
    {
        ctx.device.Reset();
        ctx.infoQueue.Reset();
        HRESULT hr = api.createDevice(adapter, level, IID_PPV_ARGS(&ctx.device));
        if (SUCCEEDED(hr) && attachInfoQueue && ctx.device != nullptr)
        {
            if (FAILED(ctx.device.As(&ctx.infoQueue)))
            {
                ctx.infoQueue.Reset();
            }
        }
        return hr;
    }

    const char* SeverityName(D3D12_MESSAGE_SEVERITY sev)
    {
        switch (sev)
        {
        case D3D12_MESSAGE_SEVERITY_CORRUPTION: return "CORRUPTION";
        case D3D12_MESSAGE_SEVERITY_ERROR: return "ERROR";
        case D3D12_MESSAGE_SEVERITY_WARNING: return "WARNING";
        case D3D12_MESSAGE_SEVERITY_INFO: return "INFO";
        case D3D12_MESSAGE_SEVERITY_MESSAGE: return "MESSAGE";
        default: return "OTHER";
        }
    }

    unsigned DrainDebugMessages(ResultLog& log, DeviceContext& ctx, const char* phase)
    {
        if (ctx.infoQueue == nullptr)
        {
            return 0;
        }
        const UINT64 count = ctx.infoQueue->GetNumStoredMessages();
        unsigned errors = 0, warnings = 0, infos = 0, others = 0;
        const UINT64 limit = count > 128 ? 128 : count;
        for (UINT64 i = 0; i < limit; ++i)
        {
            SIZE_T len = 0;
            if (FAILED(ctx.infoQueue->GetMessage(i, nullptr, &len)) || len == 0)
            {
                continue;
            }
            std::vector<BYTE> buffer(len);
            D3D12_MESSAGE* msg = reinterpret_cast<D3D12_MESSAGE*>(buffer.data());
            if (FAILED(ctx.infoQueue->GetMessage(i, msg, &len)))
            {
                continue;
            }
            switch (msg->Severity)
            {
            case D3D12_MESSAGE_SEVERITY_CORRUPTION:
            case D3D12_MESSAGE_SEVERITY_ERROR: ++errors; break;
            case D3D12_MESSAGE_SEVERITY_WARNING: ++warnings; break;
            case D3D12_MESSAGE_SEVERITY_INFO:
            case D3D12_MESSAGE_SEVERITY_MESSAGE: ++infos; break;
            default: ++others; break;
            }
            const std::string desc = msg->pDescription != nullptr ? msg->pDescription : "";
            log.kv(FormatString("debug_msg_%s_%llu", phase, static_cast<unsigned long long>(i)),
                FormatString("sev=%s id=%d desc=%s", SeverityName(msg->Severity),
                    static_cast<int>(msg->ID), SanitizeLine(desc).c_str()));
        }
        log.kv(FormatString("debug_msgs_%s", phase), static_cast<unsigned long long>(count));
        log.kv(FormatString("debug_errors_%s", phase), static_cast<unsigned long long>(errors));
        log.kv(FormatString("debug_warnings_%s", phase), static_cast<unsigned long long>(warnings));
        log.kv(FormatString("debug_infos_%s", phase), static_cast<unsigned long long>(infos + others));
        if (count > limit)
        {
            log.kv(FormatString("debug_msgs_%s_truncated", phase), static_cast<unsigned long long>(count - limit));
        }
        ctx.infoQueue->ClearStoredMessages();
        return errors;
    }

    // ------------------------------------------------------------------
    // GPU helpers
    // ------------------------------------------------------------------

    bool IsDeviceRemovedHr(HRESULT hr)
    {
        return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG ||
               hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
    }

    struct Gpu
    {
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12Fence> fence;
        HANDLE event = nullptr;
        UINT64 fenceValue = 0;
    };

    HRESULT CreateGpu(ID3D12Device* device, Gpu& gpu, std::string& err)
    {
        D3D12_COMMAND_QUEUE_DESC qd = {};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        qd.NodeMask = 0;
        HRESULT hr = device->CreateCommandQueue(&qd, IID_PPV_ARGS(&gpu.queue));
        if (FAILED(hr)) { err = "CreateCommandQueue: " + HexHr(hr); return hr; }
        hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&gpu.allocator));
        if (FAILED(hr)) { err = "CreateCommandAllocator: " + HexHr(hr); return hr; }
        hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, gpu.allocator.Get(), nullptr,
            IID_PPV_ARGS(&gpu.list));
        if (FAILED(hr)) { err = "CreateCommandList: " + HexHr(hr); return hr; }
        hr = device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gpu.fence));
        if (FAILED(hr)) { err = "CreateFence: " + HexHr(hr); return hr; }
        gpu.event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (gpu.event == nullptr) { err = "CreateEvent failed"; return E_FAIL; }
        // Command list starts open; close it so cases can Reset cleanly.
        gpu.list->Close();
        return S_OK;
    }

    void DestroyGpu(Gpu& gpu)
    {
        if (gpu.event != nullptr)
        {
            CloseHandle(gpu.event);
            gpu.event = nullptr;
        }
        gpu.list.Reset();
        gpu.fence.Reset();
        gpu.allocator.Reset();
        gpu.queue.Reset();
    }

    struct ExecResult
    {
        enum Status { Ok, Timeout, DeviceRemoved, Error } status = Error;
        HRESULT hr = E_FAIL;
        HRESULT removedReason = S_OK;
    };

    const char* ExecStatusName(ExecResult::Status s)
    {
        switch (s)
        {
        case ExecResult::Ok: return "Ok";
        case ExecResult::Timeout: return "Timeout";
        case ExecResult::DeviceRemoved: return "DeviceRemoved";
        default: return "Error";
        }
    }

    ExecResult ExecuteAndWait(ID3D12Device* device, Gpu& gpu, UINT timeoutMs)
    {
        ExecResult r;
        r.hr = gpu.list->Close();
        if (FAILED(r.hr))
        {
            r.status = IsDeviceRemovedHr(r.hr) ? ExecResult::DeviceRemoved : ExecResult::Error;
            r.removedReason = device->GetDeviceRemovedReason();
            return r;
        }
        ID3D12CommandList* lists[] = { gpu.list.Get() };
        gpu.queue->ExecuteCommandLists(1, lists);

        ++gpu.fenceValue;
        r.hr = gpu.queue->Signal(gpu.fence.Get(), gpu.fenceValue);
        if (FAILED(r.hr))
        {
            r.removedReason = device->GetDeviceRemovedReason();
            r.status = (IsDeviceRemovedHr(r.hr) || FAILED(r.removedReason)) ? ExecResult::DeviceRemoved : ExecResult::Error;
            return r;
        }
        if (gpu.fence->GetCompletedValue() < gpu.fenceValue)
        {
            r.hr = gpu.fence->SetEventOnCompletion(gpu.fenceValue, gpu.event);
            if (FAILED(r.hr))
            {
                r.removedReason = device->GetDeviceRemovedReason();
                r.status = (IsDeviceRemovedHr(r.hr) || FAILED(r.removedReason)) ? ExecResult::DeviceRemoved : ExecResult::Error;
                return r;
            }
            const DWORD wait = WaitForSingleObject(gpu.event, timeoutMs);
            if (wait != WAIT_OBJECT_0)
            {
                r.removedReason = device->GetDeviceRemovedReason();
                if (FAILED(r.removedReason))
                {
                    r.status = ExecResult::DeviceRemoved;
                }
                else
                {
                    r.status = ExecResult::Timeout;
                }
                r.hr = E_FAIL;
                return r;
            }
        }
        r.removedReason = device->GetDeviceRemovedReason();
        if (FAILED(r.removedReason))
        {
            r.status = ExecResult::DeviceRemoved;
            r.hr = r.removedReason;
            return r;
        }
        r.status = ExecResult::Ok;
        r.hr = S_OK;
        return r;
    }

    HRESULT CreateBuffer(ID3D12Device* device, D3D12_HEAP_TYPE heapType, UINT64 width,
                         D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initialState,
                         ComPtr<ID3D12Resource>& out)
    {
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = heapType;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        hp.CreationNodeMask = 1;
        hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Alignment = 0;
        rd.Width = width;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN;
        rd.SampleDesc.Count = 1;
        rd.SampleDesc.Quality = 0;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = flags;
        return device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initialState, nullptr, IID_PPV_ARGS(&out));
    }

    HRESULT CreateUploadBuffer(ID3D12Device* device, const void* data, UINT64 size, ComPtr<ID3D12Resource>& out)
    {
        HRESULT hr = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_FLAG_NONE,
            D3D12_RESOURCE_STATE_GENERIC_READ, out);
        if (FAILED(hr))
        {
            return hr;
        }
        void* p = nullptr;
        D3D12_RANGE readRange = { 0, 0 };
        hr = out->Map(0, &readRange, &p);
        if (FAILED(hr))
        {
            return hr;
        }
        if (data != nullptr)
        {
            memcpy(p, data, static_cast<size_t>(size));
        }
        else
        {
            memset(p, 0, static_cast<size_t>(size));
        }
        out->Unmap(0, nullptr);
        return S_OK;
    }

    HRESULT CreateReadbackBuffer(ID3D12Device* device, UINT64 size, ComPtr<ID3D12Resource>& out)
    {
        return CreateBuffer(device, D3D12_HEAP_TYPE_READBACK, size, D3D12_RESOURCE_FLAG_NONE,
            D3D12_RESOURCE_STATE_COPY_DEST, out);
    }

    HRESULT CreateDefaultUavBuffer(ID3D12Device* device, UINT64 size, ComPtr<ID3D12Resource>& out)
    {
        return CreateBuffer(device, D3D12_HEAP_TYPE_DEFAULT, size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON, out);
    }

    bool ReadBackBytes(ID3D12Resource* readback, UINT64 size, void* out)
    {
        void* p = nullptr;
        D3D12_RANGE readRange = { 0, static_cast<SIZE_T>(size) };
        if (FAILED(readback->Map(0, &readRange, &p)))
        {
            return false;
        }
        memcpy(out, p, static_cast<size_t>(size));
        D3D12_RANGE written = { 0, 0 };
        readback->Unmap(0, &written);
        return true;
    }

    void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* res,
                 D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        list->ResourceBarrier(1, &b);
    }

    HRESULT CreateRootSignature(const D3D12Api& api, ID3D12Device* device,
                                const D3D12_ROOT_SIGNATURE_DESC& desc,
                                ComPtr<ID3D12RootSignature>& out, std::string& serErr)
    {
        D3D12_VERSIONED_ROOT_SIGNATURE_DESC vdesc = {};
        vdesc.Version = D3D_ROOT_SIGNATURE_VERSION_1_0;
        vdesc.Desc_1_0 = desc;
        ComPtr<ID3DBlob> blob;
        ComPtr<ID3DBlob> errBlob;
        HRESULT hr = api.serializeVersionedRootSignature(&vdesc, &blob, &errBlob);
        if (FAILED(hr))
        {
            if (errBlob != nullptr)
            {
                serErr.assign(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize());
            }
            return hr;
        }
        return device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&out));
    }

    HRESULT CreateComputePso(ID3D12Device* device, ID3D12RootSignature* rs,
                             const unsigned char* code, SIZE_T size,
                             ComPtr<ID3D12PipelineState>& out)
    {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = rs;
        d.CS.pShaderBytecode = code;
        d.CS.BytecodeLength = size;
        d.NodeMask = 0;
        return device->CreateComputePipelineState(&d, IID_PPV_ARGS(&out));
    }

    struct DescriptorHeap
    {
        ComPtr<ID3D12DescriptorHeap> heap;
        UINT increment = 0;
    };

    HRESULT CreateUavDescriptorHeap(ID3D12Device* device, UINT count, DescriptorHeap& out)
    {
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = count;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hd.NodeMask = 0;
        HRESULT hr = device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out.heap));
        if (FAILED(hr))
        {
            return hr;
        }
        out.increment = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        return S_OK;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE CpuHandleAt(const DescriptorHeap& h, UINT index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = h.heap->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * h.increment;
        return handle;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE GpuHandleAt(const DescriptorHeap& h, UINT index)
    {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = h.heap->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(index) * h.increment;
        return handle;
    }

    void CreateBufferUav(ID3D12Device* device, const DescriptorHeap& h, UINT index,
                         ID3D12Resource* resource, DXGI_FORMAT format, UINT numElements,
                         D3D12_BUFFER_UAV_FLAGS uavFlags = D3D12_BUFFER_UAV_FLAG_NONE)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC vd = {};
        vd.Format = format;
        vd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        vd.Buffer.FirstElement = 0;
        vd.Buffer.NumElements = numElements;
        vd.Buffer.StructureByteStride = 0;
        vd.Buffer.CounterOffsetInBytes = 0;
        vd.Buffer.Flags = uavFlags;
        device->CreateUnorderedAccessView(resource, nullptr, &vd, CpuHandleAt(h, index));
    }

    void CreateBufferUavFromDesc(ID3D12Device* device, const DescriptorHeap& h, UINT index,
                                 ID3D12Resource* resource, const D3D12_UNORDERED_ACCESS_VIEW_DESC& vd)
    {
        device->CreateUnorderedAccessView(resource, nullptr, &vd, CpuHandleAt(h, index));
    }

    // Standard classification for an API failure that ended the pipeline.
    std::string ClassifyApiFailure(HRESULT hr)
    {
        return IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : std::string("REJECT");
    }

    std::string VerdictFromExpectation(bool expectSuccess, const std::string& classification)
    {
        if (classification == "DEVICE_REMOVED" || classification == "TIMEOUT")
        {
            return "TDR";
        }
        if (classification == "HARNESS_ERROR")
        {
            return "HARNESS_ERROR";
        }
        if (classification.rfind("SKIPPED_", 0) == 0)
        {
            return "SKIP";
        }
        const bool ok = classification == "OK_CORRECT";
        const bool rejected = classification.rfind("REJECT_", 0) == 0;
        if (expectSuccess)
        {
            return ok ? "PASS" : "CONTRADICTS_REPORT";
        }
        if (rejected)
        {
            return "PASS";
        }
        return "CONTRADICTS_REPORT";
    }

    std::string VerdictFromObservation(const std::string& classification)
    {
        if (classification == "DEVICE_REMOVED" || classification == "TIMEOUT")
        {
            return "TDR";
        }
        if (classification == "HARNESS_ERROR")
        {
            return "HARNESS_ERROR";
        }
        if (classification.rfind("SKIPPED_", 0) == 0)
        {
            return "SKIP";
        }
        if (classification == "OK_INCORRECT")
        {
            return "CONTRADICTS_REPORT";
        }
        return "PASS";
    }

    // Exploratory experiment: every completed observation is PASS; only TDR,
    // harness failure and declared skips are reported as such.
    std::string VerdictFromExperiment(const std::string& classification)
    {
        if (classification == "DEVICE_REMOVED" || classification == "TIMEOUT")
        {
            return "TDR";
        }
        if (classification == "HARNESS_ERROR")
        {
            return "HARNESS_ERROR";
        }
        if (classification.rfind("SKIPPED_", 0) == 0)
        {
            return "SKIP";
        }
        return "PASS";
    }

    // ------------------------------------------------------------------
    // Case helpers
    // ------------------------------------------------------------------

    void InitLog(ResultLog& log, const Options& opts)
    {
        log.resultsDir = opts.resultsDir;
        log.key = opts.key;
        log.kv("case", WideToUtf8(opts.caseName.c_str()));
        log.kv("key", SanitizeKey(opts.key));
        log.kv("param", WideToUtf8(opts.param.c_str()));
        log.kvBool("debug", opts.debug);
        log.kvBool("gpu_validation", opts.gpuValidation);
        log.kv("d3d12_mode", opts.useProxy ? "proxy" : "system");
        log.kv("timeout_ms", static_cast<unsigned long long>(opts.timeoutMs));
    }

    void MarkStep(ResultLog& log, const std::string& step)
    {
        AppendProgress(log.resultsDir, "RUN " + SanitizeKey(log.key) + " " + step);
        log.kv("last_step", step);
    }

    void AddCapsFieldsToLog(ResultLog& log, const std::vector<std::pair<std::string, std::string>>& fields)
    {
        for (const auto& kv : fields)
        {
            log.kv(kv.first, kv.second);
        }
    }

    bool OpenDeviceAndCaps(const D3D12Api& api, const Options& opts, const AdapterEntry& adapter,
                           size_t adapterIndex, DeviceContext& ctx, ResultLog& log, Caps& caps, std::string& err)
    {
        if (!EnableDebugLayer(api, opts, ctx, log))
        {
            err.clear();
            return false;
        }
        MarkStep(log, "device");
        const HRESULT hr = CreateDeviceOnAdapter(api, adapter.adapter.Get(), adapter.maxLevel, ctx, ctx.debugActive);
        log.kvHr("hr_device", hr);
        if (FAILED(hr))
        {
            log.harness("D3D12CreateDevice at reported max level failed: " + HexHr(hr));
            err = "device";
            return false;
        }
        DrainDebugMessages(log, ctx, "device");
        if (!QueryCaps(ctx.device.Get(), caps, err))
        {
            log.harness(err);
            return false;
        }
        AddCapsFieldsToLog(log, BuildCapsFields(caps, adapter, adapterIndex, api, opts));
        return true;
    }

    // ------------------------------------------------------------------
    // Preflight cases
    // ------------------------------------------------------------------

    int CaseAdapters(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        std::vector<AdapterEntry> entries;
        std::string err;
        if (!EnumerateAdapters(api, entries, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        log.kv("adapter_count", static_cast<unsigned long long>(entries.size()));
        for (size_t i = 0; i < entries.size(); ++i)
        {
            const AdapterEntry& e = entries[i];
            log.kv(FormatString("adapter_%zu_description", i), WideToUtf8(e.desc.Description));
            log.kv(FormatString("adapter_%zu_vendor_id", i), FormatString("0x%04X", e.desc.VendorId));
            log.kv(FormatString("adapter_%zu_device_id", i), FormatString("0x%04X", e.desc.DeviceId));
            log.kv(FormatString("adapter_%zu_software", i), e.isSoftware ? "1" : "0");
            log.kv(FormatString("adapter_%zu_d3d12_supported", i), e.d3d12Supported ? "1" : "0");
            log.kv(FormatString("adapter_%zu_max_feature_level", i),
                WideToUtf8(FeatureLevelToName(e.maxLevel).c_str()));
            log.kv(FormatString("adapter_%zu_luid", i), FormatString("0x%08lX%08lX",
                static_cast<unsigned long>(e.desc.AdapterLuid.HighPart),
                static_cast<unsigned long>(e.desc.AdapterLuid.LowPart)));
            log.kv(FormatString("adapter_%zu_umd_version", i), e.umdVersion);
        }
        size_t selected = 0;
        if (SelectAdapter(api, opts, entries, selected, err))
        {
            log.kv("selected_adapter_index", static_cast<unsigned long long>(selected));
            log.kv("selected_adapter_description", WideToUtf8(entries[selected].desc.Description));
        }
        else
        {
            log.kv("selected_adapter_error", err);
        }
        log.set("OBSERVED", "PASS", FormatString("%zu adapter(s) enumerated", entries.size()));
        return FinishCase(log);
    }

    int CaseCapsBaseline(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        const AdapterEntry& adapter = entries[selected];

        DeviceContext ctx;
        if (!EnableDebugLayer(api, opts, ctx, log))
        {
            return FinishCase(log);
        }
        MarkStep(log, "device");
        const HRESULT hr = CreateDeviceOnAdapter(api, adapter.adapter.Get(), adapter.maxLevel, ctx, ctx.debugActive);
        log.kvHr("hr_device", hr);
        if (FAILED(hr))
        {
            log.harness("D3D12CreateDevice failed: " + HexHr(hr));
            return FinishCase(log);
        }
        DrainDebugMessages(log, ctx, "device");
        Caps caps;
        if (!QueryCaps(ctx.device.Get(), caps, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        const auto fields = BuildCapsFields(caps, adapter, selected, api, opts);
        AddCapsFieldsToLog(log, fields);

        std::string baseline;
        for (const auto& kv : fields)
        {
            baseline += kv.first + "=" + SanitizeLine(kv.second) + "\r\n";
        }
        EnsureDirectory(opts.resultsDir);
        const std::wstring tmpPath = opts.resultsDir + L"\\caps_baseline.txt.tmp";
        const std::wstring finalPath = opts.resultsDir + L"\\caps_baseline.txt";
        WriteFileBytesFlushed(tmpPath, baseline, false);
        MoveFileExW(tmpPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING);
        log.kv("caps_baseline_file", WideToUtf8(finalPath.c_str()));

        log.set("OK_CORRECT", "PASS",
            FormatString("baseline written: %s max=%s sm=%s typed_uav_add=%d binding_tier=%u tiled_tier=%u",
                WideToUtf8(adapter.desc.Description).c_str(),
                WideToUtf8(FeatureLevelToName(caps.maxFeatureLevel).c_str()).c_str(),
                ShaderModelString(caps.highestShaderModel).c_str(),
                caps.options.TypedUAVLoadAdditionalFormats ? 1 : 0,
                static_cast<unsigned>(caps.options.ResourceBindingTier),
                static_cast<unsigned>(caps.options.TiledResourcesTier)));
        return FinishCase(log);
    }

    int CaseLevelAboveMaxRejected(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        const AdapterEntry& adapter = entries[selected];
        const D3D_FEATURE_LEVEL atMax = adapter.maxLevel;
        const D3D_FEATURE_LEVEL above = NextFeatureLevel(atMax);
        log.kv("adapter_max_feature_level", WideToUtf8(FeatureLevelToName(atMax).c_str()));
        log.kv("request_above_level", WideToUtf8(FeatureLevelToName(above).c_str()));

        DeviceContext ctx;
        if (!EnableDebugLayer(api, opts, ctx, log))
        {
            return FinishCase(log);
        }

        bool aboveRejected = true;
        bool sawDeviceRemoved = false;
        if (above != static_cast<D3D_FEATURE_LEVEL>(0))
        {
            MarkStep(log, "create_above");
            const HRESULT hrAbove = CreateDeviceOnAdapter(api, adapter.adapter.Get(), above, ctx, ctx.debugActive);
            log.kvHr("hr_request_above", hrAbove);
            if (SUCCEEDED(hrAbove))
            {
                aboveRejected = false;
            }
            if (IsDeviceRemovedHr(hrAbove))
            {
                sawDeviceRemoved = true;
            }
            DrainDebugMessages(log, ctx, "create_above");
            ctx.device.Reset();
            ctx.infoQueue.Reset();
        }

        MarkStep(log, "create_at_max");
        const HRESULT hrAtMax = CreateDeviceOnAdapter(api, adapter.adapter.Get(), atMax, ctx, ctx.debugActive);
        log.kvHr("hr_request_at_max", hrAtMax);
        if (IsDeviceRemovedHr(hrAtMax))
        {
            sawDeviceRemoved = true;
        }
        DrainDebugMessages(log, ctx, "create_at_max");
        const bool atMaxAccepted = SUCCEEDED(hrAtMax);

        if (sawDeviceRemoved)
        {
            log.set("DEVICE_REMOVED", "TDR", "device removed during feature level creation test");
            return FinishCase(log);
        }
        const bool ok = aboveRejected && atMaxAccepted;
        const std::string cls = ok ? "OK_CORRECT" : "OK_INCORRECT";
        log.set(cls, VerdictFromExpectation(true, cls),
            FormatString("above(%s)=%s at_max(%s)=%s",
                WideToUtf8(FeatureLevelToName(above).c_str()).c_str(),
                above == static_cast<D3D_FEATURE_LEVEL>(0) ? "n/a" : (aboveRejected ? "rejected" : "ACCEPTED"),
                WideToUtf8(FeatureLevelToName(atMax).c_str()).c_str(),
                atMaxAccepted ? "accepted" : "REJECTED"));
        return FinishCase(log);
    }

    int CaseDebugAvailable(const D3D12Api& api, ResultLog& log)
    {
        if (api.getDebugInterface == nullptr)
        {
            log.kv("hr_debug_interface", "0x80070002");
            log.set("DEBUG_UNAVAILABLE", "PASS", "D3D12GetDebugInterface export missing");
            return FinishCase(log);
        }
        ComPtr<ID3D12Debug> debug;
        const HRESULT hr = api.getDebugInterface(__uuidof(ID3D12Debug), reinterpret_cast<void**>(debug.GetAddressOf()));
        log.kvHr("hr_debug_interface", hr);
        if (SUCCEEDED(hr) && debug != nullptr)
        {
            log.set("DEBUG_AVAILABLE", "PASS", "D3D12GetDebugInterface succeeded");
        }
        else
        {
            log.set("DEBUG_UNAVAILABLE", "PASS", "D3D12GetDebugInterface failed: " + HexHr(hr));
        }
        return FinishCase(log);
    }

    int CaseRequiresFlagCheck(ResultLog& log)
    {
        typedef HRESULT(WINAPI* PFN_D3DReflect)(LPCVOID, SIZE_T, REFIID, void**);
        const std::wstring compilerPath = SystemDirectory() + L"\\d3dcompiler_47.dll";
        HMODULE compiler = LoadLibraryW(compilerPath.c_str());
        if (compiler == nullptr)
        {
            log.harness("could not load " + WideToUtf8(compilerPath.c_str()));
            return FinishCase(log);
        }
        auto reflect = reinterpret_cast<PFN_D3DReflect>(GetProcAddress(compiler, "D3DReflect"));
        if (reflect == nullptr)
        {
            log.harness("D3DReflect export missing");
            return FinishCase(log);
        }
        const unsigned long long kTypedUavLoadAdditionalFormats = 0x800ull;
        bool allHaveFlag = true;
        for (const ShaderBlob& blob : kTypedLoadBlobs)
        {
            ComPtr<ID3D12ShaderReflection> refl;
            const HRESULT hr = reflect(blob.data, blob.size, __uuidof(ID3D12ShaderReflection),
                reinterpret_cast<void**>(refl.GetAddressOf()));
            if (FAILED(hr) || refl == nullptr)
            {
                log.harness(FormatString("D3DReflect failed for typed_load_%s: 0x%08lX",
                    blob.name, static_cast<unsigned long>(hr)));
                return FinishCase(log);
            }
            const UINT64 flags = refl->GetRequiresFlags();
            log.kvHex(std::string("requires_typed_load_") + blob.name, flags);
            // fxc emits the flag for multi-component element types (which may bind to an
            // additional format). Scalar f1/u1/i1 only ever bind to the baseline R32_*
            // formats, so the compiler leaves the flag clear; that is expected and recorded.
            const bool scalarElement = strlen(blob.name) == 2 && blob.name[1] == '1';
            if (!scalarElement && (flags & kTypedUavLoadAdditionalFormats) == 0)
            {
                allHaveFlag = false;
            }
        }
        const std::string cls = allHaveFlag ? "OK_CORRECT" : "OK_INCORRECT";
        log.set(cls, VerdictFromExpectation(true, cls),
            allHaveFlag ? "multi-component typed-load blobs carry TYPED_UAV_LOAD_ADDITIONAL_FORMATS (0x800); scalar blobs clear (expected)"
                        : "one or more multi-component typed-load blobs lack TYPED_UAV_LOAD_ADDITIONAL_FORMATS (0x800)");
        return FinishCase(log);
    }

    int CaseTiledTierCheck(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        log.set("OBSERVED", "PASS",
            FormatString("TiledResourcesTier=%u (functional Tier-2 probe deferred)",
                static_cast<unsigned>(caps.options.TiledResourcesTier)));
        (void)adapterIndex;
        return FinishCase(log);
    }

    // ------------------------------------------------------------------
    // Tiled resources functional probes (opt-in; see design doc)
    // ------------------------------------------------------------------

    const UINT kTiledTileBytes = 64u * 1024u;

    struct TiledTextureDesc
    {
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        UINT64 width = 0;
        UINT height = 0;
        UINT16 arraySize = 1;
        UINT16 mipLevels = 1;
        D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
    };

    UINT TiledFormatBytesPerPixel(DXGI_FORMAT fmt)
    {
        switch (fmt)
        {
        case DXGI_FORMAT_R8G8B8A8_UNORM: return 4;
        case DXGI_FORMAT_R16G16B16A16_FLOAT: return 8;
        case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
        default: return 0;
        }
    }

    // Block-compressed formats used by the tiled-resource probes. Returns 0 for
    // uncompressed formats handled by TiledFormatBytesPerPixel.
    UINT TiledFormatBlockBytes(DXGI_FORMAT fmt)
    {
        switch (fmt)
        {
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            return 8;
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return 16;
        default:
            return 0;
        }
    }

    bool TiledFormatIsSrgb(DXGI_FORMAT fmt)
    {
        return fmt == DXGI_FORMAT_BC1_UNORM_SRGB || fmt == DXGI_FORMAT_BC7_UNORM_SRGB;
    }

    BYTE TiledClampByte(float v)
    {
        if (!(v > 0.0f)) return 0;
        if (v >= 1.0f) return 255;
        return static_cast<BYTE>(v * 255.0f + 0.5f);
    }

    BYTE TiledSignedByte(float v)
    {
        int s = 0;
        if (!(v > -1.0f)) s = -127;
        else if (v >= 1.0f) s = 127;
        else s = static_cast<int>(v * 127.0f + (v >= 0.0f ? 0.5f : -0.5f));
        return static_cast<BYTE>(static_cast<signed char>(s));
    }

    float TiledDecodeSignedByte(BYTE b)
    {
        return static_cast<float>(static_cast<signed char>(b)) / 127.0f;
    }

    UINT16 TiledPackRgb565(BYTE r, BYTE g, BYTE b)
    {
        const UINT r5 = (static_cast<UINT>(r) * 31u + 127u) / 255u;
        const UINT g6 = (static_cast<UINT>(g) * 63u + 127u) / 255u;
        const UINT b5 = (static_cast<UINT>(b) * 31u + 127u) / 255u;
        return static_cast<UINT16>((r5 << 11) | (g6 << 5) | b5);
    }

    float TiledSrgbToLinear(float v)
    {
        if (v <= 0.04045f)
        {
            return v / 12.92f;
        }
        return powf((v + 0.055f) / 1.055f, 2.4f);
    }

    // Encodes a single constant-color 4x4 BC block. Colors are treated as
    // stored (encoded) channel values; sRGB formats are decoded by the view.
    void WriteTiledBlockBytes(DXGI_FORMAT fmt, BYTE* dst, float r, float g, float b, float a)
    {
        const BYTE r8 = TiledClampByte(r);
        const BYTE g8 = TiledClampByte(g);
        const BYTE b8 = TiledClampByte(b);
        const BYTE a8 = TiledClampByte(a);
        if (fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB)
        {
            const UINT16 c = TiledPackRgb565(r8, g8, b8);
            dst[0] = static_cast<BYTE>(c & 0xFF);
            dst[1] = static_cast<BYTE>(c >> 8);
            dst[2] = dst[0];
            dst[3] = dst[1];
            memset(dst + 4, 0, 4);
            return;
        }
        if (fmt == DXGI_FORMAT_BC4_UNORM || fmt == DXGI_FORMAT_BC4_SNORM)
        {
            const BYTE rs = fmt == DXGI_FORMAT_BC4_SNORM ? TiledSignedByte(r) : r8;
            dst[0] = rs;
            dst[1] = rs;
            memset(dst + 2, 0, 6);
            return;
        }
        if (fmt == DXGI_FORMAT_BC5_UNORM || fmt == DXGI_FORMAT_BC5_SNORM)
        {
            const BYTE rs = fmt == DXGI_FORMAT_BC5_SNORM ? TiledSignedByte(r) : r8;
            const BYTE gs = fmt == DXGI_FORMAT_BC5_SNORM ? TiledSignedByte(g) : g8;
            dst[0] = rs;
            dst[1] = rs;
            memset(dst + 2, 0, 6);
            dst[8] = gs;
            dst[9] = gs;
            memset(dst + 10, 0, 6);
            return;
        }
        if (fmt == DXGI_FORMAT_BC7_UNORM || fmt == DXGI_FORMAT_BC7_UNORM_SRGB)
        {
            // BC7 mode 6 constant block: one subset, 7-bit endpoints + one
            // shared P-bit per endpoint, all indices zero (endpoint 0). Bits
            // are packed LSB-first: mode (7 bits, 0x40), R0/R1/G0/G1/B0/B1/
            // A0/A1 (7 bits each), P0, P1, anchor index (3 bits), 15 x 4-bit
            // indices (all zero).
            const UINT p = r8 & 1u;
            const UINT64 qr = static_cast<UINT64>(r8 >> 1);
            const UINT64 qg = static_cast<UINT64>(g8 >> 1);
            const UINT64 qb = static_cast<UINT64>(b8 >> 1);
            const UINT64 qa = static_cast<UINT64>(a8 >> 1);
            UINT64 lo = 0x40ull;
            lo |= qr << 7;
            lo |= qr << 14;
            lo |= qg << 21;
            lo |= qg << 28;
            lo |= qb << 35;
            lo |= qb << 42;
            lo |= qa << 49;
            lo |= qa << 56;
            lo |= static_cast<UINT64>(p) << 63;
            const UINT64 hi = static_cast<UINT64>(p);
            memcpy(dst, &lo, sizeof(lo));
            memcpy(dst + 8, &hi, sizeof(hi));
            return;
        }
    }

    // True when a constant-color block built by WriteTiledBlockBytes samples
    // as the expected (quantized; sRGB-decoded when applicable) color.
    bool TiledBlockColorNear(DXGI_FORMAT fmt, const float got[4],
                             float r, float g, float b, float a, float tol)
    {
        float e[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        const BYTE r8 = TiledClampByte(r);
        const BYTE g8 = TiledClampByte(g);
        const BYTE b8 = TiledClampByte(b);
        const BYTE a8 = TiledClampByte(a);
        if (fmt == DXGI_FORMAT_BC1_UNORM || fmt == DXGI_FORMAT_BC1_UNORM_SRGB)
        {
            const UINT r5 = (static_cast<UINT>(r8) * 31u + 127u) / 255u;
            const UINT g6 = (static_cast<UINT>(g8) * 63u + 127u) / 255u;
            const UINT b5 = (static_cast<UINT>(b8) * 31u + 127u) / 255u;
            e[0] = static_cast<float>(r5) / 31.0f;
            e[1] = static_cast<float>(g6) / 63.0f;
            e[2] = static_cast<float>(b5) / 31.0f;
            e[3] = 1.0f;
            if (TiledFormatIsSrgb(fmt))
            {
                e[0] = TiledSrgbToLinear(e[0]);
                e[1] = TiledSrgbToLinear(e[1]);
                e[2] = TiledSrgbToLinear(e[2]);
            }
        }
        else if (fmt == DXGI_FORMAT_BC4_UNORM)
        {
            e[0] = static_cast<float>(r8) / 255.0f;
            e[1] = 0.0f;
            e[2] = 0.0f;
            e[3] = 1.0f;
        }
        else if (fmt == DXGI_FORMAT_BC4_SNORM)
        {
            e[0] = TiledDecodeSignedByte(TiledSignedByte(r));
            e[1] = 0.0f;
            e[2] = 0.0f;
            e[3] = 1.0f;
        }
        else if (fmt == DXGI_FORMAT_BC5_UNORM)
        {
            e[0] = static_cast<float>(r8) / 255.0f;
            e[1] = static_cast<float>(g8) / 255.0f;
            e[2] = 0.0f;
            e[3] = 1.0f;
        }
        else if (fmt == DXGI_FORMAT_BC5_SNORM)
        {
            e[0] = TiledDecodeSignedByte(TiledSignedByte(r));
            e[1] = TiledDecodeSignedByte(TiledSignedByte(g));
            e[2] = 0.0f;
            e[3] = 1.0f;
        }
        else if (fmt == DXGI_FORMAT_BC7_UNORM || fmt == DXGI_FORMAT_BC7_UNORM_SRGB)
        {
            e[0] = static_cast<float>(r8) / 255.0f;
            e[1] = static_cast<float>(g8) / 255.0f;
            e[2] = static_cast<float>(b8) / 255.0f;
            e[3] = static_cast<float>(a8) / 255.0f;
            if (TiledFormatIsSrgb(fmt))
            {
                e[0] = TiledSrgbToLinear(e[0]);
                e[1] = TiledSrgbToLinear(e[1]);
                e[2] = TiledSrgbToLinear(e[2]);
            }
        }
        else
        {
            return false;
        }
        return fabsf(got[0] - e[0]) <= tol && fabsf(got[1] - e[1]) <= tol &&
               fabsf(got[2] - e[2]) <= tol && fabsf(got[3] - e[3]) <= tol;
    }

    UINT16 FloatToHalfBits(float value)
    {
        UINT32 bits = 0;
        memcpy(&bits, &value, sizeof(bits));
        const UINT32 sign = (bits >> 16) & 0x8000u;
        int exp = static_cast<int>((bits >> 23) & 0xFFu) - 127 + 15;
        UINT32 frac = bits & 0x7FFFFFu;
        if (exp <= 0)
        {
            if (exp < -10)
            {
                return static_cast<UINT16>(sign);
            }
            frac = (frac | 0x800000u) >> (1 - exp);
            return static_cast<UINT16>(sign | ((frac + 0x1000u) >> 13));
        }
        if (exp >= 31)
        {
            return static_cast<UINT16>(sign | 0x7C00u);
        }
        return static_cast<UINT16>(sign | (static_cast<UINT32>(exp) << 10) | ((frac + 0x1000u) >> 13));
    }

    void WriteTiledTexelBytes(DXGI_FORMAT fmt, BYTE* dst, float r, float g, float b, float a)
    {
        if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM)
        {
            const float v[4] = { r, g, b, a };
            for (UINT i = 0; i < 4; ++i)
            {
                float c = v[i];
                if (c < 0.0f) c = 0.0f;
                if (c > 1.0f) c = 1.0f;
                dst[i] = static_cast<BYTE>(c * 255.0f + 0.5f);
            }
            return;
        }
        if (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT)
        {
            const UINT16 h[4] =
            {
                FloatToHalfBits(r), FloatToHalfBits(g), FloatToHalfBits(b), FloatToHalfBits(a)
            };
            memcpy(dst, h, sizeof(h));
            return;
        }
        if (fmt == DXGI_FORMAT_R32G32B32A32_FLOAT)
        {
            const float f[4] = { r, g, b, a };
            memcpy(dst, f, sizeof(f));
            return;
        }
    }

    template <typename FillFn>
    std::vector<BYTE> BuildTiledTextureBytes(DXGI_FORMAT fmt, UINT width, UINT height, FillFn fill)
    {
        const UINT blockBytes = TiledFormatBlockBytes(fmt);
        std::vector<BYTE> data;
        if (width == 0 || height == 0)
        {
            return data;
        }
        if (blockBytes != 0)
        {
            const UINT blocksWide = (width + 3u) / 4u;
            const UINT blocksHigh = (height + 3u) / 4u;
            data.resize(static_cast<size_t>(blocksWide) * blocksHigh * blockBytes);
            for (UINT by = 0; by < blocksHigh; ++by)
            {
                for (UINT bx = 0; bx < blocksWide; ++bx)
                {
                    float c[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                    // Sample the block fill at the block's first texel so
                    // quadrant/tile patterns stay aligned to 4x4 blocks.
                    fill(bx * 4u, by * 4u, c);
                    WriteTiledBlockBytes(fmt, &data[(static_cast<size_t>(by) * blocksWide + bx) * blockBytes],
                        c[0], c[1], c[2], c[3]);
                }
            }
            return data;
        }
        const UINT bpp = TiledFormatBytesPerPixel(fmt);
        if (bpp == 0)
        {
            return data;
        }
        data.resize(static_cast<size_t>(width) * height * bpp);
        for (UINT y = 0; y < height; ++y)
        {
            for (UINT x = 0; x < width; ++x)
            {
                float c[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
                fill(x, y, c);
                WriteTiledTexelBytes(fmt, &data[(static_cast<size_t>(y) * width + x) * bpp],
                    c[0], c[1], c[2], c[3]);
            }
        }
        return data;
    }

    std::vector<BYTE> BuildTiledSolidBytes(DXGI_FORMAT fmt, UINT width, UINT height, float r, float g, float b, float a)
    {
        return BuildTiledTextureBytes(fmt, width, height,
            [r, g, b, a](UINT, UINT, float c[4])
            {
                c[0] = r; c[1] = g; c[2] = b; c[3] = a;
            });
    }

    HRESULT CreateTiledReservedTexture(ID3D12Device* device, const TiledTextureDesc& d,
                                       ComPtr<ID3D12Resource>& out)
    {
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Alignment = 0;
        rd.Width = d.width;
        rd.Height = d.height;
        rd.DepthOrArraySize = d.arraySize;
        rd.MipLevels = d.mipLevels;
        rd.Format = d.format;
        rd.SampleDesc.Count = 1;
        rd.SampleDesc.Quality = 0;
        rd.Layout = D3D12_TEXTURE_LAYOUT_64KB_UNDEFINED_SWIZZLE;
        rd.Flags = d.flags;
        return device->CreateReservedResource(&rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&out));
    }

    HRESULT CreateTiledTilePool(ID3D12Device* device, UINT tileCount, ComPtr<ID3D12Heap>& out)
    {
        D3D12_HEAP_DESC hd = {};
        hd.SizeInBytes = static_cast<UINT64>(tileCount) * kTiledTileBytes;
        hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        hd.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hd.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        hd.Properties.CreationNodeMask = 1;
        hd.Properties.VisibleNodeMask = 1;
        hd.Alignment = 0;
        hd.Flags = static_cast<D3D12_HEAP_FLAGS>(
            D3D12_HEAP_FLAG_DENY_BUFFERS | D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES);
        return device->CreateHeap(&hd, IID_PPV_ARGS(&out));
    }

    // Maps the first mappedTiles tiles of the whole resource linearly to
    // heap tiles [0, mappedTiles) and leaves the remainder NULL-mapped.
    void MapTiledPrefix(ID3D12CommandQueue* queue, ID3D12Resource* resource, ID3D12Heap* heap,
                        UINT totalTiles, UINT mappedTiles)
    {
        if (totalTiles == 0)
        {
            return;
        }
        if (mappedTiles > totalTiles)
        {
            mappedTiles = totalTiles;
        }
        if (mappedTiles == 0)
        {
            D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NULL;
            UINT heapOffset = 0;
            UINT count = totalTiles;
            queue->UpdateTileMappings(resource, 1, nullptr, nullptr, nullptr, 1, &flag,
                &heapOffset, &count, D3D12_TILE_MAPPING_FLAG_NONE);
            return;
        }
        if (mappedTiles == totalTiles)
        {
            D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NONE;
            UINT heapOffset = 0;
            UINT count = totalTiles;
            queue->UpdateTileMappings(resource, 1, nullptr, nullptr, heap, 1, &flag,
                &heapOffset, &count, D3D12_TILE_MAPPING_FLAG_NONE);
            return;
        }
        D3D12_TILE_RANGE_FLAGS flags[2] = { D3D12_TILE_RANGE_FLAG_NONE, D3D12_TILE_RANGE_FLAG_NULL };
        UINT heapOffsets[2] = { 0, 0 };
        UINT counts[2] = { mappedTiles, totalTiles - mappedTiles };
        queue->UpdateTileMappings(resource, 1, nullptr, nullptr, heap, 2, flags,
            heapOffsets, counts, D3D12_TILE_MAPPING_FLAG_NONE);
    }

    // One tile-map region: regionTiles tiles starting at the given resource
    // coordinate map to contiguous heap tiles starting at heapOffset (or to
    // NULL/SKIP/REUSE per flag, in which case heapOffset is ignored).
    struct TiledRangeMap
    {
        UINT x = 0;
        UINT y = 0;
        UINT z = 0;
        UINT subresource = 0;
        UINT regionTiles = 0;
        D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NONE;
        UINT heapOffset = 0;
    };

    void UpdateTiledRanges(ID3D12CommandQueue* queue, ID3D12Resource* resource,
                           ID3D12Heap* heap, const std::vector<TiledRangeMap>& maps)
    {
        if (maps.empty())
        {
            return;
        }
        std::vector<D3D12_TILED_RESOURCE_COORDINATE> regionStarts(maps.size());
        std::vector<D3D12_TILE_REGION_SIZE> regionSizes(maps.size());
        std::vector<D3D12_TILE_RANGE_FLAGS> flags(maps.size());
        std::vector<UINT> heapOffsets(maps.size());
        std::vector<UINT> tileCounts(maps.size());
        for (size_t i = 0; i < maps.size(); ++i)
        {
            regionStarts[i] = {};
            regionStarts[i].X = maps[i].x;
            regionStarts[i].Y = maps[i].y;
            regionStarts[i].Z = maps[i].z;
            regionStarts[i].Subresource = maps[i].subresource;
            regionSizes[i] = {};
            regionSizes[i].NumTiles = maps[i].regionTiles;
            regionSizes[i].UseBox = FALSE;
            flags[i] = maps[i].flag;
            heapOffsets[i] = maps[i].heapOffset;
            tileCounts[i] = maps[i].regionTiles;
        }
        queue->UpdateTileMappings(resource, static_cast<UINT>(maps.size()),
            regionStarts.data(), regionSizes.data(), heap,
            static_cast<UINT>(maps.size()), flags.data(), heapOffsets.data(),
            tileCounts.data(), D3D12_TILE_MAPPING_FLAG_NONE);
    }

    struct TiledTilingInfo
    {
        UINT numTiles = 0;
        D3D12_PACKED_MIP_INFO packed = {};
        D3D12_TILE_SHAPE shape = {};
        std::vector<D3D12_SUBRESOURCE_TILING> subresource;
    };

    bool QueryTiledTiling(ID3D12Device* device, ID3D12Resource* resource, ResultLog& log,
                          const std::string& prefix, TiledTilingInfo& out)
    {
        out = TiledTilingInfo();
        const D3D12_RESOURCE_DESC rd = resource->GetDesc();
        UINT numSub = static_cast<UINT>(rd.MipLevels) * static_cast<UINT>(rd.DepthOrArraySize);
        if (numSub == 0)
        {
            numSub = 1;
        }
        out.subresource.assign(numSub, D3D12_SUBRESOURCE_TILING());
        UINT numSubTilings = numSub;
        device->GetResourceTiling(resource, &out.numTiles, &out.packed, &out.shape,
            &numSubTilings, 0, out.subresource.data());
        out.subresource.resize(numSubTilings);
        log.kv(prefix + "_num_tiles", static_cast<unsigned long long>(out.numTiles));
        log.kv(prefix + "_packed_standard_mips", static_cast<unsigned long long>(out.packed.NumStandardMips));
        log.kv(prefix + "_packed_num_packed_mips", static_cast<unsigned long long>(out.packed.NumPackedMips));
        log.kv(prefix + "_packed_tiles", static_cast<unsigned long long>(out.packed.NumTilesForPackedMips));
        log.kv(prefix + "_packed_start_tile", static_cast<unsigned long long>(out.packed.StartTileIndexInOverallResource));
        log.kv(prefix + "_std_tile_width", static_cast<unsigned long long>(out.shape.WidthInTexels));
        log.kv(prefix + "_std_tile_height", static_cast<unsigned long long>(out.shape.HeightInTexels));
        log.kv(prefix + "_std_tile_depth", static_cast<unsigned long long>(out.shape.DepthInTexels));
        log.kv(prefix + "_subresource_tilings", static_cast<unsigned long long>(numSubTilings));
        for (size_t i = 0; i < out.subresource.size(); ++i)
        {
            const D3D12_SUBRESOURCE_TILING& t = out.subresource[i];
            log.kv(FormatString("%s_sub_%zu_start_tile", prefix.c_str(), i),
                static_cast<unsigned long long>(t.StartTileIndexInOverallResource));
            log.kv(FormatString("%s_sub_%zu_width_tiles", prefix.c_str(), i),
                static_cast<unsigned long long>(t.WidthInTiles));
            log.kv(FormatString("%s_sub_%zu_height_tiles", prefix.c_str(), i),
                static_cast<unsigned long long>(t.HeightInTiles));
            log.kv(FormatString("%s_sub_%zu_depth_tiles", prefix.c_str(), i),
                static_cast<unsigned long long>(t.DepthInTiles));
        }
        return true;
    }

    HRESULT UploadAndCopyTiledTexture(ID3D12Device* device, ID3D12GraphicsCommandList* list,
                                      ID3D12Resource* dst,
                                      const std::vector<std::vector<BYTE>>& rowsData,
                                      ComPtr<ID3D12Resource>& uploadOut,
                                      ResultLog& log, const std::string& label,
                                      std::string& err)
    {
        const D3D12_RESOURCE_DESC rd = dst->GetDesc();
        UINT numSub = static_cast<UINT>(rd.MipLevels) * static_cast<UINT>(rd.DepthOrArraySize);
        if (numSub == 0)
        {
            numSub = 1;
        }
        std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> layouts(numSub);
        std::vector<UINT> numRows(numSub, 0);
        std::vector<UINT64> rowSizes(numSub, 0);
        UINT64 totalBytes = 0;
        device->GetCopyableFootprints(&rd, 0, numSub, 0, layouts.data(), numRows.data(),
            rowSizes.data(), &totalBytes);
        if (totalBytes == 0 || totalBytes == UINT64_MAX)
        {
            err = "GetCopyableFootprints returned invalid total size";
            return E_FAIL;
        }
        log.kv(label + "_upload_total_bytes", static_cast<unsigned long long>(totalBytes));
        for (UINT i = 0; i < numSub; ++i)
        {
            log.kv(FormatString("%s_footprint_%u_offset", label.c_str(), i),
                static_cast<unsigned long long>(layouts[i].Offset));
            log.kv(FormatString("%s_footprint_%u_row_pitch", label.c_str(), i),
                static_cast<unsigned long long>(layouts[i].Footprint.RowPitch));
            log.kv(FormatString("%s_footprint_%u_rows", label.c_str(), i),
                static_cast<unsigned long long>(numRows[i]));
            log.kv(FormatString("%s_footprint_%u_row_size", label.c_str(), i),
                static_cast<unsigned long long>(rowSizes[i]));
        }
        ComPtr<ID3D12Resource> upload;
        HRESULT hr = CreateBuffer(device, D3D12_HEAP_TYPE_UPLOAD, totalBytes,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, upload);
        if (FAILED(hr))
        {
            err = "upload buffer creation failed: " + HexHr(hr);
            return hr;
        }
        BYTE* mapped = nullptr;
        D3D12_RANGE readRange = { 0, 0 };
        hr = upload->Map(0, &readRange, reinterpret_cast<void**>(&mapped));
        if (FAILED(hr))
        {
            err = "upload buffer map failed: " + HexHr(hr);
            return hr;
        }
        memset(mapped, 0, static_cast<size_t>(totalBytes));
        for (UINT i = 0; i < numSub; ++i)
        {
            if (i >= rowsData.size() || rowsData[i].empty())
            {
                continue;
            }
            const size_t tightRowBytes = static_cast<size_t>(rowSizes[i]);
            if (rowsData[i].size() < tightRowBytes * numRows[i])
            {
                upload->Unmap(0, nullptr);
                err = FormatString("subresource %u upload bytes too small", i);
                return E_INVALIDARG;
            }
            for (UINT r = 0; r < numRows[i]; ++r)
            {
                memcpy(mapped + layouts[i].Offset + static_cast<size_t>(r) * layouts[i].Footprint.RowPitch,
                    rowsData[i].data() + static_cast<size_t>(r) * tightRowBytes, tightRowBytes);
            }
        }
        upload->Unmap(0, nullptr);
        for (UINT i = 0; i < numSub; ++i)
        {
            if (i >= rowsData.size() || rowsData[i].empty())
            {
                continue;
            }
            D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
            dstLoc.pResource = dst;
            dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dstLoc.SubresourceIndex = i;
            D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
            srcLoc.pResource = upload.Get();
            srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            srcLoc.PlacedFootprint = layouts[i];
            list->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        }
        uploadOut = upload;
        return S_OK;
    }

    void CreateTiledTextureSrv(ID3D12Device* device, const DescriptorHeap& h, UINT index,
                               ID3D12Resource* resource, DXGI_FORMAT format,
                               bool isArray, UINT arraySize)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC vd = {};
        vd.Format = format;
        vd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (isArray)
        {
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            vd.Texture2DArray.MostDetailedMip = 0;
            vd.Texture2DArray.MipLevels = static_cast<UINT>(-1);
            vd.Texture2DArray.FirstArraySlice = 0;
            vd.Texture2DArray.ArraySize = arraySize;
            vd.Texture2DArray.PlaneSlice = 0;
            vd.Texture2DArray.ResourceMinLODClamp = 0.0f;
        }
        else
        {
            vd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MostDetailedMip = 0;
            vd.Texture2D.MipLevels = static_cast<UINT>(-1);
            vd.Texture2D.PlaneSlice = 0;
            vd.Texture2D.ResourceMinLODClamp = 0.0f;
        }
        device->CreateShaderResourceView(resource, &vd, CpuHandleAt(h, index));
    }

    void CreateTiledStructuredUav(ID3D12Device* device, const DescriptorHeap& h, UINT index,
                                  ID3D12Resource* resource, UINT numElements, UINT strideBytes)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC vd = {};
        vd.Format = DXGI_FORMAT_UNKNOWN;
        vd.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        vd.Buffer.FirstElement = 0;
        vd.Buffer.NumElements = numElements;
        vd.Buffer.StructureByteStride = strideBytes;
        device->CreateUnorderedAccessView(resource, nullptr, &vd, CpuHandleAt(h, index));
    }

    void CreateTiledTextureUav(ID3D12Device* device, const DescriptorHeap& h, UINT index,
                               ID3D12Resource* resource, DXGI_FORMAT format)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC vd = {};
        vd.Format = format;
        vd.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipSlice = 0;
        vd.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(resource, nullptr, &vd, CpuHandleAt(h, index));
    }

    D3D12_STATIC_SAMPLER_DESC MakeTiledStaticSampler(D3D12_FILTER filter,
        D3D12_TEXTURE_ADDRESS_MODE address, float minLod, float maxLod)
    {
        D3D12_STATIC_SAMPLER_DESC s = {};
        s.Filter = filter;
        s.AddressU = address;
        s.AddressV = address;
        s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        s.MipLODBias = 0.0f;
        s.MaxAnisotropy = 1;
        s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        s.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        s.MinLOD = minLod;
        s.MaxLOD = maxLod;
        s.ShaderRegister = 0;
        s.RegisterSpace = 0;
        s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        return s;
    }

    HRESULT CreateTiledComputeSampleRootSignature(const D3D12Api& api, ID3D12Device* device,
        D3D12_FILTER filter, D3D12_TEXTURE_ADDRESS_MODE address, float minLod, float maxLod,
        UINT numConstants, ComPtr<ID3D12RootSignature>& out, std::string& serErr)
    {
        D3D12_DESCRIPTOR_RANGE ranges[2] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = 1;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].RegisterSpace = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = 1;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].RegisterSpace = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[3] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = numConstants;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &ranges[0];
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &ranges[1];
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC sampler = MakeTiledStaticSampler(filter, address, minLod, maxLod);
        D3D12_ROOT_SIGNATURE_DESC desc = {};
        desc.NumParameters = 3;
        desc.pParameters = params;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        return CreateRootSignature(api, device, desc, out, serErr);
    }

    HRESULT CreateTiledWriteRootSignature(const D3D12Api& api, ID3D12Device* device,
        ComPtr<ID3D12RootSignature>& out, std::string& serErr)
    {
        D3D12_DESCRIPTOR_RANGE uavRange = {};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0;
        uavRange.RegisterSpace = 0;
        uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 8;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &uavRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC desc = {};
        desc.NumParameters = 2;
        desc.pParameters = params;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        return CreateRootSignature(api, device, desc, out, serErr);
    }

    HRESULT CreateTiledGraphicsRootSignature(const D3D12Api& api, ID3D12Device* device,
        D3D12_FILTER filter, D3D12_TEXTURE_ADDRESS_MODE address, float minLod, float maxLod,
        ComPtr<ID3D12RootSignature>& out, std::string& serErr)
    {
        D3D12_DESCRIPTOR_RANGE srvRange = {};
        srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange.NumDescriptors = 1;
        srvRange.BaseShaderRegister = 0;
        srvRange.RegisterSpace = 0;
        srvRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 8;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &srvRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;

        D3D12_STATIC_SAMPLER_DESC sampler = MakeTiledStaticSampler(filter, address, minLod, maxLod);
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC desc = {};
        desc.NumParameters = 2;
        desc.pParameters = params;
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        return CreateRootSignature(api, device, desc, out, serErr);
    }

    HRESULT CreateTiledGraphicsPsoEx(ID3D12Device* device, ID3D12RootSignature* rs,
        const unsigned char* psBlob, size_t psSize, ComPtr<ID3D12PipelineState>& out)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = rs;
        d.VS.pShaderBytecode = g_sh_tiled_fullscreen_vs;
        d.VS.BytecodeLength = sizeof(g_sh_tiled_fullscreen_vs);
        d.PS.pShaderBytecode = psBlob;
        d.PS.BytecodeLength = psSize;
        for (UINT i = 0; i < 2; ++i)
        {
            d.BlendState.RenderTarget[i].BlendEnable = FALSE;
            d.BlendState.RenderTarget[i].LogicOpEnable = FALSE;
            d.BlendState.RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
            d.BlendState.RenderTarget[i].DestBlend = D3D12_BLEND_ZERO;
            d.BlendState.RenderTarget[i].BlendOp = D3D12_BLEND_OP_ADD;
            d.BlendState.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
            d.BlendState.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ZERO;
            d.BlendState.RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            d.BlendState.RenderTarget[i].LogicOp = D3D12_LOGIC_OP_NOOP;
            d.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.FrontCounterClockwise = FALSE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.RasterizerState.MultisampleEnable = FALSE;
        d.RasterizerState.AntialiasedLineEnable = FALSE;
        d.RasterizerState.ForcedSampleCount = 0;
        d.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        d.DepthStencilState.StencilEnable = FALSE;
        d.InputLayout = { nullptr, 0 };
        d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 2;
        d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.RTVFormats[1] = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.SampleDesc.Quality = 0;
        d.NodeMask = 0;
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        return device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out));
    }

    HRESULT CreateTiledGraphicsPso(ID3D12Device* device, ID3D12RootSignature* rs,
                                   ComPtr<ID3D12PipelineState>& out)
    {
        return CreateTiledGraphicsPsoEx(device, rs, g_sh_tiled_clamp_status_ps,
            sizeof(g_sh_tiled_clamp_status_ps), out);
    }

    HRESULT CreateTiledPlainGraphicsPso(ID3D12Device* device, ID3D12RootSignature* rs,
                                        ComPtr<ID3D12PipelineState>& out)
    {
        return CreateTiledGraphicsPsoEx(device, rs, g_sh_tiled_plain_ps,
            sizeof(g_sh_tiled_plain_ps), out);
    }

    struct TiledPassResult
    {
        enum Kind { Ok, DeviceRemoved, Timeout, HarnessError } kind = HarnessError;
        HRESULT hr = E_FAIL;
        float color[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        float status[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        std::string detail;
    };

    bool TiledPassFailed(const TiledPassResult& r)
    {
        return r.kind != TiledPassResult::Ok;
    }

    int FinishTiledPassFailure(ResultLog& log, const TiledPassResult& r, const char* label)
    {
        const std::string d = std::string(label) + ": " + r.detail;
        if (r.kind == TiledPassResult::DeviceRemoved)
        {
            log.set("DEVICE_REMOVED", "TDR", d);
            return FinishCase(log);
        }
        if (r.kind == TiledPassResult::Timeout)
        {
            log.set("TIMEOUT", "TDR", d);
            return FinishCase(log);
        }
        log.harness(d);
        return FinishCase(log);
    }

    TiledPassResult InitTiledReservedTexture(const Options& opts, DeviceContext& ctx, Gpu& gpu,
        ResultLog& log, ID3D12Resource* texture,
        const std::vector<std::vector<BYTE>>& subData, const char* label)
    {
        TiledPassResult r;
        ID3D12Device* dev = ctx.device.Get();
        HRESULT hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            r.detail = "command list reset: " + HexHr(hr);
            return r;
        }
        const std::string l = label;
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        ComPtr<ID3D12Resource> upload;
        std::string err;
        hr = UploadAndCopyTiledTexture(dev, gpu.list.Get(), texture, subData, upload, log, l, err);
        if (FAILED(hr))
        {
            log.kv(l + "_upload_hr", HexHr(hr));
            if (!err.empty()) log.kv(l + "_upload_error", err);
            DrainDebugMessages(log, ctx, label);
            r.hr = hr;
            r.detail = "upload/copy failed: " + HexHr(hr) + " " + err;
            return r;
        }
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv(l + "_exec_status", ExecStatusName(exec.status));
        log.kvHr(l + "_hr_exec", exec.hr);
        log.kvHr(l + "_removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, label);
        if (exec.status == ExecResult::Timeout)
        {
            r.kind = TiledPassResult::Timeout;
            r.hr = exec.hr;
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            r.kind = TiledPassResult::DeviceRemoved;
            r.hr = exec.removedReason;
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status != ExecResult::Ok)
        {
            r.detail = "execution failed: " + HexHr(exec.hr);
            return r;
        }
        r.kind = TiledPassResult::Ok;
        r.hr = S_OK;
        return r;
    }

    TiledPassResult RunTiledSamplePass(const Options& opts, DeviceContext& ctx, Gpu& gpu,
        ResultLog& log, ID3D12RootSignature* rs, ID3D12PipelineState* pso,
        bool arrayShader, UINT arraySize, ID3D12Resource* texture, DXGI_FORMAT format,
        float u, float v, float slice, float lod, bool statusCapable, const char* label)
    {
        TiledPassResult r;
        ID3D12Device* dev = ctx.device.Get();
        const std::string l = label;
        DescriptorHeap heap;
        HRESULT hr = CreateUavDescriptorHeap(dev, 2, heap);
        if (FAILED(hr))
        {
            r.detail = "descriptor heap: " + HexHr(hr);
            return r;
        }
        CreateTiledTextureSrv(dev, heap, 0, texture, format, arrayShader, arraySize);
        const UINT64 outWidth = 256;
        ComPtr<ID3D12Resource> outBuf;
        ComPtr<ID3D12Resource> readback;
        hr = CreateDefaultUavBuffer(dev, outWidth, outBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, outWidth, readback);
        if (FAILED(hr))
        {
            r.detail = "output buffer creation: " + HexHr(hr);
            return r;
        }
        CreateTiledStructuredUav(dev, heap, 1, outBuf.Get(), static_cast<UINT>(outWidth / 16u), 16);
        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            r.detail = "command list reset: " + HexHr(hr);
            return r;
        }
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        gpu.list->SetComputeRootSignature(rs);
        ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
        gpu.list->SetDescriptorHeaps(1, heaps);
        float fconst[8] = {};
        UINT numConst = 4;
        fconst[0] = u;
        fconst[1] = v;
        if (arrayShader)
        {
            fconst[2] = slice;
            fconst[3] = lod;
            numConst = 8;
        }
        else
        {
            fconst[2] = lod;
        }
        gpu.list->SetComputeRoot32BitConstants(0, numConst, fconst, 0);
        gpu.list->SetComputeRootDescriptorTable(1, GpuHandleAt(heap, 0));
        gpu.list->SetComputeRootDescriptorTable(2, GpuHandleAt(heap, 1));
        gpu.list->SetPipelineState(pso);
        gpu.list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER uav = {};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = outBuf.Get();
        gpu.list->ResourceBarrier(1, &uav);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        gpu.list->CopyBufferRegion(readback.Get(), 0, outBuf.Get(), 0, outWidth);
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COMMON);

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv(l + "_exec_status", ExecStatusName(exec.status));
        log.kvHr(l + "_hr_exec", exec.hr);
        log.kvHr(l + "_removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, label);
        if (exec.status == ExecResult::Timeout)
        {
            r.kind = TiledPassResult::Timeout;
            r.hr = exec.hr;
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            r.kind = TiledPassResult::DeviceRemoved;
            r.hr = exec.removedReason;
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status != ExecResult::Ok)
        {
            r.detail = "execution failed: " + HexHr(exec.hr);
            return r;
        }
        float raw[8] = {};
        const UINT64 readBytes = statusCapable ? sizeof(raw) : 4 * sizeof(float);
        if (!ReadBackBytes(readback.Get(), readBytes, raw))
        {
            r.detail = "readback map failed";
            return r;
        }
        memcpy(r.color, raw, sizeof(r.color));
        if (statusCapable)
        {
            memcpy(r.status, raw + 4, sizeof(r.status));
        }
        r.kind = TiledPassResult::Ok;
        r.hr = S_OK;
        return r;
    }

    TiledPassResult RunTiledLoadPass(const Options& opts, DeviceContext& ctx, Gpu& gpu,
        ResultLog& log, ID3D12RootSignature* rs, ID3D12PipelineState* pso,
        ID3D12Resource* texture, DXGI_FORMAT format, UINT x, UINT y, UINT mip, const char* label)
    {
        TiledPassResult r;
        ID3D12Device* dev = ctx.device.Get();
        const std::string l = label;
        DescriptorHeap heap;
        HRESULT hr = CreateUavDescriptorHeap(dev, 2, heap);
        if (FAILED(hr))
        {
            r.detail = "descriptor heap: " + HexHr(hr);
            return r;
        }
        CreateTiledTextureSrv(dev, heap, 0, texture, format, false, 1);
        const UINT64 outWidth = 256;
        ComPtr<ID3D12Resource> outBuf;
        ComPtr<ID3D12Resource> readback;
        hr = CreateDefaultUavBuffer(dev, outWidth, outBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, outWidth, readback);
        if (FAILED(hr))
        {
            r.detail = "output buffer creation: " + HexHr(hr);
            return r;
        }
        CreateTiledStructuredUav(dev, heap, 1, outBuf.Get(), static_cast<UINT>(outWidth / 16u), 16);
        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            r.detail = "command list reset: " + HexHr(hr);
            return r;
        }
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        gpu.list->SetComputeRootSignature(rs);
        ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
        gpu.list->SetDescriptorHeaps(1, heaps);
        UINT raw[4] = { x, y, mip, 0 };
        gpu.list->SetComputeRoot32BitConstants(0, 4, raw, 0);
        gpu.list->SetComputeRootDescriptorTable(1, GpuHandleAt(heap, 0));
        gpu.list->SetComputeRootDescriptorTable(2, GpuHandleAt(heap, 1));
        gpu.list->SetPipelineState(pso);
        gpu.list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER uav = {};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = outBuf.Get();
        gpu.list->ResourceBarrier(1, &uav);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        gpu.list->CopyBufferRegion(readback.Get(), 0, outBuf.Get(), 0, outWidth);
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
            D3D12_RESOURCE_STATE_COMMON);

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv(l + "_exec_status", ExecStatusName(exec.status));
        log.kvHr(l + "_hr_exec", exec.hr);
        log.kvHr(l + "_removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, label);
        if (exec.status == ExecResult::Timeout)
        {
            r.kind = TiledPassResult::Timeout;
            r.hr = exec.hr;
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            r.kind = TiledPassResult::DeviceRemoved;
            r.hr = exec.removedReason;
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status != ExecResult::Ok)
        {
            r.detail = "execution failed: " + HexHr(exec.hr);
            return r;
        }
        float rawOut[4] = {};
        if (!ReadBackBytes(readback.Get(), sizeof(rawOut), rawOut))
        {
            r.detail = "readback map failed";
            return r;
        }
        memcpy(r.color, rawOut, sizeof(r.color));
        r.kind = TiledPassResult::Ok;
        r.hr = S_OK;
        return r;
    }

    TiledPassResult RunTiledWritePass(const Options& opts, DeviceContext& ctx, Gpu& gpu,
        ResultLog& log, ID3D12RootSignature* rs, ID3D12PipelineState* pso,
        ID3D12Resource* texture, DXGI_FORMAT format, UINT x, UINT y,
        const float value[4], const char* label)
    {
        TiledPassResult r;
        ID3D12Device* dev = ctx.device.Get();
        const std::string l = label;
        DescriptorHeap heap;
        HRESULT hr = CreateUavDescriptorHeap(dev, 1, heap);
        if (FAILED(hr))
        {
            r.detail = "descriptor heap: " + HexHr(hr);
            return r;
        }
        CreateTiledTextureUav(dev, heap, 0, texture, format);
        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            r.detail = "command list reset: " + HexHr(hr);
            return r;
        }
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        gpu.list->SetComputeRootSignature(rs);
        ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
        gpu.list->SetDescriptorHeaps(1, heaps);
        UINT raw[8] = {};
        memcpy(raw, value, 4 * sizeof(float));
        raw[4] = x;
        raw[5] = y;
        raw[6] = 0;
        raw[7] = 0;
        gpu.list->SetComputeRoot32BitConstants(0, 8, raw, 0);
        gpu.list->SetComputeRootDescriptorTable(1, GpuHandleAt(heap, 0));
        gpu.list->SetPipelineState(pso);
        gpu.list->Dispatch(1, 1, 1);
        D3D12_RESOURCE_BARRIER uav = {};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = texture;
        gpu.list->ResourceBarrier(1, &uav);
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COMMON);

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv(l + "_exec_status", ExecStatusName(exec.status));
        log.kvHr(l + "_hr_exec", exec.hr);
        log.kvHr(l + "_removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, label);
        if (exec.status == ExecResult::Timeout)
        {
            r.kind = TiledPassResult::Timeout;
            r.hr = exec.hr;
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            r.kind = TiledPassResult::DeviceRemoved;
            r.hr = exec.removedReason;
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status != ExecResult::Ok)
        {
            r.detail = "execution failed: " + HexHr(exec.hr);
            return r;
        }
        r.kind = TiledPassResult::Ok;
        r.hr = S_OK;
        return r;
    }

    TiledPassResult RunTiledGraphicsPass(const Options& opts, DeviceContext& ctx, Gpu& gpu,
        ResultLog& log, ID3D12RootSignature* rs, ID3D12PipelineState* pso,
        ID3D12Resource* texture, DXGI_FORMAT format, float u, float v,
        float stepU, float stepV, float clampValue, const char* label)
    {
        TiledPassResult r;
        ID3D12Device* dev = ctx.device.Get();
        const std::string l = label;
        const UINT kRtSize = 4;
        const UINT kRowPitch = 256;
        const UINT kReadbackBytes = kRowPitch * kRtSize;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        hp.CreationNodeMask = 1;
        hp.VisibleNodeMask = 1;
        D3D12_RESOURCE_DESC rtDesc = {};
        rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtDesc.Width = kRtSize;
        rtDesc.Height = kRtSize;
        rtDesc.DepthOrArraySize = 1;
        rtDesc.MipLevels = 1;
        rtDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtDesc.SampleDesc.Count = 1;
        rtDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> rt0;
        ComPtr<ID3D12Resource> rt1;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rtDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt0));
        if (SUCCEEDED(hr))
        {
            hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rtDesc,
                D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&rt1));
        }
        ComPtr<ID3D12Resource> rb0;
        ComPtr<ID3D12Resource> rb1;
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kReadbackBytes, rb0);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kReadbackBytes, rb1);
        if (FAILED(hr))
        {
            r.detail = "graphics pass resources: " + HexHr(hr);
            return r;
        }
        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 2;
        ComPtr<ID3D12DescriptorHeap> rtvHeap;
        hr = dev->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap));
        if (FAILED(hr))
        {
            r.detail = "RTV heap creation: " + HexHr(hr);
            return r;
        }
        const UINT rtvInc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        D3D12_CPU_DESCRIPTOR_HANDLE rtv0 = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        D3D12_CPU_DESCRIPTOR_HANDLE rtv1 = rtv0;
        rtv1.ptr += rtvInc;
        dev->CreateRenderTargetView(rt0.Get(), nullptr, rtv0);
        dev->CreateRenderTargetView(rt1.Get(), nullptr, rtv1);

        DescriptorHeap srvHeap;
        hr = CreateUavDescriptorHeap(dev, 1, srvHeap);
        if (FAILED(hr))
        {
            r.detail = "SRV heap creation: " + HexHr(hr);
            return r;
        }
        CreateTiledTextureSrv(dev, srvHeap, 0, texture, format, false, 1);

        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            r.detail = "command list reset: " + HexHr(hr);
            return r;
        }
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        gpu.list->SetGraphicsRootSignature(rs);
        ID3D12DescriptorHeap* heaps[] = { srvHeap.heap.Get() };
        gpu.list->SetDescriptorHeaps(1, heaps);
        float consts[8] = { u, v, stepU, stepV, clampValue, 0.0f, 0.0f, 0.0f };
        gpu.list->SetGraphicsRoot32BitConstants(0, 8, consts, 0);
        gpu.list->SetGraphicsRootDescriptorTable(1, GpuHandleAt(srvHeap, 0));
        gpu.list->SetPipelineState(pso);
        D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = { rtv0, rtv1 };
        gpu.list->OMSetRenderTargets(2, rtvs, FALSE, nullptr);
        D3D12_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>(kRtSize),
            static_cast<float>(kRtSize), 0.0f, 1.0f };
        D3D12_RECT scissor = { 0, 0, static_cast<LONG>(kRtSize), static_cast<LONG>(kRtSize) };
        gpu.list->RSSetViewports(1, &viewport);
        gpu.list->RSSetScissorRects(1, &scissor);
        gpu.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        gpu.list->DrawInstanced(3, 1, 0, 0);
        Barrier(gpu.list.Get(), rt0.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        Barrier(gpu.list.Get(), rt1.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst0 = {};
        dst0.pResource = rb0.Get();
        dst0.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst0.PlacedFootprint.Offset = 0;
        dst0.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst0.PlacedFootprint.Footprint.Width = kRtSize;
        dst0.PlacedFootprint.Footprint.Height = kRtSize;
        dst0.PlacedFootprint.Footprint.Depth = 1;
        dst0.PlacedFootprint.Footprint.RowPitch = kRowPitch;
        D3D12_TEXTURE_COPY_LOCATION src0 = {};
        src0.pResource = rt0.Get();
        src0.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src0.SubresourceIndex = 0;
        gpu.list->CopyTextureRegion(&dst0, 0, 0, 0, &src0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION dst1 = dst0;
        dst1.pResource = rb1.Get();
        D3D12_TEXTURE_COPY_LOCATION src1 = {};
        src1.pResource = rt1.Get();
        src1.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src1.SubresourceIndex = 0;
        gpu.list->CopyTextureRegion(&dst1, 0, 0, 0, &src1, nullptr);
        Barrier(gpu.list.Get(), texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_COMMON);

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv(l + "_exec_status", ExecStatusName(exec.status));
        log.kvHr(l + "_hr_exec", exec.hr);
        log.kvHr(l + "_removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, label);
        if (exec.status == ExecResult::Timeout)
        {
            r.kind = TiledPassResult::Timeout;
            r.hr = exec.hr;
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            r.kind = TiledPassResult::DeviceRemoved;
            r.hr = exec.removedReason;
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status != ExecResult::Ok)
        {
            r.detail = "execution failed: " + HexHr(exec.hr);
            return r;
        }
        BYTE colorBytes[4] = {};
        BYTE statusBytes[4] = {};
        if (!ReadBackBytes(rb0.Get(), sizeof(colorBytes), colorBytes) ||
            !ReadBackBytes(rb1.Get(), sizeof(statusBytes), statusBytes))
        {
            r.detail = "readback map failed";
            return r;
        }
        for (UINT i = 0; i < 4; ++i)
        {
            r.color[i] = static_cast<float>(colorBytes[i]) / 255.0f;
            r.status[i] = static_cast<float>(statusBytes[i]) / 255.0f;
        }
        r.kind = TiledPassResult::Ok;
        r.hr = S_OK;
        return r;
    }

    bool TiledColorNear(const float c[4], float r, float g, float b, float a, float tol)
    {
        return fabsf(c[0] - r) <= tol && fabsf(c[1] - g) <= tol &&
               fabsf(c[2] - b) <= tol && fabsf(c[3] - a) <= tol;
    }

    bool TiledColorZero(const float c[4], float tol)
    {
        return fabsf(c[0]) <= tol && fabsf(c[1]) <= tol &&
               fabsf(c[2]) <= tol && fabsf(c[3]) <= tol;
    }

    // Formats without an alpha channel (BC4/BC5) decode alpha as 1.0 even for
    // an unmapped/NULL tile, so zero checks for those formats verify RGB=0 and
    // A=1 instead.
    bool TiledColorZeroAlphaOne(const float c[4], float tol)
    {
        return fabsf(c[0]) <= tol && fabsf(c[1]) <= tol &&
               fabsf(c[2]) <= tol && fabsf(c[3] - 1.0f) <= tol;
    }

    bool TiledStatusTrue(const float s[4])
    {
        return s[0] >= 0.5f;
    }

    bool TiledStatusFalse(const float s[4])
    {
        return s[0] < 0.5f;
    }

    std::string TiledColorString(const float c[4])
    {
        return FormatString("r=%.4f g=%.4f b=%.4f a=%.4f", c[0], c[1], c[2], c[3]);
    }

    int CaseTiledT1Baseline(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        TiledTextureDesc td;
        td.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.width = 256;
        td.height = 256;
        td.arraySize = 1;
        td.mipLevels = 1;
        MarkStep(log, "create_reserved");
        ComPtr<ID3D12Resource> tex;
        hr = CreateTiledReservedTexture(dev, td, tex);
        log.kvHr("hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, VerdictFromExpectation(true, cls),
                "CreateReservedResource failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo tiling;
        QueryTiledTiling(dev, tex.Get(), log, "tiling", tiling);
        if (tiling.numTiles == 0)
        {
            DestroyGpu(gpu);
            log.harness("GetResourceTiling returned 0 tiles");
            return FinishCase(log);
        }
        MarkStep(log, "create_pool");
        ComPtr<ID3D12Heap> pool;
        hr = CreateTiledTilePool(dev, tiling.numTiles, pool);
        log.kvHr("hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, VerdictFromExpectation(true, cls),
                "CreateHeap failed: " + HexHr(hr));
            return FinishCase(log);
        }
        MapTiledPrefix(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles, tiling.numTiles);

        std::vector<std::vector<BYTE>> subData(1);
        subData[0] = BuildTiledTextureBytes(td.format, 256, 256,
            [](UINT x, UINT y, float c[4])
            {
                if (x < 128 && y < 128) { c[0] = 1; c[1] = 0; c[2] = 0; }
                else if (x >= 128 && y < 128) { c[0] = 0; c[1] = 1; c[2] = 0; }
                else if (x < 128 && y >= 128) { c[0] = 0; c[1] = 0; c[2] = 1; }
                else { c[0] = 1; c[1] = 1; c[2] = 0; }
                c[3] = 1;
            });
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), subData, "init");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "init");
        }

        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            log.set(cls, VerdictFromExpectation(true, cls),
                "tiled sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> pso;
        MarkStep(log, "pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
            sizeof(g_sh_tiled_sample_plain), pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, VerdictFromExpectation(true, cls),
                "tiled sample compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        struct Quad { const char* name; float u; float v; float r; float g; float b; };
        const Quad quads[4] =
        {
            { "tl", 0.25f, 0.25f, 1.0f, 0.0f, 0.0f },
            { "tr", 0.75f, 0.25f, 0.0f, 1.0f, 0.0f },
            { "bl", 0.25f, 0.75f, 0.0f, 0.0f, 1.0f },
            { "br", 0.75f, 0.75f, 1.0f, 1.0f, 0.0f },
        };
        bool allOk = true;
        for (const Quad& q : quads)
        {
            const std::string label = std::string("sample_") + q.name;
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), false, 1,
                tex.Get(), td.format, q.u, q.v, 0.0f, 0.0f, false, label.c_str());
            if (TiledPassFailed(pass))
            {
                DestroyGpu(gpu);
                return FinishTiledPassFailure(log, pass, label.c_str());
            }
            const bool ok = TiledColorNear(pass.color, q.r, q.g, q.b, 1.0f, 0.02f);
            if (!ok) allOk = false;
            log.kv(label + "_color", TiledColorString(pass.color));
            log.kvBool(label + "_ok", ok);
        }
        DestroyGpu(gpu);
        const std::string cls = allOk ? "OK_CORRECT" : "OK_INCORRECT";
        log.set(cls, VerdictFromExpectation(true, cls),
            allOk ? "reserved 256x256 mapped tiles initialized and sampled correctly"
                  : "mapped/initialized reserved texture sampling mismatch");
        return FinishCase(log);
    }

    int CaseTiledT2NonpackedMip(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        TiledTextureDesc td;
        td.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.width = 384;
        td.height = 384;
        td.arraySize = 1;
        // 3 mips: 384 (3x3 tiles), 192 (2x2 tiles, >= one standard tile),
        // 96 (smaller than a standard tile, allowed to be packed on Tier 2).
        // The extra coarsest mip keeps sampler MaxLOD=2 within the resource's
        // mip range while leaving mip1 strictly inside the clamped range.
        td.mipLevels = 3;
        MarkStep(log, "create_reserved");
        ComPtr<ID3D12Resource> tex;
        hr = CreateTiledReservedTexture(dev, td, tex);
        log.kvHr("hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateReservedResource(384x384, 3 mips) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo tiling;
        QueryTiledTiling(dev, tex.Get(), log, "tiling", tiling);
        if (tiling.numTiles == 0)
        {
            DestroyGpu(gpu);
            log.harness("GetResourceTiling returned 0 tiles");
            return FinishCase(log);
        }
        MarkStep(log, "create_pool");
        ComPtr<ID3D12Heap> pool;
        hr = CreateTiledTilePool(dev, tiling.numTiles, pool);
        log.kvHr("hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateHeap failed: " + HexHr(hr));
            return FinishCase(log);
        }
        MapTiledPrefix(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles, tiling.numTiles);
        std::vector<std::vector<BYTE>> subData(3);
        subData[0] = BuildTiledSolidBytes(td.format, 384, 384, 1.0f, 0.0f, 0.0f, 1.0f);
        subData[1] = BuildTiledSolidBytes(td.format, 192, 192, 0.0f, 0.0f, 1.0f, 1.0f);
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), subData, "init");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "init");
        }

        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 1.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "tiled sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> pso;
        MarkStep(log, "pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
            sizeof(g_sh_tiled_sample_plain), pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "tiled sample compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> loadPso;
        MarkStep(log, "load_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_load_mip,
            sizeof(g_sh_tiled_load_mip), loadPso);
        log.kvHr("load_hr_pso", hr);
        DrainDebugMessages(log, ctx, "load_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "tiled mip-load compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), false, 1,
            tex.Get(), td.format, 0.5f, 0.5f, 0.0f, 0.0f, false, "sample_mip0");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "sample_mip0");
        }
        const bool mip0Ok = TiledColorNear(pass.color, 1.0f, 0.0f, 0.0f, 1.0f, 0.02f);
        log.kv("sample_mip0_color", TiledColorString(pass.color));
        log.kvBool("sample_mip0_ok", mip0Ok);

        // Read mip1 via SRV Load rather than a sampler LOD: direct mip
        // addressing is independent of sampler LOD filtering and isolates
        // whether mip1 is a distinct, correctly-mapped tiled subresource.
        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            tex.Get(), td.format, 96, 96, 1, "load_mip1");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "load_mip1");
        }
        const bool mip1Ok = TiledColorNear(pass.color, 0.0f, 0.0f, 1.0f, 1.0f, 0.02f);
        log.kv("load_mip1_color", TiledColorString(pass.color));
        log.kvBool("load_mip1_ok", mip1Ok);

        // Tier 2 guarantees non-packing when a mip is at least one standard
        // tile shape (mip1 is 192x192 vs 128x128). Mip2 (96x96) may legally be
        // packed, so NumPackedMips > 0 alone does not disprove Tier 2; check
        // the mip1 subresource tiling directly.
        const bool nonpacked = tiling.subresource.size() > 1 &&
            tiling.subresource[1].WidthInTiles >= 1 &&
            tiling.subresource[1].HeightInTiles >= 1;
        log.kvBool("tiling_nonpacked", nonpacked);
        log.kvBool("mip1_covers_at_least_one_tile", nonpacked);
        const bool mip2Packed = tiling.subresource.size() > 2 &&
            tiling.subresource[2].WidthInTiles == 0 &&
            tiling.subresource[2].HeightInTiles == 0;
        log.kvBool("mip2_packed", mip2Packed);
        DestroyGpu(gpu);
        const bool tier2Semantics = nonpacked && mip0Ok && mip1Ok;
        const std::string cls = tier2Semantics ? "OK_CORRECT" : "OK_INCORRECT";
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "nonpacked=%d mip0_ok=%d mip1_ok=%d packedMips=%u packedTiles=%u tiles=%u",
            nonpacked ? 1 : 0, mip0Ok ? 1 : 0, mip1Ok ? 1 : 0,
            static_cast<unsigned>(tiling.packed.NumPackedMips),
            static_cast<unsigned>(tiling.packed.NumTilesForPackedMips), tiling.numTiles));
        return FinishCase(log);
    }

    int CaseTiledT2Null(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        TiledTextureDesc td;
        td.format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.width = 128;
        td.height = 128;
        td.arraySize = 1;
        td.mipLevels = 1;
        td.flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        MarkStep(log, "create_reserved");
        ComPtr<ID3D12Resource> tex;
        hr = CreateTiledReservedTexture(dev, td, tex);
        log.kvHr("hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateReservedResource failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo tiling;
        QueryTiledTiling(dev, tex.Get(), log, "tiling", tiling);
        if (tiling.numTiles == 0)
        {
            DestroyGpu(gpu);
            log.harness("GetResourceTiling returned 0 tiles");
            return FinishCase(log);
        }
        MarkStep(log, "create_pool");
        ComPtr<ID3D12Heap> pool;
        hr = CreateTiledTilePool(dev, tiling.numTiles, pool);
        log.kvHr("hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateHeap failed: " + HexHr(hr));
            return FinishCase(log);
        }
        MapTiledPrefix(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles, tiling.numTiles);
        std::vector<std::vector<BYTE>> subData(1);
        subData[0] = BuildTiledSolidBytes(td.format, 128, 128, 0.25f, 0.5f, 0.75f, 1.0f);
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), subData, "init");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "init");
        }
        const UINT mappedTiles = tiling.numTiles > 1 ? tiling.numTiles - 1 : 0;
        MapTiledPrefix(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles, mappedTiles);
        log.kv("mapped_tiles", static_cast<unsigned long long>(mappedTiles));
        log.kv("total_tiles", static_cast<unsigned long long>(tiling.numTiles));

        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "tiled sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> pso;
        MarkStep(log, "pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
            sizeof(g_sh_tiled_sample_plain), pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "tiled sample compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        struct Quad { const char* name; float u; float v; };
        const Quad quads[4] =
        {
            { "tl", 0.25f, 0.25f },
            { "tr", 0.75f, 0.25f },
            { "bl", 0.25f, 0.75f },
            { "br", 0.75f, 0.75f },
        };
        int mappedOk = 0;
        int nullOk = 0;
        int nullQuadrant = -1;
        for (int i = 0; i < 4; ++i)
        {
            const Quad& q = quads[i];
            const std::string label = std::string("read_") + q.name;
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), false, 1,
                tex.Get(), td.format, q.u, q.v, 0.0f, 0.0f, false, label.c_str());
            if (TiledPassFailed(pass))
            {
                DestroyGpu(gpu);
                return FinishTiledPassFailure(log, pass, label.c_str());
            }
            log.kv(label + "_color", TiledColorString(pass.color));
            const bool mapped = TiledColorNear(pass.color, 0.25f, 0.5f, 0.75f, 1.0f, 0.01f);
            const bool isNull = TiledColorZero(pass.color, 0.001f);
            log.kvBool(label + "_mapped_ok", mapped);
            log.kvBool(label + "_null_ok", isNull);
            if (mapped) ++mappedOk;
            if (isNull) { ++nullOk; nullQuadrant = i; }
        }
        const bool readSemanticsOk = mappedOk == 3 && nullOk == 1;
        log.kv("null_quadrant_index", static_cast<unsigned long long>(nullQuadrant));
        log.kvBool("null_read_semantics_ok", readSemanticsOk);

        MarkStep(log, "write_root_signature");
        ComPtr<ID3D12RootSignature> writeRs;
        serErr.clear();
        hr = CreateTiledWriteRootSignature(api, dev, writeRs, serErr);
        log.kvHr("hr_write_root_signature", hr);
        if (!serErr.empty()) log.kv("write_root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "write_root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "tiled write root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> writePso;
        MarkStep(log, "write_pso");
        hr = CreateComputePso(dev, writeRs.Get(), g_sh_tiled_write, sizeof(g_sh_tiled_write), writePso);
        log.kvHr("hr_write_pso", hr);
        DrainDebugMessages(log, ctx, "write_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "tiled write compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        // Write a mapped tile (top-left, pixel 10,10) and a NULL tile
        // (bottom-right once mappedTiles == numTiles-1 for a 2x2 grid).
        const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
        const float green[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
        pass = RunTiledWritePass(opts, ctx, gpu, log, writeRs.Get(), writePso.Get(),
            tex.Get(), td.format, 10, 10, red, "write_mapped");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "write_mapped");
        }
        pass = RunTiledWritePass(opts, ctx, gpu, log, writeRs.Get(), writePso.Get(),
            tex.Get(), td.format, 74, 74, green, "write_null");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "write_null");
        }

        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), false, 1,
            tex.Get(), td.format, 10.5f / 128.0f, 10.5f / 128.0f, 0.0f, 0.0f, false,
            "read_after_write_mapped");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "read_after_write_mapped");
        }
        const bool writeMappedOk = TiledColorNear(pass.color, 1.0f, 0.0f, 0.0f, 1.0f, 0.01f);
        log.kv("read_after_write_mapped_color", TiledColorString(pass.color));
        log.kvBool("write_mapped_ok", writeMappedOk);

        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), false, 1,
            tex.Get(), td.format, 74.5f / 128.0f, 74.5f / 128.0f, 0.0f, 0.0f, false,
            "read_after_write_null");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "read_after_write_null");
        }
        const bool writeNullOk = TiledColorZero(pass.color, 0.001f);
        log.kv("read_after_write_null_color", TiledColorString(pass.color));
        log.kvBool("write_null_discarded_ok", writeNullOk);

        DestroyGpu(gpu);
        const bool tier2Semantics = readSemanticsOk && writeMappedOk && writeNullOk;
        const std::string cls = tier2Semantics ? "OK_CORRECT" : "OK_INCORRECT";
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "readNull=%d writeMapped=%d writeNullDiscard=%d mappedQuadrants=%d nullQuadrants=%d",
            readSemanticsOk ? 1 : 0, writeMappedOk ? 1 : 0, writeNullOk ? 1 : 0, mappedOk, nullOk));
        return FinishCase(log);
    }

    int CaseTiledT2ClampStatus(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }

        // --- clamp sub-test: 256x256 with mip0 red, mip1 blue ---
        TiledTextureDesc td;
        td.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.width = 256;
        td.height = 256;
        td.arraySize = 1;
        td.mipLevels = 2;
        MarkStep(log, "clamp_create_reserved");
        ComPtr<ID3D12Resource> clampTex;
        hr = CreateTiledReservedTexture(dev, td, clampTex);
        log.kvHr("hr_clamp_create_reserved", hr);
        DrainDebugMessages(log, ctx, "clamp_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateReservedResource(clamp texture) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo clampTiling;
        QueryTiledTiling(dev, clampTex.Get(), log, "clamp_tiling", clampTiling);
        MarkStep(log, "clamp_create_pool");
        ComPtr<ID3D12Heap> clampPool;
        hr = CreateTiledTilePool(dev, clampTiling.numTiles, clampPool);
        log.kvHr("hr_clamp_create_heap", hr);
        DrainDebugMessages(log, ctx, "clamp_create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateHeap(clamp pool) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        MapTiledPrefix(gpu.queue.Get(), clampTex.Get(), clampPool.Get(), clampTiling.numTiles, clampTiling.numTiles);
        std::vector<std::vector<BYTE>> clampData(2);
        clampData[0] = BuildTiledSolidBytes(td.format, 256, 256, 1.0f, 0.0f, 0.0f, 1.0f);
        clampData[1] = BuildTiledSolidBytes(td.format, 128, 128, 0.0f, 0.0f, 1.0f, 1.0f);
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, clampTex.Get(), clampData, "clamp_init");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "clamp_init");
        }

        bool clampRejected = false;
        std::string clampRejectCls;
        bool clamp0Ok = false;
        bool clamp1Ok = false;
        bool clampAllOk = false;
        bool statusRejected = false;
        std::string statusRejectCls;
        MarkStep(log, "clamp_root_signature");
        ComPtr<ID3D12RootSignature> gfxRs;
        std::string serErr;
        hr = CreateTiledGraphicsRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 1.0f, gfxRs, serErr);
        log.kvHr("hr_clamp_root_signature", hr);
        if (!serErr.empty()) log.kv("clamp_root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "clamp_root_signature");
        if (FAILED(hr))
        {
            if (IsDeviceRemovedHr(hr))
            {
                DestroyGpu(gpu);
                log.set("DEVICE_REMOVED", "TDR", "clamp root signature created device removal: " + HexHr(hr));
                return FinishCase(log);
            }
            clampRejected = true;
            clampRejectCls = "REJECT_SIG";
            log.kv("clamp_root_signature_status", "rejected");
        }
        else
        {
            ComPtr<ID3D12PipelineState> gfxPso;
            MarkStep(log, "clamp_pso");
            hr = CreateTiledGraphicsPso(dev, gfxRs.Get(), gfxPso);
            log.kvHr("hr_clamp_pso", hr);
            DrainDebugMessages(log, ctx, "clamp_pso");
            if (FAILED(hr))
            {
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", "clamp graphics PSO created device removal: " + HexHr(hr));
                    return FinishCase(log);
                }
                clampRejected = true;
                clampRejectCls = "REJECT_PSO";
                log.kv("clamp_pso_status", "rejected");
            }
            else
            {
                const float step = 1.0f / 256.0f;
                pass = RunTiledGraphicsPass(opts, ctx, gpu, log, gfxRs.Get(), gfxPso.Get(),
                    clampTex.Get(), td.format, 0.25f, 0.25f, step, step, 0.0f, "clamp_0");
                if (TiledPassFailed(pass))
                {
                    DestroyGpu(gpu);
                    return FinishTiledPassFailure(log, pass, "clamp_0");
                }
                clamp0Ok = TiledColorNear(pass.color, 1.0f, 0.0f, 0.0f, 1.0f, 0.02f) &&
                           TiledStatusTrue(pass.status);
                log.kv("clamp_0_color", TiledColorString(pass.color));
                log.kv("clamp_0_status", TiledColorString(pass.status));
                log.kvBool("clamp_0_ok", clamp0Ok);

                pass = RunTiledGraphicsPass(opts, ctx, gpu, log, gfxRs.Get(), gfxPso.Get(),
                    clampTex.Get(), td.format, 0.25f, 0.25f, step, step, 1.0f, "clamp_1");
                if (TiledPassFailed(pass))
                {
                    DestroyGpu(gpu);
                    return FinishTiledPassFailure(log, pass, "clamp_1");
                }
                clamp1Ok = TiledColorNear(pass.color, 0.0f, 0.0f, 1.0f, 1.0f, 0.02f) &&
                           TiledStatusTrue(pass.status);
                log.kv("clamp_1_color", TiledColorString(pass.color));
                log.kv("clamp_1_status", TiledColorString(pass.status));
                log.kvBool("clamp_1_ok", clamp1Ok);
                clampAllOk = clamp0Ok && clamp1Ok;
                log.kvBool("clamp_all_ok", clampAllOk);
            }
        }

        // --- status sub-test: 256x256, one of four tiles NULL ---
        TiledTextureDesc sd;
        sd.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.width = 256;
        sd.height = 256;
        sd.arraySize = 1;
        sd.mipLevels = 1;
        MarkStep(log, "status_create_reserved");
        ComPtr<ID3D12Resource> statusTex;
        hr = CreateTiledReservedTexture(dev, sd, statusTex);
        log.kvHr("hr_status_create_reserved", hr);
        DrainDebugMessages(log, ctx, "status_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateReservedResource(status texture) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo statusTiling;
        QueryTiledTiling(dev, statusTex.Get(), log, "status_tiling", statusTiling);
        MarkStep(log, "status_create_pool");
        ComPtr<ID3D12Heap> statusPool;
        hr = CreateTiledTilePool(dev, statusTiling.numTiles, statusPool);
        log.kvHr("hr_status_create_heap", hr);
        DrainDebugMessages(log, ctx, "status_create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateHeap(status pool) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        MapTiledPrefix(gpu.queue.Get(), statusTex.Get(), statusPool.Get(), statusTiling.numTiles, statusTiling.numTiles);
        std::vector<std::vector<BYTE>> statusData(1);
        statusData[0] = BuildTiledSolidBytes(sd.format, 256, 256, 0.0f, 1.0f, 0.0f, 1.0f);
        pass = InitTiledReservedTexture(opts, ctx, gpu, log, statusTex.Get(), statusData, "status_init");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "status_init");
        }
        const UINT statusMapped = statusTiling.numTiles > 1 ? statusTiling.numTiles - 1 : 0;
        MapTiledPrefix(gpu.queue.Get(), statusTex.Get(), statusPool.Get(), statusTiling.numTiles, statusMapped);
        log.kv("status_mapped_tiles", static_cast<unsigned long long>(statusMapped));
        log.kv("status_total_tiles", static_cast<unsigned long long>(statusTiling.numTiles));

        ComPtr<ID3D12RootSignature> compRs;
        MarkStep(log, "status_root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, compRs, serErr);
        log.kvHr("hr_status_root_signature", hr);
        if (!serErr.empty()) log.kv("status_root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "status_root_signature");
        int statusMappedOk = 0;
        int statusNullOk = 0;
        if (FAILED(hr))
        {
            if (IsDeviceRemovedHr(hr))
            {
                DestroyGpu(gpu);
                log.set("DEVICE_REMOVED", "TDR", "status root signature created device removal: " + HexHr(hr));
                return FinishCase(log);
            }
            statusRejected = true;
            statusRejectCls = "REJECT_SIG";
            log.kv("status_root_signature_status", "rejected");
        }
        else
        {
            ComPtr<ID3D12PipelineState> compPso;
            MarkStep(log, "status_pso");
            hr = CreateComputePso(dev, compRs.Get(), g_sh_tiled_sample, sizeof(g_sh_tiled_sample), compPso);
            log.kvHr("hr_status_pso", hr);
            DrainDebugMessages(log, ctx, "status_pso");
            if (FAILED(hr))
            {
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", "status compute PSO created device removal: " + HexHr(hr));
                    return FinishCase(log);
                }
                statusRejected = true;
                statusRejectCls = "REJECT_PSO";
                log.kv("status_pso_status", "rejected");
            }
            else
            {
                struct StatusQuad { const char* name; float u; float v; };
                const StatusQuad squads[4] =
                {
                    { "tl", 0.25f, 0.25f },
                    { "tr", 0.75f, 0.25f },
                    { "bl", 0.25f, 0.75f },
                    { "br", 0.75f, 0.75f },
                };
                for (int i = 0; i < 4; ++i)
                {
                    const std::string label = std::string("status_") + squads[i].name;
                    pass = RunTiledSamplePass(opts, ctx, gpu, log, compRs.Get(), compPso.Get(), false, 1,
                        statusTex.Get(), sd.format, squads[i].u, squads[i].v, 0.0f, 0.0f, true, label.c_str());
                    if (TiledPassFailed(pass))
                    {
                        DestroyGpu(gpu);
                        return FinishTiledPassFailure(log, pass, label.c_str());
                    }
                    log.kv(label + "_color", TiledColorString(pass.color));
                    log.kv(label + "_status", TiledColorString(pass.status));
                    const bool mapped = TiledColorNear(pass.color, 0.0f, 1.0f, 0.0f, 1.0f, 0.02f) &&
                                        TiledStatusTrue(pass.status);
                    const bool isNull = TiledColorZero(pass.color, 0.001f) && TiledStatusFalse(pass.status);
                    log.kvBool(label + "_mapped_ok", mapped);
                    log.kvBool(label + "_null_ok", isNull);
                    if (mapped) ++statusMappedOk;
                    if (isNull) ++statusNullOk;
                }
            }
        }
        const bool statusAllOk = statusMappedOk == 3 && statusNullOk == 1;
        log.kvBool("status_all_ok", statusAllOk);

        DestroyGpu(gpu);
        const bool tier2Semantics = clampAllOk && statusAllOk;
        std::string cls;
        if (clampRejected || statusRejected)
        {
            cls = clampRejected ? clampRejectCls : statusRejectCls;
            if (cls.empty()) cls = "REJECT_PSO";
        }
        else
        {
            cls = tier2Semantics ? "OK_CORRECT" : "OK_INCORRECT";
        }
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "clamp_rejected=%d status_rejected=%d clamp0=%d clamp1=%d mapped=%d null=%d",
            clampRejected ? 1 : 0, statusRejected ? 1 : 0,
            clamp0Ok ? 1 : 0, clamp1Ok ? 1 : 0, statusMappedOk, statusNullOk));
        return FinishCase(log);
    }

    int CaseTiledT2MinMax(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        TiledTextureDesc td;
        td.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.width = 128;
        td.height = 128;
        td.arraySize = 1;
        td.mipLevels = 1;
        MarkStep(log, "create_reserved");
        ComPtr<ID3D12Resource> tex;
        hr = CreateTiledReservedTexture(dev, td, tex);
        log.kvHr("hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateReservedResource failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo tiling;
        QueryTiledTiling(dev, tex.Get(), log, "tiling", tiling);
        MarkStep(log, "create_pool");
        ComPtr<ID3D12Heap> pool;
        hr = CreateTiledTilePool(dev, tiling.numTiles, pool);
        log.kvHr("hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "CreateHeap failed: " + HexHr(hr));
            return FinishCase(log);
        }
        MapTiledPrefix(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles, tiling.numTiles);
        std::vector<std::vector<BYTE>> subData(1);
        subData[0] = BuildTiledTextureBytes(td.format, 128, 128,
            [](UINT x, UINT y, float c[4])
            {
                c[0] = 0.5f; c[1] = 0.5f; c[2] = 0.5019608f; c[3] = 1.0f;
                if (x == 0 && y == 0) { c[0] = 0.0f; c[1] = 192.0f / 255.0f; }
                else if (x == 1 && y == 0) { c[0] = 64.0f / 255.0f; c[1] = 128.0f / 255.0f; }
                else if (x == 0 && y == 1) { c[0] = 128.0f / 255.0f; c[1] = 64.0f / 255.0f; }
                else if (x == 1 && y == 1) { c[0] = 192.0f / 255.0f; c[1] = 0.0f; }
                c[2] = 128.0f / 255.0f;
            });
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), subData, "init");
        if (TiledPassFailed(pass))
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, pass, "init");
        }

        struct FilterCase
        {
            const char* name;
            D3D12_FILTER filter;
            float expR;
            float expG;
        };
        const FilterCase filters[3] =
        {
            { "linear", D3D12_FILTER_MIN_MAG_MIP_LINEAR, 96.0f / 255.0f, 96.0f / 255.0f },
            { "min", D3D12_FILTER_MINIMUM_MIN_MAG_MIP_LINEAR, 0.0f, 0.0f },
            { "max", D3D12_FILTER_MAXIMUM_MIN_MAG_MIP_LINEAR, 192.0f / 255.0f, 192.0f / 255.0f },
        };
        bool linearOk = false;
        bool minOk = false;
        bool maxOk = false;
        bool anyRejected = false;
        std::string firstReject;
        for (const FilterCase& f : filters)
        {
            const std::string prefix = std::string("filter_") + f.name;
            MarkStep(log, prefix + "_root_signature");
            ComPtr<ID3D12RootSignature> rs;
            std::string serErr;
            hr = CreateTiledGraphicsRootSignature(api, dev, f.filter, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                0.0f, 0.0f, rs, serErr);
            log.kvHr(prefix + "_hr_root_signature", hr);
            if (!serErr.empty()) log.kv(prefix + "_root_signature_error", serErr);
            DrainDebugMessages(log, ctx, (prefix + "_root_signature").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
                log.kv(prefix + "_status", "root_signature_rejected");
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " root signature filtered device removal");
                    return FinishCase(log);
                }
                continue;
            }
            MarkStep(log, prefix + "_pso");
            ComPtr<ID3D12PipelineState> pso;
            hr = CreateTiledPlainGraphicsPso(dev, rs.Get(), pso);
            log.kvHr(prefix + "_hr_pso", hr);
            DrainDebugMessages(log, ctx, (prefix + "_pso").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
                log.kv(prefix + "_status", "pso_rejected");
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " PSO filtered device removal");
                    return FinishCase(log);
                }
                continue;
            }
            pass = RunTiledGraphicsPass(opts, ctx, gpu, log, rs.Get(), pso.Get(),
                tex.Get(), td.format, 1.0f / 128.0f, 1.0f / 128.0f, 0.0f, 0.0f, 0.0f, prefix.c_str());
            if (TiledPassFailed(pass))
            {
                DestroyGpu(gpu);
                return FinishTiledPassFailure(log, pass, prefix.c_str());
            }
            const bool ok = TiledColorNear(pass.color, f.expR, f.expG, 128.0f / 255.0f, 1.0f, 0.015f) &&
                            TiledStatusTrue(pass.status);
            log.kv(prefix + "_color", TiledColorString(pass.color));
            log.kv(prefix + "_status", TiledColorString(pass.status));
            log.kvBool(prefix + "_ok", ok);
            log.kv(prefix + "_expected", FormatString("r=%.4f g=%.4f b=%.4f a=1.0000",
                f.expR, f.expG, 128.0f / 255.0f));
            if (strcmp(f.name, "linear") == 0) linearOk = ok;
            else if (strcmp(f.name, "min") == 0) minOk = ok;
            else maxOk = ok;
        }
        DestroyGpu(gpu);
        if (!linearOk && !anyRejected)
        {
            log.harness("linear-filter control sample did not match expected value; test position invalid");
            return FinishCase(log);
        }
        bool allOk = false;
        std::string cls;
        if (anyRejected)
        {
            cls = firstReject.empty() ? "REJECT_PSO" : firstReject;
            if (cls == "DEVICE_REMOVED")
            {
                log.set("DEVICE_REMOVED", "TDR", "min/max filter setup removed device");
                return FinishCase(log);
            }
        }
        else
        {
            allOk = linearOk && minOk && maxOk;
            cls = allOk ? "OK_CORRECT" : "OK_INCORRECT";
        }
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString("linear=%d min=%d max=%d rejected=%d",
            linearOk ? 1 : 0, minOk ? 1 : 0, maxOk ? 1 : 0, anyRejected ? 1 : 0));
        return FinishCase(log);
    }

    int CaseTiledT2FormatsArrays(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }

        struct FormatCase
        {
            const char* name;
            DXGI_FORMAT format;
            UINT tileW;
            UINT tileH;
        };
        const FormatCase formats[3] =
        {
            { "r8g8b8a8_unorm", DXGI_FORMAT_R8G8B8A8_UNORM, 128, 128 },
            { "r16g16b16a16_float", DXGI_FORMAT_R16G16B16A16_FLOAT, 128, 64 },
            { "r32g32b32a32_float", DXGI_FORMAT_R32G32B32A32_FLOAT, 64, 64 },
        };
        bool allFormatsOk = true;
        bool anyRejected = false;
        std::string firstReject;
        bool controlMatched = false;

        for (const FormatCase& fc : formats)
        {
            const std::string prefix = std::string("fmt_") + fc.name;
            const UINT width = fc.tileW * 2;
            const UINT height = fc.tileH * 2;
            TiledTextureDesc td;
            td.format = fc.format;
            td.width = width;
            td.height = height;
            td.arraySize = 1;
            td.mipLevels = 1;
            MarkStep(log, prefix + "_create_reserved");
            ComPtr<ID3D12Resource> tex;
            hr = CreateTiledReservedTexture(dev, td, tex);
            log.kvHr(prefix + "_hr_create_reserved", hr);
            DrainDebugMessages(log, ctx, (prefix + "_create_reserved").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_ARGS";
                allFormatsOk = false;
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " CreateReservedResource removed device");
                    return FinishCase(log);
                }
                continue;
            }
            TiledTilingInfo tiling;
            QueryTiledTiling(dev, tex.Get(), log, prefix + "_tiling", tiling);
            MarkStep(log, prefix + "_create_pool");
            ComPtr<ID3D12Heap> pool;
            hr = CreateTiledTilePool(dev, tiling.numTiles, pool);
            log.kvHr(prefix + "_hr_create_heap", hr);
            DrainDebugMessages(log, ctx, (prefix + "_create_pool").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_ARGS";
                allFormatsOk = false;
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " CreateHeap removed device");
                    return FinishCase(log);
                }
                continue;
            }
            MapTiledPrefix(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles, tiling.numTiles);
            std::vector<std::vector<BYTE>> subData(1);
            subData[0] = BuildTiledTextureBytes(fc.format, width, height,
                [width, height](UINT x, UINT y, float c[4])
                {
                    c[0] = 0.25f; c[1] = 0.5f; c[2] = 0.75f; c[3] = 1.0f;
                    if (x == 0 && y == 0) { c[0] = 1.0f; c[1] = 0.0f; c[2] = 0.0f; }
                    else if (x == width - 1 && y == 0) { c[0] = 0.0f; c[1] = 1.0f; c[2] = 0.0f; }
                    else if (x == 0 && y == height - 1) { c[0] = 0.0f; c[1] = 0.0f; c[2] = 1.0f; }
                    else if (x == width - 1 && y == height - 1) { c[0] = 1.0f; c[1] = 1.0f; c[2] = 0.0f; }
                });
            TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(),
                subData, (prefix + "_init").c_str());
            if (TiledPassFailed(pass))
            {
                DestroyGpu(gpu);
                return FinishTiledPassFailure(log, pass, (prefix + "_init").c_str());
            }
            MarkStep(log, prefix + "_root_signature");
            ComPtr<ID3D12RootSignature> rs;
            std::string serErr;
            hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
                D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
            log.kvHr(prefix + "_hr_root_signature", hr);
            if (!serErr.empty()) log.kv(prefix + "_root_signature_error", serErr);
            DrainDebugMessages(log, ctx, (prefix + "_root_signature").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
                allFormatsOk = false;
                continue;
            }
            MarkStep(log, prefix + "_pso");
            ComPtr<ID3D12PipelineState> pso;
            hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
                sizeof(g_sh_tiled_sample_plain), pso);
            log.kvHr(prefix + "_hr_pso", hr);
            DrainDebugMessages(log, ctx, (prefix + "_pso").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
                allFormatsOk = false;
                continue;
            }
            // Sample corner texel centers (not the exact 0/1 address boundary)
            // so the result is deterministic across drivers and debug layers.
            const float u0 = 0.5f / static_cast<float>(width);
            const float u1 = 1.0f - 0.5f / static_cast<float>(width);
            const float v0 = 0.5f / static_cast<float>(height);
            const float v1 = 1.0f - 0.5f / static_cast<float>(height);
            struct Probe { const char* name; float u; float v; float r; float g; float b; };
            const Probe probes[5] =
            {
                { "c00", u0, v0, 1.0f, 0.0f, 0.0f },
                { "c10", u1, v0, 0.0f, 1.0f, 0.0f },
                { "c01", u0, v1, 0.0f, 0.0f, 1.0f },
                { "c11", u1, v1, 1.0f, 1.0f, 0.0f },
                { "center", 0.5f, 0.5f, 0.25f, 0.5f, 0.75f },
            };
            bool fmtOk = true;
            for (const Probe& p : probes)
            {
                const std::string label = prefix + "_" + p.name;
                pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), false, 1,
                    tex.Get(), fc.format, p.u, p.v, 0.0f, 0.0f, false, label.c_str());
                if (TiledPassFailed(pass))
                {
                    DestroyGpu(gpu);
                    return FinishTiledPassFailure(log, pass, label.c_str());
                }
                const bool ok = TiledColorNear(pass.color, p.r, p.g, p.b, 1.0f, 0.02f);
                if (!ok) fmtOk = false;
                log.kv(label + "_color", TiledColorString(pass.color));
                log.kvBool(label + "_ok", ok);
            }
            if (strcmp(fc.name, "r8g8b8a8_unorm") == 0) controlMatched = fmtOk;
            log.kvBool(prefix + "_all_ok", fmtOk);
            if (!fmtOk) allFormatsOk = false;
        }

        // --- array sub-test: 256x256x2 R8G8B8A8, only slice 0 mapped ---
        bool arrayOk = false;
        bool arrayStatusOk = false;
        bool statusRejected = false;
        std::string statusRejectCls;
        TiledTextureDesc ad;
        ad.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ad.width = 256;
        ad.height = 256;
        ad.arraySize = 2;
        ad.mipLevels = 1;
        MarkStep(log, "array_create_reserved");
        ComPtr<ID3D12Resource> arrayTex;
        hr = CreateTiledReservedTexture(dev, ad, arrayTex);
        log.kvHr("array_hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "array_create_reserved");
        if (FAILED(hr))
        {
            anyRejected = true;
            if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_ARGS";
            if (IsDeviceRemovedHr(hr))
            {
                DestroyGpu(gpu);
                log.set("DEVICE_REMOVED", "TDR", "array CreateReservedResource removed device");
                return FinishCase(log);
            }
        }
        else
        {
            TiledTilingInfo arrayTiling;
            QueryTiledTiling(dev, arrayTex.Get(), log, "array_tiling", arrayTiling);
            MarkStep(log, "array_create_pool");
            ComPtr<ID3D12Heap> arrayPool;
            hr = CreateTiledTilePool(dev, arrayTiling.numTiles, arrayPool);
            log.kvHr("array_hr_create_heap", hr);
            DrainDebugMessages(log, ctx, "array_create_pool");
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_ARGS";
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", "array CreateHeap removed device");
                    return FinishCase(log);
                }
            }
            else
            {
                MapTiledPrefix(gpu.queue.Get(), arrayTex.Get(), arrayPool.Get(),
                    arrayTiling.numTiles, arrayTiling.numTiles);
                log.kv("array_mapped_tiles", static_cast<unsigned long long>(arrayTiling.numTiles));
                log.kv("array_total_tiles", static_cast<unsigned long long>(arrayTiling.numTiles));
                std::vector<std::vector<BYTE>> arrayData(2);
                arrayData[0] = BuildTiledTextureBytes(ad.format, 256, 256,
                    [](UINT x, UINT y, float c[4])
                    {
                        c[0] = 0.25f; c[1] = 0.5f; c[2] = 0.75f; c[3] = 1.0f;
                        if (x < 128 && y < 128) { c[0] = 1.0f; c[1] = 0.0f; c[2] = 0.0f; }
                    });
                arrayData[1] = BuildTiledTextureBytes(ad.format, 256, 256,
                    [](UINT x, UINT y, float c[4])
                    {
                        c[0] = 0.0f; c[1] = 0.0f; c[2] = 1.0f; c[3] = 1.0f;
                        if (x < 128 && y < 128) { c[0] = 0.0f; c[1] = 1.0f; c[2] = 0.0f; }
                    });
                TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, arrayTex.Get(),
                    arrayData, "array_init");
                if (TiledPassFailed(pass))
                {
                    DestroyGpu(gpu);
                    return FinishTiledPassFailure(log, pass, "array_init");
                }
                MarkStep(log, "array_root_signature");
                ComPtr<ID3D12RootSignature> rs;
                std::string serErr;
                hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
                    D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 8, rs, serErr);
                log.kvHr("array_hr_root_signature", hr);
                if (!serErr.empty()) log.kv("array_root_signature_error", serErr);
                DrainDebugMessages(log, ctx, "array_root_signature");
                if (FAILED(hr))
                {
                    anyRejected = true;
                    if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
                }
                else
                {
                    MarkStep(log, "array_pso");
                    ComPtr<ID3D12PipelineState> pso;
                    hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_array_plain,
                        sizeof(g_sh_tiled_sample_array_plain), pso);
                    log.kvHr("array_hr_pso", hr);
                    DrainDebugMessages(log, ctx, "array_pso");
                    if (FAILED(hr))
                    {
                        anyRejected = true;
                        if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
                    }
                    else
                    {
                        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), true, 2,
                            arrayTex.Get(), ad.format, 0.25f, 0.25f, 0.0f, 0.0f, false, "array_slice0");
                        if (TiledPassFailed(pass))
                        {
                            DestroyGpu(gpu);
                            return FinishTiledPassFailure(log, pass, "array_slice0");
                        }
                        const bool slice0Ok = TiledColorNear(pass.color, 1.0f, 0.0f, 0.0f, 1.0f, 0.02f);
                        log.kv("array_slice0_color", TiledColorString(pass.color));
                        log.kvBool("array_slice0_ok", slice0Ok);

                        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), true, 2,
                            arrayTex.Get(), ad.format, 0.25f, 0.25f, 1.0f, 0.0f, false, "array_slice1");
                        if (TiledPassFailed(pass))
                        {
                            DestroyGpu(gpu);
                            return FinishTiledPassFailure(log, pass, "array_slice1");
                        }
                        const bool slice1GreenOk = TiledColorNear(pass.color, 0.0f, 1.0f, 0.0f, 1.0f, 0.02f);
                        log.kv("array_slice1_color", TiledColorString(pass.color));
                        log.kvBool("array_slice1_green_ok", slice1GreenOk);

                        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), true, 2,
                            arrayTex.Get(), ad.format, 0.75f, 0.75f, 1.0f, 0.0f, false, "array_slice1_far");
                        if (TiledPassFailed(pass))
                        {
                            DestroyGpu(gpu);
                            return FinishTiledPassFailure(log, pass, "array_slice1_far");
                        }
                        const bool slice1BlueOk = TiledColorNear(pass.color, 0.0f, 0.0f, 1.0f, 1.0f, 0.02f);
                        log.kv("array_slice1_far_color", TiledColorString(pass.color));
                        log.kvBool("array_slice1_far_blue_ok", slice1BlueOk);
                        arrayOk = slice0Ok && slice1GreenOk && slice1BlueOk;

                        // Tier-2 status instruction on the mapped array slices.
                        MarkStep(log, "array_status_root_signature");
                        ComPtr<ID3D12RootSignature> statusRs;
                        serErr.clear();
                        hr = CreateTiledComputeSampleRootSignature(api, dev,
                            D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
                            0.0f, 0.0f, 8, statusRs, serErr);
                        log.kvHr("array_status_hr_root_signature", hr);
                        if (!serErr.empty()) log.kv("array_status_root_signature_error", serErr);
                        DrainDebugMessages(log, ctx, "array_status_root_signature");
                        if (FAILED(hr))
                        {
                            statusRejected = true;
                            statusRejectCls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
                            log.kv("array_status_root_signature_status", "rejected");
                        }
                        else
                        {
                            MarkStep(log, "array_status_pso");
                            ComPtr<ID3D12PipelineState> statusPso;
                            hr = CreateComputePso(dev, statusRs.Get(), g_sh_tiled_sample_array,
                                sizeof(g_sh_tiled_sample_array), statusPso);
                            log.kvHr("array_status_hr_pso", hr);
                            DrainDebugMessages(log, ctx, "array_status_pso");
                            if (FAILED(hr))
                            {
                                statusRejected = true;
                                statusRejectCls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
                                log.kv("array_status_pso_status", "rejected");
                            }
                            else
                            {
                                pass = RunTiledSamplePass(opts, ctx, gpu, log, statusRs.Get(), statusPso.Get(),
                                    true, 2, arrayTex.Get(), ad.format, 0.25f, 0.25f, 1.0f, 0.0f, true,
                                    "array_slice1_status");
                                if (TiledPassFailed(pass))
                                {
                                    DestroyGpu(gpu);
                                    return FinishTiledPassFailure(log, pass, "array_slice1_status");
                                }
                                arrayStatusOk = TiledColorNear(pass.color, 0.0f, 1.0f, 0.0f, 1.0f, 0.02f) &&
                                                TiledStatusTrue(pass.status);
                                log.kv("array_slice1_status_color", TiledColorString(pass.color));
                                log.kv("array_slice1_status_status", TiledColorString(pass.status));
                                log.kvBool("array_slice1_status_ok", arrayStatusOk);
                            }
                        }
                    }
                }
            }
        }
        log.kvBool("array_all_ok", arrayOk);
        log.kvBool("array_status_ok", arrayStatusOk);
        log.kvBool("array_status_rejected", statusRejected);
        DestroyGpu(gpu);

        if (!controlMatched && !anyRejected)
        {
            log.harness("R8G8B8A8 format control failed; edge-sampling harness assumption invalid");
            return FinishCase(log);
        }
        bool allOk = false;
        std::string cls;
        if (statusRejected && statusRejectCls == "DEVICE_REMOVED")
        {
            log.set("DEVICE_REMOVED", "TDR", "array status PSO creation removed device: " + HexHr(hr));
            return FinishCase(log);
        }
        if (anyRejected)
        {
            cls = firstReject.empty() ? "REJECT_ARGS" : firstReject;
            if (cls == "DEVICE_REMOVED")
            {
                log.set("DEVICE_REMOVED", "TDR", "formats/arrays setup removed device");
                return FinishCase(log);
            }
        }
        else if (statusRejected)
        {
            cls = statusRejectCls.empty() ? "REJECT_PSO" : statusRejectCls;
        }
        else
        {
            allOk = allFormatsOk && arrayOk && arrayStatusOk;
            cls = allOk ? "OK_CORRECT" : "OK_INCORRECT";
        }
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "formats_ok=%d array_ok=%d array_status_ok=%d setup_rejected=%d status_rejected=%d",
            allFormatsOk ? 1 : 0, arrayOk ? 1 : 0, arrayStatusOk ? 1 : 0,
            anyRejected ? 1 : 0, statusRejected ? 1 : 0));
        return FinishCase(log);
    }

    // ------------------------------------------------------------------
    // BC / packed-tail / never-mapped / explicit-NULL tiled probes
    // ------------------------------------------------------------------

    // Descriptor for the coarse tail that will be mapped while the high-res
    // standard mips stay unmapped (or explicit NULL). On drivers that pack
    // small mips the whole packed tail is one region; on drivers that keep all
    // mips non-packed, the coarsest single-tile mip plays the tail role.
    struct TiledBcTailInfo
    {
        bool packed = false;
        UINT subresource = 0;
        UINT startTile = 0;
        UINT tileCount = 0;
        UINT uploadFirst = 0;
        UINT uploadLast = 0;
    };

    bool ComputeTiledBcTailInfo(const TiledTilingInfo& tiling, TiledBcTailInfo& out,
                                std::string& why)
    {
        out = TiledBcTailInfo();
        if (tiling.packed.NumPackedMips > 0 || tiling.packed.NumTilesForPackedMips > 0)
        {
            if (tiling.packed.NumPackedMips == 0 ||
                tiling.packed.NumTilesForPackedMips == 0 ||
                tiling.packed.StartTileIndexInOverallResource == UINT32_MAX ||
                tiling.subresource.empty())
            {
                why = FormatString("invalid packed mip info: mips=%u tiles=%u start=%u",
                    static_cast<unsigned>(tiling.packed.NumPackedMips),
                    static_cast<unsigned>(tiling.packed.NumTilesForPackedMips),
                    static_cast<unsigned>(tiling.packed.StartTileIndexInOverallResource));
                return false;
            }
            out.packed = true;
            out.subresource = tiling.packed.NumStandardMips;
            out.startTile = tiling.packed.StartTileIndexInOverallResource;
            out.tileCount = tiling.packed.NumTilesForPackedMips;
            out.uploadFirst = out.subresource;
            out.uploadLast = static_cast<UINT>(tiling.subresource.size() - 1);
            if (out.subresource >= tiling.subresource.size())
            {
                why = "packed tail starts beyond tiling entry count";
                return false;
            }
            return true;
        }
        for (size_t i = tiling.subresource.size(); i > 0; --i)
        {
            const UINT index = static_cast<UINT>(i - 1);
            const D3D12_SUBRESOURCE_TILING& entry = tiling.subresource[index];
            const UINT64 count = static_cast<UINT64>(entry.WidthInTiles) *
                static_cast<UINT64>(entry.HeightInTiles) *
                static_cast<UINT64>(entry.DepthInTiles);
            if (count == 1 && entry.StartTileIndexInOverallResource != UINT32_MAX)
            {
                out.packed = false;
                out.subresource = index;
                out.startTile = entry.StartTileIndexInOverallResource;
                out.tileCount = 1;
                out.uploadFirst = index;
                out.uploadLast = index;
                return true;
            }
        }
        why = "no packed tail and no single-tile coarse mip found";
        return false;
    }

    void MapTiledAllNull(ID3D12CommandQueue* queue, ID3D12Resource* resource,
                         ID3D12Heap* heap, UINT totalTiles)
    {
        if (totalTiles == 0)
        {
            return;
        }
        D3D12_TILE_RANGE_FLAGS flag = D3D12_TILE_RANGE_FLAG_NULL;
        UINT heapOffset = 0;
        UINT count = totalTiles;
        queue->UpdateTileMappings(resource, 1, nullptr, nullptr, heap, 1, &flag,
            &heapOffset, &count, D3D12_TILE_MAPPING_FLAG_NONE);
    }

    std::vector<std::vector<BYTE>> BuildBc4MipData(const TiledBcTailInfo& tail,
        UINT mipLevels, float mip0Red, float mip1Red, float tailRed)
    {
        std::vector<std::vector<BYTE>> data(mipLevels);
        for (UINT mip = 0; mip < mipLevels; ++mip)
        {
            const UINT dim = mip >= 9 ? 1u : (1024u >> mip);
            if (tail.packed)
            {
                if (mip < tail.uploadFirst || mip > tail.uploadLast)
                {
                    continue;
                }
            }
            else if (mip != tail.uploadFirst)
            {
                continue;
            }
            const float red = mip == 0 ? mip0Red : (mip == 1 ? mip1Red : tailRed);
            data[mip] = BuildTiledSolidBytes(DXGI_FORMAT_BC4_UNORM, dim, dim, red, 0.0f, 0.0f, 1.0f);
        }
        return data;
    }

    int CaseTiledT2BcMapAll(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }

        struct BcFormatCase { const char* name; DXGI_FORMAT format; };
        const BcFormatCase formats[7] =
        {
            { "bc1_unorm", DXGI_FORMAT_BC1_UNORM },
            { "bc1_unorm_srgb", DXGI_FORMAT_BC1_UNORM_SRGB },
            { "bc4_unorm", DXGI_FORMAT_BC4_UNORM },
            { "bc5_unorm", DXGI_FORMAT_BC5_UNORM },
            { "bc5_snorm", DXGI_FORMAT_BC5_SNORM },
            { "bc7_unorm", DXGI_FORMAT_BC7_UNORM },
            { "bc7_unorm_srgb", DXGI_FORMAT_BC7_UNORM_SRGB },
        };
        bool allFormatsOk = true;
        bool anyRejected = false;
        std::string firstReject;

        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        ComPtr<ID3D12PipelineState> pso;
        if (SUCCEEDED(hr))
        {
            MarkStep(log, "pso");
            hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
                sizeof(g_sh_tiled_sample_plain), pso);
            log.kvHr("hr_pso", hr);
            DrainDebugMessages(log, ctx, "pso");
        }
        if (FAILED(hr) || pso == nullptr)
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" :
                (pso == nullptr ? "REJECT_SIG" : "REJECT_PSO");
            const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
            log.set(cls, verdict, "BC map-all root signature/PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        for (const BcFormatCase& fc : formats)
        {
            const std::string prefix = std::string("fmt_") + fc.name;
            TiledTextureDesc td;
            td.format = fc.format;
            td.width = 256;
            td.height = 256;
            td.arraySize = 1;
            td.mipLevels = 1;
            MarkStep(log, prefix + "_create_reserved");
            ComPtr<ID3D12Resource> tex;
            hr = CreateTiledReservedTexture(dev, td, tex);
            log.kvHr(prefix + "_hr_create_reserved", hr);
            DrainDebugMessages(log, ctx, (prefix + "_create_reserved").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_ARGS";
                allFormatsOk = false;
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " CreateReservedResource removed device");
                    return FinishCase(log);
                }
                continue;
            }
            TiledTilingInfo tiling;
            QueryTiledTiling(dev, tex.Get(), log, prefix + "_tiling", tiling);
            if (tiling.numTiles == 0)
            {
                DestroyGpu(gpu);
                log.harness(prefix + " GetResourceTiling returned 0 tiles");
                return FinishCase(log);
            }
            MarkStep(log, prefix + "_create_pool");
            ComPtr<ID3D12Heap> pool;
            hr = CreateTiledTilePool(dev, tiling.numTiles, pool);
            log.kvHr(prefix + "_hr_create_heap", hr);
            DrainDebugMessages(log, ctx, (prefix + "_create_pool").c_str());
            if (FAILED(hr))
            {
                anyRejected = true;
                if (firstReject.empty()) firstReject = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_ARGS";
                allFormatsOk = false;
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " CreateHeap removed device");
                    return FinishCase(log);
                }
                continue;
            }
            MapTiledPrefix(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles, tiling.numTiles);
            std::vector<std::vector<BYTE>> subData(1);
            subData[0] = BuildTiledTextureBytes(fc.format, 256, 256,
                [](UINT x, UINT y, float c[4])
                {
                    if (x < 128 && y < 128) { c[0] = 1.0f; c[1] = 0.0f; c[2] = 0.0f; c[3] = 1.0f; }
                    else if (x >= 128 && y < 128) { c[0] = 0.0f; c[1] = 1.0f; c[2] = 0.0f; c[3] = 1.0f; }
                    else if (x < 128 && y >= 128) { c[0] = 0.25f; c[1] = 0.5f; c[2] = 0.75f; c[3] = 1.0f; }
                    else { c[0] = 0.75f; c[1] = 0.25f; c[2] = 0.0f; c[3] = 1.0f; }
                });
            TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(),
                subData, (prefix + "_init").c_str());
            if (TiledPassFailed(pass))
            {
                DestroyGpu(gpu);
                return FinishTiledPassFailure(log, pass, (prefix + "_init").c_str());
            }
            struct Probe { const char* name; float u; float v; float r; float g; float b; };
            const Probe probes[4] =
            {
                { "tl", 0.25f, 0.25f, 1.0f, 0.0f, 0.0f },
                { "tr", 0.75f, 0.25f, 0.0f, 1.0f, 0.0f },
                { "bl", 0.25f, 0.75f, 0.25f, 0.5f, 0.75f },
                { "br", 0.75f, 0.75f, 0.75f, 0.25f, 0.0f },
            };
            bool fmtOk = true;
            for (const Probe& p : probes)
            {
                const std::string label = prefix + "_" + p.name;
                pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), pso.Get(), false, 1,
                    tex.Get(), fc.format, p.u, p.v, 0.0f, 0.0f, false, label.c_str());
                if (TiledPassFailed(pass))
                {
                    DestroyGpu(gpu);
                    return FinishTiledPassFailure(log, pass, label.c_str());
                }
                const bool ok = TiledBlockColorNear(fc.format, pass.color,
                    p.r, p.g, p.b, 1.0f, 0.02f);
                if (!ok) fmtOk = false;
                log.kv(label + "_color", TiledColorString(pass.color));
                log.kvBool(label + "_ok", ok);
            }
            log.kvBool(prefix + "_all_ok", fmtOk);
            if (!fmtOk) allFormatsOk = false;
        }
        DestroyGpu(gpu);

        std::string cls;
        if (anyRejected)
        {
            cls = firstReject.empty() ? "REJECT_ARGS" : firstReject;
        }
        else
        {
            cls = allFormatsOk ? "OK_CORRECT" : "OK_INCORRECT";
        }
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString("bc_formats_ok=%d setup_rejected=%d",
            allFormatsOk ? 1 : 0, anyRejected ? 1 : 0));
        return FinishCase(log);
    }

    int CaseTiledT2BcPackedTail(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        auto failPass = [&](const TiledPassResult& r, const char* label) -> int
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, r, label);
        };

        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> samplePso;
        MarkStep(log, "sample_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
            sizeof(g_sh_tiled_sample_plain), samplePso);
        log.kvHr("hr_sample_pso", hr);
        DrainDebugMessages(log, ctx, "sample_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled sample compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> loadPso;
        MarkStep(log, "load_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_load_mip,
            sizeof(g_sh_tiled_load_mip), loadPso);
        log.kvHr("hr_load_pso", hr);
        DrainDebugMessages(log, ctx, "load_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled mip-load compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        TiledTextureDesc td;
        td.format = DXGI_FORMAT_BC4_UNORM;
        td.width = 1024;
        td.height = 1024;
        td.arraySize = 1;
        td.mipLevels = 9;
        log.kv("probe_format", "BC4_UNORM");
        log.kv("probe_width", "1024");
        log.kv("probe_height", "1024");
        log.kv("probe_mips", "9");

        // --- map-all control: every tile mapped, all mips uploaded ---
        MarkStep(log, "full_create_reserved");
        ComPtr<ID3D12Resource> fullTex;
        hr = CreateTiledReservedTexture(dev, td, fullTex);
        log.kvHr("full_hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "full_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "CreateReservedResource(BC4 1024x1024 mips9, full) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo fullTiling;
        QueryTiledTiling(dev, fullTex.Get(), log, "full_tiling", fullTiling);
        TiledBcTailInfo fullTail;
        std::string tailWhy;
        if (fullTiling.numTiles == 0 || !ComputeTiledBcTailInfo(fullTiling, fullTail, tailWhy))
        {
            DestroyGpu(gpu);
            log.harness("full BC4 tiling unusable: " +
                (fullTiling.numTiles == 0 ? std::string("0 tiles") : tailWhy));
            return FinishCase(log);
        }
        log.kv("full_tail_mode", fullTail.packed ? "packed" : "coarsest_mip");
        log.kv("full_tail_subresource", static_cast<unsigned long long>(fullTail.subresource));
        log.kv("full_tail_start_tile", static_cast<unsigned long long>(fullTail.startTile));
        log.kv("full_tail_tile_count", static_cast<unsigned long long>(fullTail.tileCount));
        MarkStep(log, "full_create_pool");
        ComPtr<ID3D12Heap> fullPool;
        hr = CreateTiledTilePool(dev, fullTiling.numTiles, fullPool);
        log.kvHr("full_hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "full_create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "CreateHeap(full BC4 pool) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        MapTiledPrefix(gpu.queue.Get(), fullTex.Get(), fullPool.Get(),
            fullTiling.numTiles, fullTiling.numTiles);
        std::vector<std::vector<BYTE>> fullData(9);
        for (UINT mip = 0; mip < 9; ++mip)
        {
            const UINT dim = mip >= 9 ? 1u : (1024u >> mip);
            const float red = mip == 0 ? 1.0f : (mip == 1 ? 0.5f : 0.25f);
            fullData[mip] = BuildTiledSolidBytes(DXGI_FORMAT_BC4_UNORM, dim, dim, red, 0.0f, 0.0f, 1.0f);
        }
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, fullTex.Get(),
            fullData, "full_init");
        if (TiledPassFailed(pass)) return failPass(pass, "full_init");
        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
            fullTex.Get(), td.format, 0.5f, 0.5f, 0.0f, 0.0f, false, "full_mip0_sample");
        if (TiledPassFailed(pass)) return failPass(pass, "full_mip0_sample");
        const bool fullMip0Ok = TiledBlockColorNear(DXGI_FORMAT_BC4_UNORM, pass.color,
            1.0f, 0.0f, 0.0f, 1.0f, 0.02f);
        log.kv("full_mip0_color", TiledColorString(pass.color));
        log.kvBool("full_mip0_ok", fullMip0Ok);
        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            fullTex.Get(), td.format, 1, 1, fullTail.subresource, "full_tail_load");
        if (TiledPassFailed(pass)) return failPass(pass, "full_tail_load");
        const bool fullTailOk = TiledBlockColorNear(DXGI_FORMAT_BC4_UNORM, pass.color,
            0.25f, 0.0f, 0.0f, 1.0f, 0.02f);
        log.kv("full_tail_color", TiledColorString(pass.color));
        log.kvBool("full_tail_load_ok", fullTailOk);
        const bool fullMapOk = fullMip0Ok && fullTailOk;
        log.kvBool("full_map_all_ok", fullMapOk);

        // --- tail-only mapping: only the packed tail (or coarsest mip) mapped ---
        MarkStep(log, "tail_create_reserved");
        ComPtr<ID3D12Resource> tailTex;
        hr = CreateTiledReservedTexture(dev, td, tailTex);
        log.kvHr("tail_hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "tail_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "CreateReservedResource(BC4 1024x1024 mips9, tail) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo tailTiling;
        QueryTiledTiling(dev, tailTex.Get(), log, "tail_tiling", tailTiling);
        TiledBcTailInfo tail;
        tailWhy.clear();
        if (tailTiling.numTiles == 0 || !ComputeTiledBcTailInfo(tailTiling, tail, tailWhy))
        {
            DestroyGpu(gpu);
            log.harness("tail BC4 tiling unusable: " +
                (tailTiling.numTiles == 0 ? std::string("0 tiles") : tailWhy));
            return FinishCase(log);
        }
        log.kv("tail_mode", tail.packed ? "packed" : "coarsest_mip");
        log.kv("tail_subresource", static_cast<unsigned long long>(tail.subresource));
        log.kv("tail_start_tile", static_cast<unsigned long long>(tail.startTile));
        log.kv("tail_tile_count", static_cast<unsigned long long>(tail.tileCount));
        log.kv("tail_upload_first_subresource", static_cast<unsigned long long>(tail.uploadFirst));
        log.kv("tail_upload_last_subresource", static_cast<unsigned long long>(tail.uploadLast));
        MarkStep(log, "tail_create_pool");
        ComPtr<ID3D12Heap> tailPool;
        hr = CreateTiledTilePool(dev, tailTiling.numTiles, tailPool);
        log.kvHr("tail_hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "tail_create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "CreateHeap(tail BC4 pool) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        {
            std::vector<TiledRangeMap> tailMap(1);
            tailMap[0].subresource = tail.subresource;
            tailMap[0].regionTiles = tail.tileCount;
            tailMap[0].flag = D3D12_TILE_RANGE_FLAG_NONE;
            tailMap[0].heapOffset = 0;
            UpdateTiledRanges(gpu.queue.Get(), tailTex.Get(), tailPool.Get(), tailMap);
        }
        log.kv("tail_mapped_tiles", static_cast<unsigned long long>(tail.tileCount));
        log.kv("tail_total_tiles", static_cast<unsigned long long>(tailTiling.numTiles));
        std::vector<std::vector<BYTE>> tailData = BuildBc4MipData(tail, 9, 1.0f, 0.5f, 0.25f);
        pass = InitTiledReservedTexture(opts, ctx, gpu, log, tailTex.Get(), tailData, "tail_init");
        if (TiledPassFailed(pass)) return failPass(pass, "tail_init");
        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            tailTex.Get(), td.format, 1, 1, tail.subresource, "tail_mapped_load");
        if (TiledPassFailed(pass)) return failPass(pass, "tail_mapped_load");
        const bool tailMappedOk = TiledBlockColorNear(DXGI_FORMAT_BC4_UNORM, pass.color,
            0.25f, 0.0f, 0.0f, 1.0f, 0.02f);
        log.kv("tail_mapped_load_color", TiledColorString(pass.color));
        log.kvBool("tail_mapped_load_ok", tailMappedOk);

        DestroyGpu(gpu);
        const bool ok = fullMapOk && tailMappedOk;
        const std::string cls = ok ? "OK_CORRECT" : "OK_INCORRECT";
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "full_map_ok=%d tail_mapped_ok=%d tail_mode=%s tail_tiles=%u",
            fullMapOk ? 1 : 0, tailMappedOk ? 1 : 0,
            tail.packed ? "packed" : "coarsest_mip", tail.tileCount));
        return FinishCase(log);
    }

    // Shared body for the never-mapped and explicit-NULL BC4 mip probes.
    int RunBcMipUnmappedCase(const D3D12Api& api, const Options& opts, ResultLog& log,
                             bool explicitNull, const char* caseLabel)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        log.kvBool("explicit_null_high_res", explicitNull);
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        auto failPass = [&](const TiledPassResult& r, const char* label) -> int
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, r, label);
        };

        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> samplePso;
        MarkStep(log, "sample_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
            sizeof(g_sh_tiled_sample_plain), samplePso);
        log.kvHr("hr_sample_pso", hr);
        DrainDebugMessages(log, ctx, "sample_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled sample compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> loadPso;
        MarkStep(log, "load_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_load_mip,
            sizeof(g_sh_tiled_load_mip), loadPso);
        log.kvHr("hr_load_pso", hr);
        DrainDebugMessages(log, ctx, "load_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled mip-load compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        TiledTextureDesc td;
        td.format = DXGI_FORMAT_BC4_UNORM;
        td.width = 1024;
        td.height = 1024;
        td.arraySize = 1;
        td.mipLevels = 9;
        MarkStep(log, "create_reserved");
        ComPtr<ID3D12Resource> tex;
        hr = CreateTiledReservedTexture(dev, td, tex);
        log.kvHr("hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                std::string(caseLabel) + " CreateReservedResource failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo tiling;
        QueryTiledTiling(dev, tex.Get(), log, "tiling", tiling);
        TiledBcTailInfo tail;
        std::string tailWhy;
        if (tiling.numTiles == 0 || !ComputeTiledBcTailInfo(tiling, tail, tailWhy))
        {
            DestroyGpu(gpu);
            log.harness(std::string(caseLabel) + " tiling unusable: " +
                (tiling.numTiles == 0 ? std::string("0 tiles") : tailWhy));
            return FinishCase(log);
        }
        log.kv("tail_mode", tail.packed ? "packed" : "coarsest_mip");
        log.kv("tail_subresource", static_cast<unsigned long long>(tail.subresource));
        log.kv("tail_start_tile", static_cast<unsigned long long>(tail.startTile));
        log.kv("tail_tile_count", static_cast<unsigned long long>(tail.tileCount));
        log.kv("tail_upload_first_subresource", static_cast<unsigned long long>(tail.uploadFirst));
        log.kv("tail_upload_last_subresource", static_cast<unsigned long long>(tail.uploadLast));
        MarkStep(log, "create_pool");
        ComPtr<ID3D12Heap> pool;
        hr = CreateTiledTilePool(dev, tiling.numTiles, pool);
        log.kvHr("hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                std::string(caseLabel) + " CreateHeap failed: " + HexHr(hr));
            return FinishCase(log);
        }
        if (explicitNull)
        {
            MarkStep(log, "map_all_null");
            MapTiledAllNull(gpu.queue.Get(), tex.Get(), pool.Get(), tiling.numTiles);
            log.kv("explicit_null_tiles", static_cast<unsigned long long>(tiling.numTiles));
        }
        MarkStep(log, "map_tail");
        {
            std::vector<TiledRangeMap> tailMap(1);
            tailMap[0].subresource = tail.subresource;
            tailMap[0].regionTiles = tail.tileCount;
            tailMap[0].flag = D3D12_TILE_RANGE_FLAG_NONE;
            tailMap[0].heapOffset = 0;
            UpdateTiledRanges(gpu.queue.Get(), tex.Get(), pool.Get(), tailMap);
        }
        log.kv("mapped_tiles", static_cast<unsigned long long>(tail.tileCount));
        log.kv("total_tiles", static_cast<unsigned long long>(tiling.numTiles));
        std::vector<std::vector<BYTE>> data = BuildBc4MipData(tail, 9, 1.0f, 0.5f, 0.25f);
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), data, "tail_init");
        if (TiledPassFailed(pass)) return failPass(pass, "tail_init");
        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            tex.Get(), td.format, 1, 1, tail.subresource, "tail_mapped_load");
        if (TiledPassFailed(pass)) return failPass(pass, "tail_mapped_load");
        const bool tailMappedOk = TiledBlockColorNear(DXGI_FORMAT_BC4_UNORM, pass.color,
            0.25f, 0.0f, 0.0f, 1.0f, 0.02f);
        log.kv("tail_mapped_load_color", TiledColorString(pass.color));
        log.kvBool("tail_mapped_load_ok", tailMappedOk);

        // High-res mip 0: never mapped (default) or explicit NULL depending on
        // the case. On K6000 the unmapped/NULL read is expected to TDR; on a
        // Tier 2+ driver it should return zero.
        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
            tex.Get(), td.format, 0.5f, 0.5f, 0.0f, 0.0f, false, "highres_mip0_sample");
        if (TiledPassFailed(pass)) return failPass(pass, "highres_mip0_sample");
        const bool sampleZero = TiledColorZeroAlphaOne(pass.color, 0.001f);
        log.kv("highres_mip0_sample_color", TiledColorString(pass.color));
        log.kvBool("highres_mip0_sample_zero_ok", sampleZero);

        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            tex.Get(), td.format, 10, 10, 0, "highres_mip0_load");
        if (TiledPassFailed(pass)) return failPass(pass, "highres_mip0_load");
        const bool loadZero = TiledColorZeroAlphaOne(pass.color, 0.001f);
        log.kv("highres_mip0_load_color", TiledColorString(pass.color));
        log.kvBool("highres_mip0_load_zero_ok", loadZero);

        DestroyGpu(gpu);
        const bool ok = tailMappedOk && sampleZero && loadZero;
        const std::string cls = ok ? "OK_CORRECT" : "OK_INCORRECT";
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "explicit_null=%d tail_mapped_ok=%d sample_zero_ok=%d load_zero_ok=%d tail_mode=%s",
            explicitNull ? 1 : 0, tailMappedOk ? 1 : 0, sampleZero ? 1 : 0, loadZero ? 1 : 0,
            tail.packed ? "packed" : "coarsest_mip"));
        return FinishCase(log);
    }

    // Mitigation-equivalent control for the never-mapped/NULL BC TDR: keep
    // the packed tail mapped to real content, but map all high-res standard
    // mip tiles to shared zero-filled dummy heap tile(s) instead of leaving
    // them never-mapped or NULL. No hardware NULL range is used, mirroring
    // what a proxy mapping substitution would do.
    int CaseTiledT2BcDummyMappedMip(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        const bool tier2 = tier >= static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_2);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        log.kvBool("expect_tier2_semantics", tier2);
        log.kv("null_substitution_policy", "shared_zero_filled_dummy_tile");
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        auto failPass = [&](const TiledPassResult& r, const char* label) -> int
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, r, label);
        };

        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> samplePso;
        MarkStep(log, "sample_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
            sizeof(g_sh_tiled_sample_plain), samplePso);
        log.kvHr("hr_sample_pso", hr);
        DrainDebugMessages(log, ctx, "sample_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled sample compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> loadPso;
        MarkStep(log, "load_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_load_mip,
            sizeof(g_sh_tiled_load_mip), loadPso);
        log.kvHr("hr_load_pso", hr);
        DrainDebugMessages(log, ctx, "load_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled mip-load compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        // Scratch reserved resource used to zero the shared dummy tiles.
        const UINT dummyTiles = 4;
        TiledTextureDesc zd;
        zd.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        zd.width = 256;
        zd.height = 256;
        zd.arraySize = 1;
        zd.mipLevels = 1;
        MarkStep(log, "zero_scratch_create_reserved");
        ComPtr<ID3D12Resource> zeroTex;
        hr = CreateTiledReservedTexture(dev, zd, zeroTex);
        log.kvHr("hr_zero_scratch_create_reserved", hr);
        DrainDebugMessages(log, ctx, "zero_scratch_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "CreateReservedResource(zero scratch) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo zeroTiling;
        QueryTiledTiling(dev, zeroTex.Get(), log, "zero_scratch_tiling", zeroTiling);
        if (zeroTiling.numTiles != dummyTiles)
        {
            DestroyGpu(gpu);
            log.harness(FormatString("zero scratch expected %u tiles, got %u",
                dummyTiles, zeroTiling.numTiles));
            return FinishCase(log);
        }
        std::vector<std::vector<BYTE>> zeroData(1);
        zeroData[0] = BuildTiledSolidBytes(zd.format, 256, 256, 0.0f, 0.0f, 0.0f, 0.0f);
        const UINT zeroTileW = (!zeroTiling.subresource.empty() &&
            zeroTiling.subresource[0].WidthInTiles != 0) ?
            zeroTiling.subresource[0].WidthInTiles : 2u;
        auto makeZeroScratchMap = [&](UINT dummyBase) -> std::vector<TiledRangeMap>
        {
            std::vector<TiledRangeMap> maps;
            for (UINT i = 0; i < dummyTiles; ++i)
            {
                TiledRangeMap m;
                m.x = i % zeroTileW;
                m.y = i / zeroTileW;
                m.regionTiles = 1;
                m.flag = D3D12_TILE_RANGE_FLAG_NONE;
                m.heapOffset = dummyBase + i;
                maps.push_back(m);
            }
            return maps;
        };

        TiledTextureDesc td;
        td.format = DXGI_FORMAT_BC4_UNORM;
        td.width = 1024;
        td.height = 1024;
        td.arraySize = 1;
        td.mipLevels = 9;
        log.kv("probe_format", "BC4_UNORM");
        log.kv("probe_width", "1024");
        log.kv("probe_height", "1024");
        log.kv("probe_mips", "9");
        MarkStep(log, "create_reserved");
        ComPtr<ID3D12Resource> tex;
        hr = CreateTiledReservedTexture(dev, td, tex);
        log.kvHr("hr_create_reserved", hr);
        DrainDebugMessages(log, ctx, "create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled_t2_bc_dummy_mapped_mip CreateReservedResource failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo tiling;
        QueryTiledTiling(dev, tex.Get(), log, "tiling", tiling);
        TiledBcTailInfo tail;
        std::string tailWhy;
        if (tiling.numTiles == 0 || !ComputeTiledBcTailInfo(tiling, tail, tailWhy))
        {
            DestroyGpu(gpu);
            log.harness("tiled_t2_bc_dummy_mapped_mip tiling unusable: " +
                (tiling.numTiles == 0 ? std::string("0 tiles") : tailWhy));
            return FinishCase(log);
        }
        log.kv("tail_mode", tail.packed ? "packed" : "coarsest_mip");
        log.kv("tail_subresource", static_cast<unsigned long long>(tail.subresource));
        log.kv("tail_start_tile", static_cast<unsigned long long>(tail.startTile));
        log.kv("tail_tile_count", static_cast<unsigned long long>(tail.tileCount));
        log.kv("tail_upload_first_subresource", static_cast<unsigned long long>(tail.uploadFirst));
        log.kv("tail_upload_last_subresource", static_cast<unsigned long long>(tail.uploadLast));

        const UINT poolTiles = dummyTiles + tail.tileCount;
        MarkStep(log, "create_pool");
        ComPtr<ID3D12Heap> pool;
        hr = CreateTiledTilePool(dev, poolTiles, pool);
        log.kvHr("hr_create_heap", hr);
        DrainDebugMessages(log, ctx, "create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "tiled_t2_bc_dummy_mapped_mip CreateHeap failed: " + HexHr(hr));
            return FinishCase(log);
        }
        log.kv("pool_tiles", static_cast<unsigned long long>(poolTiles));
        log.kv("dummy_tiles", static_cast<unsigned long long>(dummyTiles));
        log.kv("tail_data_heap_offset", static_cast<unsigned long long>(dummyTiles));
        log.kv("hardware_null_ranges", static_cast<unsigned long long>(0));

        // Zero the dummy tile region through the scratch resource.
        MarkStep(log, "zero_dummy");
        UpdateTiledRanges(gpu.queue.Get(), zeroTex.Get(), pool.Get(), makeZeroScratchMap(0));
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, zeroTex.Get(),
            zeroData, "dummy_zero_init");
        if (TiledPassFailed(pass)) return failPass(pass, "dummy_zero_init");

        // Map all non-tail (standard/high-res) tiles to shared dummy tile 0,
        // and the real packed tail to dedicated data tiles after the dummy.
        std::vector<TiledRangeMap> maps;
        const UINT standardExpected = tiling.numTiles > tail.tileCount ?
            tiling.numTiles - tail.tileCount : 0;
        UINT standardMapped = 0;
        const size_t subCount = tiling.subresource.size();
        for (size_t i = 0; i < subCount; ++i)
        {
            if (tail.packed)
            {
                if (i >= tail.subresource)
                {
                    continue;
                }
            }
            else if (i == tail.subresource)
            {
                continue;
            }
            const D3D12_SUBRESOURCE_TILING& st = tiling.subresource[i];
            const UINT width = st.WidthInTiles;
            const UINT height = st.HeightInTiles;
            const UINT depth = st.DepthInTiles == 0 ? 1u : st.DepthInTiles;
            if (width == 0 || height == 0 || depth == 0)
            {
                continue;
            }
            const UINT64 count64 = static_cast<UINT64>(width) * height * depth;
            if (count64 == 0 || count64 > tiling.numTiles ||
                st.StartTileIndexInOverallResource == UINT32_MAX ||
                static_cast<UINT64>(st.StartTileIndexInOverallResource) + count64 > tiling.numTiles)
            {
                DestroyGpu(gpu);
                log.harness(FormatString("subresource %u tiling unusable", static_cast<unsigned>(i)));
                return FinishCase(log);
            }
            const UINT count = static_cast<UINT>(count64);
            for (UINT idx = 0; idx < count; ++idx)
            {
                TiledRangeMap m;
                m.x = idx % width;
                m.y = (idx / width) % height;
                m.z = idx / (width * height);
                m.subresource = static_cast<UINT>(i);
                m.regionTiles = 1;
                m.flag = D3D12_TILE_RANGE_FLAG_NONE;
                m.heapOffset = 0; // shared zero-filled dummy tile
                maps.push_back(m);
                ++standardMapped;
            }
        }
        if (standardMapped != standardExpected)
        {
            DestroyGpu(gpu);
            log.harness(FormatString("standard dummy mapping covers %u of %u non-tail tiles",
                standardMapped, standardExpected));
            return FinishCase(log);
        }
        {
            TiledRangeMap tm;
            tm.subresource = tail.subresource;
            tm.regionTiles = tail.tileCount;
            tm.flag = D3D12_TILE_RANGE_FLAG_NONE;
            tm.heapOffset = dummyTiles;
            maps.push_back(tm);
        }
        MarkStep(log, "map_dummy_and_tail");
        UpdateTiledRanges(gpu.queue.Get(), tex.Get(), pool.Get(), maps);
        log.kv("standard_tiles_mapped_to_dummy", static_cast<unsigned long long>(standardMapped));
        log.kv("mapped_tiles", static_cast<unsigned long long>(standardMapped + tail.tileCount));
        log.kv("total_tiles", static_cast<unsigned long long>(tiling.numTiles));

        std::vector<std::vector<BYTE>> data = BuildBc4MipData(tail, 9, 1.0f, 0.5f, 0.25f);
        pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), data, "tail_init");
        if (TiledPassFailed(pass)) return failPass(pass, "tail_init");
        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            tex.Get(), td.format, 1, 1, tail.subresource, "tail_mapped_load");
        if (TiledPassFailed(pass)) return failPass(pass, "tail_mapped_load");
        const bool tailMappedOk = TiledBlockColorNear(DXGI_FORMAT_BC4_UNORM, pass.color,
            0.25f, 0.0f, 0.0f, 1.0f, 0.02f);
        log.kv("tail_mapped_load_color", TiledColorString(pass.color));
        log.kvBool("tail_mapped_load_ok", tailMappedOk);

        // High-res mip 0 tiles are mapped to the zero dummy tile; both the
        // sample and load paths must return zero RGB / alpha 1 without TDR.
        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
            tex.Get(), td.format, 0.5f, 0.5f, 0.0f, 0.0f, false, "highres_mip0_sample");
        if (TiledPassFailed(pass)) return failPass(pass, "highres_mip0_sample");
        const bool sampleZero = TiledColorZeroAlphaOne(pass.color, 0.001f);
        log.kv("highres_mip0_sample_color", TiledColorString(pass.color));
        log.kvBool("highres_mip0_sample_zero_ok", sampleZero);

        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            tex.Get(), td.format, 10, 10, 0, "highres_mip0_load");
        if (TiledPassFailed(pass)) return failPass(pass, "highres_mip0_load");
        const bool loadZero = TiledColorZeroAlphaOne(pass.color, 0.001f);
        log.kv("highres_mip0_load_color", TiledColorString(pass.color));
        log.kvBool("highres_mip0_load_zero_ok", loadZero);

        DestroyGpu(gpu);
        const bool ok = tailMappedOk && sampleZero && loadZero;
        const std::string cls = ok ? "OK_CORRECT" : "OK_INCORRECT";
        const std::string verdict = tier2 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "dummy_mapped=1 tail_mapped_ok=%d sample_zero_ok=%d load_zero_ok=%d "
            "tail_mode=%s standard_dummy_tiles=%u",
            tailMappedOk ? 1 : 0, sampleZero ? 1 : 0, loadZero ? 1 : 0,
            tail.packed ? "packed" : "coarsest_mip", standardMapped));
        return FinishCase(log);
    }

    int CaseTiledT2BcNeverMappedMip(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        return RunBcMipUnmappedCase(api, opts, log, false, "tiled_t2_bc_nevermapped_mip");
    }

    int CaseTiledT2BcNullMip(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        return RunBcMipUnmappedCase(api, opts, log, true, "tiled_t2_bc_null_mip");
    }

    // ------------------------------------------------------------------
    // Probe-only POC: manual NULL-range substitution with zero-filled dummy
    // tiles in the harness. No proxy hooks or resource tracking.
    // ------------------------------------------------------------------
    int CaseTiledT2DummyPoc(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const unsigned tier = static_cast<unsigned>(caps.options.TiledResourcesTier);
        log.kv("tiled_resources_tier", static_cast<unsigned long long>(tier));
        if (tier < static_cast<unsigned>(D3D12_TILED_RESOURCES_TIER_1))
        {
            log.set("SKIPPED_TILED_NOT_SUPPORTED", "SKIP",
                FormatString("TiledResourcesTier=%u", tier));
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        auto failPass = [&](const TiledPassResult& r, const char* label) -> int
        {
            DestroyGpu(gpu);
            return FinishTiledPassFailure(log, r, label);
        };

        log.kv("null_substitution_policy", "zero_filled_dummy_tile");
        log.kv("proxy_hooks_used", static_cast<unsigned long long>(0));

        // Shared root signature and plain sample/load PSOs.
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        MarkStep(log, "root_signature");
        hr = CreateTiledComputeSampleRootSignature(api, dev, D3D12_FILTER_MIN_MAG_MIP_POINT,
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP, 0.0f, 0.0f, 4, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            log.set(cls, VerdictFromExpectation(true, cls),
                "tiled sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> samplePso;
        MarkStep(log, "sample_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_sample_plain,
            sizeof(g_sh_tiled_sample_plain), samplePso);
        log.kvHr("hr_sample_pso", hr);
        DrainDebugMessages(log, ctx, "sample_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, VerdictFromExpectation(true, cls),
                "tiled sample compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }
        ComPtr<ID3D12PipelineState> loadPso;
        MarkStep(log, "load_pso");
        hr = CreateComputePso(dev, rs.Get(), g_sh_tiled_load_mip,
            sizeof(g_sh_tiled_load_mip), loadPso);
        log.kvHr("hr_load_pso", hr);
        DrainDebugMessages(log, ctx, "load_pso");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            log.set(cls, VerdictFromExpectation(true, cls),
                "tiled mip-load compute PSO failed: " + HexHr(hr));
            return FinishCase(log);
        }

        // Zero-fill scratch: 256x256 R8G8B8A8_UNORM is 4 standard 128x128
        // tiles = 4 zeroed dummy tiles. The same scratch zeros the dummy
        // region of each tile pool.
        const UINT dummyTiles = 4;
        TiledTextureDesc zd;
        zd.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        zd.width = 256;
        zd.height = 256;
        zd.arraySize = 1;
        zd.mipLevels = 1;
        MarkStep(log, "zero_scratch_create_reserved");
        ComPtr<ID3D12Resource> zeroTex;
        hr = CreateTiledReservedTexture(dev, zd, zeroTex);
        log.kvHr("hr_zero_scratch_create_reserved", hr);
        DrainDebugMessages(log, ctx, "zero_scratch_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, VerdictFromExpectation(true, cls),
                "CreateReservedResource(zero scratch) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo zeroTiling;
        QueryTiledTiling(dev, zeroTex.Get(), log, "zero_scratch_tiling", zeroTiling);
        if (zeroTiling.numTiles != dummyTiles)
        {
            DestroyGpu(gpu);
            log.harness(FormatString("zero scratch expected %u tiles, got %u",
                dummyTiles, zeroTiling.numTiles));
            return FinishCase(log);
        }
        std::vector<std::vector<BYTE>> zeroData(1);
        zeroData[0] = BuildTiledSolidBytes(zd.format, 256, 256, 0.0f, 0.0f, 0.0f, 0.0f);
        const UINT zeroTileW = (!zeroTiling.subresource.empty() &&
            zeroTiling.subresource[0].WidthInTiles != 0) ?
            zeroTiling.subresource[0].WidthInTiles : 2u;
        auto makeZeroScratchMap = [&](UINT dummyBase) -> std::vector<TiledRangeMap>
        {
            std::vector<TiledRangeMap> maps;
            for (UINT i = 0; i < dummyTiles; ++i)
            {
                TiledRangeMap m;
                m.x = i % zeroTileW;
                m.y = i / zeroTileW;
                m.regionTiles = 1;
                m.flag = D3D12_TILE_RANGE_FLAG_NONE;
                m.heapOffset = dummyBase + i;
                maps.push_back(m);
            }
            return maps;
        };

        // --- Core sub-test: 128x128 RGBA32F (4 tiles) --------------------
        TiledTextureDesc td;
        td.format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        td.width = 128;
        td.height = 128;
        td.arraySize = 1;
        td.mipLevels = 1;
        td.flags = D3D12_RESOURCE_FLAG_NONE;
        MarkStep(log, "core_create_reserved");
        ComPtr<ID3D12Resource> tex;
        hr = CreateTiledReservedTexture(dev, td, tex);
        log.kvHr("hr_core_create_reserved", hr);
        DrainDebugMessages(log, ctx, "core_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, VerdictFromExpectation(true, cls),
                "CreateReservedResource(core) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo coreTiling;
        QueryTiledTiling(dev, tex.Get(), log, "core_tiling", coreTiling);
        if (coreTiling.numTiles != 4)
        {
            DestroyGpu(gpu);
            log.harness(FormatString("core resource expected 4 tiles, got %u", coreTiling.numTiles));
            return FinishCase(log);
        }
        const UINT coreDataBase = 0;
        const UINT coreDummyBase = 4;
        const UINT coreFreshBase = 8;
        const UINT corePoolTiles = 9;
        const UINT coreTileW = (!coreTiling.subresource.empty() &&
            coreTiling.subresource[0].WidthInTiles != 0) ?
            coreTiling.subresource[0].WidthInTiles : 2u;
        auto coreMap = [&](UINT tileIndex, UINT heapOffset) -> TiledRangeMap
        {
            TiledRangeMap m;
            m.x = tileIndex % coreTileW;
            m.y = tileIndex / coreTileW;
            m.regionTiles = 1;
            m.flag = D3D12_TILE_RANGE_FLAG_NONE;
            m.heapOffset = heapOffset;
            return m;
        };
        MarkStep(log, "core_create_pool");
        ComPtr<ID3D12Heap> corePool;
        hr = CreateTiledTilePool(dev, corePoolTiles, corePool);
        log.kvHr("hr_core_create_heap", hr);
        DrainDebugMessages(log, ctx, "core_create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, VerdictFromExpectation(true, cls),
                "CreateHeap(core pool) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        log.kv("core_pool_tiles", static_cast<unsigned long long>(corePoolTiles));
        log.kv("core_dummy_heap_offset", static_cast<unsigned long long>(coreDummyBase));
        log.kv("core_fresh_heap_offset", static_cast<unsigned long long>(coreFreshBase));

        // Zero the core dummy region via the scratch resource.
        MarkStep(log, "core_zero_dummy");
        UpdateTiledRanges(gpu.queue.Get(), zeroTex.Get(), corePool.Get(),
            makeZeroScratchMap(coreDummyBase));
        TiledPassResult pass = InitTiledReservedTexture(opts, ctx, gpu, log, zeroTex.Get(),
            zeroData, "core_dummy_zero_init");
        if (TiledPassFailed(pass)) return failPass(pass, "core_dummy_zero_init");

        // Map all 4 data tiles and initialize distinct quadrant colors.
        MarkStep(log, "core_init");
        {
            std::vector<TiledRangeMap> fullMap;
            for (UINT i = 0; i < 4; ++i)
            {
                fullMap.push_back(coreMap(i, coreDataBase + i));
            }
            UpdateTiledRanges(gpu.queue.Get(), tex.Get(), corePool.Get(), fullMap);
        }
        std::vector<std::vector<BYTE>> coreData(1);
        coreData[0] = BuildTiledTextureBytes(td.format, 128, 128,
            [](UINT x, UINT y, float c[4])
            {
                if (x < 64 && y < 64) { c[0] = 0.25f; c[1] = 0.5f; c[2] = 0.75f; c[3] = 1.0f; }
                else if (x >= 64 && y < 64) { c[0] = 1.0f; c[1] = 0.0f; c[2] = 0.0f; c[3] = 1.0f; }
                else if (x < 64 && y >= 64) { c[0] = 0.0f; c[1] = 1.0f; c[2] = 0.0f; c[3] = 1.0f; }
                else { c[0] = 0.0f; c[1] = 0.0f; c[2] = 1.0f; c[3] = 1.0f; }
            });
        pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), coreData, "core_init");
        if (TiledPassFailed(pass)) return failPass(pass, "core_init");

        struct Quad { const char* name; float u; float v; };
        const Quad quads[4] =
        {
            { "tl", 0.25f, 0.25f },
            { "tr", 0.75f, 0.25f },
            { "bl", 0.25f, 0.75f },
            { "br", 0.75f, 0.75f },
        };
        const float baseColors[4][4] =
        {
            { 0.25f, 0.5f, 0.75f, 1.0f },
            { 1.0f, 0.0f, 0.0f, 1.0f },
            { 0.0f, 1.0f, 0.0f, 1.0f },
            { 0.0f, 0.0f, 1.0f, 1.0f },
        };
        const float yellow[4] = { 1.0f, 1.0f, 0.0f, 1.0f };

        MarkStep(log, "core_baseline");
        bool coreBaselineOk = true;
        for (int i = 0; i < 4; ++i)
        {
            const std::string label = std::string("core_base_") + quads[i].name;
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
                tex.Get(), td.format, quads[i].u, quads[i].v, 0.0f, 0.0f, false, label.c_str());
            if (TiledPassFailed(pass)) return failPass(pass, label.c_str());
            const bool ok = TiledColorNear(pass.color, baseColors[i][0], baseColors[i][1],
                baseColors[i][2], baseColors[i][3], 0.02f);
            log.kv(label + "_color", TiledColorString(pass.color));
            log.kvBool(label + "_ok", ok);
            coreBaselineOk = coreBaselineOk && ok;
        }
        log.kvBool("core_baseline_ok", coreBaselineOk);

        // Substitute the bottom-right tile with the zero dummy tile. The
        // mapping uses only NONE ranges; no NULL flag reaches D3D12.
        MarkStep(log, "core_substitute_dummy");
        {
            std::vector<TiledRangeMap> subMap;
            subMap.push_back(coreMap(0, coreDataBase + 0));
            subMap.push_back(coreMap(1, coreDataBase + 1));
            subMap.push_back(coreMap(2, coreDataBase + 2));
            subMap.push_back(coreMap(3, coreDummyBase));
            UpdateTiledRanges(gpu.queue.Get(), tex.Get(), corePool.Get(), subMap);
        }
        log.kv("core_substituted_null_tiles", static_cast<unsigned long long>(1));
        log.kv("core_hardware_null_ranges", static_cast<unsigned long long>(0));
        bool substituteMappedOk = true;
        bool substituteDummyZeroOk = true;
        MarkStep(log, "core_read_dummy");
        for (int i = 0; i < 4; ++i)
        {
            const std::string label = std::string("core_dummy_") + quads[i].name;
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
                tex.Get(), td.format, quads[i].u, quads[i].v, 0.0f, 0.0f, false, label.c_str());
            if (TiledPassFailed(pass)) return failPass(pass, label.c_str());
            const bool mappedOk = i == 3 ? true : TiledColorNear(pass.color, baseColors[i][0],
                baseColors[i][1], baseColors[i][2], baseColors[i][3], 0.02f);
            const bool zeroOk = i == 3 ? TiledColorZero(pass.color, 0.001f) : true;
            log.kv(label + "_color", TiledColorString(pass.color));
            if (i != 3) log.kvBool(label + "_mapped_ok", mappedOk);
            else log.kvBool(label + "_dummy_zero_ok", zeroOk);
            substituteMappedOk = substituteMappedOk && mappedOk;
            substituteDummyZeroOk = substituteDummyZeroOk && zeroOk;
        }
        log.kvBool("core_substitute_mapped_ok", substituteMappedOk);
        log.kvBool("core_substitute_dummy_zero_ok", substituteDummyZeroOk);

        // Remap tile 3 to a fresh heap tile, fill it yellow, then remap back
        // to the old data tile and verify its blue content survived.
        MarkStep(log, "core_remap_fresh");
        {
            std::vector<TiledRangeMap> remap;
            remap.push_back(coreMap(3, coreFreshBase));
            UpdateTiledRanges(gpu.queue.Get(), tex.Get(), corePool.Get(), remap);
        }
        std::vector<std::vector<BYTE>> freshData(1);
        freshData[0] = BuildTiledTextureBytes(td.format, 128, 128,
            [](UINT x, UINT y, float c[4])
            {
                if (x < 64 && y < 64) { c[0] = 0.25f; c[1] = 0.5f; c[2] = 0.75f; c[3] = 1.0f; }
                else if (x >= 64 && y < 64) { c[0] = 1.0f; c[1] = 0.0f; c[2] = 0.0f; c[3] = 1.0f; }
                else if (x < 64 && y >= 64) { c[0] = 0.0f; c[1] = 1.0f; c[2] = 0.0f; c[3] = 1.0f; }
                else { c[0] = 1.0f; c[1] = 1.0f; c[2] = 0.0f; c[3] = 1.0f; }
            });
        pass = InitTiledReservedTexture(opts, ctx, gpu, log, tex.Get(), freshData, "core_fresh_init");
        if (TiledPassFailed(pass)) return failPass(pass, "core_fresh_init");
        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
            tex.Get(), td.format, 0.75f, 0.75f, 0.0f, 0.0f, false, "core_remap_fresh_read");
        if (TiledPassFailed(pass)) return failPass(pass, "core_remap_fresh_read");
        const bool remapFreshOk = TiledColorNear(pass.color, yellow[0], yellow[1], yellow[2], yellow[3], 0.02f);
        log.kv("core_remap_fresh_color", TiledColorString(pass.color));
        log.kvBool("core_remap_fresh_ok", remapFreshOk);

        MarkStep(log, "core_remap_old");
        {
            std::vector<TiledRangeMap> remap;
            remap.push_back(coreMap(3, 3));
            UpdateTiledRanges(gpu.queue.Get(), tex.Get(), corePool.Get(), remap);
        }
        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
            tex.Get(), td.format, 0.75f, 0.75f, 0.0f, 0.0f, false, "core_remap_old_read");
        if (TiledPassFailed(pass)) return failPass(pass, "core_remap_old_read");
        const bool remapOldOk = TiledColorNear(pass.color, baseColors[3][0], baseColors[3][1],
            baseColors[3][2], baseColors[3][3], 0.02f);
        log.kv("core_remap_old_color", TiledColorString(pass.color));
        log.kvBool("core_remap_old_data_preserved_ok", remapOldOk);

        // Shared dummy-tile aliasing: tiles 1 and 3 both point at the single
        // zero dummy tile; read-only checks must stay zero and remapping tile
        // 1 must not disturb tile 3.
        MarkStep(log, "core_shared_dummy");
        {
            std::vector<TiledRangeMap> alias;
            alias.push_back(coreMap(0, coreDataBase + 0));
            alias.push_back(coreMap(1, coreDummyBase));
            alias.push_back(coreMap(2, coreDataBase + 2));
            alias.push_back(coreMap(3, coreDummyBase));
            UpdateTiledRanges(gpu.queue.Get(), tex.Get(), corePool.Get(), alias);
        }
        bool sharedReadsOk = true;
        for (int i = 0; i < 4; ++i)
        {
            const std::string label = std::string("core_shared_") + quads[i].name;
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
                tex.Get(), td.format, quads[i].u, quads[i].v, 0.0f, 0.0f, false, label.c_str());
            if (TiledPassFailed(pass)) return failPass(pass, label.c_str());
            const bool expectZero = (i == 1 || i == 3);
            const bool ok = expectZero ? TiledColorZero(pass.color, 0.001f) :
                TiledColorNear(pass.color, baseColors[i][0], baseColors[i][1],
                    baseColors[i][2], baseColors[i][3], 0.02f);
            log.kv(label + "_color", TiledColorString(pass.color));
            log.kvBool(label + "_ok", ok);
            sharedReadsOk = sharedReadsOk && ok;
        }
        log.kvBool("core_shared_dummy_reads_ok", sharedReadsOk);

        MarkStep(log, "core_shared_remap");
        {
            std::vector<TiledRangeMap> remap;
            remap.push_back(coreMap(1, coreDataBase + 1));
            UpdateTiledRanges(gpu.queue.Get(), tex.Get(), corePool.Get(), remap);
        }
        bool sharedRemapOk = true;
        for (int i = 0; i < 4; ++i)
        {
            const std::string label = std::string("core_shared_remap_") + quads[i].name;
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
                tex.Get(), td.format, quads[i].u, quads[i].v, 0.0f, 0.0f, false, label.c_str());
            if (TiledPassFailed(pass)) return failPass(pass, label.c_str());
            const bool expectZero = (i == 3);
            const bool ok = expectZero ? TiledColorZero(pass.color, 0.001f) :
                TiledColorNear(pass.color, baseColors[i][0], baseColors[i][1],
                    baseColors[i][2], baseColors[i][3], 0.02f);
            log.kv(label + "_color", TiledColorString(pass.color));
            log.kvBool(label + "_ok", ok);
            sharedRemapOk = sharedRemapOk && ok;
        }
        log.kvBool("core_shared_dummy_remap_ok", sharedRemapOk);

        const bool coreOk = coreBaselineOk && substituteMappedOk && substituteDummyZeroOk &&
            remapFreshOk && remapOldOk && sharedReadsOk && sharedRemapOk;

        // --- Mip/tiling sub-test: 384x384 R8G8B8A8, 3 mips ----------------
        TiledTextureDesc md;
        md.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        md.width = 384;
        md.height = 384;
        md.arraySize = 1;
        md.mipLevels = 3;
        MarkStep(log, "mip_create_reserved");
        ComPtr<ID3D12Resource> mipTex;
        hr = CreateTiledReservedTexture(dev, md, mipTex);
        log.kvHr("hr_mip_create_reserved", hr);
        DrainDebugMessages(log, ctx, "mip_create_reserved");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, VerdictFromExpectation(true, cls),
                "CreateReservedResource(mip) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        TiledTilingInfo mipTiling;
        QueryTiledTiling(dev, mipTex.Get(), log, "mip_tiling", mipTiling);
        if (mipTiling.numTiles == 0)
        {
            DestroyGpu(gpu);
            log.harness("mip resource GetResourceTiling returned 0 tiles");
            return FinishCase(log);
        }
        const UINT mipDataTiles = mipTiling.numTiles;
        const UINT mipDummyBase = mipDataTiles;
        auto subresourceOwnsTiles = [&](size_t sub, UINT& startTile, UINT& tileCount) -> bool
        {
            if (sub >= mipTiling.subresource.size())
            {
                return false;
            }
            const D3D12_SUBRESOURCE_TILING& st = mipTiling.subresource[sub];
            const UINT depth = st.DepthInTiles == 0 ? 1u : st.DepthInTiles;
            if (st.WidthInTiles == 0 || st.HeightInTiles == 0 || depth == 0)
            {
                return false;
            }
            const UINT64 count = static_cast<UINT64>(st.WidthInTiles) * st.HeightInTiles * depth;
            if (count == 0 || count > mipDataTiles ||
                st.StartTileIndexInOverallResource == UINT32_MAX ||
                static_cast<UINT64>(st.StartTileIndexInOverallResource) + count > mipDataTiles)
            {
                return false;
            }
            startTile = st.StartTileIndexInOverallResource;
            tileCount = static_cast<UINT>(count);
            return true;
        };
        MarkStep(log, "mip_create_pool");
        ComPtr<ID3D12Heap> mipPool;
        hr = CreateTiledTilePool(dev, mipDataTiles + dummyTiles, mipPool);
        log.kvHr("hr_mip_create_heap", hr);
        DrainDebugMessages(log, ctx, "mip_create_pool");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = ClassifyApiFailure(hr);
            log.set(cls, VerdictFromExpectation(true, cls),
                "CreateHeap(mip pool) failed: " + HexHr(hr));
            return FinishCase(log);
        }
        log.kv("mip_pool_tiles", static_cast<unsigned long long>(mipDataTiles + dummyTiles));
        log.kv("mip_dummy_heap_offset", static_cast<unsigned long long>(mipDummyBase));
        log.kv("mip_hardware_null_ranges", static_cast<unsigned long long>(0));

        // Zero the mip dummy region via the same scratch resource.
        MarkStep(log, "mip_zero_dummy");
        UpdateTiledRanges(gpu.queue.Get(), zeroTex.Get(), mipPool.Get(),
            makeZeroScratchMap(mipDummyBase));
        pass = InitTiledReservedTexture(opts, ctx, gpu, log, zeroTex.Get(),
            zeroData, "mip_dummy_zero_init");
        if (TiledPassFailed(pass)) return failPass(pass, "mip_dummy_zero_init");

        MarkStep(log, "mip_init");
        {
            std::vector<TiledRangeMap> fullMap;
            const UINT stdMips = mipTiling.packed.NumStandardMips;
            for (UINT i = 0; i < stdMips && i < mipTiling.subresource.size(); ++i)
            {
                UINT s = 0;
                UINT c = 0;
                if (!subresourceOwnsTiles(i, s, c))
                {
                    continue;
                }
                TiledRangeMap m;
                m.subresource = i;
                m.regionTiles = c;
                m.flag = D3D12_TILE_RANGE_FLAG_NONE;
                m.heapOffset = s;
                fullMap.push_back(m);
            }
            if (mipTiling.packed.NumPackedMips > 0 &&
                mipTiling.packed.NumTilesForPackedMips > 0 &&
                mipTiling.packed.StartTileIndexInOverallResource != UINT32_MAX)
            {
                TiledRangeMap m;
                m.subresource = stdMips;
                m.regionTiles = mipTiling.packed.NumTilesForPackedMips;
                m.flag = D3D12_TILE_RANGE_FLAG_NONE;
                m.heapOffset = mipTiling.packed.StartTileIndexInOverallResource;
                fullMap.push_back(m);
            }
            UINT mappedTotal = 0;
            for (size_t i = 0; i < fullMap.size(); ++i)
            {
                mappedTotal += fullMap[i].regionTiles;
            }
            log.kv("mip_full_map_regions", static_cast<unsigned long long>(fullMap.size()));
            log.kv("mip_full_map_tiles", static_cast<unsigned long long>(mappedTotal));
            if (mappedTotal != mipDataTiles)
            {
                DestroyGpu(gpu);
                log.harness(FormatString("mip full map covers %u of %u tiles",
                    mappedTotal, mipDataTiles));
                return FinishCase(log);
            }
            UpdateTiledRanges(gpu.queue.Get(), mipTex.Get(), mipPool.Get(), fullMap);
        }
        std::vector<std::vector<BYTE>> mipData(3);
        mipData[0] = BuildTiledSolidBytes(md.format, 384, 384, 1.0f, 0.0f, 0.0f, 1.0f);
        mipData[1] = BuildTiledSolidBytes(md.format, 192, 192, 0.0f, 0.0f, 1.0f, 1.0f);
        mipData[2] = BuildTiledSolidBytes(md.format, 96, 96, 0.0f, 1.0f, 0.0f, 1.0f);
        pass = InitTiledReservedTexture(opts, ctx, gpu, log, mipTex.Get(), mipData, "mip_init");
        if (TiledPassFailed(pass)) return failPass(pass, "mip_init");

        MarkStep(log, "mip_baseline");
        pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
            mipTex.Get(), md.format, 0.5f, 0.5f, 0.0f, 0.0f, false, "mip_base_mip0");
        if (TiledPassFailed(pass)) return failPass(pass, "mip_base_mip0");
        const bool mip0BaseOk = TiledColorNear(pass.color, 1.0f, 0.0f, 0.0f, 1.0f, 0.02f);
        log.kv("mip_base_mip0_color", TiledColorString(pass.color));
        log.kvBool("mip_base_mip0_ok", mip0BaseOk);
        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            mipTex.Get(), md.format, 96, 96, 1, "mip_base_mip1");
        if (TiledPassFailed(pass)) return failPass(pass, "mip_base_mip1");
        const bool mip1BaseOk = TiledColorNear(pass.color, 0.0f, 0.0f, 1.0f, 1.0f, 0.02f);
        log.kv("mip_base_mip1_color", TiledColorString(pass.color));
        log.kvBool("mip_base_mip1_ok", mip1BaseOk);
        pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
            mipTex.Get(), md.format, 48, 48, 2, "mip_base_mip2");
        if (TiledPassFailed(pass)) return failPass(pass, "mip_base_mip2");
        const bool mip2BaseOk = TiledColorNear(pass.color, 0.0f, 1.0f, 0.0f, 1.0f, 0.02f);
        log.kv("mip_base_mip2_color", TiledColorString(pass.color));
        log.kvBool("mip_base_mip2_ok", mip2BaseOk);
        const bool mipBaselineOk = mip0BaseOk && mip1BaseOk && mip2BaseOk;
        log.kvBool("mip_baseline_ok", mipBaselineOk);

        // Separate (non-packed) mip1 range: applicable on Intel Tier 3.
        UINT mip1Start = 0;
        UINT mip1Count = 0;
        UINT mip2Start = 0;
        UINT mip2Count = 0;
        const bool mip1Separate = subresourceOwnsTiles(1, mip1Start, mip1Count);
        const bool mip2Separate = subresourceOwnsTiles(2, mip2Start, mip2Count);
        if (mip2Separate)
        {
            log.kv("mip2_start_tile", static_cast<unsigned long long>(mip2Start));
            log.kv("mip2_tile_count", static_cast<unsigned long long>(mip2Count));
        }
        bool mip1SeparateDummyOk = false;
        bool mip1SeparateRemapOk = false;
        if (mip1Separate)
        {
            log.kv("mip1_start_tile", static_cast<unsigned long long>(mip1Start));
            log.kv("mip1_tile_count", static_cast<unsigned long long>(mip1Count));
            if (mip1Count > dummyTiles)
            {
                DestroyGpu(gpu);
                log.harness(FormatString("mip1 needs %u dummy tiles, only %u available",
                    mip1Count, dummyTiles));
                return FinishCase(log);
            }
            MarkStep(log, "mip1_substitute_dummy");
            {
                std::vector<TiledRangeMap> subMap(1);
                subMap[0].subresource = 1;
                subMap[0].regionTiles = mip1Count;
                subMap[0].flag = D3D12_TILE_RANGE_FLAG_NONE;
                subMap[0].heapOffset = mipDummyBase;
                UpdateTiledRanges(gpu.queue.Get(), mipTex.Get(), mipPool.Get(), subMap);
            }
            log.kv("mip1_substituted_null_tiles", static_cast<unsigned long long>(mip1Count));
            pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
                mipTex.Get(), md.format, 96, 96, 1, "mip1_dummy_load");
            if (TiledPassFailed(pass)) return failPass(pass, "mip1_dummy_load");
            const bool dummyZero = TiledColorZero(pass.color, 0.001f);
            log.kv("mip1_dummy_color", TiledColorString(pass.color));
            log.kvBool("mip1_dummy_zero_ok", dummyZero);
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
                mipTex.Get(), md.format, 0.5f, 0.5f, 0.0f, 0.0f, false, "mip1_dummy_mip0");
            if (TiledPassFailed(pass)) return failPass(pass, "mip1_dummy_mip0");
            const bool mip0StillRed = TiledColorNear(pass.color, 1.0f, 0.0f, 0.0f, 1.0f, 0.02f);
            log.kv("mip1_dummy_mip0_color", TiledColorString(pass.color));
            log.kvBool("mip1_dummy_mip0_ok", mip0StillRed);
            pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
                mipTex.Get(), md.format, 48, 48, 2, "mip1_dummy_mip2");
            if (TiledPassFailed(pass)) return failPass(pass, "mip1_dummy_mip2");
            const bool mip2StillGreen = TiledColorNear(pass.color, 0.0f, 1.0f, 0.0f, 1.0f, 0.02f);
            log.kv("mip1_dummy_mip2_color", TiledColorString(pass.color));
            log.kvBool("mip1_dummy_mip2_ok", mip2StillGreen);
            mip1SeparateDummyOk = dummyZero && mip0StillRed && mip2StillGreen;

            MarkStep(log, "mip1_remap");
            {
                std::vector<TiledRangeMap> remap(1);
                remap[0].subresource = 1;
                remap[0].regionTiles = mip1Count;
                remap[0].flag = D3D12_TILE_RANGE_FLAG_NONE;
                remap[0].heapOffset = mip1Start;
                UpdateTiledRanges(gpu.queue.Get(), mipTex.Get(), mipPool.Get(), remap);
            }
            pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
                mipTex.Get(), md.format, 96, 96, 1, "mip1_remap_load");
            if (TiledPassFailed(pass)) return failPass(pass, "mip1_remap_load");
            const bool restored = TiledColorNear(pass.color, 0.0f, 0.0f, 1.0f, 1.0f, 0.02f);
            log.kv("mip1_remap_color", TiledColorString(pass.color));
            log.kvBool("mip1_remap_ok", restored);
            mip1SeparateRemapOk = restored;
        }
        log.kvBool("mip1_separate_applicable", mip1Separate);
        log.kvBool("mip2_separate_applicable", mip2Separate);
        const bool mipSeparateOk = !mip1Separate || (mip1SeparateDummyOk && mip1SeparateRemapOk);
        log.kvBool("mip_separate_ok", mipSeparateOk);

        // Packed mip tail range: applicable on K6000 native Tier 1 and the
        // Tier 2 overlay (both pack mip1+mip2 into a 4-tile packed chunk).
        const UINT packedTiles = mipTiling.packed.NumTilesForPackedMips;
        const UINT packedStart = mipTiling.packed.StartTileIndexInOverallResource;
        const bool mipPacked = mipTiling.packed.NumPackedMips > 0 && packedTiles > 0;
        bool mipPackedDummyOk = false;
        bool mipPackedRemapOk = false;
        if (mipPacked)
        {
            if (packedTiles > dummyTiles || packedStart == UINT32_MAX ||
                static_cast<UINT64>(packedStart) + packedTiles > mipDataTiles)
            {
                DestroyGpu(gpu);
                log.harness(FormatString("packed tail range invalid: start=%u tiles=%u dummy=%u",
                    packedStart, packedTiles, dummyTiles));
                return FinishCase(log);
            }
            log.kv("mip_packed_start_tile", static_cast<unsigned long long>(packedStart));
            log.kv("mip_packed_tile_count", static_cast<unsigned long long>(packedTiles));
            const bool mip1Packed = !mip1Separate;
            MarkStep(log, "packed_substitute_dummy");
            {
                std::vector<TiledRangeMap> subMap(1);
                subMap[0].subresource = mipTiling.packed.NumStandardMips;
                subMap[0].regionTiles = packedTiles;
                subMap[0].flag = D3D12_TILE_RANGE_FLAG_NONE;
                subMap[0].heapOffset = mipDummyBase;
                UpdateTiledRanges(gpu.queue.Get(), mipTex.Get(), mipPool.Get(), subMap);
            }
            log.kv("mip_packed_substituted_null_tiles", static_cast<unsigned long long>(packedTiles));
            pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
                mipTex.Get(), md.format, 96, 96, 1, "packed_dummy_mip1");
            if (TiledPassFailed(pass)) return failPass(pass, "packed_dummy_mip1");
            const bool mip1DummyCheck = mip1Packed ? TiledColorZero(pass.color, 0.001f) :
                TiledColorNear(pass.color, 0.0f, 0.0f, 1.0f, 1.0f, 0.02f);
            log.kv("packed_dummy_mip1_color", TiledColorString(pass.color));
            log.kvBool("packed_dummy_mip1_ok", mip1DummyCheck);
            pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
                mipTex.Get(), md.format, 48, 48, 2, "packed_dummy_mip2");
            if (TiledPassFailed(pass)) return failPass(pass, "packed_dummy_mip2");
            const bool mip2Packed = !mip2Separate;
            const bool mip2DummyCheck = mip2Packed ? TiledColorZero(pass.color, 0.001f) :
                TiledColorNear(pass.color, 0.0f, 1.0f, 0.0f, 1.0f, 0.02f);
            log.kv("packed_dummy_mip2_color", TiledColorString(pass.color));
            log.kvBool("packed_dummy_mip2_ok", mip2DummyCheck);
            pass = RunTiledSamplePass(opts, ctx, gpu, log, rs.Get(), samplePso.Get(), false, 1,
                mipTex.Get(), md.format, 0.5f, 0.5f, 0.0f, 0.0f, false, "packed_dummy_mip0");
            if (TiledPassFailed(pass)) return failPass(pass, "packed_dummy_mip0");
            const bool mip0StillRed = TiledColorNear(pass.color, 1.0f, 0.0f, 0.0f, 1.0f, 0.02f);
            log.kv("packed_dummy_mip0_color", TiledColorString(pass.color));
            log.kvBool("packed_dummy_mip0_ok", mip0StillRed);
            mipPackedDummyOk = mip1DummyCheck && mip2DummyCheck && mip0StillRed;

            MarkStep(log, "packed_remap");
            {
                std::vector<TiledRangeMap> remap(1);
                remap[0].subresource = mipTiling.packed.NumStandardMips;
                remap[0].regionTiles = packedTiles;
                remap[0].flag = D3D12_TILE_RANGE_FLAG_NONE;
                remap[0].heapOffset = packedStart;
                UpdateTiledRanges(gpu.queue.Get(), mipTex.Get(), mipPool.Get(), remap);
            }
            pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
                mipTex.Get(), md.format, 96, 96, 1, "packed_remap_mip1");
            if (TiledPassFailed(pass)) return failPass(pass, "packed_remap_mip1");
            const bool mip1Restored = TiledColorNear(pass.color, 0.0f, 0.0f, 1.0f, 1.0f, 0.02f);
            log.kv("packed_remap_mip1_color", TiledColorString(pass.color));
            log.kvBool("packed_remap_mip1_ok", mip1Restored);
            pass = RunTiledLoadPass(opts, ctx, gpu, log, rs.Get(), loadPso.Get(),
                mipTex.Get(), md.format, 48, 48, 2, "packed_remap_mip2");
            if (TiledPassFailed(pass)) return failPass(pass, "packed_remap_mip2");
            const bool mip2Restored = TiledColorNear(pass.color, 0.0f, 1.0f, 0.0f, 1.0f, 0.02f);
            log.kv("packed_remap_mip2_color", TiledColorString(pass.color));
            log.kvBool("packed_remap_mip2_ok", mip2Restored);
            mipPackedRemapOk = mip1Restored && mip2Restored;
        }
        log.kvBool("packed_applicable", mipPacked);
        const bool mipPackedOk = !mipPacked || (mipPackedDummyOk && mipPackedRemapOk);
        log.kvBool("packed_ok", mipPackedOk);

        const bool mipOk = mipBaselineOk && mipSeparateOk && mipPackedOk;
        const bool pocOk = coreOk && mipOk;
        const std::string cls = pocOk ? "OK_CORRECT" : "OK_INCORRECT";
        const std::string verdict = VerdictFromExpectation(true, cls);
        DestroyGpu(gpu);
        log.set(cls, verdict, FormatString(
            "nullDummyRead=%d remap=%d sharedAlias=%d mipBaseline=%d mipSeparate=%d(present=%d) mipPacked=%d(present=%d)",
            substituteDummyZeroOk ? 1 : 0,
            (remapFreshOk && remapOldOk) ? 1 : 0,
            (sharedReadsOk && sharedRemapOk) ? 1 : 0,
            mipBaselineOk ? 1 : 0,
            mipSeparateOk ? 1 : 0, mip1Separate ? 1 : 0,
            mipPackedOk ? 1 : 0, mipPacked ? 1 : 0));
        return FinishCase(log);
    }

    // ------------------------------------------------------------------
    // FL 12_0 mandatory raster rows: UAV-only forced sample count and
    // target-independent rasterization (TIR).
    // ------------------------------------------------------------------

    struct Fl12PassResult
    {
        enum Kind { Ok, DeviceRemoved, Timeout, HarnessError } kind = HarnessError;
        HRESULT hr = E_FAIL;
        UINT values[16] = {};
        std::string detail;
    };

    int FinishFl12PassFailure(ResultLog& log, const Fl12PassResult& r, const char* label)
    {
        const std::string d = std::string(label) + ": " + r.detail;
        if (r.kind == Fl12PassResult::DeviceRemoved)
        {
            log.set("DEVICE_REMOVED", "TDR", d);
            return FinishCase(log);
        }
        if (r.kind == Fl12PassResult::Timeout)
        {
            log.set("TIMEOUT", "TDR", d);
            return FinishCase(log);
        }
        log.harness(d);
        return FinishCase(log);
    }

    HRESULT CreateFl12RasterRootSignature(const D3D12Api& api, ID3D12Device* device,
        ComPtr<ID3D12RootSignature>& out, std::string& serErr)
    {
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        param.Constants.ShaderRegister = 0;
        param.Constants.RegisterSpace = 0;
        param.Constants.Num32BitValues = 4;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC desc = {};
        desc.NumParameters = 1;
        desc.pParameters = &param;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        return CreateRootSignature(api, device, desc, out, serErr);
    }

    HRESULT CreateFl12UavSamplesRootSignature(const D3D12Api& api, ID3D12Device* device,
        ComPtr<ID3D12RootSignature>& out, std::string& serErr)
    {
        D3D12_DESCRIPTOR_RANGE uavRange = {};
        uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uavRange.NumDescriptors = 1;
        uavRange.BaseShaderRegister = 0;
        uavRange.RegisterSpace = 0;
        uavRange.OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;

        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants.ShaderRegister = 0;
        params[0].Constants.RegisterSpace = 0;
        params[0].Constants.Num32BitValues = 4;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &uavRange;
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC desc = {};
        desc.NumParameters = 2;
        desc.pParameters = params;
        desc.NumStaticSamplers = 0;
        desc.pStaticSamplers = nullptr;
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        return CreateRootSignature(api, device, desc, out, serErr);
    }

    HRESULT CreateFl12RasterPso(ID3D12Device* device, ID3D12RootSignature* rs,
        const unsigned char* psBlob, size_t psSize, UINT forcedSampleCount,
        UINT numRenderTargets, DXGI_FORMAT rtvFormat, ComPtr<ID3D12PipelineState>& out)
    {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = rs;
        d.VS.pShaderBytecode = g_sh_fl12_raster_vs;
        d.VS.BytecodeLength = sizeof(g_sh_fl12_raster_vs);
        d.PS.pShaderBytecode = psBlob;
        d.PS.BytecodeLength = psSize;
        for (UINT i = 0; i < 2; ++i)
        {
            d.BlendState.RenderTarget[i].BlendEnable = FALSE;
            d.BlendState.RenderTarget[i].LogicOpEnable = FALSE;
            d.BlendState.RenderTarget[i].SrcBlend = D3D12_BLEND_ONE;
            d.BlendState.RenderTarget[i].DestBlend = D3D12_BLEND_ZERO;
            d.BlendState.RenderTarget[i].BlendOp = D3D12_BLEND_OP_ADD;
            d.BlendState.RenderTarget[i].SrcBlendAlpha = D3D12_BLEND_ONE;
            d.BlendState.RenderTarget[i].DestBlendAlpha = D3D12_BLEND_ZERO;
            d.BlendState.RenderTarget[i].BlendOpAlpha = D3D12_BLEND_OP_ADD;
            d.BlendState.RenderTarget[i].LogicOp = D3D12_LOGIC_OP_NOOP;
            d.BlendState.RenderTarget[i].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.FrontCounterClockwise = FALSE;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.RasterizerState.MultisampleEnable = FALSE;
        d.RasterizerState.AntialiasedLineEnable = FALSE;
        d.RasterizerState.ForcedSampleCount = forcedSampleCount;
        d.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        d.DepthStencilState.DepthEnable = FALSE;
        d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
        d.DepthStencilState.StencilEnable = FALSE;
        d.InputLayout = { nullptr, 0 };
        d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = numRenderTargets;
        if (numRenderTargets > 0)
        {
            d.RTVFormats[0] = rtvFormat;
        }
        d.DSVFormat = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        d.SampleDesc.Quality = 0;
        d.NodeMask = 0;
        d.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
        return device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&out));
    }

    Fl12PassResult RunFl12TirPass(const Options& opts, DeviceContext& ctx, Gpu& gpu, ResultLog& log,
        ID3D12RootSignature* rs, ID3D12PipelineState* pso, float xMax, UINT vertexCount, const char* label)
    {
        Fl12PassResult r;
        ID3D12Device* dev = ctx.device.Get();
        const std::string l = label;
        const UINT kRowPitch = 256;

        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        hp.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        hp.CreationNodeMask = 1;
        hp.VisibleNodeMask = 1;

        D3D12_RESOURCE_DESC rtDesc = {};
        rtDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rtDesc.Width = 1;
        rtDesc.Height = 1;
        rtDesc.DepthOrArraySize = 1;
        rtDesc.MipLevels = 1;
        rtDesc.Format = DXGI_FORMAT_R32_UINT;
        rtDesc.SampleDesc.Count = 1;
        rtDesc.SampleDesc.Quality = 0;
        rtDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        rtDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;

        D3D12_CLEAR_VALUE clearValue = {};
        clearValue.Format = DXGI_FORMAT_R32_UINT;
        clearValue.Color[0] = 0.0f;
        clearValue.Color[1] = 0.0f;
        clearValue.Color[2] = 0.0f;
        clearValue.Color[3] = 0.0f;

        ComPtr<ID3D12Resource> rt;
        ComPtr<ID3D12Resource> rb;
        HRESULT hr = dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rtDesc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &clearValue, IID_PPV_ARGS(&rt));
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kRowPitch, rb);
        if (FAILED(hr))
        {
            r.detail = "TIR pass resources: " + HexHr(hr);
            return r;
        }

        D3D12_DESCRIPTOR_HEAP_DESC rtvHeapDesc = {};
        rtvHeapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        rtvHeapDesc.NumDescriptors = 1;
        ComPtr<ID3D12DescriptorHeap> rtvHeap;
        hr = dev->CreateDescriptorHeap(&rtvHeapDesc, IID_PPV_ARGS(&rtvHeap));
        if (FAILED(hr))
        {
            r.detail = "TIR RTV heap: " + HexHr(hr);
            return r;
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvHeap->GetCPUDescriptorHandleForHeapStart();
        dev->CreateRenderTargetView(rt.Get(), nullptr, rtv);

        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            r.detail = "command list reset: " + HexHr(hr);
            return r;
        }
        gpu.list->SetGraphicsRootSignature(rs);
        float consts[4] = { xMax, 0.0f, 0.0f, 0.0f };
        gpu.list->SetGraphicsRoot32BitConstants(0, 4, consts, 0);
        gpu.list->SetPipelineState(pso);
        gpu.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        D3D12_VIEWPORT viewport = { 0.0f, 0.0f, 1.0f, 1.0f, 0.0f, 1.0f };
        D3D12_RECT scissor = { 0, 0, 1, 1 };
        gpu.list->RSSetViewports(1, &viewport);
        gpu.list->RSSetScissorRects(1, &scissor);
        gpu.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const float clear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        gpu.list->ClearRenderTargetView(rtv, clear, 0, nullptr);
        gpu.list->DrawInstanced(vertexCount, 1, 0, 0);
        Barrier(gpu.list.Get(), rt.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_SOURCE);

        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = rb.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Offset = 0;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_UINT;
        dst.PlacedFootprint.Footprint.Width = 1;
        dst.PlacedFootprint.Footprint.Height = 1;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = kRowPitch;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = rt.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv(l + "_exec_status", ExecStatusName(exec.status));
        log.kvHr(l + "_hr_exec", exec.hr);
        log.kvHr(l + "_removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, label);
        if (exec.status == ExecResult::Timeout)
        {
            r.kind = Fl12PassResult::Timeout;
            r.hr = exec.hr;
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            r.kind = Fl12PassResult::DeviceRemoved;
            r.hr = exec.removedReason;
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status != ExecResult::Ok)
        {
            r.detail = "execution failed: " + HexHr(exec.hr);
            return r;
        }
        UINT coverage = 0;
        if (!ReadBackBytes(rb.Get(), sizeof(coverage), &coverage))
        {
            r.detail = "readback map failed";
            return r;
        }
        r.values[0] = coverage;
        r.kind = Fl12PassResult::Ok;
        r.hr = S_OK;
        return r;
    }

    Fl12PassResult RunFl12UavSamplesPass(const Options& opts, DeviceContext& ctx, Gpu& gpu, ResultLog& log,
        ID3D12RootSignature* rs, ID3D12PipelineState* pso, const char* label)
    {
        Fl12PassResult r;
        ID3D12Device* dev = ctx.device.Get();
        const std::string l = label;
        const UINT kPixelCount = 16;
        const UINT kOutBytes = kPixelCount * sizeof(UINT);

        DescriptorHeap heap;
        HRESULT hr = CreateUavDescriptorHeap(dev, 1, heap);
        if (FAILED(hr))
        {
            r.detail = "descriptor heap: " + HexHr(hr);
            return r;
        }
        ComPtr<ID3D12Resource> outBuf;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12Resource> upload;
        hr = CreateDefaultUavBuffer(dev, 256, outBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, 256, readback);
        UINT sentinel[kPixelCount];
        for (UINT i = 0; i < kPixelCount; ++i)
        {
            sentinel[i] = 0xDEADBEEFu;
        }
        if (SUCCEEDED(hr)) hr = CreateUploadBuffer(dev, sentinel, sizeof(sentinel), upload);
        if (FAILED(hr))
        {
            r.detail = "UAV sample buffers: " + HexHr(hr);
            return r;
        }
        CreateTiledStructuredUav(dev, heap, 0, outBuf.Get(), kPixelCount, sizeof(UINT));

        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (FAILED(hr))
        {
            r.detail = "command list reset: " + HexHr(hr);
            return r;
        }
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COMMON,
            D3D12_RESOURCE_STATE_COPY_DEST);
        gpu.list->CopyBufferRegion(outBuf.Get(), 0, upload.Get(), 0, kOutBytes);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        gpu.list->SetGraphicsRootSignature(rs);
        ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
        gpu.list->SetDescriptorHeaps(1, heaps);
        float consts[4] = { 1.0f, 0.0f, 0.0f, 0.0f };
        gpu.list->SetGraphicsRoot32BitConstants(0, 4, consts, 0);
        gpu.list->SetGraphicsRootDescriptorTable(1, GpuHandleAt(heap, 0));
        gpu.list->SetPipelineState(pso);
        gpu.list->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
        D3D12_VIEWPORT viewport = { 0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f };
        D3D12_RECT scissor = { 0, 0, 4, 4 };
        gpu.list->RSSetViewports(1, &viewport);
        gpu.list->RSSetScissorRects(1, &scissor);
        gpu.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        gpu.list->DrawInstanced(3, 1, 0, 0);
        D3D12_RESOURCE_BARRIER uav = {};
        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        uav.UAV.pResource = outBuf.Get();
        gpu.list->ResourceBarrier(1, &uav);
        Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        gpu.list->CopyBufferRegion(readback.Get(), 0, outBuf.Get(), 0, kOutBytes);

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv(l + "_exec_status", ExecStatusName(exec.status));
        log.kvHr(l + "_hr_exec", exec.hr);
        log.kvHr(l + "_removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, label);
        if (exec.status == ExecResult::Timeout)
        {
            r.kind = Fl12PassResult::Timeout;
            r.hr = exec.hr;
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            r.kind = Fl12PassResult::DeviceRemoved;
            r.hr = exec.removedReason;
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status != ExecResult::Ok)
        {
            r.detail = "execution failed: " + HexHr(exec.hr);
            return r;
        }
        if (!ReadBackBytes(readback.Get(), kOutBytes, r.values))
        {
            r.detail = "readback map failed";
            return r;
        }
        r.kind = Fl12PassResult::Ok;
        r.hr = S_OK;
        return r;
    }

    UINT Fl12ExpectedMask(UINT forcedSampleCount)
    {
        if (forcedSampleCount <= 1)
        {
            return 1u;
        }
        return (1u << forcedSampleCount) - 1u;
    }

    int CaseFl12UavForcedSamples(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const bool fl12 = caps.maxFeatureLevel >= D3D_FEATURE_LEVEL_12_0;
        const UINT requiredMax = fl12 ? 16u : 8u;
        log.kv("max_feature_level_gate", WideToUtf8(FeatureLevelToName(caps.maxFeatureLevel).c_str()));
        log.kvBool("expect_fl12_rows", fl12);
        log.kv("required_max_forced_samples", static_cast<unsigned long long>(requiredMax));

        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        hr = CreateFl12UavSamplesRootSignature(api, dev, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            log.set(cls, fl12 ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "UAV-only sample root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }

        const UINT counts[5] = { 0, 1, 4, 8, 16 };
        bool baselineOk = false;
        bool okByCount[5] = {};
        bool rejectedByCount[5] = {};
        bool wrongByCount[5] = {};
        std::string firstReject;
        UINT maxCorrect = 0;
        for (int i = 0; i < 5; ++i)
        {
            const UINT fsc = counts[i];
            const std::string prefix = FormatString("fsc_%u", fsc);
            MarkStep(log, prefix + "_pso");
            ComPtr<ID3D12PipelineState> pso;
            hr = CreateFl12RasterPso(dev, rs.Get(), g_sh_fl12_uav_samples_ps,
                sizeof(g_sh_fl12_uav_samples_ps), fsc, 0, DXGI_FORMAT_UNKNOWN, pso);
            log.kvHr(prefix + "_hr_pso", hr);
            DrainDebugMessages(log, ctx, (prefix + "_pso").c_str());
            if (FAILED(hr))
            {
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " PSO creation removed device");
                    return FinishCase(log);
                }
                rejectedByCount[i] = true;
                if (firstReject.empty()) firstReject = "REJECT_PSO";
                log.kv(prefix + "_status", "pso_rejected");
                continue;
            }
            const std::string passLabel = prefix + "_draw";
            Fl12PassResult pass = RunFl12UavSamplesPass(opts, ctx, gpu, log, rs.Get(), pso.Get(), passLabel.c_str());
            if (pass.kind != Fl12PassResult::Ok)
            {
                DestroyGpu(gpu);
                return FinishFl12PassFailure(log, pass, passLabel.c_str());
            }
            const UINT expected = Fl12ExpectedMask(fsc);
            bool allPixelsOk = true;
            for (UINT p = 0; p < 16; ++p)
            {
                if (pass.values[p] != expected) allPixelsOk = false;
            }
            log.kv(prefix + "_expected_mask", static_cast<unsigned long long>(expected));
            std::string masks;
            for (UINT p = 0; p < 16; ++p)
            {
                if (!masks.empty()) masks += ",";
                masks += FormatString("0x%X", pass.values[p]);
            }
            log.kv(prefix + "_masks", masks);
            log.kvBool(prefix + "_ok", allPixelsOk);
            if (allPixelsOk)
            {
                okByCount[i] = true;
                if (fsc > maxCorrect) maxCorrect = fsc;
            }
            else
            {
                wrongByCount[i] = true;
            }
            if (fsc == 0)
            {
                baselineOk = allPixelsOk;
            }
        }
        DestroyGpu(gpu);
        log.kv("max_correct_forced_samples", static_cast<unsigned long long>(maxCorrect));
        if (!baselineOk && !rejectedByCount[0])
        {
            log.harness("forced-sample-count 0 baseline coverage was not 1 for all pixels");
            return FinishCase(log);
        }
        if (rejectedByCount[0] || rejectedByCount[1])
        {
            log.harness("forced-sample-count 0/1 baseline PSO was rejected");
            return FinishCase(log);
        }

        bool anyWrong = false;
        bool anyRejected = false;
        for (int i = 0; i < 5; ++i)
        {
            if (wrongByCount[i]) anyWrong = true;
            if (rejectedByCount[i]) anyRejected = true;
        }
        std::string cls;
        if (anyWrong)
        {
            cls = "OK_INCORRECT";
        }
        else if (anyRejected)
        {
            cls = firstReject.empty() ? "REJECT_PSO" : firstReject;
        }
        else
        {
            cls = "OK_CORRECT";
        }
        const bool mandatoryOk = okByCount[4] && !wrongByCount[4] && !rejectedByCount[4];
        const std::string verdict = fl12
            ? VerdictFromExpectation(true, cls)
            : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "maxCorrect=%u required=%u fsc16_ok=%d rejected=%d wrong=%d",
            maxCorrect, requiredMax, mandatoryOk ? 1 : 0, anyRejected ? 1 : 0, anyWrong ? 1 : 0));
        return FinishCase(log);
    }

    int CaseFl12TargetIndependentRaster(const D3D12Api& api, const Options& opts, ResultLog& log, size_t adapterIndex)
    {
        (void)adapterIndex;
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        // Target-independent rasterization is mandatory at FL 11_1 and above
        // (including FL 12_0); it is only observational on FL 11_0 hardware.
        const bool tirMandatory = caps.maxFeatureLevel >= D3D_FEATURE_LEVEL_11_1;
        log.kv("max_feature_level_gate", WideToUtf8(FeatureLevelToName(caps.maxFeatureLevel).c_str()));
        log.kvBool("expect_tir_mandatory", tirMandatory);

        ID3D12Device* dev = ctx.device.Get();
        Gpu gpu;
        HRESULT hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        hr = CreateFl12RasterRootSignature(api, dev, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        DrainDebugMessages(log, ctx, "root_signature");
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            const std::string cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            log.set(cls, tirMandatory ? VerdictFromExpectation(true, cls) : VerdictFromExperiment(cls),
                "TIR root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }

        const UINT counts[5] = { 0, 1, 4, 8, 16 };
        bool baselineOk = false;
        bool okByCount[5] = {};
        bool rejectedByCount[5] = {};
        bool wrongByCount[5] = {};
        std::string firstReject;
        for (int i = 0; i < 5; ++i)
        {
            const UINT fsc = counts[i];
            const std::string prefix = FormatString("tir_fsc_%u", fsc);
            MarkStep(log, prefix + "_pso");
            ComPtr<ID3D12PipelineState> pso;
            hr = CreateFl12RasterPso(dev, rs.Get(), g_sh_fl12_tir_ps,
                sizeof(g_sh_fl12_tir_ps), fsc, 1, DXGI_FORMAT_R32_UINT, pso);
            log.kvHr(prefix + "_hr_pso", hr);
            DrainDebugMessages(log, ctx, (prefix + "_pso").c_str());
            if (FAILED(hr))
            {
                if (IsDeviceRemovedHr(hr))
                {
                    DestroyGpu(gpu);
                    log.set("DEVICE_REMOVED", "TDR", prefix + " PSO creation removed device");
                    return FinishCase(log);
                }
                rejectedByCount[i] = true;
                if (firstReject.empty()) firstReject = "REJECT_PSO";
                log.kv(prefix + "_status", "pso_rejected");
                continue;
            }
            const UINT fullMask = Fl12ExpectedMask(fsc);
            const std::string fullLabel = prefix + "_full";
            Fl12PassResult full = RunFl12TirPass(opts, ctx, gpu, log, rs.Get(), pso.Get(),
                1.0f, 3, fullLabel.c_str());
            if (full.kind != Fl12PassResult::Ok)
            {
                DestroyGpu(gpu);
                return FinishFl12PassFailure(log, full, fullLabel.c_str());
            }
            const bool fullOk = full.values[0] == fullMask;
            log.kv(fullLabel + "_coverage", FormatString("0x%X", full.values[0]));
            log.kv(fullLabel + "_expected", FormatString("0x%X", fullMask));
            log.kvBool(fullLabel + "_ok", fullOk);

            const std::string stripLabel = prefix + "_strip";
            Fl12PassResult strip = RunFl12TirPass(opts, ctx, gpu, log, rs.Get(), pso.Get(),
                -0.1f, 6, stripLabel.c_str());
            if (strip.kind != Fl12PassResult::Ok)
            {
                DestroyGpu(gpu);
                return FinishFl12PassFailure(log, strip, stripLabel.c_str());
            }
            const UINT stripCov = strip.values[0];
            const bool stripOk = fsc <= 1
                ? (stripCov == 0)
                : (stripCov != 0 && stripCov != fullMask && (stripCov & ~fullMask) == 0);
            log.kv(stripLabel + "_coverage", FormatString("0x%X", stripCov));
            log.kvBool(stripLabel + "_ok", stripOk);

            const bool ok = fullOk && stripOk;
            log.kvBool(prefix + "_ok", ok);
            if (ok)
            {
                okByCount[i] = true;
            }
            else
            {
                wrongByCount[i] = true;
            }
            if (fsc == 0)
            {
                baselineOk = ok;
            }
        }
        DestroyGpu(gpu);
        if (!baselineOk)
        {
            log.harness("TIR forced-sample-count 0 baseline did not match single-sample expectations");
            return FinishCase(log);
        }
        bool anyWrong = false;
        bool anyRejected = false;
        for (int i = 0; i < 5; ++i)
        {
            if (wrongByCount[i]) anyWrong = true;
            if (rejectedByCount[i]) anyRejected = true;
        }
        std::string cls;
        if (anyWrong)
        {
            cls = "OK_INCORRECT";
        }
        else if (anyRejected)
        {
            cls = firstReject.empty() ? "REJECT_PSO" : firstReject;
        }
        else
        {
            cls = "OK_CORRECT";
        }
        const std::string verdict = tirMandatory
            ? VerdictFromExpectation(true, cls)
            : VerdictFromExperiment(cls);
        log.set(cls, verdict, FormatString(
            "tir_1=%d tir_4=%d tir_8=%d tir_16=%d rejected=%d wrong=%d",
            (okByCount[1] && !rejectedByCount[1]) ? 1 : 0,
            (okByCount[2] && !rejectedByCount[2]) ? 1 : 0,
            (okByCount[3] && !rejectedByCount[3]) ? 1 : 0,
            (okByCount[4] && !rejectedByCount[4]) ? 1 : 0,
            anyRejected ? 1 : 0, anyWrong ? 1 : 0));
        return FinishCase(log);
    }

    // ------------------------------------------------------------------
    // Raw UAV dispatch (single root UAV at u0) used by SM / min-precision cases
    // ------------------------------------------------------------------

    struct RawDispatchResult
    {
        std::string classification;
        std::string detail;
        std::vector<BYTE> output;
        bool harness = false;
    };

    RawDispatchResult RunRawUavDispatch(const D3D12Api& api, const Options& opts, DeviceContext& ctx,
                                        ResultLog& log, const unsigned char* blob, size_t blobSize,
                                        UINT outputBytes)
    {
        RawDispatchResult r;
        ID3D12Device* dev = ctx.device.Get();

        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        param.Descriptor.ShaderRegister = 0;
        param.Descriptor.RegisterSpace = 0;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        rsDesc.NumParameters = 1;
        rsDesc.pParameters = &param;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        HRESULT hr = CreateRootSignature(api, dev, rsDesc, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        if (FAILED(hr))
        {
            r.classification = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            r.detail = "root signature failed: " + HexHr(hr);
            return r;
        }

        MarkStep(log, "pso");
        ComPtr<ID3D12PipelineState> pso;
        hr = CreateComputePso(dev, rs.Get(), blob, blobSize, pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            r.classification = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
            r.detail = "PSO creation failed: " + HexHr(hr);
            return r;
        }

        MarkStep(log, "dispatch");
        Gpu gpu;
        std::string err;
        hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            r.harness = true;
            r.classification = "HARNESS_ERROR";
            r.detail = err;
            return r;
        }

        const UINT64 width = (static_cast<UINT64>(outputBytes) + 255ull) & ~255ull;
        ComPtr<ID3D12Resource> outBuf;
        ComPtr<ID3D12Resource> readback;
        hr = CreateDefaultUavBuffer(dev, width, outBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, width, readback);
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            log.harness("buffer creation failed: " + HexHr(hr));
            r.harness = true;
            r.classification = "HARNESS_ERROR";
            r.detail = "buffer creation failed";
            return r;
        }

        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (SUCCEEDED(hr))
        {
            Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            gpu.list->SetComputeRootSignature(rs.Get());
            gpu.list->SetPipelineState(pso.Get());
            gpu.list->SetComputeRootUnorderedAccessView(0, outBuf->GetGPUVirtualAddress());
            gpu.list->Dispatch(1, 1, 1);
            Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            gpu.list->CopyBufferRegion(readback.Get(), 0, outBuf.Get(), 0, width);
        }
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            log.kvHr("hr_record", hr);
            DrainDebugMessages(log, ctx, "dispatch");
            if (IsDeviceRemovedHr(hr))
            {
                r.classification = "DEVICE_REMOVED";
                r.detail = "record failed, device removed: " + HexHr(hr);
                return r;
            }
            log.harness("command recording failed: " + HexHr(hr));
            r.harness = true;
            r.classification = "HARNESS_ERROR";
            r.detail = "command recording failed";
            return r;
        }

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv("exec_status", ExecStatusName(exec.status));
        log.kvHr("hr_exec", exec.hr);
        log.kvHr("removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, "dispatch");

        if (exec.status == ExecResult::Timeout)
        {
            DestroyGpu(gpu);
            r.classification = "TIMEOUT";
            r.detail = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
            return r;
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            DestroyGpu(gpu);
            r.classification = "DEVICE_REMOVED";
            r.detail = "device removed: " + HexHr(exec.removedReason);
            return r;
        }
        if (exec.status == ExecResult::Error)
        {
            DestroyGpu(gpu);
            log.harness("execution failed: " + HexHr(exec.hr));
            r.harness = true;
            r.classification = "HARNESS_ERROR";
            r.detail = "execution failed";
            return r;
        }

        r.output.resize(outputBytes);
        if (!ReadBackBytes(readback.Get(), outputBytes, r.output.data()))
        {
            DestroyGpu(gpu);
            log.harness("readback map failed");
            r.harness = true;
            r.classification = "HARNESS_ERROR";
            r.detail = "readback map failed";
            return r;
        }
        DestroyGpu(gpu);
        r.classification = "OK_CORRECT";
        return r;
    }

    int CaseSm60Pso(const D3D12Api& api, const Options& opts, ResultLog& log, bool int64Variant)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const bool smAtLeast60 = static_cast<unsigned>(caps.highestShaderModel) >= 0x60u;
        const bool op = int64Variant ? (caps.options1.Int64ShaderOps != FALSE) : (caps.options1.WaveOps != FALSE);
        const bool expectSuccess = smAtLeast60 && op;
        log.kvBool("sm_at_least_60", smAtLeast60);
        log.kvBool(int64Variant ? "int64_shader_ops" : "wave_ops", op);
        log.kvBool("expect_success", expectSuccess);

        ID3D12Device* dev = ctx.device.Get();
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        param.Descriptor.ShaderRegister = 0;
        param.Descriptor.RegisterSpace = 0;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        rsDesc.NumParameters = 1;
        rsDesc.pParameters = &param;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        HRESULT hr = CreateRootSignature(api, dev, rsDesc, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        std::string cls;
        std::string why;
        if (FAILED(hr))
        {
            cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG";
            why = "root signature failed: " + HexHr(hr);
        }
        else
        {
            MarkStep(log, "pso");
            ComPtr<ID3D12PipelineState> pso;
            const ShaderBlob& blob = int64Variant
                ? ShaderBlob{ "sm60_int64", g_sh_sm60_int64, sizeof(g_sh_sm60_int64) }
                : ShaderBlob{ "sm60_wave", g_sh_sm60_wave, sizeof(g_sh_sm60_wave) };
            hr = CreateComputePso(dev, rs.Get(), blob.data, blob.size, pso);
            log.kvHr("hr_pso", hr);
            DrainDebugMessages(log, ctx, "pso");
            if (FAILED(hr))
            {
                cls = IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO";
                why = "PSO creation failed: " + HexHr(hr);
            }
            else
            {
                cls = "OK_CORRECT";
                why = "PSO creation succeeded";
            }
        }
        log.set(cls, VerdictFromExpectation(expectSuccess, cls), why);
        return FinishCase(log);
    }

    int CaseSm60Dispatch(const D3D12Api& api, const Options& opts, ResultLog& log, bool int64Variant)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const bool smAtLeast60 = static_cast<unsigned>(caps.highestShaderModel) >= 0x60u;
        const bool op = int64Variant ? (caps.options1.Int64ShaderOps != FALSE) : (caps.options1.WaveOps != FALSE);
        const bool expectSuccess = smAtLeast60 && op;
        log.kvBool("sm_at_least_60", smAtLeast60);
        log.kvBool(int64Variant ? "int64_shader_ops" : "wave_ops", op);
        log.kvBool("expect_success", expectSuccess);

        const ShaderBlob& blob = int64Variant
            ? ShaderBlob{ "sm60_int64", g_sh_sm60_int64, sizeof(g_sh_sm60_int64) }
            : ShaderBlob{ "sm60_wave", g_sh_sm60_wave, sizeof(g_sh_sm60_wave) };
        const UINT numThreads = int64Variant ? 16 : 32;
        const UINT outputBytes = numThreads * 8;

        RawDispatchResult r = RunRawUavDispatch(api, opts, ctx, log, blob.data, blob.size, outputBytes);
        if (r.harness)
        {
            return FinishCase(log);
        }
        std::string cls = r.classification;
        std::string detail = r.detail;
        if (cls == "OK_CORRECT")
        {
            bool ok = true;
            for (UINT tid = 0; tid < numThreads; ++tid)
            {
                const UINT32 lo = *reinterpret_cast<const UINT32*>(&r.output[tid * 8]);
                const UINT32 hi = *reinterpret_cast<const UINT32*>(&r.output[tid * 8 + 4]);
                UINT32 expLo = 0, expHi = 0;
                if (int64Variant)
                {
                    const unsigned long long a = static_cast<unsigned long long>(tid) * 0x100000003ull + 0x123456789ull;
                    const unsigned long long rr = a * 3ull + (a << 5) + (a >> 7);
                    expLo = static_cast<UINT32>(rr & 0xFFFFFFFFull);
                    expHi = static_cast<UINT32>(rr >> 32);
                    if (lo != expLo || hi != expHi)
                    {
                        detail = FormatString("tid %u: expected lo=0x%08X hi=0x%08X got lo=0x%08X hi=0x%08X",
                            tid, expLo, expHi, lo, hi);
                        ok = false;
                        break;
                    }
                }
                else
                {
                    expLo = 528u; // sum(lane+1), lane 0..31
                    expHi = (31u - tid) * 3u + 1u;
                    if (lo != expLo || hi != expHi)
                    {
                        detail = FormatString("tid %u: expected sum=%u read=%u got sum=%u read=%u",
                            tid, expLo, expHi, lo, hi);
                        ok = false;
                        break;
                    }
                }
            }
            cls = ok ? "OK_CORRECT" : "OK_INCORRECT";
            if (ok) detail = "output correct";
        }
        log.set(cls, VerdictFromExpectation(expectSuccess, cls), detail);
        return FinishCase(log);
    }

    int CaseMinPrec(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        RawDispatchResult r = RunRawUavDispatch(api, opts, ctx, log, g_sh_minprec, sizeof(g_sh_minprec), 16 * 4);
        if (r.harness)
        {
            return FinishCase(log);
        }
        std::string cls = r.classification;
        std::string detail = r.detail;
        if (cls == "OK_CORRECT")
        {
            bool ok = true;
            for (UINT tid = 0; tid < 16; ++tid)
            {
                const UINT32 actualBits = *reinterpret_cast<const UINT32*>(&r.output[tid * 4]);
                const float a = static_cast<float>(tid) * 0.5f + 1.0f;
                const float expected = a * a;
                UINT32 expBits = 0;
                memcpy(&expBits, &expected, 4);
                if (actualBits != expBits)
                {
                    float actual = 0.0f;
                    memcpy(&actual, &actualBits, 4);
                    detail = FormatString("tid %u: expected %.9g (0x%08X) got %.9g (0x%08X)",
                        tid, expected, expBits, actual, actualBits);
                    ok = false;
                    break;
                }
            }
            cls = ok ? "OK_CORRECT" : "OK_INCORRECT";
            if (ok) detail = "min16float output correct (promotion legal)";
        }
        log.set(cls, VerdictFromExpectation(true, cls), detail);
        return FinishCase(log);
    }

    // ------------------------------------------------------------------
    // Typed UAV store / load cases
    // ------------------------------------------------------------------

    int CaseTyped(bool isStore, const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        std::wstring formatName = opts.param.empty() ? std::wstring(L"R32_FLOAT") : opts.param;
        const FormatInfo* fi = FindFormat(formatName);
        if (fi == nullptr)
        {
            log.harness("unknown format: " + WideToUtf8(formatName.c_str()));
            return FinishCase(log);
        }
        if (fi->group == 2 && !opts.allFormats)
        {
            log.set("SKIPPED_OPTIONAL_DISABLED", "SKIP", "optional format requires --all-formats");
            return FinishCase(log);
        }

        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();

        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        fs.Format = fi->format;
        const HRESULT hrFs = dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));
        log.kvHr("hr_format_support", hrFs);
        log.kvHex("format_support1", static_cast<unsigned long long>(fs.Support1));
        log.kvHex("format_support2", static_cast<unsigned long long>(fs.Support2));
        log.kv("format_name", fi->name);
        log.kv("format_group", fi->group == 0 ? "baseline" : (fi->group == 1 ? "set" : "optional"));
        if (FAILED(hrFs))
        {
            log.harness("CheckFeatureSupport(FORMAT_SUPPORT) failed: " + HexHr(hrFs));
            return FinishCase(log);
        }
        if ((fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0)
        {
            log.set("SKIPPED_BUFFER_UNSUPPORTED", "SKIP",
                std::string("format has no buffer support: ") + fi->name);
            return FinishCase(log);
        }

        bool expectSuccess = true;
        bool observe = false;
        if (isStore)
        {
            const bool storeSupported = (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0;
            if (fi->group != 0 && !storeSupported)
            {
                log.set("SKIPPED_TYPED_STORE_UNSUPPORTED", "SKIP",
                    std::string("format lacks UAV_TYPED_STORE: ") + fi->name);
                return FinishCase(log);
            }
            expectSuccess = true;
        }
        else
        {
            if (fi->group == 0)
            {
                expectSuccess = true;
            }
            else if (fi->group == 1)
            {
                expectSuccess = caps.options.TypedUAVLoadAdditionalFormats != FALSE;
                observe = !expectSuccess;
            }
            else
            {
                expectSuccess = (fs.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
                observe = !expectSuccess;
            }
        }
        log.kvBool("expect_success", expectSuccess);
        log.kvBool("observe_mode", observe);

        const ShaderBlob* blob = isStore
            ? SelectTypedBlob(kTypedStoreBlobs, _countof(kTypedStoreBlobs), *fi)
            : SelectTypedBlob(kTypedLoadBlobs, _countof(kTypedLoadBlobs), *fi);
        if (blob == nullptr)
        {
            log.harness(std::string("no shader blob for format family/components of ") + fi->name);
            return FinishCase(log);
        }
        log.kv("shader_blob", blob->name);

        auto finalize = [&](const std::string& cls, const std::string& why) -> int
        {
            const std::string verdict = observe ? VerdictFromObservation(cls) : VerdictFromExpectation(expectSuccess, cls);
            log.set(cls, verdict, FormatString("format=%s %s", fi->name, why.c_str()));
            return FinishCase(log);
        };

        const UINT elemSize = fi->bytes;
        const UINT elements = 16;
        const UINT kBufSize = 256;

        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = isStore ? 1 : 2;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &range;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        rsDesc.NumParameters = 1;
        rsDesc.pParameters = &param;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        HRESULT hr = CreateRootSignature(api, dev, rsDesc, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG",
                "root signature failed: " + HexHr(hr));
        }

        MarkStep(log, "resources");
        ComPtr<ID3D12Resource> upload;
        ComPtr<ID3D12Resource> srcBuf;
        ComPtr<ID3D12Resource> dstBuf;
        ComPtr<ID3D12Resource> readback;
        DescriptorHeap heap;

        BYTE sourceBytes[kBufSize] = {};
        for (UINT i = 0; i < elements; ++i)
        {
            EncodeElem(*fi, i, sourceBytes + i * elemSize);
        }
        hr = CreateDefaultUavBuffer(dev, kBufSize, dstBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kBufSize, readback);
        if (SUCCEEDED(hr) && !isStore)
        {
            hr = CreateUploadBuffer(dev, sourceBytes, kBufSize, upload);
            if (SUCCEEDED(hr)) hr = CreateDefaultUavBuffer(dev, kBufSize, srcBuf);
        }
        if (SUCCEEDED(hr)) hr = CreateUavDescriptorHeap(dev, range.NumDescriptors, heap);
        if (FAILED(hr))
        {
            log.harness("resource/heap creation failed: " + HexHr(hr));
            return FinishCase(log);
        }

        MarkStep(log, "views");
        if (isStore)
        {
            CreateBufferUav(dev, heap, 0, dstBuf.Get(), fi->format, elements);
        }
        else
        {
            CreateBufferUav(dev, heap, 0, srcBuf.Get(), fi->format, elements);
            CreateBufferUav(dev, heap, 1, dstBuf.Get(), DXGI_FORMAT_R32_UINT, elements * 4);
        }
        DrainDebugMessages(log, ctx, "views");

        MarkStep(log, "pso");
        ComPtr<ID3D12PipelineState> pso;
        hr = CreateComputePso(dev, rs.Get(), blob->data, blob->size, pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO",
                "PSO creation failed: " + HexHr(hr));
        }

        MarkStep(log, "dispatch");
        Gpu gpu;
        hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (SUCCEEDED(hr) && !isStore)
        {
            Barrier(gpu.list.Get(), srcBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyBufferRegion(srcBuf.Get(), 0, upload.Get(), 0, kBufSize);
            Barrier(gpu.list.Get(), srcBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (SUCCEEDED(hr))
        {
            Barrier(gpu.list.Get(), dstBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            gpu.list->SetComputeRootSignature(rs.Get());
            gpu.list->SetPipelineState(pso.Get());
            ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
            gpu.list->SetDescriptorHeaps(1, heaps);
            gpu.list->SetComputeRootDescriptorTable(0, GpuHandleAt(heap, 0));
            gpu.list->Dispatch(1, 1, 1);
            Barrier(gpu.list.Get(), dstBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            gpu.list->CopyBufferRegion(readback.Get(), 0, dstBuf.Get(), 0, kBufSize);
        }
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            log.kvHr("hr_record", hr);
            DrainDebugMessages(log, ctx, "dispatch");
            if (IsDeviceRemovedHr(hr))
            {
                return finalize("DEVICE_REMOVED", "record failed, device removed: " + HexHr(hr));
            }
            log.harness("command recording failed: " + HexHr(hr));
            return FinishCase(log);
        }

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv("exec_status", ExecStatusName(exec.status));
        log.kvHr("hr_exec", exec.hr);
        log.kvHr("removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, "dispatch");
        DestroyGpu(gpu);

        if (exec.status == ExecResult::Timeout)
        {
            return finalize("TIMEOUT", FormatString("fence wait timed out after %u ms", opts.timeoutMs));
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            return finalize("DEVICE_REMOVED", "device removed: " + HexHr(exec.removedReason));
        }
        if (exec.status == ExecResult::Error)
        {
            log.harness("execution failed: " + HexHr(exec.hr));
            return FinishCase(log);
        }

        BYTE actual[kBufSize] = {};
        if (!ReadBackBytes(readback.Get(), kBufSize, actual))
        {
            log.harness("readback map failed");
            return FinishCase(log);
        }

        if (isStore)
        {
            UINT mismatches = 0;
            std::string firstMismatch;
            for (UINT i = 0; i < elements; ++i)
            {
                for (UINT b = 0; b < elemSize; ++b)
                {
                    const UINT off = i * elemSize + b;
                    if (actual[off] != sourceBytes[off])
                    {
                        if (mismatches == 0)
                        {
                            firstMismatch = FormatString("elem %u byte %u: expected 0x%02X got 0x%02X",
                                i, b, sourceBytes[off], actual[off]);
                        }
                        ++mismatches;
                    }
                }
            }
            log.kv("mismatches", static_cast<unsigned long long>(mismatches));
            if (mismatches == 0)
            {
                return finalize("OK_CORRECT", "typed store bytes match");
            }
            return finalize("OK_INCORRECT", FormatString("%u byte(s) differ; first: %s", mismatches, firstMismatch.c_str()));
        }

        UINT mismatches = 0;
        std::string firstMismatch;
        for (UINT i = 0; i < elements; ++i)
        {
            for (UINT c = 0; c < fi->components; ++c)
            {
                const UINT lane = i * 4 + c;
                UINT32 actualBits = 0;
                memcpy(&actualBits, actual + lane * 4, 4);
                std::string why;
                if (!CompareLoadLane(*fi, i, c, actualBits, why))
                {
                    if (mismatches == 0)
                    {
                        firstMismatch = why;
                    }
                    ++mismatches;
                }
            }
        }
        log.kv("mismatches", static_cast<unsigned long long>(mismatches));
        if (mismatches == 0)
        {
            return finalize("OK_CORRECT", "typed load values match");
        }
        return finalize("OK_INCORRECT", FormatString("%u lane(s) differ; first: %s", mismatches, firstMismatch.c_str()));
    }

    // ------------------------------------------------------------------
    // SFI0-strip experiment (opt-in, self-contained, probe-only)
    // ------------------------------------------------------------------
    //
    // Copies the typed-load shader blob and applies an SFI0 container patch
    // (see tests/caps_probe_sfi0_design.md), then runs the same typed-load
    // dispatch. One process per (format, mode, debug) variant. No proxy change.
    int CaseSfi0Strip(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        const std::string mode = WideToUtf8(opts.sfi0Mode.c_str());
        log.kv("sfi0_mode", mode);

        const std::wstring formatName = opts.param.empty() ? std::wstring(L"R32G32_FLOAT") : opts.param;
        const FormatInfo* fi = FindFormat(formatName);
        if (fi == nullptr)
        {
            log.harness("unknown format: " + WideToUtf8(formatName.c_str()));
            return FinishCase(log);
        }

        const ShaderBlob* blob = SelectTypedBlob(kTypedLoadBlobs, _countof(kTypedLoadBlobs), *fi);
        if (blob == nullptr)
        {
            log.harness(std::string("no typed-load shader blob for format ") + fi->name);
            return FinishCase(log);
        }
        log.kv("format_name", fi->name);
        log.kv("format_group", fi->group == 0 ? "baseline" : (fi->group == 1 ? "set" : "optional"));
        log.kv("shader_blob", blob->name);
        log.kv("shader_blob_size", static_cast<unsigned long long>(blob->size));

        const Sfi0Patch patch = PrepareSfi0Blob(blob->data, blob->size, mode);
        log.kvBool("sfi0_present", patch.sfi0Present);
        log.kv("orig_checksum", patch.origChecksum);
        log.kvBool("orig_checksum_valid", patch.origChecksumValid);
        if (patch.skip)
        {
            log.set(patch.skipClass, "SKIP", patch.skipDetail);
            return FinishCase(log);
        }
        if (!patch.ok)
        {
            log.harness("SFI0 patch failed: " + patch.err);
            return FinishCase(log);
        }
        log.kv("sfi0_offset", static_cast<unsigned long long>(patch.sfi0Offset));
        log.kv("sfi0_size", static_cast<unsigned long long>(patch.sfi0Size));
        log.kv("patch_byte_offset", patch.patchByteOffset);
        log.kv("patch_byte_count", patch.patchByteCount);
        log.kvHex("orig_sfi0_flags", static_cast<unsigned long long>(patch.origFlags));
        log.kvHex("patched_sfi0_flags", static_cast<unsigned long long>(patch.patchedFlags));
        log.kvBool("sfi0_dropped", patch.sfi0Dropped);
        log.kv("patched_blob_size", static_cast<unsigned long long>(patch.bytes.size()));
        log.kv("patched_checksum", patch.patchedChecksum);
        log.kvBool("checksum_recomputed", patch.checksumRecomputed);
        log.kvBool("patched_checksum_valid", patch.patchedChecksumValid);

        auto finalize = [&](const std::string& cls, const std::string& why) -> int
        {
            log.set(cls, VerdictFromExperiment(cls),
                FormatString("mode=%s format=%s %s", mode.c_str(), fi->name, why.c_str()));
            return FinishCase(log);
        };

        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();

        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        fs.Format = fi->format;
        const HRESULT hrFs = dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));
        log.kvHr("hr_format_support", hrFs);
        log.kvHex("format_support1", static_cast<unsigned long long>(fs.Support1));
        log.kvHex("format_support2", static_cast<unsigned long long>(fs.Support2));
        if (FAILED(hrFs))
        {
            log.harness("CheckFeatureSupport(FORMAT_SUPPORT) failed: " + HexHr(hrFs));
            return FinishCase(log);
        }
        if ((fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0)
        {
            log.set("SKIPPED_BUFFER_UNSUPPORTED", "SKIP",
                std::string("format has no buffer support: ") + fi->name);
            return FinishCase(log);
        }

        const UINT elemSize = fi->bytes;
        const UINT elements = 16;
        const UINT kBufSize = 256;

        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 2;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &range;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        rsDesc.NumParameters = 1;
        rsDesc.pParameters = &param;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        HRESULT hr = CreateRootSignature(api, dev, rsDesc, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG",
                "root signature failed: " + HexHr(hr));
        }

        MarkStep(log, "resources");
        ComPtr<ID3D12Resource> upload;
        ComPtr<ID3D12Resource> srcBuf;
        ComPtr<ID3D12Resource> dstBuf;
        ComPtr<ID3D12Resource> readback;
        DescriptorHeap heap;

        BYTE sourceBytes[kBufSize] = {};
        for (UINT i = 0; i < elements; ++i)
        {
            EncodeElem(*fi, i, sourceBytes + i * elemSize);
        }
        hr = CreateDefaultUavBuffer(dev, kBufSize, dstBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kBufSize, readback);
        if (SUCCEEDED(hr)) hr = CreateUploadBuffer(dev, sourceBytes, kBufSize, upload);
        if (SUCCEEDED(hr)) hr = CreateDefaultUavBuffer(dev, kBufSize, srcBuf);
        if (SUCCEEDED(hr)) hr = CreateUavDescriptorHeap(dev, range.NumDescriptors, heap);
        if (FAILED(hr))
        {
            log.harness("resource/heap creation failed: " + HexHr(hr));
            return FinishCase(log);
        }

        MarkStep(log, "views");
        CreateBufferUav(dev, heap, 0, srcBuf.Get(), fi->format, elements);
        CreateBufferUav(dev, heap, 1, dstBuf.Get(), DXGI_FORMAT_R32_UINT, elements * 4);
        DrainDebugMessages(log, ctx, "views");

        MarkStep(log, "pso");
        ComPtr<ID3D12PipelineState> pso;
        hr = CreateComputePso(dev, rs.Get(), patch.bytes.data(), patch.bytes.size(), pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO",
                "PSO creation failed: " + HexHr(hr));
        }

        MarkStep(log, "dispatch");
        Gpu gpu;
        hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (SUCCEEDED(hr))
        {
            Barrier(gpu.list.Get(), srcBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyBufferRegion(srcBuf.Get(), 0, upload.Get(), 0, kBufSize);
            Barrier(gpu.list.Get(), srcBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (SUCCEEDED(hr))
        {
            Barrier(gpu.list.Get(), dstBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            gpu.list->SetComputeRootSignature(rs.Get());
            gpu.list->SetPipelineState(pso.Get());
            ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
            gpu.list->SetDescriptorHeaps(1, heaps);
            gpu.list->SetComputeRootDescriptorTable(0, GpuHandleAt(heap, 0));
            gpu.list->Dispatch(1, 1, 1);
            Barrier(gpu.list.Get(), dstBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            gpu.list->CopyBufferRegion(readback.Get(), 0, dstBuf.Get(), 0, kBufSize);
        }
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            log.kvHr("hr_record", hr);
            DrainDebugMessages(log, ctx, "dispatch");
            if (IsDeviceRemovedHr(hr))
            {
                return finalize("DEVICE_REMOVED", "record failed, device removed: " + HexHr(hr));
            }
            log.harness("command recording failed: " + HexHr(hr));
            return FinishCase(log);
        }

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv("exec_status", ExecStatusName(exec.status));
        log.kvHr("hr_exec", exec.hr);
        log.kvHr("removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, "dispatch");
        DestroyGpu(gpu);

        if (exec.status == ExecResult::Timeout)
        {
            return finalize("TIMEOUT", FormatString("fence wait timed out after %u ms", opts.timeoutMs));
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            return finalize("DEVICE_REMOVED", "device removed: " + HexHr(exec.removedReason));
        }
        if (exec.status == ExecResult::Error)
        {
            log.harness("execution failed: " + HexHr(exec.hr));
            return FinishCase(log);
        }

        BYTE actual[kBufSize] = {};
        if (!ReadBackBytes(readback.Get(), kBufSize, actual))
        {
            log.harness("readback map failed");
            return FinishCase(log);
        }

        UINT mismatches = 0;
        std::string firstMismatch;
        std::string actualLanes;
        for (UINT i = 0; i < elements; ++i)
        {
            for (UINT c = 0; c < fi->components; ++c)
            {
                const UINT lane = i * 4 + c;
                UINT32 actualBits = 0;
                memcpy(&actualBits, actual + lane * 4, 4);
                if (!actualLanes.empty())
                {
                    actualLanes += ",";
                }
                actualLanes += FormatString("0x%08X", actualBits);
                std::string why;
                if (!CompareLoadLane(*fi, i, c, actualBits, why))
                {
                    if (mismatches == 0)
                    {
                        firstMismatch = why;
                    }
                    ++mismatches;
                }
            }
        }
        log.kv("actual_lanes", actualLanes);
        log.kv("mismatches", static_cast<unsigned long long>(mismatches));
        if (mismatches == 0)
        {
            return finalize("OK_CORRECT", "typed load values match");
        }
        return finalize("OK_INCORRECT", FormatString("%u lane(s) differ; first: %s", mismatches, firstMismatch.c_str()));
    }

    // ------------------------------------------------------------------
    // Hoist-patch POC shared runner (opt-in, self-contained, probe-only)
    // ------------------------------------------------------------------
    //
    // Runs the original typed-load PSO + source view ("before"), applies the
    // hoist patch (view remap + precompiled lowered shader) and runs the
    // patched pair ("after") on the same source data. See
    // tests/caps_probe_hoist_design.md and tests/caps_probe_hoist_fl12_design.md.
    // One process per (format, debug).
    typedef HoistPatchResult (*HoistPatchFn)(const HoistPatchInput&);

    int RunHoistPatchCase(const D3D12Api& api, const Options& opts, ResultLog& log,
                          const wchar_t* defaultFormat, const char* skipUnsupportedClass,
                          DXGI_FORMAT (*expectedFormatFn)(const FormatInfo&),
                          HoistPatchFn patchFn)
    {
        const std::wstring formatName = opts.param.empty() ? std::wstring(defaultFormat) : opts.param;
        const FormatInfo* fi = FindFormat(formatName);
        if (fi == nullptr)
        {
            log.harness("unknown format: " + WideToUtf8(formatName.c_str()));
            return FinishCase(log);
        }
        if (expectedFormatFn == nullptr)
        {
            log.harness("no expected post-patch format mapping");
            return FinishCase(log);
        }
        const DXGI_FORMAT expectedAfterFormat = expectedFormatFn(*fi);
        if (expectedAfterFormat == DXGI_FORMAT_UNKNOWN)
        {
            log.set(skipUnsupportedClass, "SKIP",
                std::string("format is not covered by this hoist patch: ") + fi->name);
            return FinishCase(log);
        }

        const ShaderBlob* origBlob = SelectTypedBlob(kTypedLoadBlobs, _countof(kTypedLoadBlobs), *fi);
        if (origBlob == nullptr)
        {
            log.harness(std::string("no typed-load shader blob for format ") + fi->name);
            return FinishCase(log);
        }

        log.kv("format_name", fi->name);
        log.kv("format_group", fi->group == 0 ? "baseline" : (fi->group == 1 ? "set" : "optional"));
        log.kv("original_blob", origBlob->name);
        log.kv("original_blob_size", static_cast<unsigned long long>(origBlob->size));

        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        ID3D12Device* dev = ctx.device.Get();

        const UINT elements = 16;
        const UINT kBufSize = 256;

        D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {};
        fs.Format = fi->format;
        const HRESULT hrFs = dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs));
        log.kvHr("hr_format_support", hrFs);
        log.kvHex("format_support1", static_cast<unsigned long long>(fs.Support1));
        log.kvHex("format_support2", static_cast<unsigned long long>(fs.Support2));
        if (FAILED(hrFs))
        {
            log.harness("CheckFeatureSupport(FORMAT_SUPPORT) failed: " + HexHr(hrFs));
            return FinishCase(log);
        }
        if ((fs.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0)
        {
            log.set("SKIPPED_BUFFER_UNSUPPORTED", "SKIP",
                std::string("format has no buffer support: ") + fi->name);
            return FinishCase(log);
        }

        D3D12_FEATURE_DATA_FORMAT_SUPPORT fsAfter = {};
        fsAfter.Format = expectedAfterFormat;
        const HRESULT hrFsAfter = dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fsAfter, sizeof(fsAfter));
        log.kvHr("hr_format_support_after", hrFsAfter);
        log.kv("format_name_after", HoistR32Name(expectedAfterFormat));
        log.kvHex("format_support1_after", static_cast<unsigned long long>(fsAfter.Support1));
        if (FAILED(hrFsAfter))
        {
            log.harness("CheckFeatureSupport(FORMAT_SUPPORT, R32) failed: " + HexHr(hrFsAfter));
            return FinishCase(log);
        }
        if ((fsAfter.Support1 & D3D12_FORMAT_SUPPORT1_BUFFER) == 0)
        {
            log.set("SKIPPED_BUFFER_UNSUPPORTED", "SKIP",
                std::string("scalar R32 format has no buffer support: ") + HoistR32Name(expectedAfterFormat));
            return FinishCase(log);
        }

        D3D12_UNORDERED_ACCESS_VIEW_DESC sourceViewDesc = {};
        sourceViewDesc.Format = fi->format;
        sourceViewDesc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        sourceViewDesc.Buffer.FirstElement = 0;
        sourceViewDesc.Buffer.NumElements = elements;
        sourceViewDesc.Buffer.StructureByteStride = 0;
        sourceViewDesc.Buffer.CounterOffsetInBytes = 0;
        sourceViewDesc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;

        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 2;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &range;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        rsDesc.NumParameters = 1;
        rsDesc.pParameters = &param;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        HRESULT hr = CreateRootSignature(api, dev, rsDesc, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        if (FAILED(hr))
        {
            log.set(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG",
                VerdictFromExpectation(true, IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG"),
                "root signature failed: " + HexHr(hr));
            return FinishCase(log);
        }

        MarkStep(log, "resources");
        ComPtr<ID3D12Resource> upload;
        ComPtr<ID3D12Resource> srcBuf;
        ComPtr<ID3D12Resource> dstBuf;
        ComPtr<ID3D12Resource> readback;
        DescriptorHeap heapBefore;
        DescriptorHeap heapAfter;

        BYTE sourceBytes[kBufSize] = {};
        for (UINT i = 0; i < elements; ++i)
        {
            EncodeElem(*fi, i, sourceBytes + i * fi->bytes);
        }
        hr = CreateDefaultUavBuffer(dev, kBufSize, dstBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kBufSize, readback);
        if (SUCCEEDED(hr)) hr = CreateUploadBuffer(dev, sourceBytes, kBufSize, upload);
        if (SUCCEEDED(hr)) hr = CreateDefaultUavBuffer(dev, kBufSize, srcBuf);
        if (SUCCEEDED(hr)) hr = CreateUavDescriptorHeap(dev, 2, heapBefore);
        if (SUCCEEDED(hr)) hr = CreateUavDescriptorHeap(dev, 2, heapAfter);
        if (FAILED(hr))
        {
            log.harness("resource/heap creation failed: " + HexHr(hr));
            return FinishCase(log);
        }

        MarkStep(log, "views_before");
        CreateBufferUav(dev, heapBefore, 0, srcBuf.Get(), fi->format, elements);
        CreateBufferUav(dev, heapBefore, 1, dstBuf.Get(), DXGI_FORMAT_R32_UINT, elements * 4);
        DrainDebugMessages(log, ctx, "views_before");

        // Stage dispatcher shared by before/after. Restores resource states so
        // the second stage can reuse srcBuf/dstBuf/readback.
        auto dispatchStage = [&](const char* prefix, ID3D12PipelineState* stagePso,
                                 const DescriptorHeap& stageHeap, std::string& cls,
                                 std::string& why, std::string& lanesOut) -> bool
        {
            const std::string p(prefix);
            lanesOut.clear();
            MarkStep(log, p + "_dispatch");
            Gpu gpu;
            std::string gerr;
            HRESULT hr2 = CreateGpu(dev, gpu, gerr);
            if (FAILED(hr2))
            {
                log.harness(gerr);
                cls = "HARNESS_ERROR";
                why = gerr;
                return false;
            }
            hr2 = gpu.allocator->Reset();
            if (SUCCEEDED(hr2)) hr2 = gpu.list->Reset(gpu.allocator.Get(), nullptr);
            if (SUCCEEDED(hr2))
            {
                Barrier(gpu.list.Get(), srcBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                gpu.list->CopyBufferRegion(srcBuf.Get(), 0, upload.Get(), 0, kBufSize);
                Barrier(gpu.list.Get(), srcBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                Barrier(gpu.list.Get(), dstBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                gpu.list->SetComputeRootSignature(rs.Get());
                gpu.list->SetPipelineState(stagePso);
                ID3D12DescriptorHeap* heaps[] = { stageHeap.heap.Get() };
                gpu.list->SetDescriptorHeaps(1, heaps);
                gpu.list->SetComputeRootDescriptorTable(0, GpuHandleAt(stageHeap, 0));
                gpu.list->Dispatch(1, 1, 1);
                Barrier(gpu.list.Get(), dstBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                gpu.list->CopyBufferRegion(readback.Get(), 0, dstBuf.Get(), 0, kBufSize);
                Barrier(gpu.list.Get(), dstBuf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
                Barrier(gpu.list.Get(), srcBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
            }
            if (FAILED(hr2))
            {
                DestroyGpu(gpu);
                log.kvHr(p + "_hr_record", hr2);
                DrainDebugMessages(log, ctx, (p + "_dispatch").c_str());
                if (IsDeviceRemovedHr(hr2))
                {
                    cls = "DEVICE_REMOVED";
                    why = "record failed, device removed: " + HexHr(hr2);
                    return false;
                }
                const std::string msg = "command recording failed: " + HexHr(hr2);
                log.harness(msg);
                cls = "HARNESS_ERROR";
                why = msg;
                return false;
            }

            const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
            log.kv(p + "_exec_status", ExecStatusName(exec.status));
            log.kvHr(p + "_hr_exec", exec.hr);
            log.kvHr(p + "_removed_reason", exec.removedReason);
            DrainDebugMessages(log, ctx, (p + "_dispatch").c_str());
            DestroyGpu(gpu);

            if (exec.status == ExecResult::Timeout)
            {
                cls = "TIMEOUT";
                why = FormatString("fence wait timed out after %u ms", opts.timeoutMs);
                return false;
            }
            if (exec.status == ExecResult::DeviceRemoved)
            {
                cls = "DEVICE_REMOVED";
                why = "device removed: " + HexHr(exec.removedReason);
                return false;
            }
            if (exec.status == ExecResult::Error)
            {
                log.harness("execution failed: " + HexHr(exec.hr));
                cls = "HARNESS_ERROR";
                why = "execution failed: " + HexHr(exec.hr);
                return false;
            }

            BYTE actual[kBufSize] = {};
            if (!ReadBackBytes(readback.Get(), kBufSize, actual))
            {
                log.harness("readback map failed");
                cls = "HARNESS_ERROR";
                why = "readback map failed";
                return false;
            }
            UINT mismatches = 0;
            std::string firstMismatch;
            for (UINT i = 0; i < elements; ++i)
            {
                for (UINT c = 0; c < fi->components; ++c)
                {
                    const UINT lane = i * 4 + c;
                    UINT32 actualBits = 0;
                    memcpy(&actualBits, actual + lane * 4, 4);
                    if (!lanesOut.empty()) lanesOut += ",";
                    lanesOut += FormatString("0x%08X", actualBits);
                    std::string whyLane;
                    if (!CompareLoadLane(*fi, i, c, actualBits, whyLane))
                    {
                        if (mismatches == 0) firstMismatch = whyLane;
                        ++mismatches;
                    }
                }
            }
            log.kv(p + "_actual_lanes", lanesOut);
            log.kv(p + "_mismatches", static_cast<unsigned long long>(mismatches));
            if (mismatches == 0)
            {
                cls = "OK_CORRECT";
                why = "typed load values match";
            }
            else
            {
                cls = "OK_INCORRECT";
                why = FormatString("%u lane(s) differ; first: %s", mismatches, firstMismatch.c_str());
            }
            return true;
        };

        // ---- Stage 1: original (known-not-to-work on K6000) pair -----------
        MarkStep(log, "before_pso");
        ComPtr<ID3D12PipelineState> beforePso;
        hr = CreateComputePso(dev, rs.Get(), origBlob->data, origBlob->size, beforePso);
        log.kvHr("before_hr_pso", hr);
        DrainDebugMessages(log, ctx, "before_pso");
        std::string beforeClass;
        std::string beforeWhy;
        std::string beforeLanes;
        if (FAILED(hr))
        {
            if (IsDeviceRemovedHr(hr))
            {
                beforeClass = "DEVICE_REMOVED";
                beforeWhy = "PSO creation failed: " + HexHr(hr);
            }
            else
            {
                beforeClass = "REJECT_PSO";
                beforeWhy = "PSO creation failed: " + HexHr(hr);
            }
        }
        else
        {
            dispatchStage("before", beforePso.Get(), heapBefore, beforeClass, beforeWhy, beforeLanes);
        }
        log.kv("before_classification", beforeClass);
        log.kv("before_detail", beforeWhy);
        if (beforeClass == "DEVICE_REMOVED" || beforeClass == "TIMEOUT" || beforeClass == "HARNESS_ERROR")
        {
            log.kvBool("patch_verified", false);
            log.kvBool("patch_demonstrated", false);
            log.set(beforeClass, VerdictFromExpectation(true, beforeClass),
                FormatString("format=%s before=%s after=NOT_RUN %s",
                    fi->name, beforeClass.c_str(), beforeWhy.c_str()));
            return FinishCase(log);
        }

        // ---- Patch step ----------------------------------------------------
        MarkStep(log, "patch");
        HoistPatchInput pin;
        pin.format = fi;
        pin.originalShader = origBlob;
        pin.sourceViewDesc = sourceViewDesc;
        pin.logicalElementCount = elements;
        const HoistPatchResult patch = patchFn(pin);
        if (!patch.ok)
        {
            if (patch.unsupported)
            {
                log.set(skipUnsupportedClass, "SKIP", patch.err);
                return FinishCase(log);
            }
            log.harness("hoist patch failed: " + patch.err);
            return FinishCase(log);
        }
        if (!patch.patchNeeded && fi->components != 1)
        {
            log.harness("hoist patch unexpectedly reported identity for vector format");
            return FinishCase(log);
        }
        if (patch.patchedFormat != expectedAfterFormat)
        {
            log.harness("hoist patch selected unexpected output format");
            return FinishCase(log);
        }

        const char* afterFormatName = HoistR32Name(patch.patchedFormat);
        log.kvBool("patch_needed", patch.patchNeeded);
        log.kv("patched_blob", patch.patchedBlob != nullptr ? patch.patchedBlob->name : "");
        log.kv("patched_blob_size", static_cast<unsigned long long>(patch.shaderSize));
        log.kvBool("original_sfi0_present", patch.originalSfi0Present);
        log.kvHex("original_sfi0_flags", patch.originalSfi0Flags);
        log.kvBool("original_checksum_valid", patch.originalChecksumValid);
        log.kvBool("patched_sfi0_present", patch.patchedSfi0Present);
        log.kvHex("patched_sfi0_flags", patch.patchedSfi0Flags);
        log.kvBool("patched_checksum_valid", patch.patchedChecksumValid);
        log.kv("view_format_before", fi->name);
        log.kv("view_format_after", afterFormatName);
        log.kv("view_num_elements_before", static_cast<unsigned long long>(sourceViewDesc.Buffer.NumElements));
        log.kv("view_num_elements_after", static_cast<unsigned long long>(patch.patchedNumElements));
        log.kv("view_first_element_before", static_cast<unsigned long long>(sourceViewDesc.Buffer.FirstElement));
        log.kv("view_first_element_after", static_cast<unsigned long long>(patch.patchedFirstElement));
        log.kv("view_byte_span_before", static_cast<unsigned long long>(patch.bytesSpanBefore));
        log.kv("view_byte_span_after", static_cast<unsigned long long>(patch.bytesSpanAfter));
        log.kvBool("view_byte_span_equal", patch.bytesSpanBefore == patch.bytesSpanAfter);
        log.kv("patch_summary", patch.summary);

        // ---- Stage 2: patched (lowered) view + shader ----------------------
        MarkStep(log, "views_after");
        CreateBufferUavFromDesc(dev, heapAfter, 0, srcBuf.Get(), patch.patchedViewDesc);
        CreateBufferUav(dev, heapAfter, 1, dstBuf.Get(), DXGI_FORMAT_R32_UINT, elements * 4);
        DrainDebugMessages(log, ctx, "views_after");

        MarkStep(log, "after_pso");
        ComPtr<ID3D12PipelineState> afterPso;
        hr = CreateComputePso(dev, rs.Get(), patch.shaderData, patch.shaderSize, afterPso);
        log.kvHr("after_hr_pso", hr);
        const unsigned afterPsoErrors = DrainDebugMessages(log, ctx, "after_pso");
        log.kvBool("after_pso_debug_errors_clean", afterPsoErrors == 0);

        std::string afterClass;
        std::string afterWhy;
        std::string afterLanes;
        if (FAILED(hr))
        {
            if (IsDeviceRemovedHr(hr))
            {
                afterClass = "DEVICE_REMOVED";
                afterWhy = "PSO creation failed: " + HexHr(hr);
            }
            else
            {
                afterClass = "REJECT_PSO";
                afterWhy = "PSO creation failed: " + HexHr(hr);
            }
        }
        else
        {
            dispatchStage("after", afterPso.Get(), heapAfter, afterClass, afterWhy, afterLanes);
        }
        log.kv("after_classification", afterClass);
        log.kv("after_detail", afterWhy);

        const bool beforeOk = beforeClass == "OK_CORRECT";
        const bool afterOk = afterClass == "OK_CORRECT";
        const bool verified = afterOk && afterPsoErrors == 0;
        const bool demonstrated = !beforeOk && verified;
        log.kvBool("patch_verified", verified);
        log.kvBool("patch_demonstrated", demonstrated);
        log.kvBool("lanes_identical", !beforeLanes.empty() && beforeLanes == afterLanes);

        std::string detail = FormatString("format=%s before=%s after=%s view=%s[%u]->%s[%u]",
            fi->name, beforeClass.c_str(), afterClass.c_str(),
            fi->name, elements, afterFormatName, patch.patchedNumElements);
        if (afterOk)
        {
            detail += " typed load values match";
        }
        else if (!afterWhy.empty())
        {
            detail += " " + afterWhy;
        }
        log.set(afterClass, VerdictFromExpectation(true, afterClass), detail);
        return FinishCase(log);
    }

    // R32 hoist-patch POC: scalar R32 identity controls + six 32-bit vector formats.
    int CaseHoistPatch(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        return RunHoistPatchCase(api, opts, log, L"R32G32_FLOAT",
            "SKIPPED_HOIST_UNSUPPORTED_FORMAT",
            [](const FormatInfo& f) -> DXGI_FORMAT
            {
                return IsHoistSupportedFormat(f) ? HoistR32FormatForFamily(f.family) : DXGI_FORMAT_UNKNOWN;
            },
            HoistPatchR32);
    }

    // FL 12_0 mandatory sub-32-bit hoist POC: 12 non-R32 formats.
    int CaseHoistPatchFl12(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        return RunHoistPatchCase(api, opts, log, L"R16G16B16A16_FLOAT",
            "SKIPPED_HOIST_FL12_UNSUPPORTED_FORMAT",
            [](const FormatInfo& f) -> DXGI_FORMAT
            {
                return IsHoistFl12SupportedFormat(f) ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_UNKNOWN;
            },
            HoistPatchFl12);
    }

    // ------------------------------------------------------------------
    // UAV slot count case
    // ------------------------------------------------------------------

    int CaseUavSlots(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        if (opts.param.empty())
        {
            log.harness("uav_slots requires --param <N>");
            return FinishCase(log);
        }
        wchar_t* end = nullptr;
        const unsigned long parsed = wcstoul(opts.param.c_str(), &end, 10);
        if (end == opts.param.c_str() || *end != L'\0' || parsed == 0 || parsed > 65)
        {
            log.harness("invalid uav_slots param: " + WideToUtf8(opts.param.c_str()));
            return FinishCase(log);
        }
        const UINT slots = static_cast<UINT>(parsed);
        const ShaderBlob* blob = FindUavSlotsBlob(slots);
        if (blob == nullptr)
        {
            log.harness(FormatString("no shader blob for uav_slots %u (supported: 8, 9, 64, 65)", slots));
            return FinishCase(log);
        }

        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }

        UINT limit = 64;
        if (caps.options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_1 &&
            caps.maxFeatureLevel == D3D_FEATURE_LEVEL_11_0)
        {
            limit = 8;
        }
        else if (caps.options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_3)
        {
            limit = 65; // boundary beyond 64: 65 allowed on tier 3
        }
        const bool expectSuccess = slots <= limit;
        log.kv("uav_slots_requested", static_cast<unsigned long long>(slots));
        log.kv("binding_tier_limit", static_cast<unsigned long long>(limit));
        log.kvBool("expect_success", expectSuccess);

        auto finalize = [&](const std::string& cls, const std::string& why) -> int
        {
            log.set(cls, VerdictFromExpectation(expectSuccess, cls),
                FormatString("slots=%u limit=%u %s", slots, limit, why.c_str()));
            return FinishCase(log);
        };

        ID3D12Device* dev = ctx.device.Get();
        D3D12_DESCRIPTOR_RANGE range = {};
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = slots;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER param = {};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable.NumDescriptorRanges = 1;
        param.DescriptorTable.pDescriptorRanges = &range;
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        rsDesc.NumParameters = 1;
        rsDesc.pParameters = &param;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        HRESULT hr = CreateRootSignature(api, dev, rsDesc, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG",
                "root signature failed: " + HexHr(hr));
        }

        MarkStep(log, "resources");
        const UINT kBufSize = 256;
        const UINT kElems = 16;
        const UINT inputCount = slots - 1;
        ComPtr<ID3D12Resource> outBuf;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12Resource> upload;
        std::vector<ComPtr<ID3D12Resource>> inputs(inputCount);
        DescriptorHeap heap;

        std::vector<BYTE> uploadBytes(static_cast<size_t>(inputCount) * kBufSize, 0);
        for (UINT k = 1; k < slots; ++k)
        {
            for (UINT i = 0; i < kElems; ++i)
            {
                const UINT32 v = k * 1000u + i;
                memcpy(&uploadBytes[static_cast<size_t>(k - 1) * kBufSize + i * 4], &v, 4);
            }
        }
        hr = CreateDefaultUavBuffer(dev, kBufSize, outBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kBufSize, readback);
        if (SUCCEEDED(hr) && inputCount > 0)
        {
            hr = CreateUploadBuffer(dev, uploadBytes.data(), uploadBytes.size(), upload);
        }
        if (SUCCEEDED(hr))
        {
            for (UINT k = 0; k < inputCount && SUCCEEDED(hr); ++k)
            {
                hr = CreateDefaultUavBuffer(dev, kBufSize, inputs[k]);
            }
        }
        if (SUCCEEDED(hr)) hr = CreateUavDescriptorHeap(dev, slots, heap);
        if (FAILED(hr))
        {
            log.harness("resource/heap creation failed: " + HexHr(hr));
            return FinishCase(log);
        }

        MarkStep(log, "views");
        CreateBufferUav(dev, heap, 0, outBuf.Get(), DXGI_FORMAT_R32_UINT, kElems);
        for (UINT k = 0; k < inputCount; ++k)
        {
            CreateBufferUav(dev, heap, k + 1, inputs[k].Get(), DXGI_FORMAT_R32_UINT, kElems);
        }
        DrainDebugMessages(log, ctx, "views");

        MarkStep(log, "pso");
        ComPtr<ID3D12PipelineState> pso;
        hr = CreateComputePso(dev, rs.Get(), blob->data, blob->size, pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO",
                "PSO creation failed: " + HexHr(hr));
        }

        MarkStep(log, "dispatch");
        Gpu gpu;
        hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (SUCCEEDED(hr))
        {
            for (UINT k = 0; k < inputCount; ++k)
            {
                Barrier(gpu.list.Get(), inputs[k].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
                gpu.list->CopyBufferRegion(inputs[k].Get(), 0, upload.Get(),
                    static_cast<UINT64>(k) * kBufSize, kBufSize);
                Barrier(gpu.list.Get(), inputs[k].Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            gpu.list->SetComputeRootSignature(rs.Get());
            gpu.list->SetPipelineState(pso.Get());
            ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
            gpu.list->SetDescriptorHeaps(1, heaps);
            gpu.list->SetComputeRootDescriptorTable(0, GpuHandleAt(heap, 0));
            gpu.list->Dispatch(1, 1, 1);
            Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            gpu.list->CopyBufferRegion(readback.Get(), 0, outBuf.Get(), 0, kBufSize);
        }
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            log.kvHr("hr_record", hr);
            DrainDebugMessages(log, ctx, "dispatch");
            if (IsDeviceRemovedHr(hr))
            {
                return finalize("DEVICE_REMOVED", "record failed, device removed: " + HexHr(hr));
            }
            log.harness("command recording failed: " + HexHr(hr));
            return FinishCase(log);
        }

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv("exec_status", ExecStatusName(exec.status));
        log.kvHr("hr_exec", exec.hr);
        log.kvHr("removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, "dispatch");
        DestroyGpu(gpu);

        if (exec.status == ExecResult::Timeout)
        {
            return finalize("TIMEOUT", FormatString("fence wait timed out after %u ms", opts.timeoutMs));
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            return finalize("DEVICE_REMOVED", "device removed: " + HexHr(exec.removedReason));
        }
        if (exec.status == ExecResult::Error)
        {
            log.harness("execution failed: " + HexHr(exec.hr));
            return FinishCase(log);
        }

        BYTE actual[kBufSize] = {};
        if (!ReadBackBytes(readback.Get(), kBufSize, actual))
        {
            log.harness("readback map failed");
            return FinishCase(log);
        }
        const UINT64 kSum = static_cast<UINT64>(slots) * (slots - 1) / 2;
        UINT mismatches = 0;
        std::string firstMismatch;
        for (UINT i = 0; i < kElems; ++i)
        {
            UINT32 got = 0;
            memcpy(&got, actual + i * 4, 4);
            const UINT32 expected = static_cast<UINT32>(1000ull * kSum + static_cast<UINT64>(i) * (slots - 1));
            if (got != expected)
            {
                if (mismatches == 0)
                {
                    firstMismatch = FormatString("elem %u: expected %u got %u", i, expected, got);
                }
                ++mismatches;
            }
        }
        log.kv("mismatches", static_cast<unsigned long long>(mismatches));
        if (mismatches == 0)
        {
            return finalize("OK_CORRECT", "all slots summed correctly");
        }
        return finalize("OK_INCORRECT", FormatString("%u mismatch(es); first: %s", mismatches, firstMismatch.c_str()));
    }

    // ------------------------------------------------------------------
    // Unbounded UAV descriptor range case
    // ------------------------------------------------------------------

    int CaseUnboundedRange(const D3D12Api& api, const Options& opts, ResultLog& log)
    {
        std::vector<AdapterEntry> entries;
        size_t selected = 0;
        std::string err;
        if (!SelectAdapter(api, opts, entries, selected, err))
        {
            log.harness(err);
            return FinishCase(log);
        }
        DeviceContext ctx;
        Caps caps;
        if (!OpenDeviceAndCaps(api, opts, entries[selected], selected, ctx, log, caps, err))
        {
            return FinishCase(log);
        }
        const bool expectSuccess = caps.options.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_3;
        log.kvBool("expect_success", expectSuccess);

        auto finalize = [&](const std::string& cls, const std::string& why) -> int
        {
            log.set(cls, VerdictFromExpectation(expectSuccess, cls),
                FormatString("unbounded uav range: %s", why.c_str()));
            return FinishCase(log);
        };

        ID3D12Device* dev = ctx.device.Get();
        D3D12_DESCRIPTOR_RANGE ranges[2] = {};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[0].NumDescriptors = 1;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].RegisterSpace = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = UINT_MAX;
        ranges[1].BaseShaderRegister = 1;
        ranges[1].RegisterSpace = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable.NumDescriptorRanges = 1;
        params[0].DescriptorTable.pDescriptorRanges = &ranges[0];
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &ranges[1];
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rsDesc = {};
        rsDesc.NumParameters = 2;
        rsDesc.pParameters = params;
        rsDesc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

        MarkStep(log, "root_signature");
        ComPtr<ID3D12RootSignature> rs;
        std::string serErr;
        HRESULT hr = CreateRootSignature(api, dev, rsDesc, rs, serErr);
        log.kvHr("hr_root_signature", hr);
        if (!serErr.empty()) log.kv("root_signature_error", serErr);
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_SIG",
                "root signature failed: " + HexHr(hr));
        }

        MarkStep(log, "resources");
        const UINT kBufSize = 256;
        const UINT kElems = 16;
        ComPtr<ID3D12Resource> outBuf;
        ComPtr<ID3D12Resource> readback;
        ComPtr<ID3D12Resource> upload;
        ComPtr<ID3D12Resource> input0;
        ComPtr<ID3D12Resource> input1;
        DescriptorHeap heap;

        BYTE uploadBytes[2 * kBufSize] = {};
        for (UINT i = 0; i < kElems; ++i)
        {
            const UINT32 a = i;
            const UINT32 b = 1000u + i;
            memcpy(uploadBytes + i * 4, &a, 4);
            memcpy(uploadBytes + kBufSize + i * 4, &b, 4);
        }
        hr = CreateDefaultUavBuffer(dev, kBufSize, outBuf);
        if (SUCCEEDED(hr)) hr = CreateReadbackBuffer(dev, kBufSize, readback);
        if (SUCCEEDED(hr)) hr = CreateUploadBuffer(dev, uploadBytes, sizeof(uploadBytes), upload);
        if (SUCCEEDED(hr)) hr = CreateDefaultUavBuffer(dev, kBufSize, input0);
        if (SUCCEEDED(hr)) hr = CreateDefaultUavBuffer(dev, kBufSize, input1);
        if (SUCCEEDED(hr)) hr = CreateUavDescriptorHeap(dev, 3, heap);
        if (FAILED(hr))
        {
            log.harness("resource/heap creation failed: " + HexHr(hr));
            return FinishCase(log);
        }

        MarkStep(log, "views");
        CreateBufferUav(dev, heap, 0, outBuf.Get(), DXGI_FORMAT_R32_UINT, kElems);
        CreateBufferUav(dev, heap, 1, input0.Get(), DXGI_FORMAT_R32_UINT, kElems);
        CreateBufferUav(dev, heap, 2, input1.Get(), DXGI_FORMAT_R32_UINT, kElems);
        DrainDebugMessages(log, ctx, "views");

        MarkStep(log, "pso");
        ComPtr<ID3D12PipelineState> pso;
        hr = CreateComputePso(dev, rs.Get(), g_sh_unbounded, sizeof(g_sh_unbounded), pso);
        log.kvHr("hr_pso", hr);
        DrainDebugMessages(log, ctx, "pso");
        if (FAILED(hr))
        {
            return finalize(IsDeviceRemovedHr(hr) ? "DEVICE_REMOVED" : "REJECT_PSO",
                "PSO creation failed: " + HexHr(hr));
        }

        MarkStep(log, "dispatch");
        Gpu gpu;
        hr = CreateGpu(dev, gpu, err);
        if (FAILED(hr))
        {
            log.harness(err);
            return FinishCase(log);
        }
        hr = gpu.allocator->Reset();
        if (SUCCEEDED(hr)) hr = gpu.list->Reset(gpu.allocator.Get(), nullptr);
        if (SUCCEEDED(hr))
        {
            Barrier(gpu.list.Get(), input0.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyBufferRegion(input0.Get(), 0, upload.Get(), 0, kBufSize);
            Barrier(gpu.list.Get(), input0.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Barrier(gpu.list.Get(), input1.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            gpu.list->CopyBufferRegion(input1.Get(), 0, upload.Get(), kBufSize, kBufSize);
            Barrier(gpu.list.Get(), input1.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            gpu.list->SetComputeRootSignature(rs.Get());
            gpu.list->SetPipelineState(pso.Get());
            ID3D12DescriptorHeap* heaps[] = { heap.heap.Get() };
            gpu.list->SetDescriptorHeaps(1, heaps);
            gpu.list->SetComputeRootDescriptorTable(0, GpuHandleAt(heap, 0));
            gpu.list->SetComputeRootDescriptorTable(1, GpuHandleAt(heap, 1));
            gpu.list->Dispatch(1, 1, 1);
            Barrier(gpu.list.Get(), outBuf.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            gpu.list->CopyBufferRegion(readback.Get(), 0, outBuf.Get(), 0, kBufSize);
        }
        if (FAILED(hr))
        {
            DestroyGpu(gpu);
            log.kvHr("hr_record", hr);
            DrainDebugMessages(log, ctx, "dispatch");
            if (IsDeviceRemovedHr(hr))
            {
                return finalize("DEVICE_REMOVED", "record failed, device removed: " + HexHr(hr));
            }
            log.harness("command recording failed: " + HexHr(hr));
            return FinishCase(log);
        }

        const ExecResult exec = ExecuteAndWait(dev, gpu, opts.timeoutMs);
        log.kv("exec_status", ExecStatusName(exec.status));
        log.kvHr("hr_exec", exec.hr);
        log.kvHr("removed_reason", exec.removedReason);
        DrainDebugMessages(log, ctx, "dispatch");
        DestroyGpu(gpu);

        if (exec.status == ExecResult::Timeout)
        {
            return finalize("TIMEOUT", FormatString("fence wait timed out after %u ms", opts.timeoutMs));
        }
        if (exec.status == ExecResult::DeviceRemoved)
        {
            return finalize("DEVICE_REMOVED", "device removed: " + HexHr(exec.removedReason));
        }
        if (exec.status == ExecResult::Error)
        {
            log.harness("execution failed: " + HexHr(exec.hr));
            return FinishCase(log);
        }

        BYTE actual[kBufSize] = {};
        if (!ReadBackBytes(readback.Get(), kBufSize, actual))
        {
            log.harness("readback map failed");
            return FinishCase(log);
        }
        UINT mismatches = 0;
        std::string firstMismatch;
        for (UINT i = 0; i < kElems; ++i)
        {
            UINT32 got = 0;
            memcpy(&got, actual + i * 4, 4);
            const UINT32 expected = 1000u + 2u * i;
            if (got != expected)
            {
                if (mismatches == 0)
                {
                    firstMismatch = FormatString("elem %u: expected %u got %u", i, expected, got);
                }
                ++mismatches;
            }
        }
        log.kv("mismatches", static_cast<unsigned long long>(mismatches));
        if (mismatches == 0)
        {
            return finalize("OK_CORRECT", "unbounded range resolved descriptors correctly");
        }
        return finalize("OK_INCORRECT", FormatString("%u mismatch(es); first: %s", mismatches, firstMismatch.c_str()));
    }

    // ------------------------------------------------------------------
    // Argument parsing / main
    // ------------------------------------------------------------------

    void PrintUsage()
    {
        printf(
            "caps_probe.exe --case <name> [options]\n"
            "  --case <name>        case to run (see tests/caps_probe_design.md)\n"
            "  --param <value>      case parameter (format name for typed_*, slot count for uav_slots)\n"
            "  --key <key>          ledger key (default derived from case/param/debug)\n"
            "  --results <dir>      durable results directory (default <exe dir>\\caps_results)\n"
            "  --adapter <auto|index|substring>  adapter selection (default auto)\n"
            "  --vendor <0x....>    filter by adapter vendor id\n"
            "  --device <0x....>    filter by adapter device id\n"
            "  --list-adapters      print adapters and exit\n"
            "  --d3d12 <system|proxy>  d3d12 module to load (default system)\n"
            "  --proxy-dir <dir>    with --d3d12 proxy: directory containing proxy d3d12.dll\n"
            "  --debug <off|on>     D3D12 debug layer (default off)\n"
            "  --gpu-validation     enable GPU-based validation (requires --debug on)\n"
            "  --timeout-ms <N>     fence wait timeout in ms (default 5000)\n"
            "  --all-formats        allow optional typed-UAV formats\n"
            "  --formats <set|optional|all>\n"
            "  --sfi0-mode <mode>   sfi0_strip patch mode: baseline|strip|strip_rehash|\n"
            "                       zero_rehash|drop_rehash|bad_hash (default strip)\n"
            "  --case hoist_patch   R32 hoist-patch POC (--param <format>)\n"
            "  --case hoist_patch_fl12  FL 12_0 mandatory sub-32-bit hoist POC\n"
            "  --case tiled_t2_bc_mapall          BC1/BC4/BC5/BC7 map-all decode control\n"
            "  --case tiled_t2_bc_packed_tail     BC4 packed-tail-only mapping control\n"
            "  --case tiled_t2_bc_nevermapped_mip BC4 mapped tail + never-mapped high-res mip read\n"
            "  --case tiled_t2_bc_null_mip        BC4 mapped tail + explicit-NULL high-res mip read\n"
            "  --case tiled_t2_bc_dummy_mapped_mip BC4 mapped tail + dummy-mapped high-res mip read\n"
            "  --case tiled_t2_dummy_poc  probe-only NULL-range dummy-tile POC\n"
            "  --observe | --verify\n"
            "  --retry-crashed\n"
            "  --help\n");
    }

    bool ParseUIntValue(const std::wstring& text, UINT& out)
    {
        wchar_t* end = nullptr;
        const unsigned long value = wcstoul(text.c_str(), &end, 0);
        if (end == text.c_str() || *end != L'\0' || value > 0xFFFFFFFFul)
        {
            return false;
        }
        out = static_cast<UINT>(value);
        return true;
    }

    int RunMain(int argc, wchar_t** argv)
    {
        Options opts;
        for (int i = 1; i < argc; ++i)
        {
            const std::wstring arg = argv[i];
            auto nextValue = [&](std::wstring& out) -> bool
            {
                if (i + 1 >= argc)
                {
                    return false;
                }
                out = argv[++i];
                return true;
            };
            if (EqualsNoCase(arg, L"--case")) { if (!nextValue(opts.caseName)) { printf("missing value for --case\n"); return 1; } }
            else if (EqualsNoCase(arg, L"--key")) { if (!nextValue(opts.key)) { printf("missing value for --key\n"); return 1; } }
            else if (EqualsNoCase(arg, L"--param")) { if (!nextValue(opts.param)) { printf("missing value for --param\n"); return 1; } }
            else if (EqualsNoCase(arg, L"--results")) { if (!nextValue(opts.resultsDir)) { printf("missing value for --results\n"); return 1; } }
            else if (EqualsNoCase(arg, L"--adapter")) { if (!nextValue(opts.adapterSpec)) { printf("missing value for --adapter\n"); return 1; } opts.haveAdapterSpec = true; }
            else if (EqualsNoCase(arg, L"--vendor")) { std::wstring v; if (!nextValue(v) || !ParseUIntValue(v, opts.vendor)) { printf("invalid --vendor\n"); return 1; } opts.haveVendor = true; }
            else if (EqualsNoCase(arg, L"--device")) { std::wstring v; if (!nextValue(v) || !ParseUIntValue(v, opts.device)) { printf("invalid --device\n"); return 1; } opts.haveDevice = true; }
            else if (EqualsNoCase(arg, L"--list-adapters")) { opts.listAdapters = true; }
            else if (EqualsNoCase(arg, L"--d3d12"))
            {
                std::wstring v;
                if (!nextValue(v) || !(EqualsNoCase(v, L"system") || EqualsNoCase(v, L"proxy")))
                {
                    printf("invalid --d3d12 (expected system|proxy)\n");
                    return 1;
                }
                opts.useProxy = EqualsNoCase(v, L"proxy");
            }
            else if (EqualsNoCase(arg, L"--proxy-dir"))
            {
                if (!nextValue(opts.proxyDir) || opts.proxyDir.empty())
                {
                    printf("missing value for --proxy-dir\n");
                    return 1;
                }
            }
            else if (EqualsNoCase(arg, L"--debug"))
            {
                std::wstring v;
                if (!nextValue(v) || !(EqualsNoCase(v, L"on") || EqualsNoCase(v, L"off")))
                {
                    printf("invalid --debug (expected on|off)\n");
                    return 1;
                }
                opts.debug = EqualsNoCase(v, L"on");
            }
            else if (EqualsNoCase(arg, L"--gpu-validation")) { opts.gpuValidation = true; }
            else if (EqualsNoCase(arg, L"--timeout-ms"))
            {
                std::wstring v;
                if (!nextValue(v) || !ParseUIntValue(v, opts.timeoutMs) || opts.timeoutMs == 0)
                {
                    printf("invalid --timeout-ms\n");
                    return 1;
                }
            }
            else if (EqualsNoCase(arg, L"--all-formats")) { opts.allFormats = true; opts.formatsMode = L"all"; }
            else if (EqualsNoCase(arg, L"--formats"))
            {
                std::wstring v;
                if (!nextValue(v) || !(EqualsNoCase(v, L"set") || EqualsNoCase(v, L"optional") || EqualsNoCase(v, L"all")))
                {
                    printf("invalid --formats (expected set|optional|all)\n");
                    return 1;
                }
                opts.formatsMode = v;
                if (EqualsNoCase(v, L"all")) opts.allFormats = true;
            }
            else if (EqualsNoCase(arg, L"--sfi0-mode"))
            {
                std::wstring v;
                if (!nextValue(v) || !IsKnownSfi0Mode(v))
                {
                    printf("invalid --sfi0-mode (expected baseline|strip|strip_rehash|zero_rehash|drop_rehash|bad_hash)\n");
                    return 1;
                }
                opts.sfi0Mode = v;
            }
            else if (EqualsNoCase(arg, L"--observe")) { opts.verify = false; }
            else if (EqualsNoCase(arg, L"--verify")) { opts.verify = true; }
            else if (EqualsNoCase(arg, L"--retry-crashed")) { opts.retryCrashed = true; }
            else if (EqualsNoCase(arg, L"--help") || EqualsNoCase(arg, L"-h") || EqualsNoCase(arg, L"/?"))
            {
                PrintUsage();
                return 0;
            }
            else
            {
                printf("unknown argument: %s\n", Narrow(arg.c_str()).c_str());
                PrintUsage();
                return 1;
            }
        }

        if (opts.resultsDir.empty())
        {
            opts.resultsDir = ExeDirectory() + L"\\caps_results";
        }

        D3D12Api api;
        std::string err;
        if (!LoadD3D12Api(opts, api, err))
        {
            printf("[caps_probe] HARNESS_ERROR: %s\n", err.c_str());
            return 1;
        }

        if (opts.listAdapters)
        {
            std::vector<AdapterEntry> entries;
            if (!EnumerateAdapters(api, entries, err))
            {
                printf("[caps_probe] HARNESS_ERROR: %s\n", err.c_str());
                return 1;
            }
            printf("Adapters (%zu), d3d12 module: %s\n", entries.size(), WideToUtf8(api.modulePath.c_str()).c_str());
            for (size_t i = 0; i < entries.size(); ++i)
            {
                const AdapterEntry& e = entries[i];
                printf("  [%zu] %s | vendor=0x%04X device=0x%04X | software=%d | d3d12=%d | max_fl=%s | umd=%s\n",
                    i, WideToUtf8(e.desc.Description).c_str(), e.desc.VendorId, e.desc.DeviceId,
                    e.isSoftware ? 1 : 0, e.d3d12Supported ? 1 : 0,
                    WideToUtf8(FeatureLevelToName(e.maxLevel).c_str()).c_str(), WideToUtf8(e.umdVersion.c_str()).c_str());
            }
            return 0;
        }

        if (opts.caseName.empty())
        {
            printf("--case is required\n");
            PrintUsage();
            return 1;
        }

        if (opts.key.empty())
        {
            const bool hasDebugDimension =
                !(EqualsNoCase(opts.caseName, L"adapters") || EqualsNoCase(opts.caseName, L"caps_baseline") ||
                  EqualsNoCase(opts.caseName, L"level_above_max_rejected") || EqualsNoCase(opts.caseName, L"debug_available") ||
                  EqualsNoCase(opts.caseName, L"requires_flag_check"));
            std::wstring key = opts.caseName;
            if (!opts.param.empty())
            {
                key += L"_" + opts.param;
            }
            if (EqualsNoCase(opts.caseName, L"sfi0_strip"))
            {
                key += L"_" + opts.sfi0Mode;
            }
            if (hasDebugDimension)
            {
                key += opts.debug ? L"_debug_on" : L"_debug_off";
            }
            opts.key = key;
        }

        EnsureDirectory(opts.resultsDir);

        ResultLog log;
        InitLog(log, opts);
        const std::wstring& c = opts.caseName;

        if (EqualsNoCase(c, L"adapters")) return CaseAdapters(api, opts, log);
        if (EqualsNoCase(c, L"caps_baseline")) return CaseCapsBaseline(api, opts, log);
        if (EqualsNoCase(c, L"level_above_max_rejected")) return CaseLevelAboveMaxRejected(api, opts, log);
        if (EqualsNoCase(c, L"debug_available")) return CaseDebugAvailable(api, log);
        if (EqualsNoCase(c, L"requires_flag_check")) return CaseRequiresFlagCheck(log);
        if (EqualsNoCase(c, L"sm60_wave_pso")) return CaseSm60Pso(api, opts, log, false);
        if (EqualsNoCase(c, L"sm60_int64_pso")) return CaseSm60Pso(api, opts, log, true);
        if (EqualsNoCase(c, L"sm60_wave_dispatch")) return CaseSm60Dispatch(api, opts, log, false);
        if (EqualsNoCase(c, L"sm60_int64_dispatch")) return CaseSm60Dispatch(api, opts, log, true);
        if (EqualsNoCase(c, L"minprec_min16_shader")) return CaseMinPrec(api, opts, log);
        if (EqualsNoCase(c, L"typed_store")) return CaseTyped(true, api, opts, log);
        if (EqualsNoCase(c, L"typed_load")) return CaseTyped(false, api, opts, log);
        if (EqualsNoCase(c, L"sfi0_strip")) return CaseSfi0Strip(api, opts, log);
        if (EqualsNoCase(c, L"hoist_patch")) return CaseHoistPatch(api, opts, log);
        if (EqualsNoCase(c, L"hoist_patch_fl12")) return CaseHoistPatchFl12(api, opts, log);
        if (EqualsNoCase(c, L"uav_slots")) return CaseUavSlots(api, opts, log);
        if (EqualsNoCase(c, L"unbounded_uav_range")) return CaseUnboundedRange(api, opts, log);
        if (EqualsNoCase(c, L"tiled_tier_check")) return CaseTiledTierCheck(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t1_baseline")) return CaseTiledT1Baseline(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_nonpacked_mip")) return CaseTiledT2NonpackedMip(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_null")) return CaseTiledT2Null(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_clamp_status")) return CaseTiledT2ClampStatus(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_minmax")) return CaseTiledT2MinMax(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_formats_arrays")) return CaseTiledT2FormatsArrays(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_bc_mapall")) return CaseTiledT2BcMapAll(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_bc_packed_tail")) return CaseTiledT2BcPackedTail(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_bc_nevermapped_mip")) return CaseTiledT2BcNeverMappedMip(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_bc_null_mip")) return CaseTiledT2BcNullMip(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_bc_dummy_mapped_mip")) return CaseTiledT2BcDummyMappedMip(api, opts, log, 0);
        if (EqualsNoCase(c, L"tiled_t2_dummy_poc")) return CaseTiledT2DummyPoc(api, opts, log, 0);
        if (EqualsNoCase(c, L"fl12_uav_forced_samples")) return CaseFl12UavForcedSamples(api, opts, log, 0);
        if (EqualsNoCase(c, L"fl12_tir")) return CaseFl12TargetIndependentRaster(api, opts, log, 0);

        log.harness("unknown case: " + WideToUtf8(c.c_str()));
        return FinishCase(log);
    }

} // namespace

int wmain(int argc, wchar_t** argv)
{
    return RunMain(argc, argv);
}