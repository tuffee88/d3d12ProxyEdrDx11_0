#pragma once

#include <Windows.h>

/*Stage 0 tiled-resource tracing (opt-in via TiledTrace=1). Trace-only: the
 *hooks log tiled-resource creation and mapping calls, cache per-subresource
 *tiling, and emit per-resource mapped/explicit-NULL/never-mapped rollups at
 *pointer reuse and detach. Original arguments/return values are always
 *forwarded unchanged. No COM wrapper is used; vtables are patched in place per
 *base pointer so COM identity/refcounts are unchanged.*/
bool ProxyTiledTraceEnabled();

/*Install the tiled-resource tracing slots on a device vtable (and optionally
 *on versioned device interfaces when the object supports them).*/
bool ProxyTiledInstallDeviceHook(void* device);

/*Restore all patched vtable slots (called on DLL_PROCESS_DETACH).*/
void ProxyTiledUninstallAll();
