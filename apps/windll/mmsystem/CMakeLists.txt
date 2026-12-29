# MMSYSTEM.DLL: Windows' multimedia system as a native DLL of WINN.EXE,
# loaded when a program needs it.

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

project(mmsystem C CXX ASM)
pico_sdk_init()
set(CMAKE_C_STANDARD 11)

include(${CMAKE_CURRENT_SOURCE_DIR}/../../win/sdk/windll.cmake)
win_dll(MMSYSTEM mmsystem.c wave.c midi.c mci.c mci_wave.c mci_avi.c snd.c sounds.c audio.c video.c vfw.c volume.c mixer.c)
