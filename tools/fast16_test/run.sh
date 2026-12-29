#!/usr/bin/env bash
# fast16 (src/xrip386/fast16_m33.S) against XRIP's run_instructions() on
# random real-mode programs, on ARM code under qemu-user.
#   tools/fast16_test/run.sh [programs per CPU] [seed]
#   tools/fast16_test/run.sh --jit [programs per CPU] [seed]     with its traces (fast16_jit.c)
#   tools/fast16_test/run.sh --frames [programs per CPU] [seed]  the same with the traces' fast ways for the stack
#   tools/fast16_test/run.sh --display [programs per CPU] [seed] --jit with src/vga.c, and more programs that write to it
#   tools/fast16_test/run.sh --32 [programs per CPU] [seed]      fast32 (fast32_m33.S), flat protected mode; and with paging (fast32p_m33.S)
#   tools/fast16_test/run.sh --jit32 [programs per CPU] [seed]   and its traces (fast32_jit.c)
#   tools/fast16_test/run.sh --protected [programs per CPU] [seed]      fast16 in 16-bit protected mode
#   tools/fast16_test/run.sh --protected-jit, --protected-frames, --protected-display [programs per CPU] [seed]      and as --jit, --frames, --display
#   tools/fast16_test/run.sh --paging [programs per CPU] [seed]  the firmware with guest-RAM paging (paging_test.h)
# Programs, not thousands of them: below some 2000 per CPU even gross mistakes stay unseen.
#   tools/fast16_test/run.sh --bench     ARM instructions per x86 instruction
# With EMS=1 in the environment as in a build with EMM=ON: D0000-DFFFF is no RAM.
set -euo pipefail
cd "$(dirname "$0")"
out="${TMPDIR:-/tmp}/fast16_test"
model=()
[[ -z "${EMS:-}" ]] || model=(-DEMULATE_LTEMS=1 -DEMS_START=0xD0000ul -DEMS_END=0xE0000ul)
build=(-g -O2 -mthumb -march=armv7ve+fp -mtune=cortex-m33 -static -no-pie -fno-pie -fno-stack-protector -w)
flags=("${build[@]}" -DNO_PAGING -DFAST16=1 -DFAST32=1 -DFAST16_COUNT -Istub -I../../src "${model[@]}")
[[ "${1:-}" == --*32 ]] || flags+=(-DFPU_TEST_POPS)     # fpu_state.h (fast32_m33.S has no such thing)
sources=(fast16_test.c ../../src/xrip386/fast16_m33.S ../../src/xrip386/fast32_m33.S ../../src/xrip386/fast32p_m33.S ../../src/fpu.c)
if [[ "${1:-}" == --paging ]]; then
    flags=("${build[@]}" -DFAST16=1 -DFAST16_COUNT -Istub_paging -Istub -I../../src "${model[@]}")
    pids=()
    for mode in real protected; do
        arm-linux-gnueabihf-gcc "${flags[@]}" $([[ $mode == real ]] || echo -DPROTECTED) fast16_test.c \
            ../../src/xrip386/fast16_m33.S ../../src/xrip386/fast16p_m33.S ../../src/fpu.c -lm \
            -Wl,-z,noexecstack -o "$out-paging-$mode"
        for k in $(seq "$(nproc)"); do
            qemu-arm "$out-paging-$mode" "${2:-12000}" $((${3:-1} + k * 10000000)) | grep -v '^\[op_' & pids+=($!)
        done
    done
    qemu-arm "$out-paging-real" --pages 3000000 "${3:-1}"
    for p in "${pids[@]}"; do wait "$p"; done
    exit
fi
if [[ "${1:-}" == --32 || "${1:-}" == --protected ]]; then
    test=fast32_test.c
    [[ "$1" == --32 ]] || { test=fast16_test.c; flags+=(-DPROTECTED); }
    arm-linux-gnueabihf-gcc "${flags[@]}" "$test" "${sources[@]:1}" -lm -Wl,-z,noexecstack -o "$out-32"
    pids=()
    for k in $(seq "$(nproc)"); do
        qemu-arm "$out-32" "${2:-12000}" $((${3:-1} + k * 10000000)) | grep -v '^\[op_' & pids+=($!)
    done
    for p in "${pids[@]}"; do wait "$p"; done
    exit
fi
if [[ "${1:-}" == --protected-* ]]; then
    out="$out-protected"
    flags+=(-DPROTECTED -DFAST32_MANY=60u)
    set -- "--${1#--protected-}" "${@:2}"
