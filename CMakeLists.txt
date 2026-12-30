# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 14_2_Rel1)
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
cmake_minimum_required(VERSION 3.13)

set(SELECTED_BOARD M2 CACHE STRING "Board variant: M1, M2, PC, Z2, C0 or C2")
# Enable LTEMM support (performance degradation is expected)
option(EMM "Enable LTEMM support" OFF)
option(NO_PAGING "Disable guest-RAM paging and use direct QSPI PSRAM access" ON)

# EXT coprocessor test bench. No role keeps the original standalone build.
option(HOST "Build the M1P2 EXT host" OFF)
option(SLAVE "Build the M2P2 EXT video coprocessor" OFF)
option(EXT_LINK_TEST "Enable the standalone EXT transport test bench" OFF)
option(EXT_HOST_BENCH "Build the HOST transport benchmark instead of the emulator" OFF)
#set(SLAVE OFF)
#W/A to fast switch between HOST and SLAVE builds without changing the CMake cache.
#if (SLAVE)
#    set(HOST OFF)
#    set(EXT_LINK_TEST ON)
#else()
#    set(HOST ON)
#    set(EXT_LINK_TEST ${EXT_HOST_BENCH})
#endif()

if(EXT_LINK_TEST AND NOT (HOST OR SLAVE))
    message(FATAL_ERROR "EXT_LINK_TEST requires HOST or SLAVE")
endif()
if(HOST AND SLAVE)
    message(FATAL_ERROR "HOST and SLAVE are mutually exclusive")
endif()
if(HOST)
    set(_default_board M1)
elseif(SLAVE)
    set(_default_board C0)
else()
    set(_default_board ${SELECTED_BOARD})
endif()
# Board configuration variant (M1, M2, PC, Z2, C0 or C2)
set(BOARD "${_default_board}" CACHE STRING "Board variant: M1, M2, PC, Z2, C0 or C2")
if((HOST AND NOT BOARD STREQUAL "M1") OR
   (SLAVE AND NOT (BOARD STREQUAL "M2" OR BOARD STREQUAL "C0")))
    message(FATAL_ERROR "EXT test bench requires HOST: BOARD=M1 or SLAVE: BOARD=M2/C0; use separate build directories")
endif()
if(BOARD STREQUAL "C0" AND NOT SLAVE)
    message(FATAL_ERROR "BOARD=C0 is currently a SLAVE-only bring-up profile")
endif()

if (NO_PAGING)
# MIDI GM DLS
    option(MIDI_GM_DLS "Load a General MIDI wavetable bank from SD into PSRAM" OFF)
# x86 -> Thumb-2 translation of hot real-mode loops (src/fdos/xlat,
# docs/FDOS-JIT-architecture.md). The arena and tables are allocated from
# the native PSRAM pool on first use.
    option(XLAT "Translate hot real-mode x86 loops to ARM code" ON)
    option(XLAT_PM32 "Translate flat unpaged protected-mode 32-bit x86" ON)
    option(XLAT_PM32_POLL_AB "Enable the JITAB diagnostic for PM32 entry code" OFF)
    option(XLAT_MPU "Experimental core0 MPU validation bypass for hot PM32 source and RM16 HLE bodies" ON)
    option(XLAT_MPU_TIMING "Sample PM32 source validation cycles (requires XLAT_LOG and XLAT_MPU)" OFF)
    set(XLAT_PM32_ARENA_KB 384 CACHE STRING "PM32 code/source ring maximum, KiB, loaned from RM16 (default; JITMEM changes it at run time)")
    set(XLAT_PM32_COMPACT_KB 64 CACHE STRING "PM32 maximum bytes moved per allocation, KiB, within a budget from the evictions avoided (0 disables compaction)")
    option(XLAT_PRECOMPILE "Prepare real-mode XLAT regions at DOS EXEC/00" ON)
    option(XLAT_HLE "Recognize and execute audited guest library functions" ON)
    option(XLAT_LINK_STAMPS_SRAM "Keep JIT region last-entry stamps in SRAM (1536 bytes by default)" ON)
    option(XLAT_LINK_PRIMARY_SRAM "Keep the primary JIT link bank in main SRAM (4096 bytes)" ON)
    option(XRIP_IRQ_BRIDGE "Core0 NVIC-to-x86 IRQ bridge" ON)
    option(XLAT_IRQ_EVENT_GATE "Fold JIT IRQ polling into link epoch and deadline guards" ON)
    option(XLAT_HW_PREEMPT "Hardware-preempted JIT compiler on Cortex-M33 NO_PAGING builds" ON)
    message(STATUS "XRIP_IRQ_BRIDGE=${XRIP_IRQ_BRIDGE}; XLAT=${XLAT}")
    set(XLAT_ARENA_KB 512 CACHE STRING "Translator code arena (ring), KiB, from the native PSRAM pool (default; JITMEM changes it at run time)")
# A threaded interpreter in SRAM for 16-bit real-mode code (fast16_m33.S).
# XRIP's loop is then its fallback and stays in flash.
    option(FAST16 "Fast interpreter for real-mode code, in SRAM" ON)
    option(FAST16_JIT "Traces for fast16 (JITMODE 2); the older RM16 JIT (JITMODE 0) then runs from flash" ON)
# L1 mirror in RAM_4_EXT for standalone builds; its unused tail extends
# the emergency core0 stack. EXT HOST has a separate upper-SRAM budget.
    if(FAST16 AND FAST16_JIT)
        set(XLAT_SRAM_ARENA_KB 36 CACHE STRING "Standalone JIT SRAM code cache, KiB (0 disables)")
    else()
        set(XLAT_SRAM_ARENA_KB 24 CACHE STRING "Standalone JIT SRAM code cache, KiB (0 disables)")
    endif()
    option(XLAT_L1_MAIN_RAM "JIT SRAM code cache in main SRAM instead of RAM_4_EXT" OFF)
    option(FAST32 "Fast interpreter for flat protected-mode code (DOS extenders), in the SRAM of the traces" ON)
    option(FAST32_PAST_PAGES "With paging: memory that is mostly written goes past the XIP cache (needs XLAT_MPU)" ON)
    option(FAST16_STATS "Count who runs the guest: fast16, JIT, XRIP (the command JITMODE)" OFF)
    option(XRIP_SRAM "XRIP interpreter loop in RAM_4_EXT (off: flash)" ON)
    option(XRIP_MAIN_RAM "XRIP interpreter loop in main SRAM instead of RAM_4_EXT (NO_PAGING)" ON)
    set(XLAT_HOST_SRAM_ARENA_KB 112 CACHE STRING "EXT HOST JIT SRAM code cache, KiB (0 disables)")
# Diagnostics: at each DOS program exit append the translated regions (their
# x86 bytes), per-region entry/exit counts and totals to <SD_DATA_DIR>/xlat.log.
    option(XLAT_LOG "Log translated regions to the SD card" OFF)
    option(PC_SAMPLE "Sample core-0 ARM PC (Flash/SRAM/JIT/IRQ); append AP records to xlat.log" OFF)
    option(AUDIO_TRACE "Log audio click diagnostics (mixer timing, SB16) to xlat.log; requires XLAT_LOG" OFF)
    option(AUDIO_STATS "Audio timing counters in any build, read by INT 2Fh AX=E309h (tools/austat)" OFF)
    option(XLAT_WORKLOAD_PROFILE "Capture the reference workload of all guest modes, PWB2 (JIT off)" OFF)
    option(XLAT_STREAM_TRACE "Stream every dispatch decision to SD_DATA_DIR/TRACEnn.BIN (slow)" OFF)
# Regions without a loop at hot CALL targets and at hot region exit targets
# (return sites...), linked to the regions that reach them
# (docs/FDOS-JIT-architecture.md, 28)
    option(XLAT_TRACES "Translate hot code without loops (traces)" ON)
# Real-time length of a CPU burst with translated code (XRIP: 4096 instructions).
    set(XLAT_SLICE_US 400 CACHE STRING "Translator burst length, microseconds")
else()
# The same threaded interpreter, copied into RAM_4_EXT at the start: for all
# boards with PSRAM, and without it for the video profiles whose page cache is
# not there (MCGA, EGA128, VGA128, TGA, Hercules). XRIP runs the rest.
    option(FAST16 "Fast interpreter for real-mode code, in RAM_4_EXT" ON)
    set(XLAT OFF)       # the translator needs NO_PAGING
