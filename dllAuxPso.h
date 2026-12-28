#pragma once

#include <Windows.h>

/*Opt-in, trace-only PSO/device-removed tracing (PsoTrace=1). Patches
 *ID3D12Device::CreateGraphicsPipelineState (slot 10),
 *CreateComputePipelineState (slot 11) and GetDeviceRemovedReason (slot 37) in
 *place; hooks log and forward arguments/return values unchanged. No COM
 *wrapper is used, so COM identity/refcounts/GetDevice are unchanged.*/
bool ProxyPsoInstallDeviceHook(void* device);

/*Restore all patched vtable slots (called on DLL_PROCESS_DETACH).*/
void ProxyPsoUninstallAll();
