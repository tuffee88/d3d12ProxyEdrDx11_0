# Mock "original" d3d12 DLL used by the proxy tests so no real GPU/driver is required.
add_library(mock_d3d12_original SHARED
    mock_d3d12_original.cpp
)

target_compile_definitions(mock_d3d12_original PRIVATE
    UNICODE
    _UNICODE
    WIN32
    _USRDLL
)

target_compile_options(mock_d3d12_original PRIVATE /W3 /permissive-)

target_link_options(mock_d3d12_original PRIVATE
    "/DEF:${CMAKE_CURRENT_SOURCE_DIR}/mock_d3d12_original.def"
)

set_target_properties(mock_d3d12_original PROPERTIES
    OUTPUT_NAME "d3d12_original"
    PREFIX ""
)

# Self-contained test program. Deliberately does NOT link d3d12.lib; it loads the
# proxy DLL from the current directory at runtime.
add_executable(proxy_test
    proxy_test.cpp
)

target_compile_definitions(proxy_test PRIVATE
    UNICODE
    _UNICODE
    WIN32
)

target_compile_options(proxy_test PRIVATE /W3 /permissive-)

# Hardware capability probe (E1). Like proxy_test, it does NOT link d3d12.lib;
# it resolves D3D12CreateDevice/D3D12GetDebugInterface/D3D12SerializeVersionedRootSignature
# and CreateDXGIFactory1 with GetProcAddress so it can load either system d3d12.dll
# or a fixture-local proxy d3d12.dll. Requires a real D3D12 adapter at run time.
add_executable(caps_probe
    caps_probe.cpp
)

target_compile_definitions(caps_probe PRIVATE
    UNICODE
    _UNICODE
    WIN32
)

target_compile_options(caps_probe PRIVATE /W3 /permissive-)

# Standalone visual demo summarizing the typed-UAV-load investigations:
# canonical VS/PS triangle with three modes (original vector typed load,
# SFI0 strip+rehash wrong lowering, hoisted scalar-R32 patch). Unlike the
# probe it is a normal Win32 graphics application, but it resolves the three
# flat D3D12 exports from System32 d3d12.dll so it can also be launched from
# build\bin\Release (where the proxy/test d3d12.dll lives) without loading the
# proxy; see tests/triangle_demo.cpp and tests/triangle_demo_design.md.
add_executable(triangle_demo
    triangle_demo.cpp
)

target_compile_definitions(triangle_demo PRIVATE
    UNICODE
    _UNICODE
    WIN32
)

target_compile_options(triangle_demo PRIVATE /W3 /permissive-)

target_link_libraries(triangle_demo PRIVATE dxgi user32)

# E2 capability overlay tests. Loads a fixture-local proxy d3d12.dll from
# --proxy-dir; does NOT link d3d12.lib. Runs against the mock fake device
# (MOCK_RETURN_DEVICE=1) or a native d3d12_original.dll in the fixture.
add_executable(overlay_test
    overlay_test.cpp
)

target_compile_definitions(overlay_test PRIVATE
    UNICODE
    _UNICODE
    WIN32
)

target_compile_options(overlay_test PRIVATE /W3 /permissive-)

# Replay host used by run_pso_replay.bat. Same probe-only test binary, but it
# opts into an application-local D3D12Core.dll (Agility SDK) via the
# D3D12SDKVersion/D3D12SDKPath exports that the game executable also exports.
# overlay_test.exe stays without these exports so existing real tests keep
# using the inbox runtime.
add_executable(pso_replay_host
    overlay_test.cpp
)

target_compile_definitions(pso_replay_host PRIVATE
    UNICODE
    _UNICODE
    WIN32
    PSO_REPLAY_HOST=1
)

target_compile_options(pso_replay_host PRIVATE /W3 /permissive-)

# Offline DXBC audit tool (step 2): walks a PsoDump manifest or explicit blobs,
# parses the DXBC container/SFI0 chunk, dynamically loads D3DDisassemble from
# System32\D3DCompiler_47.dll, and reports typed-UAV load / graphics linkage
# findings. Never links d3d12.lib and never modifies the files it reads.
add_executable(dxbc_inspect
    dxbc_inspect.cpp
)

target_compile_definitions(dxbc_inspect PRIVATE
    UNICODE
    _UNICODE
    WIN32
)

target_compile_options(dxbc_inspect PRIVATE /W3 /permissive-)

# Isolated capability probe for the typed-UAV "raw lowering" patch idea:
# dispatches a raw-declared (RWByteAddressBuffer) compute shader against a
# descriptor created as a typed R32G32_UINT buffer UAV, with raw-on-raw and
# typed-on-typed controls. Compiles its HLSL at run time with D3DCompile from
# System32\D3DCompiler_47.dll and resolves d3d12/dxgi exports dynamically; never
# links d3d12.lib, dxgi.lib or d3dcompiler.lib. Exports D3D12SDKVersion/Path so
# the inbox d3d12.dll loader can select a fixture-local Agility D3D12Core.dll.
add_executable(typed_uav_raw_probe
    typed_uav_raw_probe.cpp
)

target_compile_definitions(typed_uav_raw_probe PRIVATE
    UNICODE
    _UNICODE
    WIN32
)

target_compile_options(typed_uav_raw_probe PRIVATE /W3 /permissive-)

# Paired descriptor + shader rewrite POC ("structured pairing") for the
# shape-8 typed-UAV bitonic sort: R32G32_UINT typed view + RWBuffer<uint2>
# shader vs UNKNOWN stride-8 structured view + RWStructuredBuffer<uint2>
# shader. Compiles its HLSL at run time with D3DCompile from
# System32\D3DCompiler_47.dll and resolves d3d12/dxgi exports dynamically;
# never links d3d12.lib, dxgi.lib or d3dcompiler.lib. Exports
# D3D12SDKVersion/Path so the inbox d3d12.dll loader can select a
# fixture-local Agility D3D12Core.dll.
add_executable(structured_uav_pair_probe
    structured_uav_pair_probe.cpp
)

target_compile_definitions(structured_uav_pair_probe PRIVATE
    UNICODE
    _UNICODE
    WIN32
)

target_compile_options(structured_uav_pair_probe PRIVATE /W3 /permissive-)
