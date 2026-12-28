/*Dumpbin /exports d3d12.dll:
104    0 00004910 D3D12CoreCreateLayeredDevice
105    1 000048D0 D3D12CoreGetLayeredDeviceSize
106    2 000047E0 D3D12CoreRegisterLayers

101    3 00006AF0 D3D12CreateDevice
107    4 00010150 D3D12CreateRootSignatureDeserializer
108    5 000101B0 D3D12CreateVersionedRootSignatureDeserializer

109    6 00019218 D3D12DeviceRemovedExtendedData
110    7 00010210 D3D12EnableExperimentalFeatures
102    8 00010270 D3D12GetDebugInterface

111    9 00008F40 D3D12GetInterface
112    A 00010940 D3D12PIXEventsReplaceBlock
113    B 00010950 D3D12PIXGetThreadInfo

114    C 00010960 D3D12PIXNotifyWakeFromFenceSignal
115    D 00010990 D3D12PIXReportCounter
116    E 000102B0 D3D12SerializeRootSignature

117    F 00010310 D3D12SerializeVersionedRootSignature
100   10 00006ED0 GetBehaviorValue
103   11 0000FF40 SetAppCompatStringPointer
*/

#include <Windows.h>
#include <string>
#include <stdio.h>
#include <d3d12.h>
#include <d3dcommon.h>
#include <dxgi.h>

#include "dllAuxCfg.h"
#include "dllAuxCaps.h"
#include "dllAuxTiled.h"
#include "dllAuxPso.h"

extern void enablePixRuntimeAttach(void);

/*This is probably the noob way to do it, but wtf...*/
typedef HRESULT(__cdecl* D3D12CreateDeviceFnc)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

/*Global stuff...*/
HMODULE hL = 0;
D3D12CreateDeviceFnc D3D12CreateDeviceOrg = nullptr;

/*Functions that are just forwarded...at least for now -> See dllAuxFwd.cpp for details*/
FARPROC D3D12CoreCreateLayeredDeviceOrg;
FARPROC D3D12CoreGetLayeredDeviceSizeOrg;
FARPROC D3D12CoreRegisterLayersOrg; 

FARPROC D3D12CreateRootSignatureDeserializerOrg;
FARPROC D3D12CreateVersionedRootSignatureDeserializerOrg;

FARPROC D3D12DeviceRemovedExtendedDataOrg;
FARPROC D3D12EnableExperimentalFeaturesOrg;
FARPROC D3D12GetDebugInterfaceOrg;

FARPROC D3D12GetInterfaceOrg;
FARPROC D3D12PIXEventsReplaceBlockOrg; 
FARPROC D3D12PIXGetThreadInfoOrg; 

FARPROC D3D12PIXNotifyWakeFromFenceSignalOrg;
FARPROC D3D12PIXReportCounterOrg; 
FARPROC D3D12SerializeRootSignatureOrg;

FARPROC D3D12SerializeVersionedRootSignatureOrg;
FARPROC GetBehaviorValueOrg; 
FARPROC SetAppCompatStringPointerOrg; 

namespace
{
    /*All standard feature levels that are valid for D3D12, highest first.*/
    const D3D_FEATURE_LEVEL kFeatureLevelLadder[] =
    {
        D3D_FEATURE_LEVEL_12_2,
        D3D_FEATURE_LEVEL_12_1,
        D3D_FEATURE_LEVEL_12_0,
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
    };

    const wchar_t* HResultName(HRESULT hr)
    {
        switch (hr)
        {
        case S_OK: return L"S_OK";
        case S_FALSE: return L"S_FALSE";
        case E_INVALIDARG: return L"E_INVALIDARG";
        case E_FAIL: return L"E_FAIL";
        case E_OUTOFMEMORY: return L"E_OUTOFMEMORY";
        case E_NOINTERFACE: return L"E_NOINTERFACE";
        case DXGI_ERROR_UNSUPPORTED: return L"DXGI_ERROR_UNSUPPORTED";
        case DXGI_ERROR_DEVICE_REMOVED: return L"DXGI_ERROR_DEVICE_REMOVED";
        case DXGI_ERROR_DEVICE_RESET: return L"DXGI_ERROR_DEVICE_RESET";
        case DXGI_ERROR_DEVICE_HUNG: return L"DXGI_ERROR_DEVICE_HUNG";
        case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE: return L"DXGI_ERROR_NOT_CURRENTLY_AVAILABLE";
        default: return L"";
        }
    }

