# PROG98.EXE: a shell in the style of Windows 95 and 98: a desktop, a taskbar
# with the Start menu. shell=prog98.exe in SYSTEM.INI has WINN.EXE start it.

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

project(prog98 C CXX ASM)
pico_sdk_init()
set(CMAKE_C_STANDARD 11)

include(${CMAKE_CURRENT_SOURCE_DIR}/../../win/sdk/winapp.cmake)
win_app(PROG98 prog98.c p98bar.c p98menu.c p98fold.c p98file.c p98link.c ../progman/pmgroup.c
    DESCRIPTION "PROG98"
    ICON prog98.icon computer.icon folder.icon document.icon program.icon drive.icon floppy.icon
         programs.icon docs.icon settings.icon help.icon run.icon shutdown.icon taskbar.icon
         start.icon ../control/volume.icon recycle.icon recyfull.icon arrow.icon cdrom.icon)
