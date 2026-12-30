#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

BOARDS=(M1 M2 PC Z2 C2)
EXTRA_ARGS=("$@")
for arg in "${EXTRA_ARGS[@]}"; do
    case "$arg" in
        --emm|--pio)
            echo "build_all builds the variants with and without $arg itself; do not pass it." >&2
            exit 2 ;;
    esac
done
COUNT=0
HSTX_BOARDS=(M2 PC C2)   # these have a variant with PIO video, too
TOTAL=$(( (${#BOARDS[@]} + ${#HSTX_BOARDS[@]}) * 4 ))

build_one() {
    local board="$1" emm="$2" paging="$3" video="${4:-}"
    local tag="${board}-386"
    local emm_args=() paging_args=() video_args=()
    if [[ "$video" == "PIO" ]]; then
        tag+="-pio"
        video_args+=(--pio)
    fi
    if [[ "$emm" == "ON" ]]; then
        tag+="-emm"
        emm_args+=(--emm)
    fi
    if [[ "$paging" == "NP" ]]; then
        tag+="-np"
        paging_args+=(--no-paging)
    fi
    COUNT=$((COUNT + 1))
    printf '\n[%d/%d] %s\n' "$COUNT" "$TOTAL" "$tag"
    "$SCRIPT_DIR/build.sh" \
        --board "$board" \
        --build-dir "$SCRIPT_DIR/build/all/$tag" \
        "${emm_args[@]}" "${paging_args[@]}" "${video_args[@]}" "${EXTRA_ARGS[@]}"
}

for board in "${BOARDS[@]}"; do
    for emm in OFF ON; do
        build_one "$board" "$emm" PAGING
        build_one "$board" "$emm" NP
    done
done
for board in "${HSTX_BOARDS[@]}"; do
    for emm in OFF ON; do
        build_one "$board" "$emm" PAGING PIO
        build_one "$board" "$emm" NP PIO
    done
done

printf '\nAll %d XRIP 386 variants (with and without EMM) built. UF2 files are under bin/<build-type>/.\n' "$TOTAL"