endif()
# CPU overclock configuration (252, 378, 504 MHz)
# 252 - very basic overclock, 378 = stable overclock, 504 = high overclock
set(CPU_SPEED "504" CACHE STRING "CPU clock in MHz: 378, 504")
# PSRAM speed configuration (133, 166 MHz target)
set(PSRAM_SPEED "66" CACHE STRING "PSRAM max frequency in MHz: 66, 84, 100, 133, 166")
# USB role is selected at runtime (HOST by default, DEVICE via config.ini).
# Both TinyUSB roles are compiled into every firmware image.
# Force HDMI output (skip VGA/HDMI pin auto-detection)
option(FORCE_HDMI "Force HDMI output instead of VGA" OFF)
# Force VGA output (skip auto-detection). Takes precedence over FORCE_HDMI.
option(FORCE_VGA "Force VGA output instead of HDMI" OFF)
# Debug output (disabled by default for cleaner console)
option(DEBUG_ENABLED "Enable verbose debug output" OFF)
option(EZ_LOAD_DIAG "Enable EZ loader and runtime startup diagnostics" OFF)
# Profiling (for performance analysis)
option(PROFILE_ENABLED "Enable i386 instruction profiling" OFF)
option(DIAG_ENABLED "Enable on-device core0 fault/hang catcher (src/diag.c)" OFF)
# Refuse a new EXEC level (task.c DosExec) and refuse opening the OSD dialogs
# (main.c Win+F11/F12) when the core0 native stack is too close to its floor.
option(CONTROL_STACK "Guard core0 stack: refuse deep EXEC / OSD when stack low" ON)
# Coarse per-subsystem cycle accounting on core 0 (docs/C2_SPLIT_PLAN.md).
# Distinct from PROFILE_ENABLED, which profiles instructions.
option(SUBSYS_PROFILE "Enable core-0 subsystem cycle profiling" OFF)
# Ignore cpu_freq/psram_freq from the SD card's config.ini. Needed for any
# clock-scaling measurement, since config.ini otherwise pins this board to
# 504 MHz regardless of what the build asked for.
option(PIN_CLOCKS "Ignore config.ini clock settings" OFF)
# Guest code footprint measurement, for JIT cache sizing. See codeprofile.h.
option(CODE_PROFILE "Measure the guest code working set" OFF)


# Alias for backwards compatibility
if(DEFINED BOARD_VARIANT AND NOT DEFINED BOARD)
    set(BOARD ${BOARD_VARIANT})
endif()

if(NO_PAGING)
    add_compile_definitions(NO_PAGING=1)
endif()

if(BOARD STREQUAL "Z2")
    # Waveshare RP2350-PiZero uses RP2350B (48 GPIOs). The stock pico2
    # board definition selects RP2350A and therefore caps GPIOs at 0..29,
    # breaking Z2 peripherals on GPIO30..47 and PIO's movable GPIO window.
    set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards CACHE PATH "" FORCE)
    set(PICO_BOARD "waveshare_rp2350_pizero" CACHE STRING "Pico board type" FORCE)
elseif(BOARD STREQUAL "C2")
    # FRANK Core 2 master is an RP2350B. The stock pico2 definition
    # declares PICO_RP2350A 1, capping NUM_BANK0_GPIOS at 30 and
    # switching off PIO's movable GPIO window — the link bus (GPIO20..42),
    # the WS2812 (GPIO46) and PSRAM CS (GPIO47) would alias down into
    # 0..29. Our own header sets PICO_RP2350A 0 / PICO_PIO_USE_GPIO_BASE 1.
    set(PICO_BOARD_HEADER_DIRS ${CMAKE_CURRENT_LIST_DIR}/boards CACHE PATH "" FORCE)
    set(PICO_BOARD "frank_core2_master" CACHE STRING "Pico board type" FORCE)
    # USB HOST is the only keyboard input path on C2 — no PS/2 header.
    # HDMI is the default video output; there is no analog VGA DAC to
    # auto-detect, so the pin probe is skipped either way. -DFORCE_VGA=ON
    # drives VGA timing out of GPIO12..19 instead, for bench debug.
    if(NOT FORCE_VGA)
        set(FORCE_HDMI ON CACHE BOOL "Force HDMI" FORCE)
    endif()
else()
    # Set board to Pico 2 (RP2350)
    set(PICO_BOARD pico2 CACHE STRING "Pico board type")
endif()


if(BOARD STREQUAL "M1")
    SET(BUILD_NAME "m1p2")
elseif(BOARD STREQUAL "PC")
    SET(BUILD_NAME "PCp2")
elseif(BOARD STREQUAL "Z2")
    SET(BUILD_NAME "z0p2")
elseif(BOARD STREQUAL "C2")
    SET(BUILD_NAME "c2p2")
else()  # M2 or C0 (SLAVE name set below)
    SET(BUILD_NAME "m2p2")
endif()

if(NO_PAGING)
    SET(BUILD_NAME "${BUILD_NAME}p-")
else()
    SET(BUILD_NAME "${BUILD_NAME}-")
endif()

# XRIP is the only guest CPU. A stale -DCPU_TARGET cache entry cannot
# select the removed 286 or original 386 interpreters.
set(CPU_TARGET "386")
if(HOST AND NOT EXT_LINK_TEST)
    set(BUILD_NAME "${BUILD_NAME}386-SVGA512")
else()
    set(BUILD_NAME "${BUILD_NAME}386")
endif()
if(MIDI_GM_DLS)
    string(APPEND BUILD_NAME "-GMDLS")
endif()
message(STATUS "CPU target: 386 (XRIP)")

# Firmware version string (set by release.sh or manually)
# FIRMWARE_VERSION is derived from version.txt after parsing (see below)

# HSTX has GPIO12..19 only, and these boards have the video there. It needs
# clk_sys at 504 MHz; OFF is the PIO driver, as on the other boards.
if(BOARD MATCHES "^(M2|PC|C2)$")
    if(CPU_SPEED STREQUAL "504")
        set(HSTX_DEFAULT ON)
    else()
        set(HSTX_DEFAULT OFF)
    endif()
    option(M2P2_HSTX_AUDIO "VGA or HDMI with audio by HSTX (M2, PC, C2)" ${HSTX_DEFAULT})
endif()

# The autonomous C0 slave uses its own HSTX driver, just like M2 SLAVE.
# Ignore a cached standalone M2P2_HSTX_AUDIO setting in a C0 build.
if(M2P2_HSTX_AUDIO AND NOT (SLAVE AND BOARD STREQUAL "C0"))
    if(NOT BOARD MATCHES "^(M2|PC|C2)$" OR NOT CPU_SPEED STREQUAL "504")
        message(FATAL_ERROR "M2P2_HSTX_AUDIO requires BOARD=M2, PC or C2 and CPU_SPEED=504")
    endif()
    string(APPEND BUILD_NAME "-HSTX")
endif()

if(HOST)
    string(APPEND BUILD_NAME "-HOST")
elseif(SLAVE)
    if(BOARD STREQUAL "C0")
        set(BUILD_NAME "c0p2-SVGA512-SLAVE-${CPU_SPEED}MHz")
    else()
        set(BUILD_NAME "m2p2-SVGA512-SLAVE-${CPU_SPEED}MHz")
    endif()
endif()

# CPU voltage selection based on speed
if(CPU_SPEED GREATER_EQUAL 504)
    set(CPU_VOLTAGE "VREG_VOLTAGE_1_60")
elseif(CPU_SPEED GREATER_EQUAL 378)
    set(CPU_VOLTAGE "VREG_VOLTAGE_1_60")
else()
    set(CPU_VOLTAGE "VREG_VOLTAGE_1_60")
endif()

message(STATUS "murm-386: Board=${BOARD}, CPU=${CPU_SPEED}MHz, PSRAM=${PSRAM_SPEED}MHz, Voltage=${CPU_VOLTAGE}")

include(pico_sdk_import.cmake)

