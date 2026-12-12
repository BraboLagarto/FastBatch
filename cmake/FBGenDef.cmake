# FBGenDef.cmake
#
# Generates, for a proxy DLL (d3d9 / d3d11 / d3d12), from the export table of the REAL system DLL:
#   <build>/gen/<api>.def      every export keeps its NAME and ORDINAL
#   <build>/gen/<api>_fwd.cpp  jump thunks for every export we do not implement ourselves
#
# Exports we implement (the hooks) point at our code. Every other export is a tiny thunk
#     x64:  mov rax, &table[i] ; jmp [rax]          x86:  jmp [&table[i]]
# placed in an executable section. A static initializer fills the table from the real DLL in System32
# (by name, or by ordinal for unnamed exports). Registers and stack are untouched, so any signature works.
#
# (Linker-level forwarders to a full path -- "Name=C:\Windows\System32\d3d12.Name" -- are rejected by link.exe
#  both in .def files and in /EXPORT, which is why thunks are used instead.)
#
# Needs dumpbin.exe (ships next to cl.exe). If anything fails the caller falls back to the static <api>.def.

# writes a file only when its content changed (keeps timestamps stable -> no needless rebuilds/relinks)
function(fb__write_if_changed path text)
    set(_old "")
    if(EXISTS "${path}")
        file(READ "${path}" _old)
    endif()
    if(NOT _old STREQUAL text)
        file(WRITE "${path}" "${text}")
    endif()
endfunction()

