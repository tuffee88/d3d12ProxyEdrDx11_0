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
