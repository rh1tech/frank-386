# Native Windows 3.x for murm386: WIN.COM loads the WINN.EXE core.
#
#   cmake -S apps/win -B build-win && cmake --build build-win
#
# The outputs are apps/compiled/win31x/win.com and winn.exe.
#
# The same sources build on Linux for snapshot tests: see host/Makefile.

# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.2.0)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.2.0)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
set(PICO_BOARD pico2 CACHE STRING "Board type")
set(PICO_NO_PICOTOOL ON)

cmake_minimum_required(VERSION 3.22)
include(pico_sdk_import.cmake)

project(winn C CXX ASM)
pico_sdk_init()

set(CMAKE_C_STANDARD 11)

include(${CMAKE_CURRENT_SOURCE_DIR}/../api/ez-publish.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/../api/cortex-m33.cmake)

file(GLOB WIN_CORE "${CMAKE_CURRENT_SOURCE_DIR}/core/*.c")
file(GLOB WIN_USER "${CMAKE_CURRENT_SOURCE_DIR}/user/*.c")
file(GLOB WIN_DRV  "${CMAKE_CURRENT_SOURCE_DIR}/drivers/dos/*.c")

add_executable(${PROJECT_NAME}
    ${WIN_CORE}
    ${WIN_USER}
    ${WIN_DRV}
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/winmain_ez.c
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ez_process.c
)

# The rest for size, as most of it runs once: less to fetch from PSRAM. These
# draw every pixel there is.
set_source_files_properties(core/dib.c core/gdi_text.c core/cursor.c drivers/dos/disp_vga.c
    PROPERTIES COMPILE_OPTIONS "-O2")

add_executable(win_loader
    core/ez_image.c
    runtime/win_loader.c
    runtime/ez_process.c
)

include(${CMAKE_CURRENT_SOURCE_DIR}/../api/native-dos-runtime.cmake)
configure_file(memmap.ld.in memmap.ld @ONLY)

function(win_ez_target target filename)
    native_dos_runtime_attach(${target})
    target_sources(${target} PRIVATE ../api/crt0.c ../api/crt0.S)
    target_include_directories(${target} PRIVATE include core ddi user)
    pico_set_linker_script(${target} ${CMAKE_CURRENT_BINARY_DIR}/memmap.ld)
    target_link_options(${target} PRIVATE -Xlinker --print-memory-usage -r)
    if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
        target_compile_options(${target} PRIVATE -fno-jump-tables -Wall -Wno-unused-parameter)
    endif()
    target_compile_definitions(${target} PRIVATE ELF_MODE)
    ez_cortex_m33(${target})
    pico_enable_stdio_uart(${target} 0)
    pico_enable_stdio_usb(${target} 0)

    add_custom_command(TARGET ${target} POST_BUILD
        COMMAND ${CMAKE_COMMAND}
            -DNM=${CMAKE_NM}
            -DINPUT=$<TARGET_FILE:${target}>
            -DALLOW_UNRESOLVED=__ez_preinit_array_start,__ez_preinit_array_end,__ez_init_array_start,__ez_init_array_end,__ez_fini_array_start,__ez_fini_array_end
            -P ${CMAKE_CURRENT_SOURCE_DIR}/check_unresolved.cmake
        VERBATIM
    )
    ez_publish(${target} "${COMPILED_WIN}/${filename}" --thumb2)
endfunction()

win_ez_target(winn winn.exe)
win_ez_target(win_loader win.com)
# WINN's functions in the order of call_path.ld
target_compile_options(winn PRIVATE -ffunction-sections)
target_link_options(winn PRIVATE -Wl,--script=${CMAKE_CURRENT_SOURCE_DIR}/call_path.ld)
set_target_properties(winn PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/call_path.ld)
add_dependencies(win_loader winn)
