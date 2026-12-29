# WINWEB.EXE: a graphical web browser.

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
include(${CMAKE_CURRENT_SOURCE_DIR}/../../win/pico_sdk_import.cmake)

project(winweb C CXX ASM)
pico_sdk_init()
set(CMAKE_C_STANDARD 11)

include(${CMAKE_CURRENT_SOURCE_DIR}/../../win/sdk/winapp.cmake)
win_app(WINWEB winweb.c page.c layout.c style.c script.c pool.c picture.c svg.c text.c cache.c prelude.S
    ${CMAKE_CURRENT_SOURCE_DIR}/../../api/dos-api-js.S
    DESCRIPTION "WinWeb" ICON winweb.icon STACK 262144)
# prelude.S takes prelude.js as it is
target_include_directories(winweb PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
set_source_files_properties(prelude.S PROPERTIES OBJECT_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/prelude.js)
