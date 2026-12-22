#!/usr/bin/env bash
# Start Mesosphere on the T239 virt board and log its semihosting output.
# Works on macOS and Linux.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/.." && pwd)"
OZONE="${OZONE:-$REPO/../Ozone}"
IMAGE="${IMAGE:-$OZONE/mesosphere/out/qemu_virt_arm64_armv8a/debug/mesosphere-kips.bin}"
LOG="${LOG:-$SCRIPT_DIR/logs/mesosphere-virt.log}"
CPUS="${CPUS:-4}"
CPU="${CPU:-max}"
CNTFRQ="${CNTFRQ:-31250000}"
DEBUG_FLAGS="${DEBUG_FLAGS:-guest_errors,unimp}"
SHOW_DISPLAY="${SHOW_DISPLAY:-0}"
EXTRA="${EXTRA:-}"
QMP_PORT="${QMP_PORT:-4444}"
CALLER_DIR=$PWD

while [[ $# -gt 0 ]]; do
    case "$1" in
        --image)        IMAGE="$2"; shift 2 ;;
        --log)          LOG="$2"; shift 2 ;;
        --cpus)         CPUS="$2"; shift 2 ;;
        --cpu)          CPU="$2"; shift 2 ;;
        --cntfrq)       CNTFRQ="$2"; shift 2 ;;
        --debug)        DEBUG_FLAGS="$2"; shift 2 ;;
        --show-display) SHOW_DISPLAY=1; shift ;;
        --extra)        EXTRA="$2"; shift 2 ;;
        --qmp-port)     QMP_PORT="$2"; shift 2 ;;
        *) echo "Unknown argument: $1" >&2; exit 2 ;;
    esac
done

[[ $IMAGE == /* ]] || IMAGE="$CALLER_DIR/$IMAGE"
[[ $LOG == /* ]] || LOG="$CALLER_DIR/$LOG"
QEMU="$REPO/build/qemu-system-aarch64"
if [[ ! -x "$QEMU" ]]; then
    echo "ERROR: $QEMU not found or not executable" >&2
    exit 1
fi
if [[ ! -f "$IMAGE" ]]; then
    echo "ERROR: image not found: $IMAGE" >&2
    exit 1
fi

LOG_DIR="$(dirname "$LOG")"
mkdir -p "$LOG_DIR"

QEMU_ARGS=(
    -name "mesosphere-$$"
    -machine "virt,virtualization=on,gic-version=2,num-spis=672,t239-memmap=on"
    -cpu "$CPU,cntfrq=$CNTFRQ"
    -smp "$CPUS"
    -m 4G
    -kernel "$IMAGE"
    -semihosting-config "enable=on,target=native,userspace=on"
    -nic none
    -L "$REPO/pc-bios"
    -qmp "tcp:127.0.0.1:$QMP_PORT,server,wait=off"
)

if [[ -n "$DEBUG_FLAGS" ]]; then
    QEMU_ARGS+=(-d "$DEBUG_FLAGS")
    if [[ "$DEBUG_FLAGS" =~ (^|,)(int|in_asm|exec|cpu)(,|$) ]]; then
        QEMU_ARGS+=(-D "$LOG_DIR/qemu-debug.log")
    fi
fi

if [[ "$SHOW_DISPLAY" == "1" ]]; then
    export T239_GPU_GL=1
    QEMU_ARGS+=(-display sdl3 -serial mon:stdio)
else
    QEMU_ARGS+=(-nographic)
fi

if [[ ! -f "$SCRIPT_DIR/ounce-hostfs.cfg" ]]; then
    echo "WARNING: Missing $SCRIPT_DIR/ounce-hostfs.cfg (copy ounce-hostfs.cfg.example and fill in local paths)." >&2
fi

cd "$SCRIPT_DIR"
# shellcheck disable=SC2086
exec "$QEMU" "${QEMU_ARGS[@]}" $EXTRA 2>&1 | tee "$LOG"