set(OUTPUT_DIR "${CMAKE_SOURCE_DIR}/bin/${CMAKE_BUILD_TYPE}")
# The libraries stay in the build directory: in OUTPUT_DIR, builds for several
# boards from the same source tree would link each other's drivers.
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/lib")

project(${BUILD_NAME} C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

# Read version from version.txt (format: "MAJOR MINOR" e.g. "1 00" = v1.00)
file(READ "${CMAKE_CURRENT_LIST_DIR}/version.txt" VERSION_CONTENT)
string(STRIP "${VERSION_CONTENT}" VERSION_CONTENT)
string(REPLACE " " ";" VERSION_LIST "${VERSION_CONTENT}")
list(GET VERSION_LIST 0 FRANK_386_VERSION_MAJOR)
list(GET VERSION_LIST 1 FRANK_386_VERSION_MINOR)
string(LENGTH "${FRANK_386_VERSION_MINOR}" _minor_len)
if(_minor_len LESS 2)
    set(FIRMWARE_VERSION "v${FRANK_386_VERSION_MAJOR}.0${FRANK_386_VERSION_MINOR}")
else()
    set(FIRMWARE_VERSION "v${FRANK_386_VERSION_MAJOR}.${FRANK_386_VERSION_MINOR}")
endif()
message(STATUS "murm-386 version: ${FIRMWARE_VERSION}")

pico_sdk_init()
if(M2P2_HSTX_AUDIO AND NOT PICO_PLATFORM STREQUAL "rp2350-arm-s")
    message(FATAL_ERROR "M2P2_HSTX_AUDIO requires the RP2350 Arm platform")
endif()

if(HOST AND EXT_LINK_TEST)
    include(coprocessor/host_test.cmake)
    return()
endif()
if(SLAVE)
    include(coprocessor/slave.cmake)
    return()
endif()
if(HOST)
    # The r21 EXT transport is qualified on M1P2 at 504 MHz only.
    if(NOT PICO_PLATFORM STREQUAL "rp2350-arm-s" OR NOT CPU_SPEED STREQUAL "504")
        message(FATAL_ERROR "EXT emulator HOST requires RP2350 Arm at 504 MHz")
    endif()
    add_compile_definitions(MURM_EXT_HOST=1)
endif()

#=============================================================================
# SRAM reclaim, step 1: drop DWARF/ARM exception-unwinding.
#
# This C firmware never throws, catches, or backtraces. GCC still emits
# .ARM.exidx/.extab for every function by default, and the C++ TUs pull in
# libstdc++ (snprintf_lite.o -> __aeabi_unwind_cpp_pr0), which drags the whole
# libgcc unwinder (unwind-arm.o/pr-support.o/libunwind.o, ~4.4 KiB) into the
# .data RAM catch-all. The linker places surviving unwind helpers in XIP.
# Disable new tables for every target defined below
# (our libs, the executable, drivers/usbhid); rtti/exceptions are C++-only.
#
# If a C++ TU turns out to need exceptions the build will fail loudly here;
# that is intended for this verification step.
#=============================================================================
add_compile_options(
    $<$<COMPILE_LANGUAGE:C>:-fno-unwind-tables>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-unwind-tables>
    $<$<COMPILE_LANGUAGE:C>:-fno-asynchronous-unwind-tables>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-asynchronous-unwind-tables>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-rtti>
)

#=============================================================================
# FatFS Library
#=============================================================================
add_library(fatfs
    drivers/fatfs/ff.c
    drivers/fatfs/ffsystem.c
    drivers/fatfs/ffunicode.c
    drivers/fatfs/f_util.c
)
target_include_directories(fatfs PUBLIC drivers/fatfs)
target_link_libraries(fatfs pico_stdlib)

#=============================================================================
# SD Card Driver
#=============================================================================
add_library(sdcard
    drivers/sdcard/sdcard.c
    drivers/sdcard/pio_spi.c
)
target_include_directories(sdcard PUBLIC drivers/sdcard drivers/fatfs src)
target_compile_definitions(sdcard PRIVATE
    BOARD_${BOARD}
    RP2350_BUILD=1
    # SDCARD_PIO=1  # Disabled - use hardware SPI instead
    # SDCARD_VERIFY_CRC=1
)
target_link_libraries(sdcard pico_stdlib hardware_spi hardware_pio hardware_dma)
pico_generate_pio_header(sdcard ${CMAKE_CURRENT_LIST_DIR}/drivers/sdcard/spi.pio)

#=============================================================================
# Unified PS/2 Driver (keyboard + mouse on shared PIO)
#=============================================================================
add_library(ps2_driver
    drivers/ps2/ps2.c
)
target_include_directories(ps2_driver PUBLIC drivers/ps2 src)
target_compile_definitions(ps2_driver PRIVATE
    BOARD_${BOARD}
)
target_link_libraries(ps2_driver pico_stdlib hardware_pio hardware_gpio hardware_clocks)
pico_generate_pio_header(ps2_driver ${CMAKE_CURRENT_LIST_DIR}/drivers/ps2/ps2.pio)

#=============================================================================
# NES/SNES Gamepad Driver
#=============================================================================
add_library(nespad
    drivers/nespad/nespad.c
)
target_include_directories(nespad PUBLIC drivers/nespad src)
target_compile_definitions(nespad PRIVATE
    BOARD_${BOARD}
)
target_link_libraries(nespad pico_stdlib hardware_pio hardware_gpio)

#=============================================================================
# PSRAM Driver
#=============================================================================
add_library(psram
    drivers/psram/psram_init.c
)
target_include_directories(psram PUBLIC drivers/psram src)
target_compile_definitions(psram PRIVATE
    BOARD_${BOARD}
    PSRAM_MAX_FREQ_MHZ=${PSRAM_SPEED}
    # memmap.ld.in has a .core0_stack_ext section for boot-only RAM code
    PSRAM_BOOT_IN_STACK_EXT=1
)
target_link_libraries(psram pico_stdlib hardware_clocks hardware_xip_cache)

#=============================================================================
# VGA Video Driver
#=============================================================================
add_library(video_driver
    drivers/hdmi/hdmi.c
    drivers/vga/test_pins.c
    drivers/vga/vga_hw.c
    drivers/vga/vga_osd.c
    drivers/vga/vga_tga.c
    drivers/vga/font8x16.c
)
target_include_directories(video_driver PUBLIC drivers/vga drivers/hdmi src)
if(HOST)
    target_include_directories(video_driver PRIVATE coprocessor)
endif()
target_compile_definitions(video_driver PRIVATE
    BOARD_${BOARD}
    RP2350_BUILD=1
)
target_link_libraries(video_driver pico_stdlib hardware_dma hardware_pio hardware_clocks hardware_sync)
if(M2P2_HSTX_AUDIO)
    target_sources(video_driver PRIVATE
        drivers/hdmi-hstx/hstx_video.c
        drivers/hdmi-hstx/hstx_audio.c
        drivers/hdmi-hstx/hstx_data_island.c
    )
    target_include_directories(video_driver PUBLIC drivers/hdmi-hstx)
    target_compile_definitions(video_driver PUBLIC M2P2_HSTX_AUDIO=1 PRIVATE HDMI_SOUND=1)
    set_source_files_properties(
        drivers/hdmi/hdmi.c drivers/hdmi-hstx/hstx_video.c drivers/hdmi-hstx/hstx_audio.c
        PROPERTIES COMPILE_OPTIONS "-fno-tree-loop-distribute-patterns"
    )
endif()


#=============================================================================
# Runtime I2S/PWM Audio Driver
#=============================================================================
add_library(audio_driver
    drivers/audio/audio.c
    drivers/audio/ay_hw.c
    drivers/audio/csm_psg.c
)
target_include_directories(audio_driver PUBLIC drivers/audio src)
target_compile_definitions(audio_driver PRIVATE
    BOARD_${BOARD}
    SOUND_FREQUENCY=44100
)
pico_generate_pio_header(audio_driver ${CMAKE_CURRENT_LIST_DIR}/drivers/audio/audio_i2s.pio)
target_link_libraries(audio_driver pico_stdlib hardware_dma hardware_pio hardware_clocks hardware_sync hardware_irq hardware_pwm video_driver)

#=============================================================================
# USB HID Keyboard Driver (optional)
#=============================================================================
add_subdirectory(drivers/usbhid)

if(EMM)
    SET(BUILD_NAME "${BUILD_NAME}-${CPU_SPEED}MHz-1.6V-P${PSRAM_SPEED}-${FIRMWARE_VERSION}-emm")
else ()
    SET(BUILD_NAME "${BUILD_NAME}-${CPU_SPEED}MHz-1.6V-P${PSRAM_SPEED}-${FIRMWARE_VERSION}")
endif()

if (XLAT)
    if (XLAT_PM32)
        SET(BUILD_NAME "${BUILD_NAME}-jit32")
    else()
        SET(BUILD_NAME "${BUILD_NAME}-jit16")
    endif()
endif()

#=============================================================================
# Core 386 Emulator Sources
#=============================================================================
set(CPU_SOURCES src/xrip386/cpu.c)
set_source_files_properties(src/xrip386/cpu.c PROPERTIES COMPILE_OPTIONS "-O2;-fno-strict-aliasing")
# They run seldom, from flash: what does not fit into its cache costs more than the
# instructions. (fast16_jit.c is small enough with -O2.)
set_source_files_properties(src/xrip386/fast32_jit.c PROPERTIES COMPILE_OPTIONS "-Os")
# The same, and the JavaScript engine is large
set_source_files_properties(src/js_api.c PROPERTIES COMPILE_OPTIONS "-Os")
# It is copied to where the display lends memory (src/xrip386/lent_code.h): no
# relative calls out of there, and no tables with addresses in it
set_source_files_properties(src/fpu.c PROPERTIES COMPILE_OPTIONS "-mlong-calls;-fno-jump-tables")
set(EMU_CORE_SOURCES
    # CPU and core
    ${CPU_SOURCES}
    src/pc.c
    src/video_profile.c

    # RP2350 SeaBIOS BIOS port
    src/bios/bios_00h.c
    src/bios/bios_05h.c
    src/bios/bios_08h.c
    src/bios/bios_09h.c
    src/bios/bios_10h.c
    src/bios/bios_11h.c
    src/bios/bios_12h.c
    src/bios/bios_13h.c
    src/bios/bios_14h.c
    src/bios/bios_15h.c
    src/bios/bios_16h.c
    src/bios/bios_17h.c
    src/bios/bios_18h.c
    src/bios/bios_19h.c
    src/bios/bios_1Ah.c
    src/bios/bios_33h.c
    src/bios/bios_FFh.c
    src/bios/bios_intcall.c
    src/bios/bios_printf.c
    drivers/vga/font8x8.c
    drivers/vga/font8x14.c

    # FreeDOS kernel
    src/fdos/boot.c
    src/fdos/intr.c
    src/fdos/initclk.c
    src/fdos/initdisk.c
    src/fdos/dyninit.c
    src/fdos/config.cpp
    src/fdos/memmgr.cpp
    src/fdos/inithma.c
    src/fdos/dsk.cpp
    src/fdos/dosfns.cpp
    src/fdos/fcbfns.c
    src/fdos/lfnapi.c
    src/fdos/lfn_guest_proxy.cpp
    src/fdos/fatfs.cpp
    src/fdos/fattab.cpp
    src/fdos/fatdir.cpp
    src/fdos/blockio.cpp
    src/fdos/chario.c
    src/fdos/kernel.c
    src/fdos/native_devices.cpp
    src/fdos/kernel_guest_proxy.cpp
    src/fdos/mcb_proxy.cpp
    src/fdos/task.c
    src/fdos/fcom/fcom.c
    src/fdos/fcom/fcom_guest.cpp
    src/fdos/fcom/jit_shell.c    # JITMODE, JITMEM
    src/fdos/nls.c
    src/fdos/ioctl.c
    src/fdos/ioctl_guest_proxy.cpp
    src/fdos/fdos_21h.cpp
    src/fdos/fdos_2528.c
    src/fdos/fdos_29h.c
    src/fdos/fdos_2fh.c

    src/dos_api.c
    src/compat/frank/exports.c
    src/compat/frank/stdio.c
    src/compat/frank/input.c
    src/compat/frank/text.c
    src/compat/frank/unicode.c
    src/compat/frank/gfx.c
    src/compat/frank/pcm.c
    src/fdos/frank_io.c

    # Peripheral chips
    src/i8042.c      # Keyboard controller
    src/i8254.c      # Timer
    src/i8257.c      # DMA
    src/i8259.c      # PIC

    # Devices
    src/vga.c        # VGA emulation
    src/disk.c       # INT 13h disk handler (from pico-286)
    src/ide.c
    src/fdd.c
    src/pci.c        # PCI bus
    src/misc.c       # Serial, RTC, CMOS
    src/netdrv.c     # Packet driver for the USB modem; WIFI, PING, WGET
    src/web.c        # The text browser WEB
    src/inflate.c    # gzip for it
    src/html.c       # Tags and character sets for it
    src/net_api.c    # The same for programs: slot 126 of the API table
    src/js_api.c     # QuickJS for programs: slot 127
    src/timezone.c   # The variable TZ, for WIFI /T

    # Sound devices
    src/adlib.c      # Adlib/OPL2
    src/sb16.c       # Sound Blaster 16
    src/pcspk.c      # PC Speaker
    src/sn76489.c    # Tandy 3-Voice Sound (SN76489)
    src/dss.c        # Disney Sound Source
    src/csm.c        # Covox Sound Master AYDMA/DAC
    # FM OPL synthesis engine
    src/emu8950/emu8950.c
    src/emu8950/emuadpcm.c
    src/emu8950/slot_render.cpp

    # Optional devices (can be disabled for size)
    src/fpu.c      # FPU emulation - disabled for initial port
    src/xrip386/dcp_double.S
    # src/ne2000.c   # Network - disabled for initial port

    # Configuration
    src/ini.c
    src/profile_subsys.c
    src/codeprofile.c
    src/gameport.c
    $<$<STREQUAL:${BOARD},C2>:${CMAKE_CURRENT_LIST_DIR}/src/diskcache.c>
    src/pcsample.c
    src/bbprofile.c
    src/autotype.c
    $<$<STREQUAL:${BOARD},C2>:${CMAKE_CURRENT_LIST_DIR}/src/remote_mem.c>
    $<$<STREQUAL:${BOARD},C2>:${CMAKE_CURRENT_LIST_DIR}/link/link_fast.c>

)

#=============================================================================
# Main Executable
#=============================================================================
add_executable(${BUILD_NAME}
    src/main.c
    src/platform_rp2350.c
    src/stubs_rp2350.c
    src/diskui.c
    src/settingsui.c
    src/config_save.c
    src/gfx_scratch.c
    src/espflash.c
    src/ps2kbd_mrmltr.cpp
    src/ps2kbd_wrapper.cpp
    ${EMU_CORE_SOURCES}
)

if(PICO_PLATFORM STREQUAL "rp2350-arm-s")
    target_sources(${BUILD_NAME} PRIVATE
        src/compat/frank/pmapp_runtime.c
        src/compat/frank/pmapp_stack.S
        src/compat/frank/pmapp_fdos.c)
    # APP v2 needs real SRAM, and the APP stack may fall back to PSRAM.
    # An allocation failure must return NULL, not panic the firmware.
    if(NO_PAGING)
        target_compile_definitions(${BUILD_NAME} PRIVATE PICO_MALLOC_PANIC=0)
    endif()
endif()

if(HOST)
    # Core 1 owns the r21 link. Local scanout stays on PIO1 for stage 11.1b.
    target_sources(${BUILD_NAME} PRIVATE coprocessor/ext_sio.c coprocessor/ext_wire.c
        coprocessor/ext_host_client.c coprocessor/ext_host_vga.c
        coprocessor/ext_host_osd.c)
    target_include_directories(${BUILD_NAME} PRIVATE coprocessor)
    target_compile_definitions(${BUILD_NAME} PRIVATE RPC_HOST_DMA_TX=0)
    pico_generate_pio_header(${BUILD_NAME} ${CMAKE_CURRENT_LIST_DIR}/coprocessor/ext_uart.pio)
endif()

if(MIDI_GM_DLS)
    target_sources(${BUILD_NAME} PRIVATE src/midi/gm_bank.c)
    target_compile_definitions(${BUILD_NAME} PRIVATE MIDI_GM_DLS=1)
    target_compile_definitions(audio_driver PRIVATE MIDI_GM_DLS=1)
endif()

target_sources(${BUILD_NAME} PRIVATE src/ega128_paging.c)
if(NO_PAGING)
    # The direct build only uses the Flash command path during the QE fixup.
    set(BOOT_FLASH_SECTIONS "*hardware_flash/flash.c.o*(.time_critical.* .bss.*)")
else()
    target_sources(${BUILD_NAME} PRIVATE src/fdos/ez_flash.c)
    target_link_libraries(${BUILD_NAME} pico_flash)
    # A native EZ that exceeds the available SRAM must return DOS error 8.
    target_compile_definitions(${BUILD_NAME} PRIVATE PICO_MALLOC_PANIC=0)
endif()
if(BOARD STREQUAL "M1")
    target_include_directories(${BUILD_NAME} PRIVATE drivers/psram_spi)
    target_sources(${BUILD_NAME} PRIVATE drivers/psram_spi/psram_spi.c)
endif()

if(HOST)
    set(GFX_BUFFER_EXPECTED_SIZE 98304)
    set(EXT_HOST_RAM_ORIGIN 0x20058000)
    set(EXT_HOST_RAM_LENGTH 163840)
    set(EXT_HOST_JIT_LENGTH 0)
    if(XLAT AND NO_PAGING)
        math(EXPR EXT_HOST_JIT_LENGTH "${XLAT_HOST_SRAM_ARENA_KB} * 1024")
        if(EXT_HOST_JIT_LENGTH LESS 0 OR EXT_HOST_JIT_LENGTH GREATER 163840)
            message(FATAL_ERROR "Invalid XLAT_HOST_SRAM_ARENA_KB")
        endif()
        math(EXPR EXT_HOST_RAM_LENGTH "163840 - ${EXT_HOST_JIT_LENGTH}")
    endif()
    math(EXPR EXT_HOST_JIT_ORIGIN "0x20080000 - ${EXT_HOST_JIT_LENGTH}" OUTPUT_FORMAT HEXADECIMAL)
    # Collect code and its literal/constant data before the normal FLASH/RAM
    # wildcards. The upper SRAM group now has a dedicated transport region.
    set(EXT_HOST_CODE_SECTIONS "")
    foreach(ext_file ext_host_client ext_host_vga ext_sio ext_wire)
        string(APPEND EXT_HOST_CODE_SECTIONS
            "\n        *${ext_file}.c.obj(.text* .rodata* .srodata* .time_critical*)"
            "\n        *${ext_file}.c.o(.text* .rodata* .srodata* .time_critical*)")
    endforeach()
else()
    set(GFX_BUFFER_EXPECTED_SIZE 262144)
    set(EXT_HOST_RAM_ORIGIN 0x20080000)
    set(EXT_HOST_RAM_LENGTH 0)
    set(EXT_HOST_JIT_ORIGIN 0x20080000)
    set(EXT_HOST_JIT_LENGTH 0)
    set(EXT_HOST_CODE_SECTIONS "")
endif()
# OPL synthesis code runs from SRAM. XLAT_LOG builds keep it in flash: the
# log and its statics would otherwise leave too little heap to start.
# OPL_SRAM_LOG keeps it in SRAM there too (about 8 KiB since the emu8950
# envelope loop is one copy), to time the FM path as release builds run it.
option(OPL_SRAM "Run the OPL synthesis code from SRAM (off: flash)" ON)
option(OPL_SRAM_LOG "XLAT_LOG builds: OPL code in SRAM as well" OFF)
if((XLAT AND XLAT_LOG AND NOT OPL_SRAM_LOG) OR NOT OPL_SRAM)
    set(OPL_SRAM_OBJECTS "")
else()
    set(OPL_SRAM_OBJECTS "*emu8950.c.obj *emu8950.c.o *slot_render.cpp.obj *slot_render.cpp.o")
endif()
# fast32 leaves the rare instructions of fast16 and the rare functions of XRIP
# in flash (COLD in fast16_m33.S, XRIP_RARE_FN). The SRAM they would take is the
# traces', besides XLAT_SRAM_ARENA_KB: RAM_4_EXT begins so many bytes earlier.
# Whole pages of 4 KB: malloc() of newlib does not take a part of one at the
# end of the heap (memmap.ld.in checks it).
set(WITH_FAST32 OFF)
set(RAM_4_EXT_MORE 0)
set(XLAT_SRAM_ARENA_MORE 0)     # with what RAM_4_EXT has free, and the tables of the traces in .bss
if(XLAT AND FAST16 AND FAST16_JIT AND FAST32 AND NO_PAGING AND NOT HOST
   AND NOT XLAT_L1_MAIN_RAM AND XLAT_SRAM_ARENA_KB GREATER_EQUAL 32)
    set(WITH_FAST32 ON)
    set(RAM_4_EXT_MORE 16384)
    set(XLAT_SRAM_ARENA_MORE 17408)
endif()
configure_file(memmap.ld.in memmap.ld @ONLY)
pico_set_linker_script(${BUILD_NAME} ${CMAKE_CURRENT_BINARY_DIR}/memmap.ld)

target_include_directories(${BUILD_NAME} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/src
    ${CMAKE_CURRENT_LIST_DIR}/drivers/fatfs
    ${CMAKE_CURRENT_LIST_DIR}/drivers/sdcard
    ${CMAKE_CURRENT_LIST_DIR}/drivers/ps2
    ${CMAKE_CURRENT_LIST_DIR}/drivers/psram
    ${CMAKE_CURRENT_LIST_DIR}/drivers/vga
    ${CMAKE_CURRENT_LIST_DIR}/drivers/hdmi
    ${CMAKE_CURRENT_LIST_DIR}/drivers/audio
    ${CMAKE_CURRENT_LIST_DIR}/drivers/nespad
    ${CMAKE_CURRENT_LIST_DIR}/link
)
if(BOARD STREQUAL "C2")
    pico_generate_pio_header(${BUILD_NAME} ${CMAKE_CURRENT_LIST_DIR}/link/link_bus.pio)
endif()
if(BOARD STREQUAL "M1")
    target_include_directories(${BUILD_NAME} PRIVATE ${CMAKE_CURRENT_LIST_DIR}/drivers/psram_spi)
    pico_generate_pio_header(${BUILD_NAME} ${CMAKE_CURRENT_LIST_DIR}/drivers/psram_spi/psram_spi.pio)
    target_compile_definitions(${BUILD_NAME} PRIVATE
        PSRAM_PIN_CS=18 PSRAM_PIN_SCK=19 PSRAM_PIN_MOSI=20 PSRAM_PIN_MISO=21
    )
endif()
target_include_directories(${BUILD_NAME} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/drivers/usbhid
)


if(EMM)
    target_compile_definitions(${BUILD_NAME} PRIVATE
        EMULATE_LTEMS=1
        EMS_START=0xD0000ul
        EMS_END=0xE0000ul
    )
endif()
target_compile_definitions(${BUILD_NAME} PRIVATE I386_MODE=1 XRIP386_CORE=1 EMU_CPU_GEN=3)

# --- Нативный стек core0 -----------------------------------------------
target_compile_definitions(${BUILD_NAME} PRIVATE
    PICO_STACK_SIZE=0x1000
    PICO_CORE1_STACK_SIZE=0xBE0
)

# Точная карта кадров для дальнейшей разгрузки стека: родные .su-файлы
# ARM-тулчейна (build/**/*.su после сборки).
target_compile_options(${BUILD_NAME} PRIVATE -fstack-usage)

# The single 386 core stores its data under /386.
set(SD_CPU_DIR 386)
target_compile_definitions(${BUILD_NAME} PRIVATE
    SD_DATA_DIR="${SD_CPU_DIR}"
    SD_DATA_DIR_SLASH="${SD_CPU_DIR}/")
target_compile_definitions(${BUILD_NAME} PRIVATE
    # Version information
    FRANK_386_VERSION_MAJOR=${FRANK_386_VERSION_MAJOR}
    FRANK_386_VERSION_MINOR=${FRANK_386_VERSION_MINOR}
    #WELCOME_SCREEN=1

    # no FreeDOS redundant messages
    QUIET=1
    #PDB_DEBUG=1
    #INT21_DIAG=1
    #DIAG=1
    #XMS_DEBUG=1
    # FreeDOS FAT32 support
    WITHFAT32=1
    WITHLFNAPI=1
    #FDOS_BUFFER_NOCACHE=1
    #FDOS_BUFFER_NOCACHE_UNIT=2
    #FDOS_FAT_DIAG=1
    #FDOS_RAWSD_DIAG=1

    # Board configuration
    BOARD_${BOARD}
    BOARD_VARIANT_STR="${BOARD}"
    CPU_CLOCK_MHZ=${CPU_SPEED}
    CPU_VOLTAGE=${CPU_VOLTAGE}
    PSRAM_MAX_FREQ_MHZ=${PSRAM_SPEED}

    # Platform identification
    PICO_ON_DEVICE=1
    RP2350_BUILD=1

    # Disable features for initial port
#    NO_FPU=1
    # NO_SOUND=1  # Sound enabled with I2S output
    NO_NETWORK=1

    SOUND_FREQUENCY=44100

    # OPL2
    USE_EMU8950_OPL
    EMU8950_SLOT_RENDER=1
    EMU8950_NO_RATECONV=1
    EMU8950_NO_WAVE_TABLE_MAP=1
    EMU8950_NO_TLL=1
    EMU8950_NO_FLOAT=1
    EMU8950_NO_TIMER=1
    EMU8950_NO_TEST_FLAG=1
    EMU8950_SIMPLER_NOISE=1
    EMU8950_SHORT_NOISE_UPDATE_CHECK=1
    EMU8950_LINEAR_SKIP=1
    EMU8950_LINEAR_END_OF_NOTE_OPTIMIZATION
    EMU8950_NO_PERCUSSION_MODE=1
    EMU8950_LINEAR=1
)

# Add DEBUG_ENABLED if enabled
if(DEBUG_ENABLED)
    target_compile_definitions(${BUILD_NAME} PRIVATE DEBUG_ENABLED=1)
endif()

# Force HDMI output
if(FORCE_HDMI)
    target_compile_definitions(${BUILD_NAME} PRIVATE FORCE_HDMI=1)
    target_compile_definitions(video_driver PRIVATE FORCE_HDMI=1)
endif()

# Force VGA output (wins over FORCE_HDMI in vga_hw_init)
if(FORCE_VGA)
    target_compile_definitions(${BUILD_NAME} PRIVATE FORCE_VGA=1)
    target_compile_definitions(video_driver PRIVATE FORCE_VGA=1)
endif()

# The removed original i386 backend owned I386_PROFILE.
if(PROFILE_ENABLED)
    message(WARNING "I386_PROFILE is unavailable for the XRIP interpreter")
endif()

# On-device diagnostics: core0 hardfault/stack-overflow/hang catcher.
# Off by default (zero cost in release). When on, compile diag.c and
# define DIAG_ENABLED so the three hooks in main.c are activated.
if(DIAG_ENABLED)
    target_sources(${BUILD_NAME} PRIVATE src/diag.c)
    target_compile_definitions(${BUILD_NAME} PRIVATE DIAG_ENABLED=1)
endif()

if(EZ_LOAD_DIAG)
    target_compile_definitions(${BUILD_NAME} PRIVATE EZ_LOAD_DIAG=1)
endif()

if(CONTROL_STACK)
    target_compile_definitions(${BUILD_NAME} PRIVATE CONTROL_STACK=1)
endif()

if(FAST16 AND NO_PAGING)
    target_compile_definitions(${BUILD_NAME} PRIVATE FAST16=1 XRIP_SRAM=0)
    target_sources(${BUILD_NAME} PRIVATE src/xrip386/fast16_m33.S)
    if(FAST16_JIT AND XLAT)
        target_compile_definitions(${BUILD_NAME} PRIVATE FAST16_JIT=1 XLAT_POLICY_DEFAULT=2)
        target_sources(${BUILD_NAME} PRIVATE src/xrip386/fast16_jit.c)
        # The older JIT's tables leave SRAM with its code; its compiler
        # needs no stack of its own any more.
        set(XLAT_LINK_STAMPS_SRAM OFF)
        set(XLAT_LINK_PRIMARY_SRAM OFF)
        set(XLAT_HW_PREEMPT OFF)
        if(WITH_FAST32)
            target_compile_definitions(${BUILD_NAME} PRIVATE FAST32=1)
            if(XLAT_MPU AND FAST32_PAST_PAGES)
                target_compile_definitions(${BUILD_NAME} PRIVATE F32_PAST_PAGES=1 F32_PAST_CACHE=1)
            endif()
            target_sources(${BUILD_NAME} PRIVATE src/xrip386/fast32_m33.S src/xrip386/fast32p_m33.S src/xrip386/fast32_jit.c)
        endif()
    endif()
    if(FAST16_STATS)
        target_compile_definitions(${BUILD_NAME} PRIVATE FAST16_STATS=1)
        target_compile_definitions(sdcard PRIVATE FAST16_STATS=1)
        target_compile_definitions(psram PRIVATE FAST16_STATS=1)
        target_sources(${BUILD_NAME} PRIVATE src/hang_dump.c src/mem_cost.c)
        # A start that stops before there is a picture: the next one shows where
        target_compile_definitions(${BUILD_NAME} PRIVATE BOOT_WATCH=1)
        target_sources(${BUILD_NAME} PRIVATE src/boot_watch.c)
        target_link_options(${BUILD_NAME} PRIVATE -Wl,--wrap=panic,--wrap=watchdog_reboot)
    endif()
else()
    if(XLAT AND NOT XRIP_SRAM)
        target_compile_definitions(${BUILD_NAME} PRIVATE XRIP_SRAM=0)
    endif()
    if(XLAT AND XRIP_MAIN_RAM AND NO_PAGING)
        target_compile_definitions(${BUILD_NAME} PRIVATE XRIP_MAIN_RAM=1)
    endif()
    if(FAST16 AND NOT NO_PAGING)
        target_compile_definitions(${BUILD_NAME} PRIVATE FAST16=1)
        target_sources(${BUILD_NAME} PRIVATE src/xrip386/fast16_m33.S src/xrip386/fast16p_m33.S)
    endif()
endif()

if(XRIP_IRQ_BRIDGE)
    target_compile_definitions(${BUILD_NAME} PRIVATE XRIP_IRQ_BRIDGE=1)
endif()

if(XLAT)
    math(EXPR XLAT_ARENA_BYTES "${XLAT_ARENA_KB} * 1024")
    set(XLAT_SRAM_ARENA_BYTES 0)
    if(NO_PAGING)
        if(HOST)
            set(XLAT_SRAM_ARENA_BYTES ${EXT_HOST_JIT_LENGTH})
        else()
            math(EXPR XLAT_SRAM_ARENA_BYTES "${XLAT_SRAM_ARENA_KB} * 1024")
            if(XLAT_L1_MAIN_RAM)
                # L1 in main SRAM (with OPL_SRAM=OFF that has room); RAM_4_EXT
                # then also takes the string helpers of translated code.
                if(XLAT_SRAM_ARENA_BYTES LESS 0 OR XLAT_SRAM_ARENA_BYTES GREATER 65536)
                    message(FATAL_ERROR "Invalid XLAT_SRAM_ARENA_KB for main SRAM")
                endif()
                target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_L1_MAIN_RAM=1)
            elseif(XLAT_SRAM_ARENA_BYTES LESS 0 OR XLAT_SRAM_ARENA_BYTES GREATER 40960)
                message(FATAL_ERROR "Invalid XLAT_SRAM_ARENA_KB for RAM_4_EXT")
            endif()
            math(EXPR XLAT_SRAM_ARENA_BYTES "${XLAT_SRAM_ARENA_BYTES} + ${XLAT_SRAM_ARENA_MORE}")
        endif()
    endif()
    target_sources(${BUILD_NAME} PRIVATE
        src/fdos/xlat/arm_emit.c
        src/fdos/xlat/x86_decode.c
        src/fdos/xlat/x86_translate.c
        src/fdos/xlat/xlat_cache.c
    )
    if(XLAT_PM32 AND NO_PAGING)
        math(EXPR XLAT_PM32_ARENA_BYTES "${XLAT_PM32_ARENA_KB} * 1024")
        if(XLAT_PM32_ARENA_BYTES LESS 32768 OR XLAT_PM32_ARENA_BYTES GREATER 1048576)
            message(FATAL_ERROR "XLAT_PM32_ARENA_KB must be 32..1024")
        endif()
        target_sources(${BUILD_NAME} PRIVATE
            src/fdos/xlat/pm32_decode.c
            src/fdos/xlat/pm32_native.c
            src/fdos/xlat/pm32_cache.c)
        if(NOT XLAT_PM32_COMPACT_KB MATCHES "^[0-9]+$" OR XLAT_PM32_COMPACT_KB GREATER 64)
            message(FATAL_ERROR "XLAT_PM32_COMPACT_KB must be 0..64")
        endif()
        math(EXPR XLAT_PM32_COMPACT_BYTES "${XLAT_PM32_COMPACT_KB} * 1024")
        if(XLAT_PM32_POLL_AB)
            target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_PM32_POLL_AB=1)
        endif()
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_PM32=1
            XLAT_PM32_ARENA_SIZE=${XLAT_PM32_ARENA_BYTES}u
            PM32_COMPACT_MAX_BYTES=${XLAT_PM32_COMPACT_BYTES}u)
        if(XLAT_MPU_TIMING AND (NOT XLAT_MPU OR NOT XLAT_LOG))
            message(FATAL_ERROR "XLAT_MPU_TIMING requires XLAT_MPU and XLAT_LOG")
        endif()
        if(XLAT_MPU_TIMING)
            target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_MPU_TIMING=1)
        endif()
    endif()
    # The MPU also protects RM16 HLE bodies: not only with PM32.
    if(XLAT_MPU AND NO_PAGING)
        target_sources(${BUILD_NAME} PRIVATE src/fdos/xlat/pm32_mpu.c)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_MPU=1)
    endif()
    target_compile_definitions(${BUILD_NAME} PRIVATE XLAT=1 XLAT_ARENA_SIZE=${XLAT_ARENA_BYTES}u
                               XLAT_SLICE_US=${XLAT_SLICE_US}u)
    if(NOT XLAT_LINK_STAMPS_SRAM)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_LINK_STAMPS_SRAM=0)
    endif()
    if(NOT XLAT_LINK_PRIMARY_SRAM)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_LINK_PRIMARY_SRAM=0)
    endif()
    if(XLAT_HLE)
        target_sources(${BUILD_NAME} PRIVATE src/fdos/xlat/xlat_hle.c)
    else()
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_HLE=0)
    endif()
    if(XLAT_PRECOMPILE)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_PRECOMPILE=1)
    endif()
    if(NOT XLAT_IRQ_EVENT_GATE)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_IRQ_EVENT_GATE=0)
    endif()
    if(XLAT_HW_PREEMPT AND XRIP_IRQ_BRIDGE)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_HW_PREEMPT=1)
    endif()
    if(XLAT_WORKLOAD_PROFILE)
        if(NOT XLAT_LOG OR NOT XLAT_PM32 OR NOT NO_PAGING)
            message(FATAL_ERROR "XLAT_WORKLOAD_PROFILE requires XLAT_LOG, XLAT_PM32 and NO_PAGING")
        endif()
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_WORKLOAD_PROFILE=1)
        target_sources(${BUILD_NAME} PRIVATE src/fdos/xlat/workload.c)
    endif()
    if(XLAT_STREAM_TRACE)
        if(NOT XLAT_LOG OR NOT XLAT_PM32 OR NOT NO_PAGING)
            message(FATAL_ERROR "XLAT_STREAM_TRACE requires XLAT_LOG, XLAT_PM32 and NO_PAGING")
        endif()
        if(XLAT_WORKLOAD_PROFILE)
            message(FATAL_ERROR "XLAT_STREAM_TRACE and XLAT_WORKLOAD_PROFILE cannot be combined")
        endif()
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_STREAM_TRACE=1)
        target_sources(${BUILD_NAME} PRIVATE src/fdos/xlat/stream_trace.c)
    endif()
    if(AUDIO_STATS)
        target_compile_definitions(${BUILD_NAME} PRIVATE AUDIO_STATS=1)
        target_compile_definitions(audio_driver PRIVATE AUDIO_STATS=1)
        target_sources(${BUILD_NAME} PRIVATE src/audio_stats.c)
    endif()
    if(AUDIO_TRACE)
        if(NOT XLAT_LOG)
            message(FATAL_ERROR "AUDIO_TRACE requires XLAT_LOG")
        endif()
        # Both keep their state in SCRATCH_Y on HSTX builds (no main
        # SRAM); together they exceed its free space. One diagnostic at a time.
        if(PC_SAMPLE)
            message(FATAL_ERROR "AUDIO_TRACE and PC_SAMPLE cannot be combined")
        endif()
        target_compile_definitions(${BUILD_NAME} PRIVATE AUDIO_TRACE=1)
        # The mixer (drivers/audio/audio.c) is a separate library: without
        # this its final-mix hook was silently compiled out.
        target_compile_definitions(audio_driver PRIVATE AUDIO_TRACE=1)
        target_compile_definitions(video_driver PRIVATE AUDIO_TRACE=1)
        target_sources(${BUILD_NAME} PRIVATE src/audio_trace.c)
    endif()
    if(XLAT_LOG)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_LOG=1)
        # XRIP opcode histogram ("O" lines): 4 KiB of main SRAM, which the
        # 24-KiB L1 layout needs for the heap of a log build.
        option(XRIP_OP_HIST "xlat.log: XRIP opcode histogram" ON)
        if(NOT XRIP_OP_HIST)
            target_compile_definitions(${BUILD_NAME} PRIVATE XRIP_OP_HIST_OFF=1)
        endif()
        option(XRIP_CLICK_PROFILE "Log mouse and protected-mode timing after a click" OFF)
        if(XRIP_CLICK_PROFILE)
            target_compile_definitions(${BUILD_NAME} PRIVATE XRIP_CLICK_PROFILE=1)
            target_sources(${BUILD_NAME} PRIVATE src/xrip386/click_profile.c)
        endif()
    endif()
    target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_SRAM_ARENA_SIZE=${XLAT_SRAM_ARENA_BYTES}u)
    if(XLAT_TRACES)
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_TRACES=1)
    else()
        target_compile_definitions(${BUILD_NAME} PRIVATE XLAT_TRACES=0)
    endif()
