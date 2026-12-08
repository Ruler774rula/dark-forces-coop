# Keep the C++ name lookup and the ABI-transparent export stubs in sync with the .def.
set(export_def "${CMAKE_CURRENT_SOURCE_DIR}/src/proxy/dxgi.def")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${export_def}")
file(STRINGS "${export_def}" exports REGEX "^[ ]+[^ ]+ @[0-9]+")
set(names "")
if(MSVC)
    enable_language(ASM_MASM)
    set(DF_DXGI_THUNKS "${CMAKE_CURRENT_BINARY_DIR}/dxgi_thunks.asm")
    set(assembly "EXTERN ResolveDxgiExport:PROC\n.code\n")
else()
    enable_language(ASM)
    set(DF_DXGI_THUNKS "${CMAKE_CURRENT_BINARY_DIR}/dxgi_thunks.S")
    set(assembly ".intel_syntax noprefix\n.text\n")
endif()

foreach(line IN LISTS exports)
    string(REGEX MATCH "^[ ]+([^ =]+)(=proxy_[0-9]+)? @([0-9]+)( NONAME)?$" matched "${line}")
    set(name "${CMAKE_MATCH_1}")
    set(ordinal "${CMAKE_MATCH_3}")
    if(CMAKE_MATCH_4)
        string(APPEND names "    nullptr,\n")
    else()
        string(APPEND names "    \"${name}\",\n")
    endif()

    # Microsoft x64 ABI: save register arguments, preserve the caller's stack
    # arguments, resolve the symbol, then tail-jump to the original entry point.
    if(MSVC)
        string(APPEND assembly "PUBLIC proxy_${ordinal}\nproxy_${ordinal} PROC FRAME\n")
        set(stack_directive ".allocstack 088h\n    .endprolog")
        set(stack_size "088h")
    else()
        string(APPEND assembly ".globl proxy_${ordinal}\n.seh_proc proxy_${ordinal}\nproxy_${ordinal}:\n")
        set(stack_directive ".seh_stackalloc 0x88\n    .seh_endprologue")
        set(stack_size "0x88")
    endif()

    string(APPEND assembly
        "    sub rsp, ${stack_size}\n"
        "    ${stack_directive}\n"
        "    mov [rsp+32], rcx\n"
        "    mov [rsp+40], rdx\n"
        "    mov [rsp+48], r8\n"
        "    mov [rsp+56], r9\n"
        "    movaps [rsp+64], xmm0\n"
        "    movaps [rsp+80], xmm1\n"
        "    movaps [rsp+96], xmm2\n"
        "    movaps [rsp+112], xmm3\n"
        "    mov ecx, ${ordinal}\n"
        "    call ResolveDxgiExport\n"
        "    mov rcx, [rsp+32]\n"
        "    mov rdx, [rsp+40]\n"
        "    mov r8, [rsp+48]\n"
        "    mov r9, [rsp+56]\n"
        "    movaps xmm0, [rsp+64]\n"
        "    movaps xmm1, [rsp+80]\n"
        "    movaps xmm2, [rsp+96]\n"
        "    movaps xmm3, [rsp+112]\n"
        "    add rsp, ${stack_size}\n"
        "    jmp rax\n"
    )
    if(MSVC)
        string(APPEND assembly "proxy_${ordinal} ENDP\n")
    else()
        string(APPEND assembly ".seh_endproc\n")
    endif()
endforeach()

if(MSVC)
    string(APPEND assembly "END\n")
endif()

file(GENERATE OUTPUT "${DF_DXGI_THUNKS}" CONTENT "${assembly}")
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/dxgi_exports.inc" CONTENT "${names}")