    void LogHResult(const wchar_t* level, const wchar_t* prefix, HRESULT hr)
    {
        const wchar_t* name = HResultName(hr);
        if (name[0] != L'\0')
        {
            ProxyLog(level, L"%s: 0x%08lX (%s)", prefix, static_cast<unsigned long>(hr), name);
        }
        else
        {
            ProxyLog(level, L"%s: 0x%08lX", prefix, static_cast<unsigned long>(hr));
        }
    }

    /*
     * Resolve the feature level using the official D3D12 capability probe:
     * D3D12CreateDevice(..., ppDevice = nullptr) creates no device and returns
     * S_FALSE when the feature level is supported (or a failure HRESULT otherwise).
     * Candidates never exceed the level requested by the game and descend down to 11_0.
     */
    D3D_FEATURE_LEVEL ResolveAutoFeatureLevel(
        IUnknown* pAdapter,
        D3D_FEATURE_LEVEL requestedLevel,
        REFIID riid,
        bool* outCapabilityConfirmed)
    {
        bool haveCandidate = false;
        D3D_FEATURE_LEVEL selectedLevel = D3D_FEATURE_LEVEL_11_0;
        bool confirmed = false;

        for (const D3D_FEATURE_LEVEL level : kFeatureLevelLadder)
        {
            if (level > requestedLevel)
            {
                continue;
            }

            haveCandidate = true;
            const HRESULT hrProbe = D3D12CreateDeviceOrg(pAdapter, level, riid, nullptr);
            const wchar_t* levelName = ProxyFeatureLevelName(level);

            wchar_t prefix[128] = {};
            _snwprintf_s(prefix, _countof(prefix), _TRUNCATE, L"Feature level probe %s", levelName);

            if (SUCCEEDED(hrProbe))
            {
                LogHResult(L"INFO", prefix, hrProbe);
                ProxyLog(L"INFO", L"Feature level probe %s -> supported", levelName);
                selectedLevel = level;
                confirmed = true;
                break;
            }

            LogHResult(L"INFO", prefix, hrProbe);
            ProxyLog(L"INFO", L"Feature level probe %s -> not supported", levelName);
        }

        if (!haveCandidate)
        {
            /*Requested level below 11_0: pass through as-is so the original call reports the error.*/
            selectedLevel = requestedLevel;
        }
        else if (!confirmed)
        {
            ProxyLog(L"WARN", L"No feature level capability probe succeeded; attempting creation at 11_0 and returning the original result");
            selectedLevel = D3D_FEATURE_LEVEL_11_0;
        }

        if (outCapabilityConfirmed != nullptr)
        {
            *outCapabilityConfirmed = confirmed;
        }
        return selectedLevel;
    }
}

