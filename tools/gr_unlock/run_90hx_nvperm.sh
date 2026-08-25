#!/bin/bash
# run_90hx_nvperm.sh — Linux host for the NVPermissive CMP 90HX sequence.
#
# Part 1 of the 90HX unlock (hardware): open GA102 PLM, write SM_SPD
# (SS0/SS1), GFX speed override, then GR reset + ACR/FECS bring-up.
# Part 2 remains tools/gr_unlock/install_gr_unlock.sh (closed 610.43.02
# CPU-RM GR patches with GSP off).
#
# This must run against an unbound 10de:220d. The helper unbinds only
# that function so a second NVIDIA GPU can keep driving the display.
#
# Usage:
#   sudo ./run_90hx_nvperm.sh inspect
#   sudo ./run_90hx_nvperm.sh full
#   sudo ./run_90hx_nvperm.sh full --force-sbr
#   sudo ./run_90hx_nvperm.sh full --boot
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
NVPERM_DIR="$SCRIPT_DIR/nvperm"
CONF="$SCRIPT_DIR/nvperm.conf"
MODE="inspect"
FORCE_SBR=0
BOOT=0

die() { echo "error: $*" >&2; exit 1; }
info() { echo "[info] $*"; }
ok() { echo "[ok]   $*"; }

if [ -f "$CONF" ]; then
    # shellcheck disable=SC1090
    . "$CONF"
fi

usage() {
    cat <<EOF
usage: $0 [inspect|full|compute|graphics|gr-reset|gr-acr] [--force-sbr] [--boot]

inspect     read-only (default). Still unbinds 10de:220d.
full        compute + graphics + gr-reset + gr-acr with dual SBR.
--force-sbr allow SBR when storage/network shares the GPU's PCI bus.
--boot      non-interactive; used by cmp90hx-nvperm.service.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help)
            usage
            exit 0
            ;;
        --force-sbr)
            FORCE_SBR=1
            ;;
        --boot)
            BOOT=1
            MODE="full"
            ;;
        inspect|full|compute|graphics|gr-reset|gr-acr)
            MODE="$1"
            ;;
        *)
            die "unknown argument: $1"
            ;;
    esac
    shift
done

[ "$(uname -s)" = Linux ] || die "this helper is Linux-only"
[ "$(id -u)" -eq 0 ] || die "run as root"

list_90hx() {
    local dev vendor device
    for dev in /sys/bus/pci/devices/*; do
        [ -f "$dev/vendor" ] || continue
        vendor=$(cat "$dev/vendor")
        device=$(cat "$dev/device")
        if [ "$vendor" = "0x10de" ] && [ "$device" = "0x220d" ]; then
            basename "$dev"
        fi
    done
}

have_prebuilt() {
    [ -x "$NVPERM_DIR/nvperm_run" ] && \
    [ -f "$NVPERM_DIR/vendor/nvpermissive-core.o" ] && \
    [ -f "$NVPERM_DIR/kmod/nvperm_host.ko" ]
}

build_tools() {
    command -v python3 >/dev/null || die "python3 is required"
    command -v make >/dev/null || die "make is required"
    command -v gcc >/dev/null || die "gcc is required"
    [ -d "/lib/modules/$(uname -r)/build" ] || \
        die "kernel headers for $(uname -r) are not installed"
    if [ ! -f "$NVPERM_DIR/vendor/nvpermissive-core.o" ]; then
        info "fetching pinned NVPermissive core"
        (cd "$NVPERM_DIR" && ./fetch-core.sh)
    fi
    (cd "$NVPERM_DIR" && python3 verify_core.py vendor/nvpermissive-core.o)
    (cd "$NVPERM_DIR" && make nvperm_run)
    (cd "$NVPERM_DIR" && make kmod)
}

mapfile -t GPUS < <(list_90hx)
[ "${#GPUS[@]}" -eq 1 ] || \
    die "found ${#GPUS[@]} CMP 90HX (10de:220d) functions; expected exactly one"

BDF="${GPUS[0]}"
SYS="/sys/bus/pci/devices/$BDF"
PREV_DRIVER=""
if [ -e "$SYS/driver" ]; then
    PREV_DRIVER=$(basename "$(readlink -f "$SYS/driver")")
fi

info "CMP 90HX $BDF  driver=${PREV_DRIVER:-unbound}  mode=$MODE boot=$BOOT"
if [ "$MODE" != inspect ]; then
    info "mode=$MODE performs PCIe secondary-bus resets"
    info "keep a second display adapter; do not power off after success"
fi

if [ "$BOOT" -eq 1 ] && have_prebuilt; then
    info "using installed nvperm binaries"
    if ! modinfo "$NVPERM_DIR/kmod/nvperm_host.ko" 2>/dev/null | \
            grep -q "vermagic:.*$(uname -r)"; then
        info "nvperm_host.ko vermagic does not match $(uname -r); rebuilding"
        build_tools
    fi
else
    build_tools
fi

if [ -e /dev/nvperm ]; then
    info "unloading previous nvperm_host"
    rmmod nvperm_host 2>/dev/null || true
fi

if [ -n "$PREV_DRIVER" ]; then
    info "unbinding $BDF from $PREV_DRIVER"
    echo "$BDF" > "$SYS/driver/unbind"
fi

info "loading nvperm_host.ko"
if [ "$FORCE_SBR" -eq 1 ]; then
    insmod "$NVPERM_DIR/kmod/nvperm_host.ko" allow_unsafe_sbr=1
else
    insmod "$NVPERM_DIR/kmod/nvperm_host.ko"
fi
for _ in 1 2 3 4 5 6 7 8 9 10; do
    [ -e /dev/nvperm ] && break
    sleep 0.2
done
[ -e /dev/nvperm ] || die "/dev/nvperm did not appear; check dmesg"

set +e
(cd "$NVPERM_DIR" && ./nvperm_run --core vendor/nvpermissive-core.o "$MODE")
RUN_STATUS=$?
set -e

info "unloading nvperm_host"
rmmod nvperm_host 2>/dev/null || true

TARGET_DRIVER="$PREV_DRIVER"
if [ -z "$TARGET_DRIVER" ] && [ -d /sys/bus/pci/drivers/nvidia ]; then
    TARGET_DRIVER="nvidia"
fi
if [ -n "$TARGET_DRIVER" ] && [ -d "/sys/bus/pci/drivers/$TARGET_DRIVER" ]; then
    if [ ! -e "$SYS/driver" ]; then
        info "binding $BDF to $TARGET_DRIVER"
        echo "$BDF" > "/sys/bus/pci/drivers/$TARGET_DRIVER/bind" || \
            echo "[warn] bind to $TARGET_DRIVER failed" >&2
    fi
fi

if [ "$RUN_STATUS" -ne 0 ]; then
    echo "[error] nvperm_run exited $RUN_STATUS" >&2
    echo "        if an SBR hung the bus, power the machine fully off" >&2
    exit "$RUN_STATUS"
fi

if [ "$MODE" = inspect ]; then
    ok "inspect finished"
else
    ok "$MODE finished; do not power off if you need the override to stick"
    if [ "$BOOT" -eq 0 ]; then
        info "next: confirm nvidia-smi, then a short CUDA/graphics comparison"
    fi
fi
