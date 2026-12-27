/*
 * Self-contained test program for the d3d12 proxy.
 *
 * Runs inside a fixture directory prepared by run_tests.bat containing:
 *   d3d12.dll           - the proxy DLL under test
 *   d3d12_original.dll  - mock "original" DLL
 *   d3d12_proxy.ini     - optional configuration file
 *
 * It loads the proxy from the current directory by absolute path, calls its
 * exported D3D12CreateDevice, and verifies the HRESULT, the mock call trace
 * and (optionally) the proxy log file.
 */

#include <Windows.h>
#include <d3d12.h>
#include <d3dcommon.h>
#include <dxgi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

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

    struct TestArguments
    {
        D3D_FEATURE_LEVEL requestedLevel = D3D_FEATURE_LEVEL_11_0;
        HRESULT expectedHr = S_OK;
        std::wstring expectedTrace;
        bool expectLog = false;
        bool expectNoLog = false;
        bool nativeMode = false;
        bool hasRequested = false;
        bool hasExpectedHr = false;
        bool hasExpectedTrace = false;
    };

    bool ParseFeatureLevel(const wchar_t* name, D3D_FEATURE_LEVEL* outLevel)
    {
        if (name == nullptr || outLevel == nullptr)
        {
            return false;
        }
        for (const FeatureLevelNameEntry& entry : kFeatureLevelNames)
        {
            if (_wcsicmp(name, entry.name) == 0)
            {
                *outLevel = entry.level;
                return true;
            }
        }
        return false;
    }

    std::wstring FeatureLevelName(D3D_FEATURE_LEVEL level)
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

    bool ParseHResult(const wchar_t* text, HRESULT* outHr)
    {
        if (text == nullptr || outHr == nullptr)
        {
            return false;
        }

        if (_wcsicmp(text, L"S_OK") == 0) { *outHr = S_OK; return true; }
        if (_wcsicmp(text, L"S_FALSE") == 0) { *outHr = S_FALSE; return true; }
        if (_wcsicmp(text, L"E_INVALIDARG") == 0) { *outHr = E_INVALIDARG; return true; }
        if (_wcsicmp(text, L"E_FAIL") == 0) { *outHr = E_FAIL; return true; }
        if (_wcsicmp(text, L"E_OUTOFMEMORY") == 0) { *outHr = E_OUTOFMEMORY; return true; }
        if (_wcsicmp(text, L"E_NOTIMPL") == 0) { *outHr = E_NOTIMPL; return true; }
        if (_wcsicmp(text, L"DXGI_ERROR_UNSUPPORTED") == 0) { *outHr = DXGI_ERROR_UNSUPPORTED; return true; }

        if (text[0] == L'0' && (text[1] == L'x' || text[1] == L'X'))
        {
            wchar_t* end = nullptr;
            const unsigned long value = wcstoul(text, &end, 16);
            if (end != text && *end == L'\0')
            {
                *outHr = static_cast<HRESULT>(value);
                return true;
            }
        }
        return false;
    }

    std::wstring HexHResult(HRESULT hr)
    {
        wchar_t buffer[32] = {};
        _snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"0x%08lX", static_cast<unsigned long>(hr));
        return buffer;
    }

    std::string ToUtf8(const std::wstring& text)
    {
        if (text.empty())
        {
            return std::string();
        }
        const int length = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        if (length <= 0)
        {
            return std::string();
        }
        std::string result(static_cast<size_t>(length), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), &result[0], length, nullptr, nullptr);
        return result;
    }

    bool ReadFileBytes(const wchar_t* path, std::string& outData)
    {
        HANDLE file = CreateFileW(
            path,
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (file == INVALID_HANDLE_VALUE)
        {
            return false;
        }

        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024)
        {
            CloseHandle(file);
            return false;
        }

        outData.assign(static_cast<size_t>(size.QuadPart), '\0');
        if (size.QuadPart > 0)
        {
            DWORD bytesRead = 0;
            if (!ReadFile(file, &outData[0], static_cast<DWORD>(outData.size()), &bytesRead, nullptr))
            {
                CloseHandle(file);
                return false;
            }
            outData.resize(bytesRead);
        }

        CloseHandle(file);
        return true;
    }

    std::wstring Trim(const std::wstring& value)
    {
        const size_t first = value.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos)
        {
            return std::wstring();
        }
        const size_t last = value.find_last_not_of(L" \t\r\n");
        return value.substr(first, last - first + 1);
    }

    std::string TrimNarrow(const std::string& value)
    {
        const size_t first = value.find_first_not_of(" \t\r\n");
        if (first == std::string::npos)
        {
            return std::string();
        }
        const size_t last = value.find_last_not_of(" \t\r\n");
        return value.substr(first, last - first + 1);
    }

    std::vector<std::wstring> Split(const std::wstring& value, wchar_t delimiter)
    {
        std::vector<std::wstring> parts;
        size_t start = 0;
        while (start <= value.size())
        {
            const size_t position = value.find(delimiter, start);
            const std::wstring part = position == std::wstring::npos
                ? value.substr(start)
                : value.substr(start, position - start);
            const std::wstring trimmed = Trim(part);
            if (!trimmed.empty())
            {
                parts.push_back(trimmed);
            }
            if (position == std::wstring::npos)
            {
                break;
            }
            start = position + 1;
        }
        return parts;
    }

    std::wstring GetCurrentDirectoryPath()
    {
        wchar_t buffer[MAX_PATH] = {};
        const DWORD length = GetCurrentDirectoryW(_countof(buffer), buffer);
        if (length == 0 || length >= _countof(buffer))
        {
            return L".";
        }
        return buffer;
    }

    std::wstring GetTraceFilePath()
    {
        wchar_t buffer[1024] = {};
        const DWORD length = GetEnvironmentVariableW(L"MOCK_TRACE_FILE", buffer, _countof(buffer));
        if (length == 0 || length >= _countof(buffer))
        {
            return L"mock_trace.txt";
        }
        return buffer;
    }

    bool ParseArguments(int argc, wchar_t** argv, TestArguments& arguments)
    {
        for (int i = 1; i < argc; ++i)
        {
            const std::wstring arg = argv[i];
            if (arg == L"--requested" && i + 1 < argc)
            {
                if (!ParseFeatureLevel(argv[++i], &arguments.requestedLevel))
                {
                    fwprintf(stderr, L"Invalid --requested value: %s\n", argv[i]);
                    return false;
                }
                arguments.hasRequested = true;
            }
            else if (arg == L"--expect-hr" && i + 1 < argc)
            {
                if (!ParseHResult(argv[++i], &arguments.expectedHr))
                {
                    fwprintf(stderr, L"Invalid --expect-hr value: %s\n", argv[i]);
                    return false;
                }
                arguments.hasExpectedHr = true;
            }
            else if (arg == L"--expect-trace" && i + 1 < argc)
            {
                arguments.expectedTrace = argv[++i];
                arguments.hasExpectedTrace = true;
            }
            else if (arg == L"--expect-log")
            {
                arguments.expectLog = true;
            }
            else if (arg == L"--expect-no-log")
            {
                arguments.expectNoLog = true;
            }
            else if (arg == L"--native")
            {
                arguments.nativeMode = true;
            }
            else
            {
                fwprintf(stderr, L"Unknown or incomplete argument: %s\n", arg.c_str());
                return false;
            }
        }

        if (!arguments.hasRequested || !arguments.hasExpectedHr || (!arguments.nativeMode && !arguments.hasExpectedTrace))
        {
            fwprintf(stderr, L"Usage: proxy_test --requested <level> --expect-hr <hr|hex> [--expect-trace <csv>] [--expect-log | --expect-no-log] [--native]\n");
            return false;
        }
        if (arguments.expectLog && arguments.expectNoLog)
        {
            fwprintf(stderr, L"--expect-log and --expect-no-log are mutually exclusive\n");
            return false;
        }
        return true;
    }

    int Fail(const wchar_t* message)
    {
        fwprintf(stderr, L"FAIL: %s\n", message);
        return 1;
    }

    int CheckLog(const TestArguments& arguments)
    {
        const wchar_t* logPath = L"d3d12_proxy.log";
        const bool logExists = GetFileAttributesW(logPath) != INVALID_FILE_ATTRIBUTES;

        if (arguments.expectNoLog)
        {
            if (logExists)
            {
                return Fail(L"expected no log file, but d3d12_proxy.log exists");
            }
            return 0;
        }

        if (!arguments.expectLog)
        {
            return 0;
        }

        if (!logExists)
        {
            return Fail(L"expected d3d12_proxy.log to exist, but it does not");
        }

        std::string logBytes;
        if (!ReadFileBytes(logPath, logBytes))
        {
            return Fail(L"could not read d3d12_proxy.log");
        }

        auto checkContains = [&logBytes](const std::wstring& needle, const char* description) -> bool
        {
            const std::string utf8Needle = ToUtf8(needle);
            if (logBytes.find(utf8Needle) == std::string::npos)
            {
                fwprintf(stderr, L"FAIL: log is missing %hs '%s'\n", description, needle.c_str());
                return false;
            }
            return true;
        };

        if (!checkContains(L"Proxy config:", "config line"))
        {
            return 1;
        }

        if (!checkContains(L"requested=" + FeatureLevelName(arguments.requestedLevel), "requested-level marker"))
        {
            return 1;
        }

        if (!checkContains(L"result: " + HexHResult(arguments.expectedHr), "result marker"))
        {
            return 1;
        }

        const std::vector<std::wstring> traceParts = Split(arguments.expectedTrace, L',');
        for (const std::wstring& part : traceParts)
        {
            std::wstring logToken;
            if (part.compare(0, 6, L"probe:") == 0)
            {
                logToken = L"probe " + part.substr(6);
            }
            else if (part.compare(0, 7, L"create:") == 0)
            {
                logToken = L"create " + part.substr(7);
            }
            else
            {
                fwprintf(stderr, L"FAIL: invalid expected trace token '%s'\n", part.c_str());
                return 1;
            }

            if (!checkContains(logToken, "attempt marker"))
            {
                return 1;
            }
        }

        return 0;
    }

    int CheckTrace(const TestArguments& arguments)
    {
        const std::wstring tracePath = GetTraceFilePath();
        std::string traceBytes;
        if (!ReadFileBytes(tracePath.c_str(), traceBytes))
        {
            fwprintf(stderr, L"FAIL: could not read mock trace file '%s'\n", tracePath.c_str());
            return 1;
        }

        std::string actualTrace;
        size_t start = 0;
        while (start < traceBytes.size())
        {
            const size_t newline = traceBytes.find('\n', start);
            const std::string line = TrimNarrow(traceBytes.substr(
                start,
                newline == std::string::npos ? std::string::npos : newline - start));
            if (!line.empty())
            {
                if (!actualTrace.empty())
                {
                    actualTrace += ",";
                }
                actualTrace += line;
            }
            if (newline == std::string::npos)
            {
                break;
            }
            start = newline + 1;
        }

        const std::string expectedTrace = TrimNarrow(ToUtf8(arguments.expectedTrace));
        if (actualTrace != expectedTrace)
        {
            fwprintf(
                stderr,
                L"FAIL: trace mismatch\n  expected: %hs\n  actual:   %hs\n",
                expectedTrace.c_str(),
                actualTrace.c_str());
            return 1;
        }
        return 0;
    }
}

