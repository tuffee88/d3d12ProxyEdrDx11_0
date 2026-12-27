#pragma once

#include <Windows.h>
#include <d3d12.h>

/*E2 capability overlay: patch ID3D12Device::CheckFeatureSupport in-place on the
 *device's vtable (no COM wrapper, so COM identity/refcounts/GetDevice are unchanged).
 *Only installed when an override or CapsTrace is active.*/
bool ProxyCapsInstallDeviceHook(void* device);

/*Restore all patched vtable slots (called on DLL_PROCESS_DETACH).*/
void ProxyCapsUninstallAll();