endif()

# Statistical PC sampling of core 0 via SysTick. See src/pcsample.c.
# Scripted keystrokes for unattended benchmarking. See src/autotype.h.
set(AUTOTYPE "" CACHE STRING "Keys to type into the guest after boot")
if(NOT AUTOTYPE STREQUAL "")
    target_compile_definitions(${BUILD_NAME} PRIVATE AUTOTYPE_STR="${AUTOTYPE}")
endif()

option(CORE0_DIRECT_PERIODIC "Dedicated alarm for core-0 TSR0 and audio deadlines" ON)
if(CORE0_DIRECT_PERIODIC)
    target_compile_definitions(${BUILD_NAME} PRIVATE CORE0_DIRECT_PERIODIC=1)
endif()
# The 44.1-kHz mixer (timer_callback0) on an alarm pool core 1 owns, as in
# frank-dos, instead of core 0's interrupts. Core 1's HSTX line IRQ keeps
# priority 0 and preempts it. TSR0 stays on core 0.
option(AUDIO_MIXER_CORE1 "Run the audio mixer on core 1" ON)
if(AUDIO_MIXER_CORE1)
    target_compile_definitions(${BUILD_NAME} PRIVATE AUDIO_MIXER_CORE1=1)
endif()
# The OPL synth in core 1's main loop instead of a 200-us timer IRQ on
# core 0 (frank-dos does this on NX: about 18% of Doom with music). Needs the
# mixer on core 1 as well, so the PCM buffers have a single owner.
# Not on the EXT HOST by default: its core 1 serves the link too (untried).
if(AUDIO_MIXER_CORE1 AND NOT HOST)
    set(adlib_core1_default ON)
