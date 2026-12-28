# Native programs in the code of the board's own CPU, an RP2350 (Cortex-M33,
# Thumb-2), not in the Thumb-1 of an RP2040. Before pico_sdk_init():
#
#   set(PICO_BOARD pico2 CACHE STRING "Board type")
#   set(PICO_NO_PICOTOOL ON)            # (nothing here makes a UF2)
#
# and after the target:
#
#   include(${CMAKE_CURRENT_SOURCE_DIR}/../api/cortex-m33.cmake)
#   ez_cortex_m33(my_target)
#   ez_publish(my_target "..." --thumb2)
include_guard(GLOBAL)

# No FPU registers: WINN's tasks (task_swap in apps/win/core/task.c) and the
# firmware's nested calls keep the core registers only, and floating point
# goes through the DOS API's math as before.
function(ez_cortex_m33 target)
    if(NOT PICO_PLATFORM STREQUAL "rp2350-arm-s")
        message(FATAL_ERROR "${target}: PICO_BOARD must be one with an RP2350 (${PICO_PLATFORM}). "
            "Remove the build directory if it was made for another board.")
    endif()
    target_compile_options(${target} PRIVATE -march=armv8-m.main+dsp -mfloat-abi=soft)
    target_link_options(${target} PRIVATE -march=armv8-m.main+dsp -mfloat-abi=soft)
endfunction()
