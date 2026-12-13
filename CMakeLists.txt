# FastBatch - builds d3d9.dll / d3d11.dll / d3d12.dll proxies for x86 AND x64.
#
#   cmake --preset vs2026            # configures x64 and (via ExternalProject) the x86 counterpart
#   cmake --build --preset release   # builds both architectures
#
# Requires CMake >= 4.2 for the "Visual Studio 18 2026" generator (check: cmake --help).
cmake_minimum_required(VERSION 3.21)
project(FastBatch LANGUAGES CXX)
if(POLICY CMP0225)
    cmake_policy(SET CMP0225 NEW)    # silences the ExternalProject install-prefix warning
endif()

if(NOT MSVC)
    message(FATAL_ERROR "FastBatch targets MSVC (Visual Studio 2026 / cl.exe).")
endif()
if(NOT CMAKE_GENERATOR MATCHES "Visual Studio")
    message(WARNING "Designed for the Visual Studio generator; other generators are untested.")
endif()

option(FB_BUILD_BOTH_ARCHS "Also build the other architecture (x86 <-> x64) via ExternalProject" ON)
option(FB_INNER_BUILD      "Internal: set for the nested other-arch build"                      OFF)
mark_as_advanced(FB_INNER_BUILD)
option(FB_USE_AVX2 "Build the x64 DLLs with AVX2 (they then require an AVX2 CPU)"   OFF)

# ---- per-architecture settings (spec section 6) --------------------------------------------
if(CMAKE_SIZEOF_VOID_P EQUAL 8)
    set(FB_ARCH "x64")
    set(FB_DLL_SUFFIX "64")
    set(FB_ARCH_FLAG "")                 # SSE2 is the x64 baseline; /arch:SSE2 is not an x64 option
    if(FB_USE_AVX2)
        set(FB_ARCH_FLAG /arch:AVX2)
    endif()
else()
    set(FB_ARCH "x86")
    set(FB_DLL_SUFFIX "32")
    set(FB_ARCH_FLAG /arch:SSE2)
endif()

set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "" FORCE)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")   # /MT, /MTd (static CRT)

# Drop CMake's default /EHsc and /GR so /EHa- and /GR- from the spec apply cleanly
foreach(var CMAKE_CXX_FLAGS CMAKE_CXX_FLAGS_DEBUG CMAKE_CXX_FLAGS_RELEASE)
    string(REPLACE "/EHsc" "" ${var} "${${var}}")
    string(REPLACE "/GR"   "" ${var} "${${var}}")
endforeach()
set(CMAKE_CXX_FLAGS_RELEASE "/DNDEBUG")        # optimisation flags are supplied explicitly below

# ---- shared objects (compiled once per arch, linked into all three DLLs) --------------------
add_library(fb_core OBJECT
    FastBatch.cpp
    FB_D3D9.cpp
    FB_D3D11.cpp
    FB_D3D12.cpp
    FastBatch.h)

set(FB_COMPILE_OPTIONS
    /W3 /utf-8 /Zi /GS- /EHa- /GR- ${FB_ARCH_FLAG}
    $<$<CONFIG:Release>:/O2 /Ob3 /Oi /Ot /GL>
    $<$<CONFIG:Debug>:/Od>)
target_compile_definitions(fb_core PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(fb_core PRIVATE ${FB_COMPILE_OPTIONS})

# ---- one DLL per proxied API --------------------------------------------------------------
# Output: bin/<Config>/<arch>/<api>/<api>.dll  -> drop that DLL next to the game .exe
# Export tables are generated from the REAL system DLLs so every export keeps its name AND ordinal
# (needed by executables that import d3d12/d3d11 functions by ordinal, e.g. Atelier Yumia).
option(FB_GENERATE_DEFS "Generate .def files from the real system DLLs (forward all other exports)" ON)
include("${CMAKE_SOURCE_DIR}/cmake/FBGenDef.cmake")

foreach(api d3d9 d3d11 d3d12)
    set(_gen_def "")
    set(_gen_cpp "")
    if(FB_GENERATE_DEFS)
        fb_gen_def(${api} _gen_def _gen_cpp)
    endif()
    if(_gen_def)
        set(_def_file "${_gen_def}")
    else()
        set(_def_file "${CMAKE_SOURCE_DIR}/${api}.def")      # static fallback
    endif()
    add_library(fb_${api} SHARED $<TARGET_OBJECTS:fb_core> ${_def_file} ${_gen_cpp})
    set_target_properties(fb_${api} PROPERTIES
        OUTPUT_NAME            ${api}
        PDB_NAME               FastBatch${FB_DLL_SUFFIX}_${api}
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/bin/$<CONFIG>/${FB_ARCH}"
        PDB_OUTPUT_DIRECTORY     "${CMAKE_SOURCE_DIR}/bin/$<CONFIG>/${FB_ARCH}"
        ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/${api}"      # import libs are not deliverables
        LINKER_LANGUAGE CXX)
    target_link_libraries(fb_${api} PRIVATE user32)
    if(_gen_cpp)    # generated thunk source is compiled as part of the DLL itself
        target_include_directories(fb_${api} PRIVATE "${CMAKE_SOURCE_DIR}")
        target_compile_definitions(fb_${api} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
        target_compile_options(fb_${api} PRIVATE ${FB_COMPILE_OPTIONS})
    endif()
    target_link_options(fb_${api} PRIVATE /DEBUG
        $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF>)
endforeach()

# Convenience aggregate
add_custom_target(fb_all DEPENDS fb_d3d9 fb_d3d11 fb_d3d12)

# ---- build the other architecture in the same invocation ---------------------------------------
if(FB_BUILD_BOTH_ARCHS AND NOT FB_INNER_BUILD)
    include(ExternalProject)
    if(CMAKE_SIZEOF_VOID_P EQUAL 8)
        set(FB_OTHER_PLATFORM "Win32")
        set(FB_OTHER_DIR      "x86")
    else()
        set(FB_OTHER_PLATFORM "x64")
        set(FB_OTHER_DIR      "x64")
    endif()
    ExternalProject_Add(fb_other_arch
        SOURCE_DIR   "${CMAKE_SOURCE_DIR}"
        BINARY_DIR   "${CMAKE_BINARY_DIR}/other-${FB_OTHER_DIR}"
        CMAKE_GENERATOR          "${CMAKE_GENERATOR}"
        CMAKE_GENERATOR_PLATFORM "${FB_OTHER_PLATFORM}"
        CMAKE_GENERATOR_TOOLSET  "${CMAKE_GENERATOR_TOOLSET}"
        CMAKE_ARGS   -DFB_INNER_BUILD=ON -DFB_BUILD_BOTH_ARCHS=OFF -DFB_USE_AVX2=${FB_USE_AVX2}
        BUILD_COMMAND   ${CMAKE_COMMAND} --build <BINARY_DIR> --config $<CONFIG> --target fb_all
        INSTALL_COMMAND ""
        BUILD_ALWAYS ON
        USES_TERMINAL_BUILD ON)
endif()