typedef HRESULT(WINAPI* D3D12CreateDeviceFn)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

int wmain(int argc, wchar_t** argv)
{
    TestArguments arguments;
    if (!ParseArguments(argc, argv, arguments))
    {
        return 2;
    }

    const std::wstring proxyPath = GetCurrentDirectoryPath() + L"\\d3d12.dll";
    HMODULE proxyModule = LoadLibraryW(proxyPath.c_str());
    if (proxyModule == nullptr)
    {
        fwprintf(stderr, L"FAIL: LoadLibraryW('%s') failed (GetLastError=%lu)\n", proxyPath.c_str(), GetLastError());
        return 1;
    }

    D3D12CreateDeviceFn createDevice = reinterpret_cast<D3D12CreateDeviceFn>(
        reinterpret_cast<void*>(GetProcAddress(proxyModule, "D3D12CreateDevice")));
    if (createDevice == nullptr)
    {
        fwprintf(stderr, L"FAIL: GetProcAddress(D3D12CreateDevice) failed (GetLastError=%lu)\n", GetLastError());
        FreeLibrary(proxyModule);
        return 1;
    }

    void* device = nullptr;
    const HRESULT actualHr = createDevice(nullptr, arguments.requestedLevel, __uuidof(ID3D12Device), &device);

    if (arguments.nativeMode && actualHr == S_OK && device == nullptr)
    {
        fwprintf(stderr, L"FAIL: native D3D12CreateDevice returned S_OK but no device pointer\n");
        FreeLibrary(proxyModule);
        return 1;
    }

    /* Real DX12 returns a COM object that must be released; the mock returns nullptr. */
    if (device != nullptr)
    {
        static_cast<IUnknown*>(device)->Release();
        device = nullptr;
    }

    int result = 0;
    if (actualHr != arguments.expectedHr)
    {
        fwprintf(
            stderr,
            L"FAIL: HRESULT mismatch\n  expected: %s\n  actual:   %s\n",
            HexHResult(arguments.expectedHr).c_str(),
            HexHResult(actualHr).c_str());
        result = 1;
    }

    if (result == 0 && !arguments.nativeMode)
    {
        result = CheckTrace(arguments);
    }
    if (result == 0)
    {
        result = CheckLog(arguments);
    }

    FreeLibrary(proxyModule);
    return result;
}