else()
    set(adlib_core1_default OFF)
endif()
option(ADLIB_CORE1 "Render AdLib (OPL) on core 1" ${adlib_core1_default})
if(ADLIB_CORE1)
    if(NOT AUDIO_MIXER_CORE1)
        message(FATAL_ERROR "ADLIB_CORE1 requires AUDIO_MIXER_CORE1")
    endif()
    target_compile_definitions(${BUILD_NAME} PRIVATE ADLIB_CORE1=1)
endif()

# Basic-block discovery and reuse profiling. Stage 1 of the JIT.
# SD block cache in the slave RP2350's PSRAM (C2 only). See src/diskcache.h.
# Inline the instruction-fetch fast path. Worth +5.6% but costs ~12 KB of
# RAM, so it is on only for the board it was measured and boot-tested on.
if(BOARD STREQUAL "C2")
    option(FAST_FETCH "Inline the instruction-fetch fast path" ON)
else()
    option(FAST_FETCH "Inline the instruction-fetch fast path" OFF)
endif()
if(FAST_FETCH)
    target_compile_definitions(${BUILD_NAME} PRIVATE FAST_FETCH=1)
endif()

option(DISK_CACHE "C2: cache SD blocks in the slave's PSRAM" OFF)
if(DISK_CACHE AND BOARD STREQUAL "C2")
    target_compile_definitions(${BUILD_NAME} PRIVATE DISK_CACHE=1)
    target_compile_definitions(sdcard PRIVATE DISK_CACHE=1)
