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

    struct FormatNameEntry
    {
        const wchar_t* name;
        DXGI_FORMAT format;
        int group; /*0=baseline, 1=typed-UAV set, 2=optional*/
    };

    const FormatNameEntry kFormatNames[] =
    {
        { L"R32_FLOAT", DXGI_FORMAT_R32_FLOAT, 0 },
        { L"R32_UINT", DXGI_FORMAT_R32_UINT, 0 },
        { L"R32_SINT", DXGI_FORMAT_R32_SINT, 0 },

        { L"R32G32B32A32_FLOAT", DXGI_FORMAT_R32G32B32A32_FLOAT, 1 },
        { L"R32G32B32A32_UINT", DXGI_FORMAT_R32G32B32A32_UINT, 1 },
        { L"R32G32B32A32_SINT", DXGI_FORMAT_R32G32B32A32_SINT, 1 },
        { L"R16G16B16A16_FLOAT", DXGI_FORMAT_R16G16B16A16_FLOAT, 1 },
        { L"R16G16B16A16_UINT", DXGI_FORMAT_R16G16B16A16_UINT, 1 },
        { L"R16G16B16A16_SINT", DXGI_FORMAT_R16G16B16A16_SINT, 1 },
        { L"R8G8B8A8_UNORM", DXGI_FORMAT_R8G8B8A8_UNORM, 1 },
        { L"R8G8B8A8_UINT", DXGI_FORMAT_R8G8B8A8_UINT, 1 },
        { L"R8G8B8A8_SINT", DXGI_FORMAT_R8G8B8A8_SINT, 1 },
        { L"R16_FLOAT", DXGI_FORMAT_R16_FLOAT, 1 },
        { L"R16_UINT", DXGI_FORMAT_R16_UINT, 1 },
        { L"R16_SINT", DXGI_FORMAT_R16_SINT, 1 },
        { L"R8_UNORM", DXGI_FORMAT_R8_UNORM, 1 },
        { L"R8_UINT", DXGI_FORMAT_R8_UINT, 1 },
        { L"R8_SINT", DXGI_FORMAT_R8_SINT, 1 },

        { L"R16G16B16A16_UNORM", DXGI_FORMAT_R16G16B16A16_UNORM, 2 },
        { L"R16G16B16A16_SNORM", DXGI_FORMAT_R16G16B16A16_SNORM, 2 },
        { L"R32G32_FLOAT", DXGI_FORMAT_R32G32_FLOAT, 2 },
        { L"R32G32_UINT", DXGI_FORMAT_R32G32_UINT, 2 },
        { L"R32G32_SINT", DXGI_FORMAT_R32G32_SINT, 2 },
        { L"R10G10B10A2_UNORM", DXGI_FORMAT_R10G10B10A2_UNORM, 2 },
        { L"R10G10B10A2_UINT", DXGI_FORMAT_R10G10B10A2_UINT, 2 },
        { L"R11G11B10_FLOAT", DXGI_FORMAT_R11G11B10_FLOAT, 2 },
        { L"R8G8B8A8_SNORM", DXGI_FORMAT_R8G8B8A8_SNORM, 2 },
        { L"R16G16_FLOAT", DXGI_FORMAT_R16G16_FLOAT, 2 },
        { L"R16G16_UNORM", DXGI_FORMAT_R16G16_UNORM, 2 },
        { L"R16G16_UINT", DXGI_FORMAT_R16G16_UINT, 2 },
        { L"R16G16_SNORM", DXGI_FORMAT_R16G16_SNORM, 2 },
        { L"R16G16_SINT", DXGI_FORMAT_R16G16_SINT, 2 },
        { L"R8G8_UNORM", DXGI_FORMAT_R8G8_UNORM, 2 },
        { L"R8G8_UINT", DXGI_FORMAT_R8G8_UINT, 2 },
        { L"R8G8_SNORM", DXGI_FORMAT_R8G8_SNORM, 2 },
        { L"R8G8_SINT", DXGI_FORMAT_R8G8_SINT, 2 },
        { L"R16_UNORM", DXGI_FORMAT_R16_UNORM, 2 },
        { L"R16_SNORM", DXGI_FORMAT_R16_SNORM, 2 },
        { L"R8_SNORM", DXGI_FORMAT_R8_SNORM, 2 },
        { L"A8_UNORM", DXGI_FORMAT_A8_UNORM, 2 },
        { L"B5G6R5_UNORM", DXGI_FORMAT_B5G6R5_UNORM, 2 },
        { L"B5G5R5A1_UNORM", DXGI_FORMAT_B5G5R5A1_UNORM, 2 },
        { L"B4G4R4A4_UNORM", DXGI_FORMAT_B4G4R4A4_UNORM, 2 },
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

    std::wstring FormatUnsigned(unsigned value)
    {
        wchar_t buffer[32] = {};
        _snwprintf_s(buffer, _countof(buffer), _TRUNCATE, L"%u", value);
        return buffer;
    }

    void AppendWarning(std::vector<std::wstring>& warnings, const std::wstring& text)
    {
        warnings.push_back(text);
    }

    bool EqualsNoCase(const std::wstring& value, const wchar_t* expected)
    {
        return _wcsicmp(value.c_str(), expected) == 0;
    }

    bool ParseBoolText(const std::wstring& value, bool* out)
    {
        if (EqualsNoCase(value, L"1") || EqualsNoCase(value, L"true") ||
            EqualsNoCase(value, L"on") || EqualsNoCase(value, L"yes"))
        {
            *out = true;
            return true;
        }
        if (EqualsNoCase(value, L"0") || EqualsNoCase(value, L"false") ||
            EqualsNoCase(value, L"off") || EqualsNoCase(value, L"no"))
        {
            *out = false;
            return true;
        }
        return false;
    }

    bool ParseFormatToken(const std::wstring& rawToken, DXGI_FORMAT* outFormat)
    {
        std::wstring token = rawToken;
        TrimWhitespace(token);
        if (token.empty())
        {
            return false;
        }

        if (token.size() > 11 && _wcsnicmp(token.c_str(), L"DXGI_FORMAT_", 12) == 0)
        {
            token = token.substr(12);
        }

        for (const FormatNameEntry& entry : kFormatNames)
        {
            if (_wcsicmp(token.c_str(), entry.name) == 0)
            {
                *outFormat = entry.format;
                return true;
            }
        }

        wchar_t* end = nullptr;
        const unsigned long numeric = wcstoul(token.c_str(), &end, 0);
        if (end != token.c_str() && *end == L'\0' && numeric <= 0xFFFFFFFFul)
        {
            *outFormat = static_cast<DXGI_FORMAT>(numeric);
            return true;
        }
        return false;
    }

    bool AddUniqueFormat(std::vector<DXGI_FORMAT>& formats, DXGI_FORMAT format)
    {
        for (const DXGI_FORMAT existing : formats)
        {
            if (existing == format)
            {
                return false;
            }
        }
        formats.push_back(format);
        return true;
    }

    void AppendGroupFormats(std::vector<DXGI_FORMAT>& formats, int groupMask)
    {
        for (const FormatNameEntry& entry : kFormatNames)
        {
            if ((groupMask & (1 << entry.group)) != 0)
            {
                AddUniqueFormat(formats, entry.format);
            }
        }
    }

    unsigned ParseTiledResourcesTier(const std::wstring& value, bool* ok)
    {
        *ok = true;
        if (EqualsNoCase(value, L"0") || EqualsNoCase(value, L"not_supported") ||
            EqualsNoCase(value, L"none"))
        {
            return D3D12_TILED_RESOURCES_TIER_NOT_SUPPORTED;
        }
        if (EqualsNoCase(value, L"1") || EqualsNoCase(value, L"tier1") || EqualsNoCase(value, L"tier_1"))
        {
            return D3D12_TILED_RESOURCES_TIER_1;
        }
        if (EqualsNoCase(value, L"2") || EqualsNoCase(value, L"tier2") || EqualsNoCase(value, L"tier_2"))
        {
            return D3D12_TILED_RESOURCES_TIER_2;
        }
        if (EqualsNoCase(value, L"3") || EqualsNoCase(value, L"tier3") || EqualsNoCase(value, L"tier_3"))
        {
            return D3D12_TILED_RESOURCES_TIER_3;
        }
        *ok = false;
        return D3D12_TILED_RESOURCES_TIER_1;
    }

    unsigned ParseMinPrecision(const std::wstring& value, bool* ok)
    {
        *ok = true;
        unsigned bits = 0;
        if (EqualsNoCase(value, L"none") || EqualsNoCase(value, L"0"))
        {
            return D3D12_SHADER_MIN_PRECISION_SUPPORT_NONE;
        }
        if (EqualsNoCase(value, L"10bit") || EqualsNoCase(value, L"10_bit") || EqualsNoCase(value, L"1"))
        {
            return D3D12_SHADER_MIN_PRECISION_SUPPORT_10_BIT;
        }
        if (EqualsNoCase(value, L"16bit") || EqualsNoCase(value, L"16_bit") || EqualsNoCase(value, L"2"))
        {
            return D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT;
        }
        if (EqualsNoCase(value, L"both") || EqualsNoCase(value, L"3"))
        {
            return static_cast<D3D12_SHADER_MIN_PRECISION_SUPPORT>(
                D3D12_SHADER_MIN_PRECISION_SUPPORT_10_BIT | D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT);
        }

        wchar_t* end = nullptr;
        const unsigned long numeric = wcstoul(value.c_str(), &end, 0);
        if (end != value.c_str() && *end == L'\0' && numeric <= 3)
        {
            bits = static_cast<unsigned>(numeric);
            return static_cast<D3D12_SHADER_MIN_PRECISION_SUPPORT>(bits);
        }
        *ok = false;
        return D3D12_SHADER_MIN_PRECISION_SUPPORT_NONE;
    }

    const wchar_t* TriStateText(CapsTriState state)
    {
        switch (state)
        {
        case CapsTriState::Off: return L"off";
        case CapsTriState::On: return L"on";
        default: return L"auto";
        }
    }

    std::wstring FormatListSummary(const CapsOverrideConfig& caps)
    {
        if (caps.typedUavLoadFormats.empty())
        {
            return caps.typedUavLoadFormatsSpecified ? std::wstring(L"none") : std::wstring(L"(not specified)");
        }

        std::wstring result;
        for (size_t i = 0; i < caps.typedUavLoadFormats.size(); ++i)
        {
            if (i != 0)
            {
                result += L",";
            }
            const DXGI_FORMAT format = caps.typedUavLoadFormats[i];
            const wchar_t* name = ProxyDxgiFormatName(format);
            if (name != nullptr)
            {
                result += name;
            }
            else
            {
                result += FormatUnsigned(static_cast<unsigned>(format));
            }
        }
        return result;
    }

    std::wstring MinPrecisionSummary(const CapsOverrideConfig& caps)
    {
        if (!caps.minPrecisionSet)
        {
            return L"off";
        }
        switch (caps.minPrecision)
        {
        case D3D12_SHADER_MIN_PRECISION_SUPPORT_NONE: return L"none";
        case D3D12_SHADER_MIN_PRECISION_SUPPORT_10_BIT: return L"10bit";
        case D3D12_SHADER_MIN_PRECISION_SUPPORT_16_BIT: return L"16bit";
        default:
            return FormatUnsigned(static_cast<unsigned>(caps.minPrecision));
        }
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

const wchar_t* ProxyDxgiFormatName(DXGI_FORMAT format)
{
    for (const FormatNameEntry& entry : kFormatNames)
    {
        if (entry.format == format)
        {
            return entry.name;
        }
    }
    /*Display-only names for block-compressed formats (not accepted in the
     *typed-UAV format config lists).*/
    static const FormatNameEntry kBlockCompressedNames[] =
    {
        { L"BC1_TYPELESS", DXGI_FORMAT_BC1_TYPELESS, 63 },
        { L"BC1_UNORM", DXGI_FORMAT_BC1_UNORM, 63 },
        { L"BC1_UNORM_SRGB", DXGI_FORMAT_BC1_UNORM_SRGB, 63 },
        { L"BC2_TYPELESS", DXGI_FORMAT_BC2_TYPELESS, 63 },
        { L"BC2_UNORM", DXGI_FORMAT_BC2_UNORM, 63 },
        { L"BC2_UNORM_SRGB", DXGI_FORMAT_BC2_UNORM_SRGB, 63 },
        { L"BC3_TYPELESS", DXGI_FORMAT_BC3_TYPELESS, 63 },
        { L"BC3_UNORM", DXGI_FORMAT_BC3_UNORM, 63 },
        { L"BC3_UNORM_SRGB", DXGI_FORMAT_BC3_UNORM_SRGB, 63 },
        { L"BC4_TYPELESS", DXGI_FORMAT_BC4_TYPELESS, 63 },
        { L"BC4_UNORM", DXGI_FORMAT_BC4_UNORM, 63 },
        { L"BC4_SNORM", DXGI_FORMAT_BC4_SNORM, 63 },
        { L"BC5_TYPELESS", DXGI_FORMAT_BC5_TYPELESS, 63 },
        { L"BC5_UNORM", DXGI_FORMAT_BC5_UNORM, 63 },
        { L"BC5_SNORM", DXGI_FORMAT_BC5_SNORM, 63 },
        { L"BC6H_TYPELESS", DXGI_FORMAT_BC6H_TYPELESS, 63 },
        { L"BC6H_UF16", DXGI_FORMAT_BC6H_UF16, 63 },
        { L"BC6H_SF16", DXGI_FORMAT_BC6H_SF16, 63 },
        { L"BC7_TYPELESS", DXGI_FORMAT_BC7_TYPELESS, 63 },
        { L"BC7_UNORM", DXGI_FORMAT_BC7_UNORM, 63 },
        { L"BC7_UNORM_SRGB", DXGI_FORMAT_BC7_UNORM_SRGB, 63 },
    };
    for (const FormatNameEntry& entry : kBlockCompressedNames)
    {
        if (entry.format == format)
        {
            return entry.name;
        }
    }
    return nullptr;
}

void ProxyConfigInit(HMODULE hModule)
{
    g_config = ProxyConfig{};
    g_config.moduleDir = GetModuleDirectory(hModule);
    g_config.configPath = g_config.moduleDir + L"\\d3d12_proxy.ini";

    const bool iniExists = GetFileAttributesW(g_config.configPath.c_str()) != INVALID_FILE_ATTRIBUTES;
    std::vector<std::wstring> initWarnings;
    const wchar_t* iniPath = g_config.configPath.c_str();

    wchar_t featureLevelBuffer[128] = {};
    GetPrivateProfileStringW(L"Proxy", L"FeatureLevel", L"auto", featureLevelBuffer, _countof(featureLevelBuffer), iniPath);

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
            AppendWarning(initWarnings, L"Invalid FeatureLevel '" + featureLevelValue + L"' in d3d12_proxy.ini; using auto");
        }
    }

    const int logEnabledValue = GetPrivateProfileIntW(L"Proxy", L"LogEnabled", 1, iniPath);
    g_config.logEnabled = logEnabledValue != 0;

    wchar_t logFileBuffer[1024] = {};
    GetPrivateProfileStringW(L"Proxy", L"LogFile", L"d3d12_proxy.log", logFileBuffer, _countof(logFileBuffer), iniPath);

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

    /*PixAttach*/
    wchar_t pixAttachBuffer[64] = {};
    GetPrivateProfileStringW(L"Proxy", L"PixAttach", L"0", pixAttachBuffer, _countof(pixAttachBuffer), iniPath);
    std::wstring pixAttachValue(pixAttachBuffer);
    TrimWhitespace(pixAttachValue);
    if (!pixAttachValue.empty())
    {
        bool parsedBool = false;
        if (ParseBoolText(pixAttachValue, &parsedBool))
        {
            g_config.pixAttach = parsedBool;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid PixAttach '" + pixAttachValue + L"' in d3d12_proxy.ini; using 0");
        }
    }

    CapsOverrideConfig& caps = g_config.caps;

    /*OverrideFeatureLevel*/
    wchar_t overrideFeatureLevelBuffer[128] = {};
    GetPrivateProfileStringW(L"Proxy", L"OverrideFeatureLevel", L"", overrideFeatureLevelBuffer,
        _countof(overrideFeatureLevelBuffer), iniPath);
    std::wstring overrideFeatureLevelValue(overrideFeatureLevelBuffer);
    TrimWhitespace(overrideFeatureLevelValue);
    if (!overrideFeatureLevelValue.empty() &&
        !EqualsNoCase(overrideFeatureLevelValue, L"off") &&
        !EqualsNoCase(overrideFeatureLevelValue, L"auto") &&
        !EqualsNoCase(overrideFeatureLevelValue, L"none"))
    {
        D3D_FEATURE_LEVEL parsedLevel = D3D_FEATURE_LEVEL_11_0;
        if (ProxyParseFeatureLevelName(overrideFeatureLevelValue.c_str(), &parsedLevel))
        {
            caps.featureLevelOverrideEnabled = true;
            caps.featureLevelOverride = parsedLevel;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid OverrideFeatureLevel '" + overrideFeatureLevelValue + L"' in d3d12_proxy.ini; ignoring override");
        }
    }

    /*OverrideTypedUavLoad*/
    wchar_t overrideTypedUavBuffer[128] = {};
    GetPrivateProfileStringW(L"Proxy", L"OverrideTypedUavLoad", L"", overrideTypedUavBuffer,
        _countof(overrideTypedUavBuffer), iniPath);
    std::wstring overrideTypedUavValue(overrideTypedUavBuffer);
    TrimWhitespace(overrideTypedUavValue);
    if (!overrideTypedUavValue.empty() && !EqualsNoCase(overrideTypedUavValue, L"auto"))
    {
        bool parsedBool = false;
        if (ParseBoolText(overrideTypedUavValue, &parsedBool))
        {
            caps.typedUavLoad = parsedBool ? CapsTriState::On : CapsTriState::Off;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid OverrideTypedUavLoad '" + overrideTypedUavValue + L"' in d3d12_proxy.ini; using auto");
        }
    }

    /*OverrideTypedUavLoadFormats*/
    wchar_t overrideFormatsBuffer[4096] = {};
    GetPrivateProfileStringW(L"Proxy", L"OverrideTypedUavLoadFormats", L"", overrideFormatsBuffer,
        _countof(overrideFormatsBuffer), iniPath);
    std::wstring overrideFormatsValue(overrideFormatsBuffer);
    TrimWhitespace(overrideFormatsValue);
    if (!overrideFormatsValue.empty())
    {
        caps.typedUavLoadFormatsSpecified = true;
        std::wstring invalidTokens;
        size_t position = 0;
        while (position < overrideFormatsValue.size())
        {
            size_t end = position;
            while (end < overrideFormatsValue.size())
            {
                const wchar_t c = overrideFormatsValue[end];
                if (c == L',' || c == L';' || c == L' ' || c == L'\t' || c == L'\r' || c == L'\n')
                {
                    break;
                }
                ++end;
            }
            if (end == position)
            {
                ++position;
                continue;
            }

            std::wstring token = overrideFormatsValue.substr(position, end - position);
            position = end;

            if (EqualsNoCase(token, L"set"))
            {
                AppendGroupFormats(caps.typedUavLoadFormats, 1 << 1);
            }
            else if (EqualsNoCase(token, L"baseline"))
            {
                AppendGroupFormats(caps.typedUavLoadFormats, 1 << 0);
            }
            else if (EqualsNoCase(token, L"optional"))
            {
                AppendGroupFormats(caps.typedUavLoadFormats, 1 << 2);
            }
            else if (EqualsNoCase(token, L"all"))
            {
                AppendGroupFormats(caps.typedUavLoadFormats, (1 << 0) | (1 << 1) | (1 << 2));
            }
            else if (EqualsNoCase(token, L"none"))
            {
                /*explicitly empty*/
            }
            else
            {
                DXGI_FORMAT parsedFormat = DXGI_FORMAT_UNKNOWN;
                if (ParseFormatToken(token, &parsedFormat))
                {
                    AddUniqueFormat(caps.typedUavLoadFormats, parsedFormat);
                }
                else
                {
                    if (!invalidTokens.empty())
                    {
                        invalidTokens += L",";
                    }
                    invalidTokens += token;
                }
            }
        }

        if (!invalidTokens.empty())
        {
            AppendWarning(initWarnings,
                L"Invalid OverrideTypedUavLoadFormats token(s) '" + invalidTokens + L"' in d3d12_proxy.ini; ignored");
        }
        if (caps.typedUavLoad != CapsTriState::On)
        {
            AppendWarning(initWarnings,
                L"OverrideTypedUavLoadFormats is set but OverrideTypedUavLoad is not 1; FORMAT_SUPPORT2 will be overridden independently");
        }
    }
    else if (caps.typedUavLoad == CapsTriState::On)
    {
        /*Couple the master flag to the 15-format typed UAV set by default.*/
        AppendGroupFormats(caps.typedUavLoadFormats, 1 << 1);
    }

    /*OverrideTiledResourcesTier*/
    wchar_t overrideTiledBuffer[128] = {};
    GetPrivateProfileStringW(L"Proxy", L"OverrideTiledResourcesTier", L"", overrideTiledBuffer,
        _countof(overrideTiledBuffer), iniPath);
    std::wstring overrideTiledValue(overrideTiledBuffer);
    TrimWhitespace(overrideTiledValue);
    if (!overrideTiledValue.empty() &&
        !EqualsNoCase(overrideTiledValue, L"off") &&
        !EqualsNoCase(overrideTiledValue, L"auto"))
    {
        bool ok = false;
        const unsigned tier = ParseTiledResourcesTier(overrideTiledValue, &ok);
        if (ok)
        {
            caps.tiledResourcesTierSet = true;
            caps.tiledResourcesTier = static_cast<D3D12_TILED_RESOURCES_TIER>(tier);
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid OverrideTiledResourcesTier '" + overrideTiledValue + L"' in d3d12_proxy.ini; ignoring override");
        }
    }

    /*OverrideMinPrecision*/
    wchar_t overrideMinPrecBuffer[128] = {};
    GetPrivateProfileStringW(L"Proxy", L"OverrideMinPrecision", L"", overrideMinPrecBuffer,
        _countof(overrideMinPrecBuffer), iniPath);
    std::wstring overrideMinPrecValue(overrideMinPrecBuffer);
    TrimWhitespace(overrideMinPrecValue);
    if (!overrideMinPrecValue.empty() &&
        !EqualsNoCase(overrideMinPrecValue, L"off") &&
        !EqualsNoCase(overrideMinPrecValue, L"auto"))
    {
        bool ok = false;
        const unsigned support = ParseMinPrecision(overrideMinPrecValue, &ok);
        if (ok)
        {
            caps.minPrecisionSet = true;
            caps.minPrecision = static_cast<D3D12_SHADER_MIN_PRECISION_SUPPORT>(support);
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid OverrideMinPrecision '" + overrideMinPrecValue + L"' in d3d12_proxy.ini; ignoring override");
        }
    }

    /*CapsTrace*/
    wchar_t capsTraceBuffer[64] = {};
    GetPrivateProfileStringW(L"Proxy", L"CapsTrace", L"0", capsTraceBuffer, _countof(capsTraceBuffer), iniPath);
    std::wstring capsTraceValue(capsTraceBuffer);
    TrimWhitespace(capsTraceValue);
    if (!capsTraceValue.empty())
    {
        bool parsedBool = false;
        if (ParseBoolText(capsTraceValue, &parsedBool))
        {
            caps.capsTrace = parsedBool;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid CapsTrace '" + capsTraceValue + L"' in d3d12_proxy.ini; using 0");
        }
    }

    /*TiledTrace*/
    wchar_t tiledTraceBuffer[64] = {};
    GetPrivateProfileStringW(L"Proxy", L"TiledTrace", L"0", tiledTraceBuffer, _countof(tiledTraceBuffer), iniPath);
    std::wstring tiledTraceValue(tiledTraceBuffer);
    TrimWhitespace(tiledTraceValue);
    if (!tiledTraceValue.empty())
    {
        bool parsedBool = false;
        if (ParseBoolText(tiledTraceValue, &parsedBool))
        {
            caps.tiledTrace = parsedBool;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid TiledTrace '" + tiledTraceValue + L"' in d3d12_proxy.ini; using 0");
        }
    }

    /*PsoTrace*/
    wchar_t psoTraceBuffer[64] = {};
    GetPrivateProfileStringW(L"Proxy", L"PsoTrace", L"0", psoTraceBuffer, _countof(psoTraceBuffer), iniPath);
    std::wstring psoTraceValue(psoTraceBuffer);
    TrimWhitespace(psoTraceValue);
    if (!psoTraceValue.empty())
    {
        bool parsedBool = false;
        if (ParseBoolText(psoTraceValue, &parsedBool))
        {
            caps.psoTrace = parsedBool;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid PsoTrace '" + psoTraceValue + L"' in d3d12_proxy.ini; using 0");
        }
    }

    /*PsoDump*/
    wchar_t psoDumpBuffer[64] = {};
    GetPrivateProfileStringW(L"Proxy", L"PsoDump", L"0", psoDumpBuffer, _countof(psoDumpBuffer), iniPath);
    std::wstring psoDumpValue(psoDumpBuffer);
    TrimWhitespace(psoDumpValue);
    if (!psoDumpValue.empty())
    {
        bool parsedBool = false;
        if (ParseBoolText(psoDumpValue, &parsedBool))
        {
            caps.psoDump = parsedBool;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid PsoDump '" + psoDumpValue + L"' in d3d12_proxy.ini; using 0");
        }
    }

    /*PsoDumpDir: relative paths resolve against the proxy DLL directory (the
     *game folder by default), matching LogFile.*/
    wchar_t psoDumpDirBuffer[1024] = {};
    GetPrivateProfileStringW(L"Proxy", L"PsoDumpDir", L"pso_dump", psoDumpDirBuffer,
        _countof(psoDumpDirBuffer), iniPath);
    std::wstring psoDumpDirName(psoDumpDirBuffer);
    TrimWhitespace(psoDumpDirName);
    if (psoDumpDirName.empty())
    {
        psoDumpDirName = L"pso_dump";
    }
    caps.psoDumpDir = ResolvePath(g_config.moduleDir, psoDumpDirName);

    /*StructuredUavPair*/
    wchar_t structuredUavPairBuffer[64] = {};
    GetPrivateProfileStringW(L"Proxy", L"StructuredUavPair", L"0", structuredUavPairBuffer,
        _countof(structuredUavPairBuffer), iniPath);
    std::wstring structuredUavPairValue(structuredUavPairBuffer);
    TrimWhitespace(structuredUavPairValue);
    if (!structuredUavPairValue.empty())
    {
        bool parsedBool = false;
        if (ParseBoolText(structuredUavPairValue, &parsedBool))
        {
            caps.structuredUavPair = parsedBool;
        }
        else
        {
            AppendWarning(initWarnings,
                L"Invalid StructuredUavPair '" + structuredUavPairValue + L"' in d3d12_proxy.ini; using 0");
        }
    }

    if (caps.psoDump && !caps.psoTrace)
    {
        AppendWarning(initWarnings,
            L"PsoDump=1 requires PsoTrace=1; shader dumps disabled");
        caps.psoDump = false;
    }

    const wchar_t* modeText = g_config.featureLevelMode == FeatureLevelSelection::Auto
        ? L"auto"
        : ProxyFeatureLevelName(g_config.pinnedFeatureLevel);

    ProxyLog(
        L"INFO",
        L"Proxy config: ini=%s (%s), FeatureLevel=%s, LogEnabled=%d, LogFile=%s, PixAttach=%d",
        g_config.configPath.c_str(),
        iniExists ? L"found" : L"not found, using defaults",
        modeText,
        g_config.logEnabled ? 1 : 0,
        g_config.logFilePath.c_str(),
        g_config.pixAttach ? 1 : 0);

    const std::wstring overrideFeatureText = caps.featureLevelOverrideEnabled
        ? std::wstring(ProxyFeatureLevelName(caps.featureLevelOverride))
        : std::wstring(L"off");
    const std::wstring formatsText = FormatListSummary(caps);
    const std::wstring tiledText = caps.tiledResourcesTierSet
        ? FormatUnsigned(static_cast<unsigned>(caps.tiledResourcesTier))
        : std::wstring(L"off");
    const std::wstring minPrecText = MinPrecisionSummary(caps);
    ProxyLog(
        L"INFO",
        L"Proxy caps config: OverrideFeatureLevel=%s, OverrideTypedUavLoad=%s, OverrideTypedUavLoadFormats=%s (%zu format(s)), OverrideTiledResourcesTier=%s, OverrideMinPrecision=%s, CapsTrace=%d, TiledTrace=%d, PsoTrace=%d, PsoDump=%d, PsoDumpDir=%s, StructuredUavPair=%d",
        overrideFeatureText.c_str(),
        TriStateText(caps.typedUavLoad),
        formatsText.c_str(),
        caps.typedUavLoadFormats.size(),
        tiledText.c_str(),
        minPrecText.c_str(),
        caps.capsTrace ? 1 : 0,
        caps.tiledTrace ? 1 : 0,
        caps.psoTrace ? 1 : 0,
        caps.psoDump ? 1 : 0,
        caps.psoDumpDir.c_str(),
        caps.structuredUavPair ? 1 : 0);

    for (const std::wstring& warning : initWarnings)
    {
        ProxyLog(L"WARN", L"%s", warning.c_str());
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
