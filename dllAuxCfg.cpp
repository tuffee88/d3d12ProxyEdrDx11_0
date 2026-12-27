#include "dllAuxCfg.h"

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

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

    ProxyConfig g_config;
    SRWLOCK g_logLock = SRWLOCK_INIT;
    HANDLE g_logFile = INVALID_HANDLE_VALUE;

    void TrimWhitespace(std::wstring& value)
    {
        const size_t first = value.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos)
        {
            value.clear();
            return;
        }
        const size_t last = value.find_last_not_of(L" \t\r\n");
        value = value.substr(first, last - first + 1);
    }

    std::wstring GetModuleDirectory(HMODULE hModule)
    {
        wchar_t path[MAX_PATH] = {};
        const DWORD length = GetModuleFileNameW(hModule, path, _countof(path));
        if (length == 0)
        {
            return L".";
        }

        path[_countof(path) - 1] = L'\0';
        wchar_t* slash = wcsrchr(path, L'\\');
        if (slash == nullptr)
        {
            slash = wcsrchr(path, L'/');
        }
        if (slash == nullptr)
        {
            return L".";
        }

        if (slash == path)
        {
            slash[1] = L'\0';
        }
        else
        {
            *slash = L'\0';
        }
        return path;
    }

    bool IsAbsolutePath(const std::wstring& path)
    {
        if (path.size() >= 2 && path[1] == L':')
        {
            return true;
        }
        if (!path.empty() && (path[0] == L'\\' || path[0] == L'/'))
        {
            return true;
        }
        return false;
    }

    std::wstring ResolvePath(const std::wstring& baseDir, const std::wstring& path)
    {
        if (IsAbsolutePath(path))
        {
            return path;
        }
        return baseDir + L"\\" + path;
    }
}

const ProxyConfig& ProxyGetConfig()
{
    return g_config;
}

bool ProxyParseFeatureLevelName(const wchar_t* name, D3D_FEATURE_LEVEL* outLevel)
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

const wchar_t* ProxyFeatureLevelName(D3D_FEATURE_LEVEL level)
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

void ProxyConfigInit(HMODULE hModule)
{
    g_config = ProxyConfig{};
    g_config.moduleDir = GetModuleDirectory(hModule);
    g_config.configPath = g_config.moduleDir + L"\\d3d12_proxy.ini";

    const bool iniExists = GetFileAttributesW(g_config.configPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    std::wstring initWarning;

    wchar_t featureLevelBuffer[128] = {};
    GetPrivateProfileStringW(
        L"Proxy",
        L"FeatureLevel",
        L"auto",
        featureLevelBuffer,
        _countof(featureLevelBuffer),
        g_config.configPath.c_str());

    std::wstring featureLevelValue(featureLevelBuffer);
    TrimWhitespace(featureLevelValue);

    if (featureLevelValue.empty() || _wcsicmp(featureLevelValue.c_str(), L"auto") == 0)
    {
        g_config.featureLevelMode = FeatureLevelSelection::Auto;
    }
    else
    {
        D3D_FEATURE_LEVEL parsedLevel = D3D_FEATURE_LEVEL_11_0;
        if (ProxyParseFeatureLevelName(featureLevelValue.c_str(), &parsedLevel))
        {
            g_config.featureLevelMode = FeatureLevelSelection::Pinned;
            g_config.pinnedFeatureLevel = parsedLevel;
        }
        else
        {
            g_config.featureLevelMode = FeatureLevelSelection::Auto;
            initWarning = L"Invalid FeatureLevel '" + featureLevelValue + L"' in d3d12_proxy.ini; using auto";
        }
    }

    const int logEnabledValue = GetPrivateProfileIntW(L"Proxy", L"LogEnabled", 1, g_config.configPath.c_str());
    g_config.logEnabled = logEnabledValue != 0;

    wchar_t logFileBuffer[1024] = {};
    GetPrivateProfileStringW(
        L"Proxy",
        L"LogFile",
        L"d3d12_proxy.log",
        logFileBuffer,
        _countof(logFileBuffer),
        g_config.configPath.c_str());

    std::wstring logFileName(logFileBuffer);
    TrimWhitespace(logFileName);
    if (logFileName.empty())
    {
        logFileName = L"d3d12_proxy.log";
    }
    g_config.logFilePath = ResolvePath(g_config.moduleDir, logFileName);

    if (g_config.logEnabled)
    {
        g_logFile = CreateFileW(
            g_config.logFilePath.c_str(),
            GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
    }

    const wchar_t* modeText = g_config.featureLevelMode == FeatureLevelSelection::Auto
        ? L"auto"
        : ProxyFeatureLevelName(g_config.pinnedFeatureLevel);

    ProxyLog(
        L"INFO",
        L"Proxy config: ini=%s (%s), FeatureLevel=%s, LogEnabled=%d, LogFile=%s",
        g_config.configPath.c_str(),
        iniExists ? L"found" : L"not found, using defaults",
        modeText,
        g_config.logEnabled ? 1 : 0,
        g_config.logFilePath.c_str());

    if (!initWarning.empty())
    {
        ProxyLog(L"WARN", L"%s", initWarning.c_str());
    }

    if (g_config.logEnabled && g_logFile == INVALID_HANDLE_VALUE)
    {
        wchar_t debugMessage[512] = {};
        _snwprintf_s(
            debugMessage,
            _countof(debugMessage),
            _TRUNCATE,
            L"[WARN] Could not open log file '%s' (GetLastError=%lu); continuing with OutputDebugString only\r\n",
            g_config.logFilePath.c_str(),
            GetLastError());
        OutputDebugStringW(debugMessage);
    }
}

void ProxyConfigShutdown()
{
    AcquireSRWLockExclusive(&g_logLock);
    if (g_logFile != INVALID_HANDLE_VALUE)
    {
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void ProxyLog(const wchar_t* level, const wchar_t* format, ...)
{
    wchar_t message[2048] = {};
    va_list args;
    va_start(args, format);
    _vsnwprintf_s(message, _countof(message), _TRUNCATE, format, args);
    va_end(args);

    SYSTEMTIME localTime = {};
    GetLocalTime(&localTime);

    wchar_t line[2304] = {};
    _snwprintf_s(
        line,
        _countof(line),
        _TRUNCATE,
        L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%s] %s\r\n",
        localTime.wYear,
        localTime.wMonth,
        localTime.wDay,
        localTime.wHour,
        localTime.wMinute,
        localTime.wSecond,
        localTime.wMilliseconds,
        level != nullptr ? level : L"INFO",
        message);

    OutputDebugStringW(line);

    if (!g_config.logEnabled)
    {
        return;
    }

    const int utf8Length = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (utf8Length <= 1)
    {
        return;
    }

    std::string utf8Line(static_cast<size_t>(utf8Length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, &utf8Line[0], utf8Length, nullptr, nullptr);

    AcquireSRWLockExclusive(&g_logLock);
    if (g_logFile != INVALID_HANDLE_VALUE)
    {
        DWORD bytesWritten = 0;
        WriteFile(g_logFile, utf8Line.data(), static_cast<DWORD>(utf8Length - 1), &bytesWritten, nullptr);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}