endif()

option(BB_PROFILE "Profile guest basic blocks" OFF)
if(BB_PROFILE)
    target_compile_definitions(${BUILD_NAME} PRIVATE BB_PROFILE=1)
endif()
if(PC_SAMPLE)
    target_compile_definitions(${BUILD_NAME} PRIVATE PC_SAMPLE=1)
endif()
if(CODE_PROFILE)
    target_compile_definitions(${BUILD_NAME} PRIVATE CODE_PROFILE=1)
endif()
if(PIN_CLOCKS)
    target_compile_definitions(${BUILD_NAME} PRIVATE PIN_CLOCKS=1)
endif()

# Subsystem cycle profiling. sdcard needs it too: the timed disk_read /
# disk_write wrappers live there.
if(SUBSYS_PROFILE)
    target_compile_definitions(${BUILD_NAME} PRIVATE SUBSYS_PROFILE=1)
    target_compile_definitions(sdcard PRIVATE SUBSYS_PROFILE=1)
endif()

# Compiler optimizations for performance
target_compile_options(${BUILD_NAME} PRIVATE
    -O3
    -ffunction-sections
    -fdata-sections
)

# --- FreeDOS kernel port (src/fdos): stricter diagnostics -------------
#
# The port models guest far pointers as `dos_far_ptr`, a *struct*
# { uint16_t offset; uint16_t segment; }.  Two GCC warnings are
# load-bearing for that design and are BOTH off by default:
#
#   -Wmissing-braces   `.some_far_ptr = 0` is brace elision: it
#                      initialises only the first member (.offset) and
#                      zero-fills the rest.  That happens to be correct
#                      for a 0000:0000 sentinel, but the identical
#                      spelling `.some_far_ptr = 0xFFFF` would silently
#                      yield 0000:FFFF instead of FFFF:FFFF.
#   -Wunused-function  catches helpers that were ported over but never
#                      wired up to a call site.
#
# Scoped to src/fdos (+ fcom) only: the emulator/BIOS/peripheral sources
# are third-party derived and would bury the signal.
#
# -Wno-unused-parameter / -Wno-sign-compare: inherited wholesale from
# upstream FreeDOS' own style; they are pure noise here and hide nothing
# relevant to the guest-pointer model.  Re-enable once the port is clean.
set(FDOS_WARN_SOURCES
    src/fdos/boot.c
    src/fdos/intr.c
    src/fdos/initclk.c
    src/fdos/initdisk.c
    src/fdos/dyninit.c
    src/fdos/config.cpp
    src/fdos/memmgr.cpp
    src/fdos/inithma.c
    src/fdos/dsk.cpp
    src/fdos/dosfns.cpp
    src/fdos/fcbfns.c
    src/fdos/lfnapi.c
    src/fdos/lfn_guest_proxy.cpp
    src/fdos/fatfs.cpp
    src/fdos/fattab.cpp
    src/fdos/fatdir.cpp
    src/fdos/blockio.cpp
    src/fdos/chario.c
    src/fdos/kernel.c
    src/fdos/native_devices.cpp
    src/fdos/kernel_guest_proxy.cpp
    src/fdos/mcb_proxy.cpp
    src/fdos/task.c
    src/fdos/fcom/fcom.c
    src/fdos/fcom/fcom_guest.cpp
    src/fdos/nls.c
    src/fdos/ioctl.c
    src/fdos/ioctl_guest_proxy.cpp
    src/fdos/fdos_21h.cpp
    src/fdos/fdos_2528.c
    src/fdos/fdos_29h.c
    src/fdos/fdos_2fh.c
)
set_source_files_properties(${FDOS_WARN_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wall;-Wextra;-Wno-unused-parameter;-Wno-sign-compare"
)
set_source_files_properties(src/fdos/fcom/fcom.c PROPERTIES LANGUAGE CXX)

target_link_libraries(${BUILD_NAME}
    pico_stdlib
    pico_multicore
    hardware_spi
    hardware_dma
    hardware_pio
    hardware_clocks
    hardware_vreg
    hardware_flash
    hardware_watchdog
    hardware_irq
    hardware_interp
    fatfs
    sdcard
    ps2_driver
    psram
    video_driver
    audio_driver
    nespad
    usbhid
)

# The native USB controller is owned by TinyUSB in either runtime role,
# therefore USB CDC stdio cannot share it.
pico_enable_stdio_usb(${BUILD_NAME} 0)
if(BOARD STREQUAL "C2")
    # C2 has a dedicated debug UART header (J2: GPIO0 TX, GPIO1 RX).
    pico_enable_stdio_uart(${BUILD_NAME} 1)
else()
    # Other boards route GPIO0/1 to PS/2 or a gamepad.
    pico_enable_stdio_uart(${BUILD_NAME} 0)
endif()

#=============================================================================
# Print configuration summary
#=============================================================================
message(STATUS "")
message(STATUS "murm-386 Build Configuration:")
message(STATUS "  Board Variant:  ${BOARD}")
message(STATUS "  EMM:            ${EMM}")
message(STATUS "  CPU Speed:      ${CPU_SPEED} MHz")
message(STATUS "  CPU Voltage:    ${CPU_VOLTAGE}")
message(STATUS "  PSRAM Speed:    ${PSRAM_SPEED} MHz")
message(STATUS "  NO_PAGING:      ${NO_PAGING}")
if(HOST)
    math(EXPR EXT_HOST_JIT_KIB "${EXT_HOST_JIT_LENGTH} / 1024")
    message(STATUS "  HOST SRAM JIT:  ${EXT_HOST_JIT_KIB} KiB at ${EXT_HOST_JIT_ORIGIN}")
endif()
if(M2P2_HSTX_AUDIO)
    message(STATUS "  Audio Output:   HSTX HDMI LPCM stereo 44.1 kHz + runtime AUTO/PWM/I2S/HW AY")
else()
    message(STATUS "  Audio Output:   runtime AUTO/PWM/I2S/HW AY-3-8910 (board-dependent)")
endif()
message(STATUS "  USB:            runtime HOST/DEVICE")
message(STATUS "  Debug Output:   ${DEBUG_ENABLED}")
if(HOST)
    message(STATUS "  Remote VBE:     512 KiB address space")
    message(STATUS "  Local display:  96 KiB text/fonts")
else()
    message(STATUS "  Video adapter:  runtime, MCGA 64K to VGA 512K")
endif()
message(STATUS "  Build Name:     ${BUILD_NAME}")
message(STATUS "")

# Create UF2 output
# Pico SDK uses this property for UF2 output, even on an executable.
set_property(TARGET ${BUILD_NAME} PROPERTY ARCHIVE_OUTPUT_DIRECTORY "${OUTPUT_DIR}")
pico_add_extra_outputs(${BUILD_NAME})

target_link_options(${BUILD_NAME} PRIVATE -Xlinker --print-memory-usage --data-sections -Wl,--gc-sections)