function(fb_gen_def api out_def out_cpp)
    set(${out_def} "" PARENT_SCOPE)
    set(${out_cpp} "" PARENT_SCOPE)

    # exports implemented by FastBatch itself (must match the extern "C" functions in FB_D3D*.cpp)
    if(api STREQUAL "d3d9")
        set(_impl Direct3DCreate9 Direct3DCreate9Ex D3DPERF_BeginEvent D3DPERF_EndEvent D3DPERF_SetMarker)
    elseif(api STREQUAL "d3d11")
        set(_impl D3D11CreateDevice D3D11CreateDeviceAndSwapChain)
    elseif(api STREQUAL "d3d12")
        set(_impl D3D12CreateDevice D3D12GetDebugInterface D3D12SerializeRootSignature
                  D3D12SerializeVersionedRootSignature D3D12CreateRootSignatureDeserializer
                  D3D12CreateVersionedRootSignatureDeserializer D3D12EnableExperimentalFeatures)
    else()
        return()
    endif()
    set(_fb FB_WrapD3D9Device FB_WrapD3D11Context FB_WrapD3D12CmdList FB_Flush FB_Destroy FB_GetD3D12CommandSignature)

    # --- locate the real DLL (32-bit builds read SysWOW64) ---
    file(TO_CMAKE_PATH "$ENV{SystemRoot}" _win)
    if(NOT _win)
        set(_win "C:/Windows")
    endif()
    if(CMAKE_SIZEOF_VOID_P EQUAL 4 AND EXISTS "${_win}/SysWOW64/${api}.dll")
        set(_src "${_win}/SysWOW64/${api}.dll")
    else()
        set(_src "${_win}/System32/${api}.dll")
    endif()

    get_filename_component(_cl_dir "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(FB_DUMPBIN dumpbin HINTS "${_cl_dir}")
    if(NOT FB_DUMPBIN OR NOT EXISTS "${_src}")
        message(WARNING "FastBatch: cannot read exports of ${api}.dll (dumpbin='${FB_DUMPBIN}', dll='${_src}') - using static ${api}.def")
        return()
    endif()

    execute_process(COMMAND "${FB_DUMPBIN}" /nologo /exports "${_src}"
                    OUTPUT_VARIABLE _dump RESULT_VARIABLE _rc ERROR_QUIET)
    if(NOT _rc EQUAL 0 OR NOT _dump)
        message(WARNING "FastBatch: dumpbin failed on ${_src} - using static ${api}.def")
        return()
    endif()

    # brackets / semicolons confuse CMake list handling
    string(REPLACE "\r" "" _dump "${_dump}")
    string(REPLACE "[" "<" _dump "${_dump}")
    string(REPLACE "]" ">" _dump "${_dump}")
    string(REPLACE ";" "," _dump "${_dump}")
    string(REPLACE "\n" ";" _lines "${_dump}")

    set(_in_table FALSE)
    set(_max_ord 0)
    set(_n_fwd 0)
    set(_found "")
    set(_def_body "")
    set(_thunks "")
    set(_init "")

    foreach(_l IN LISTS _lines)
        if(_l MATCHES "ordinal +hint +RVA +name")
            set(_in_table TRUE)
        elseif(_l MATCHES "^ +Summary")
            set(_in_table FALSE)
        elseif(_in_table)
            set(_name "")
            set(_ord "")
            if(_l MATCHES "^ +([0-9]+) +([0-9A-Fa-f]+) +([0-9A-Fa-f]+) +([A-Za-z_?@$][^ ]*)")
                set(_ord  "${CMAKE_MATCH_1}")          # named:   <ordinal> <hint> <RVA> <name>
                set(_name "${CMAKE_MATCH_4}")
            elseif(_l MATCHES "^ +([0-9]+) +([0-9A-Fa-f]+) +<NONAME>")
                set(_ord  "${CMAKE_MATCH_1}")          # unnamed: <ordinal> <RVA> <NONAME>
                set(_name "NONAME_${_ord}")
            endif()

            if(NOT _ord STREQUAL "")
                if(_ord GREATER _max_ord)
                    set(_max_ord ${_ord})
                endif()
                list(FIND _impl "${_name}" _idx)
                if(_idx GREATER -1)
                    string(APPEND _def_body "    ${_name} @${_ord}\n")          # our own implementation
                    list(APPEND _found "${_name}")
                else()
                    set(_sym "fwd_${_name}")
                    if(_name MATCHES "^NONAME_")
                        string(APPEND _def_body "    ${_name}=${_sym} @${_ord} NONAME\n")
                        string(APPEND _init "    g_fwd_tbl[${_n_fwd}] = (void*)GetProcAddress(m, MAKEINTRESOURCEA(${_ord}));\n")
                    else()
                        string(APPEND _def_body "    ${_name}=${_sym} @${_ord}\n")
                        string(APPEND _init "    g_fwd_tbl[${_n_fwd}] = (void*)GetProcAddress(m, \"${_name}\");\n")
                    endif()
                    string(APPEND _thunks "extern \"C\" __declspec(allocate(\".fwdtext\")) FwdThunk ${_sym} = FB_THUNK(${_n_fwd});\n")
                    math(EXPR _n_fwd "${_n_fwd}+1")
                endif()
            endif()
        endif()
    endforeach()

    if(_n_fwd EQUAL 0 AND NOT _found)
        message(WARNING "FastBatch: could not parse any exports of ${_src} - using static ${api}.def")
        return()
    endif()

    # hooks the real DLL does not export (shouldn't happen) - export by name so the link still works
    foreach(_n IN LISTS _impl)
        list(FIND _found "${_n}" _idx)
        if(_idx EQUAL -1)
            string(APPEND _def_body "    ${_n}\n")
        endif()
    endforeach()

    # engine C-ABI: explicit ordinals above everything the real DLL uses
    foreach(_n IN LISTS _fb)
        math(EXPR _max_ord "${_max_ord}+1")
        string(APPEND _def_body "    ${_n} @${_max_ord}\n")
    endforeach()

    # ---------------- <api>.def ----------------
    set(_def_text "LIBRARY ${api}\nEXPORTS\n${_def_body}")

    # ---------------- <api>_fwd.cpp ----------------
    set(_n_tbl ${_n_fwd})
    if(_n_tbl EQUAL 0)
        set(_n_tbl 1)
    endif()
    set(_cpp_text "// GENERATED by cmake/FBGenDef.cmake from ${_src} - do not edit
#include \"FastBatch.h\"

#pragma section(\".fwdtext\", read, execute)

static void* g_fwd_tbl[${_n_tbl}];

#pragma pack(push, 1)
#if defined(_M_X64)
struct FwdThunk { unsigned char mov[2]; void* addr; unsigned char jmp[2]; };        // mov rax, imm64 ; jmp [rax]
#define FB_THUNK(i) { { 0x48, 0xB8 }, &g_fwd_tbl[i], { 0xFF, 0x20 } }
#else
struct FwdThunk { unsigned char jmp[2]; void* addr; };                              // jmp dword ptr [imm32]
#define FB_THUNK(i) { { 0xFF, 0x25 }, &g_fwd_tbl[i] }
#endif
#pragma pack(pop)

${_thunks}
namespace {
struct FwdInit {
    FwdInit() {
        HMODULE m = fb::LoadSystemDll(L\"${api}.dll\");
        if (!m) return;
${_init}    }
} g_fwd_init;
}
")

    set(_gen_dir "${CMAKE_BINARY_DIR}/gen")
    set(_def "${_gen_dir}/${api}.def")
    set(_cpp "${_gen_dir}/${api}_fwd.cpp")
    fb__write_if_changed("${_def}" "${_def_text}")
    fb__write_if_changed("${_cpp}" "${_cpp_text}")

    message(STATUS "FastBatch: ${api} proxy exports generated from ${_src} (${_n_fwd} forwarded via thunks, ordinals preserved)")
    set(${out_def} "${_def}" PARENT_SCOPE)
    set(${out_cpp} "${_cpp}" PARENT_SCOPE)
endfunction()
