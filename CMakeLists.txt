cmake_minimum_required(VERSION 3.20)

project(d3d12ProxyEdrDx11_0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR "This project only supports Windows.")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "This project only supports x64 builds.")
endif()

# Match the existing Visual Studio project: statically linked MSVC runtime.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Keep build outputs in predictable folders:
#   <build>/bin/<Config>/d3d12.dll
#   <build>/bin/<Config>/d3d12_original.dll  (test mock)
#   <build>/bin/<Config>/proxy_test.exe
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

enable_language(ASM_MASM)

add_library(d3d12AddExp UNKNOWN IMPORTED)
set_target_properties(d3d12AddExp PROPERTIES
    IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/d3d12AddExp.lib")

add_library(d3d12_proxy SHARED
    dllmain.cpp
    dllAuxCaps.cpp
    dllAuxCfg.cpp
    dllAuxDbg.cpp
    dllAuxTiled.cpp
    dllAuxPso.cpp
    dllAuxFwd.cpp
    dllAuxFwdAsm.asm
)

target_compile_definitions(d3d12_proxy PRIVATE
    UNICODE
    _UNICODE
    WIN32
    _WINDOWS
    _USRDLL
    D3D12PROXYTST_EXPORTS
)

target_compile_options(d3d12_proxy PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:/W3 /permissive->
)

target_include_directories(d3d12_proxy PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")

target_link_libraries(d3d12_proxy PRIVATE d3d12 d3d12AddExp)

# Preserve the exact export names and ordinals of the original d3d12.dll.
target_link_options(d3d12_proxy PRIVATE "/DEF:${CMAKE_CURRENT_SOURCE_DIR}/dllmain.def")

set_target_properties(d3d12_proxy PROPERTIES
    OUTPUT_NAME "d3d12"
    PREFIX ""
)

include(CTest)
if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