/*Main Entry point*/
BOOL APIENTRY DllMain( HMODULE hModule,
                       DWORD  ul_reason_for_call,
                       LPVOID lpReserved
                     )
{
    switch (ul_reason_for_call)
    {
    case DLL_PROCESS_ATTACH:
    {
        ProxyConfigInit(hModule);
        ProxyLog(L"INFO", L"Proxy DLL process attach (module=0x%p)", hModule);

        /*Load original function dll: Try d3d12_original.dll next to this proxy DLL first - fall back to the system32 d3d12.dll if unsuccessful*/
        const std::wstring originalDllPath = ProxyGetConfig().moduleDir + L"\\d3d12_original.dll";
        hL = LoadLibraryW(originalDllPath.c_str());
        if (hL != NULL)
        {
            wchar_t loadedModulePath[MAX_PATH] = {};
            GetModuleFileNameW(hL, loadedModulePath, _countof(loadedModulePath));
            ProxyLog(L"INFO", L"D3D12CreateDevice - Loaded '%s' (module=0x%p)", loadedModulePath, hL);
        }
        else 
        {
            const DWORD originalLoadError = GetLastError();

            wchar_t systemDirectory[MAX_PATH] = {};
            const UINT systemDirectoryLength = GetSystemDirectoryW(systemDirectory, _countof(systemDirectory));
            std::wstring systemDllPath = systemDirectoryLength > 0 && systemDirectoryLength < _countof(systemDirectory)
                ? std::wstring(systemDirectory) + L"\\d3d12.dll"
                : std::wstring(L"d3d12.dll");

            hL = LoadLibraryExW(systemDllPath.c_str(), NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
            ProxyLog(
                L"INFO",
                L"D3D12CreateDevice - Couldn't load '%s' (GetLastError=%lu), attempting '%s' instead",
                originalDllPath.c_str(),
                originalLoadError,
                systemDllPath.c_str());
            if (hL != NULL)
            {
                wchar_t loadedModulePath[MAX_PATH] = {};
                GetModuleFileNameW(hL, loadedModulePath, _countof(loadedModulePath));
                ProxyLog(L"INFO", L"D3D12CreateDevice - Loaded '%s' (module=0x%p)", loadedModulePath, hL);
            }
        }

        if (hL == NULL)
        {
            ProxyLog(L"ERROR", L"D3D12CreateDevice - Failed to load an original d3d12 DLL (GetLastError=%lu); proxy disabled", GetLastError());
            ProxyConfigShutdown();
            return FALSE; /*Exit on Error*/
        }

        /*Attempt to insert Pix runtime if avilable - see https://devblogs.microsoft.com/pix/taking-a-capture/ for extended debugging purposes, have a look at dllAuxDbg.cpp for details*/
        ProxyLog(L"INFO", L"D3D12CreateDevice - DEBUG: Checking Pix support");
        enablePixRuntimeAttach();       

        /*Get function addrs from original dll*/
        D3D12CreateDeviceOrg = (D3D12CreateDeviceFnc)GetProcAddress(hL, "D3D12CreateDevice");
        
        D3D12CoreCreateLayeredDeviceOrg = GetProcAddress(hL, "D3D12CoreCreateLayeredDevice");              
        D3D12CoreGetLayeredDeviceSizeOrg = GetProcAddress(hL, "D3D12CoreGetLayeredDeviceSize");
        D3D12CoreRegisterLayersOrg = GetProcAddress(hL, "D3D12CoreRegisterLayers");

        D3D12CreateRootSignatureDeserializerOrg = GetProcAddress(hL, "D3D12CreateRootSignatureDeserializer");
        D3D12CreateVersionedRootSignatureDeserializerOrg = GetProcAddress(hL, "D3D12CreateVersionedRootSignatureDeserializer");

        D3D12DeviceRemovedExtendedDataOrg = GetProcAddress(hL, "D3D12DeviceRemovedExtendedData");
        D3D12EnableExperimentalFeaturesOrg = GetProcAddress(hL, "D3D12EnableExperimentalFeatures");
        D3D12GetDebugInterfaceOrg = GetProcAddress(hL, "D3D12GetDebugInterface");

        D3D12GetInterfaceOrg = GetProcAddress(hL, "D3D12GetInterface");
        D3D12PIXEventsReplaceBlockOrg = GetProcAddress(hL, "D3D12PIXEventsReplaceBlock");
        D3D12PIXGetThreadInfoOrg = GetProcAddress(hL, "D3D12PIXGetThreadInfo");

        D3D12PIXNotifyWakeFromFenceSignalOrg = GetProcAddress(hL, "D3D12PIXNotifyWakeFromFenceSignal");
        D3D12PIXReportCounterOrg = GetProcAddress(hL, "D3D12PIXReportCounter");
        D3D12SerializeRootSignatureOrg = GetProcAddress(hL, "D3D12SerializeRootSignature");

        D3D12SerializeVersionedRootSignatureOrg = GetProcAddress(hL, "D3D12SerializeVersionedRootSignature");
        GetBehaviorValueOrg = GetProcAddress(hL, "GetBehaviorValue");
        SetAppCompatStringPointerOrg = GetProcAddress(hL, "SetAppCompatStringPointer");

        if (D3D12CreateDeviceOrg == nullptr)
        {
            ProxyLog(L"ERROR", L"D3D12CreateDevice - Export not found in original DLL; proxy cannot intercept device creation");
        }
        else
        {
            ProxyLog(L"INFO", L"D3D12CreateDevice - Resolved original exports");
        }
                
        break;
    }
    case DLL_THREAD_ATTACH:
        break;
    case DLL_THREAD_DETACH:
        break;
    case DLL_PROCESS_DETACH:
        ProxyLog(L"INFO", L"Proxy DLL process detach");
        ProxyPsoUninstallAll();
        ProxyTiledUninstallAll();
        ProxyCapsUninstallAll();
        if (hL != NULL)
        {
            FreeLibrary(hL);
            hL = NULL;
        }
        ProxyConfigShutdown();
        break;
    }
    return TRUE;
}

/*Proxy D3D12CreateDevice function*/
HRESULT Proxy_D3D12CreateDevice(
    IUnknown* pAdapter,
    D3D_FEATURE_LEVEL MinimumFeatureLevel,
    REFIID            riid,
    void** ppDevice)
{
    const ProxyConfig& config = ProxyGetConfig();

    ProxyLog(
        L"INFO",
        L"D3D12CreateDevice requested=%s pAdapter=0x%p ppDevice=0x%p",
        ProxyFeatureLevelName(MinimumFeatureLevel),
        pAdapter,
        ppDevice);

    /*Check function addr from original dll and call D3D12CreateDevice with the resolved feature level*/
    if (D3D12CreateDeviceOrg == nullptr)
    {
        ProxyLog(L"ERROR", L"D3D12CreateDevice - Original function address unavailable, quitting!");
        return S_FALSE;
    }

    /*When an advertised feature-level ceiling is configured, requests above it fail
     *just like on a real device (DXGI_ERROR_UNSUPPORTED). Requests at/below it are
     *still resolved to the real driver's level so the hoist can create a device.*/
    if (config.caps.featureLevelOverrideEnabled && MinimumFeatureLevel > config.caps.featureLevelOverride)
    {
        ProxyLog(
            L"WARN",
            L"D3D12CreateDevice requested=%s exceeds OverrideFeatureLevel=%s; returning DXGI_ERROR_UNSUPPORTED",
            ProxyFeatureLevelName(MinimumFeatureLevel),
            ProxyFeatureLevelName(config.caps.featureLevelOverride));
        return DXGI_ERROR_UNSUPPORTED;
    }

    D3D_FEATURE_LEVEL resolvedLevel = MinimumFeatureLevel;

    if (config.featureLevelMode == FeatureLevelSelection::Pinned)
    {
        resolvedLevel = config.pinnedFeatureLevel;
        ProxyLog(
            L"INFO",
            L"Feature level mode: pinned; resolved=%s (skipping capability probe)",
            ProxyFeatureLevelName(resolvedLevel));
    }
    else
    {
        ProxyLog(L"INFO", L"Feature level mode: auto; resolving via capability probes");
        bool capabilityConfirmed = false;
        resolvedLevel = ResolveAutoFeatureLevel(pAdapter, MinimumFeatureLevel, riid, &capabilityConfirmed);

        if (capabilityConfirmed)
        {
            ProxyLog(L"INFO", L"Feature level resolved: %s (capability probe succeeded)", ProxyFeatureLevelName(resolvedLevel));
        }
        else
        {
            ProxyLog(L"WARN", L"Feature level resolved: %s (no capability probe succeeded)", ProxyFeatureLevelName(resolvedLevel));
        }
    }

    const HRESULT hD = D3D12CreateDeviceOrg(
        pAdapter,
        resolvedLevel,
        riid,
        ppDevice);

    wchar_t createPrefix[128] = {};
    _snwprintf_s(
        createPrefix,
        _countof(createPrefix),
        _TRUNCATE,
        L"D3D12CreateDevice create %s",
        ProxyFeatureLevelName(resolvedLevel));
    LogHResult(SUCCEEDED(hD) ? L"INFO" : L"ERROR", createPrefix, hD);
    LogHResult(SUCCEEDED(hD) ? L"INFO" : L"ERROR", L"D3D12CreateDevice result", hD);

    /*Extract some additional useful information from the return code*/
    if (hD == S_OK)
    {
        ProxyLog(L"INFO", L"D3D12CreateDevice - CallResult indicates SUCCESS (S_OK)");
    }
    if (hD == S_FALSE)
    {
        ProxyLog(L"INFO", L"D3D12CreateDevice - CallResult S_FALSE (capability probe succeeded, no device created)");
    }

    if (static_cast<unsigned long>(hD) >= 0x887A0000UL)
    {
        ProxyLog(L"WARN", L"Possible DXGI_ERROR code, check MSDN for more information on: 0x%08lX", static_cast<unsigned long>(hD));
    }

    const bool capsHookWanted = config.caps.AnyOverride() || config.caps.capsTrace || config.caps.tiledTrace;
    if (SUCCEEDED(hD) && ppDevice != nullptr && *ppDevice != nullptr && capsHookWanted)
    {
        const bool hooked = ProxyCapsInstallDeviceHook(*ppDevice);
        if (hooked)
        {
            ProxyLog(L"INFO", L"Caps overlay: CheckFeatureSupport hook installed (overrides=%d, CapsTrace=%d, TiledTrace=%d)",
                config.caps.AnyOverride() ? 1 : 0,
                config.caps.capsTrace ? 1 : 0,
                config.caps.tiledTrace ? 1 : 0);
        }
        else
        {
            ProxyLog(L"WARN", L"Caps overlay: could not install CheckFeatureSupport hook (vtable patch failed)");
        }
    }

    if (SUCCEEDED(hD) && ppDevice != nullptr && *ppDevice != nullptr && config.caps.tiledTrace)
    {
        const bool tiledHooked = ProxyTiledInstallDeviceHook(*ppDevice);
        if (tiledHooked)
        {
            ProxyLog(L"INFO", L"Tiled trace: tiled-resource hooks installed");
        }
        else
        {
            ProxyLog(L"WARN", L"Tiled trace: could not install all tiled-resource hooks (vtable patch failed)");
        }
    }

    if (SUCCEEDED(hD) && ppDevice != nullptr && *ppDevice != nullptr &&
        (config.caps.psoTrace || config.caps.structuredUavPair))
    {
        const bool psoHooked = ProxyPsoInstallDeviceHook(*ppDevice);
        if (psoHooked)
        {
            if (config.caps.psoTrace)
            {
                ProxyLog(L"INFO", L"Pso trace: hooks installed (CreateGraphicsPipelineState, CreateComputePipelineState, GetDeviceRemovedReason)");
            }
            if (config.caps.structuredUavPair)
            {
                ProxyLog(L"INFO", L"Structured-UAV pairing: hooks installed (CreateUnorderedAccessView, CreateComputePipelineState)");
            }
        }
        else
        {
            if (config.caps.psoTrace)
            {
                ProxyLog(L"WARN", L"Pso trace: could not install all PSO trace hooks (vtable patch failed)");
            }
            if (config.caps.structuredUavPair)
            {
                ProxyLog(L"WARN", L"Structured-UAV pairing: could not install all hooks (vtable patch failed)");
            }
        }
    }

    return hD;
}
