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