fi
if [[ "${1:-}" == --jit || "${1:-}" == --frames || "${1:-}" == --jit32 || "${1:-}" == --display ]]; then
    exact=(-DJIT16_EXACT=1)
    [[ "$1" != --display ]] || {
        out="$out-display"
        flags+=(-DVGA_C -I../../drivers/psram)
        sources+=(vga_c.c ../../src/video_profile.c)
    }
    [[ "$1" != --frames ]] || { exact=(-DJIT16_FRAMES=1); out="$out-frames"; }
    [[ "$1" != --jit32 ]] || {
        sources[0]=fast32_test.c; out="$out-jit32"
        flags+=(-DF32_PAST_PAGES=1 -DF32_PAST_CACHE=1 -DPAST_LEAST=1u -DPAST_WORTH=1 -DPAST_PAGE=0 -DPAST_GAP=0 -DPAST_SAMPLES=1u -DPAST_ROUND=20000u -DPAST_FILL=0u
            -DPAST_WAIT=0u -DPAST_WAIT_MAX=0u -DPAST_LOOK=0u -DPAST_LOOKS=4u -DPAST_TIME=0u -DPAST_TIME_ANEW=0u -DPAST_BACK=0u -DPAST_SHORT=250000u -DPAST_AGO=4000000u      # (in no time)
            -DJIT32_TEST_LEAVES=3u)
    }
    shift
    flags+=(-DFAST16_JIT=1 "${exact[@]}" -DJIT16_HOT=1u -DJIT16_BIG_HOT=1u -DJIT16_ENOUGH=0u -DJIT32_HOT=1u -DXLAT=1 -DXLAT_HOST_TEST -DXLAT_ARENA_SIZE=524288u
        -DXLAT_SLICE_US=400u -DXLAT_TRACES=1 -DXLAT_HLE=1 -I../../src/fdos/xlat)
    sources+=(../../src/fdos/xlat/*.c ../../src/xrip386/fast16_jit.c ../../src/xrip386/fast32_jit.c)
    [[ "$out" != *-jit32 ]] || {        # with the copy of src/xrip386/lent_code.h, as memmap.ld.in has it
        flags+=(-DLENT_CODE_TEST)
        arm-linux-gnueabihf-gcc "${flags[@]}" -mlong-calls -fno-jump-tables -c ../../src/fpu.c -o "$out-fpu.o"
        arm-linux-gnueabihf-objcopy --rename-section .text=lent_text "$out-fpu.o"
        sources=("${sources[@]/..\/..\/src\/fpu.c/$out-fpu.o}")
    }
    # a small arena: every trace makes room for itself; a large one, as in the firmware: they stay
    arm-linux-gnueabihf-gcc "${flags[@]}" -DJIT32_PATIENCE=1u -DJIT32_STAYS=1u -DXLAT_SRAM_ARENA_SIZE=1536u -DJIT32_TEST_ARENA=2560u -DJIT16_TEST_ARENA=1024u -DJIT16_PAYS=0u -DJIT16_MARGIN=0u \
        -DJIT16_BATCH=64u -DJIT32_BIG=0x3C00u -DJIT32_TRACES=40u -DJIT32_SLOTS=1024u -DJIT32_FEW_TRACES=40u -DJIT32_FEW_SLOTS=1024u -DJIT16_BIG_TRACES=40u -DJIT16_BIG_SLOTS=1024u -DJIT32_ENOUGH=0u -DROOM_WAIT=4096u -DROOM_WAIT_MAX=8192u "${sources[@]}" -lm -Wl,-z,noexecstack -o "$out-small" & small=$!
    arm-linux-gnueabihf-gcc "${flags[@]}" -DJIT32_PATIENCE=2u -DJIT32_STAYS=32u -DXLAT_SRAM_ARENA_SIZE=36864u -DJIT32_TEST_ARENA=19584u -DJIT32_ENOUGH=0u -DROOM_WAIT=4096u -DROOM_WAIT_MAX=8192u "${sources[@]}" -lm \
        -Wl,-z,noexecstack -o "$out"
    wait "$small"
    qemu-arm "$out-small" "${1:-25000}" "${2:-1}" | grep -v '^\[op_'
else
    arm-linux-gnueabihf-gcc "${flags[@]}" "${sources[@]}" -lm -Wl,-z,noexecstack -o "$out"
fi
if [[ "${1:-}" == --bench ]]; then
    python3 -I count.py "$out" x
    python3 -I count.py "$out" f
    exit
fi
[[ "$out" == *-jit32 || "$out" == *-frames || "$out" == *-protected || "$out" == *-display ]] || { qemu-arm "$out" --irq; qemu-arm "$out" --when 3000 "${2:-1}"; qemu-arm "$out" --flags 10000 "${2:-1}"; qemu-arm "$out" --compares 1500 "${2:-1}"; qemu-arm "$out" --native 20000 "${2:-1}"; }
pids=()
for k in $(seq "$(nproc)"); do
    [[ "$out" != *-display ]] || {          # one of them with the least memory
        export VIDEO=VGA512
        [[ $k != 1 ]] || export VIDEO=MCGA
    }
    qemu-arm "$out" "${1:-25000}" $((${2:-1} + k * 10000000)) | grep -v '^\[op_' & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done
