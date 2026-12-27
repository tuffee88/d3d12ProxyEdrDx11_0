#pragma once

#include <Windows.h>
#include <d3dcommon.h>
#include <string>

enum class FeatureLevelSelection
{
    Auto,
    Pinned
};

struct ProxyConfig
{
    FeatureLevelSelection featureLevelMode = FeatureLevelSelection::Auto;
    D3D_FEATURE_LEVEL pinnedFeatureLevel = D3D_FEATURE_LEVEL_11_0;
    bool logEnabled = true;
    std::wstring moduleDir;
    std::wstring configPath;
    std::wstring logFilePath;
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

/*Writes a timestamped line to the log file (if enabled) and to OutputDebugString.*/
void ProxyLog(const wchar_t* level, const wchar_t* format, ...);
