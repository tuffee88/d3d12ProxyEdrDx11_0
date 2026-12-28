#pragma once

#include <Windows.h>
#include <d3d12.h>
#include <d3dcommon.h>
#include <string>
#include <vector>

enum class FeatureLevelSelection
{
    Auto,
    Pinned
};

enum class CapsTriState
{
    Auto,
    Off,
    On
};

/*E2 capability overlay configuration. Every option defaults to passthrough.*/
struct CapsOverrideConfig
{
    bool featureLevelOverrideEnabled = false;
    D3D_FEATURE_LEVEL featureLevelOverride = D3D_FEATURE_LEVEL_11_0;

    CapsTriState typedUavLoad = CapsTriState::Auto;
    bool typedUavLoadFormatsSpecified = false;
    std::vector<DXGI_FORMAT> typedUavLoadFormats;

    bool tiledResourcesTierSet = false;
    D3D12_TILED_RESOURCES_TIER tiledResourcesTier = D3D12_TILED_RESOURCES_TIER_1;

    bool minPrecisionSet = false;
    D3D12_SHADER_MIN_PRECISION_SUPPORT minPrecision = D3D12_SHADER_MIN_PRECISION_SUPPORT_NONE;

    bool capsTrace = false;
    bool tiledTrace = false;
    bool psoTrace = false;
    bool psoDump = false;
    std::wstring psoDumpDir;
    bool structuredUavPair = false;

    bool AnyOverride() const
    {
        return featureLevelOverrideEnabled ||
            typedUavLoad != CapsTriState::Auto ||
            !typedUavLoadFormats.empty() ||
            tiledResourcesTierSet ||
            minPrecisionSet;
    }
};

struct ProxyConfig
{
    FeatureLevelSelection featureLevelMode = FeatureLevelSelection::Auto;
    D3D_FEATURE_LEVEL pinnedFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    bool logEnabled = true;
    std::wstring moduleDir;
    std::wstring configPath;
    std::wstring logFilePath;
    bool pixAttach = false;
    CapsOverrideConfig caps;
};

/*Load config from d3d12_proxy.ini next to the proxy DLL and open the log file.*/
void ProxyConfigInit(HMODULE hModule);

/*Flush/close the log file.*/
void ProxyConfigShutdown();

const ProxyConfig& ProxyGetConfig();

/*Returns true and writes *outLevel when name is a valid D3D12 feature level (11_0, 11_1, 12_0, 12_1, 12_2).*/
bool ProxyParseFeatureLevelName(const wchar_t* name, D3D_FEATURE_LEVEL* outLevel);

/*Human readable name for a feature level, e.g. L"11_0".*/
const wchar_t* ProxyFeatureLevelName(D3D_FEATURE_LEVEL level);

/*Human readable name for a DXGI format (nullptr when not in the known table).*/
const wchar_t* ProxyDxgiFormatName(DXGI_FORMAT format);

/*Writes a timestamped line to the log file (if enabled) and to OutputDebugString.*/
void ProxyLog(const wchar_t* level, const wchar_t* format, ...);
