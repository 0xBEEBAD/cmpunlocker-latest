#!/bin/bash
# install_90hx.sh — one-shot CMP 90HX Linux unlock.
#
# 1. Patch and install closed NVIDIA 610.43.02 (GR + GSP off).
# 2. Install the NVPermissive hardware helper and a boot service.
# 3. Prompt for reboot. After that, every boot runs the hardware pass.
#
# Usage:
#   sudo ./install_90hx.sh
#   sudo ./install_90hx.sh --force-sbr --yes
#   sudo ./install_90hx.sh /path/to/NVIDIA-Linux-x86_64-610.43.02.run
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="/opt/cmp90hx-gr-unlock"
SERVICE_DST="/etc/systemd/system/cmp90hx-nvperm.service"
FORCE_SBR=0
ASSUME_YES=0
SKIP_DRIVER=0
INPUT=""

die() { echo "error: $*" >&2; exit 1; }
info() { echo "[info] $*"; }
ok() { echo "[ok]   $*"; }

usage() {
    cat <<EOF
usage: $0 [options] [NVIDIA-Linux-x86_64-610.43.02.run]

With no .run path, fetch the stock 610.43.02 installer from NVIDIA into
tools/gr_unlock/vendor/ (checksum-pinned, not stored in git).

  --force-sbr       allow SBR if storage/network shares the GPU bus
  --yes             do not wait for a keypress after printing the reboot hint
  --skip-driver     only install the boot helper (driver already patched)
EOF
}

for arg in "$@"; do
    case "$arg" in
        -h|--help)
            usage
            exit 0
            ;;
        --force-sbr) FORCE_SBR=1 ;;
        --yes|-y) ASSUME_YES=1 ;;
        --skip-driver) SKIP_DRIVER=1 ;;
        -*) die "unknown option: $arg" ;;
        *)
            [ -z "$INPUT" ] || die "multiple input files given"
            INPUT="$arg"
            ;;
    esac
done

[ "$(uname -s)" = Linux ] || die "this installer is Linux-only"
[ "$(id -u)" -eq 0 ] || die "run as root"
if [ "$SKIP_DRIVER" -eq 0 ]; then
    if [ -z "$INPUT" ]; then
        info "no .run given; fetching stock 610.43.02 into vendor/"
        "$SCRIPT_DIR/vendor/fetch-driver.sh"
        INPUT="$SCRIPT_DIR/vendor/NVIDIA-Linux-x86_64-610.43.02.run"
    fi
    [ -f "$INPUT" ] || die "input file not found: $INPUT"
fi

command -v python3 >/dev/null || die "python3 is required"
command -v make >/dev/null || die "make is required"
command -v gcc >/dev/null || die "gcc is required"
command -v systemctl >/dev/null || die "systemd is required"
[ -d "/lib/modules/$(uname -r)/build" ] || \
    die "kernel headers for $(uname -r) are not installed"

other_display() {
    local dev vendor device class
    for dev in /sys/bus/pci/devices/*; do
        [ -f "$dev/class" ] || continue
        class=$(cat "$dev/class")
        vendor=$(cat "$dev/vendor")
        device=$(cat "$dev/device")
        case "$class" in
            0x030000|0x030200)
                if [ "$vendor$device" != "0x10de0x220d" ]; then
                    return 0
                fi
                ;;
        esac
    done
    return 1
}

if ! other_display; then
    echo "[warn] no second display adapter (iGPU/dGPU) besides 10de:220d" >&2
    echo "       unbinding the 90HX at boot can blank the console" >&2
    if [ "$ASSUME_YES" -eq 0 ] && [ -t 0 ]; then
        printf "continue anyway? [y/N] "
        read -r reply
        case "$reply" in
            y|Y|yes|YES) ;;
            *) exit 1 ;;
        esac
    fi
fi

if [ "$SKIP_DRIVER" -eq 0 ]; then
    info "patching closed 610.43.02 (GR unlock, GSP off, NVPermissive core)"
    "$SCRIPT_DIR/install_gr_unlock.sh" --with-nvperm "$INPUT"

    INSTALLER=""
    RUN_FILE="$SCRIPT_DIR/NVIDIA-Linux-x86_64-610.43.02-gr-unlock.run"
    RUN_DIR="$SCRIPT_DIR/NVIDIA-Linux-x86_64-610.43.02-gr-unlock"
    if [ -f "$RUN_FILE" ]; then
        INSTALLER="$RUN_FILE"
    elif [ -x "$RUN_DIR/nvidia-installer" ]; then
        INSTALLER="$RUN_DIR/nvidia-installer"
    else
        die "patched driver tree was not produced"
    fi

    info "installing patched NVIDIA driver"
    set +e
    if [ -f "$INSTALLER" ] && [ ! -x "$RUN_DIR/nvidia-installer" ]; then
        sh "$INSTALLER" --accept-license --silent --no-questions --ui=none \
            --no-x-check --no-nouveau-check --no-cc-version-check
    else
        (cd "$RUN_DIR" && ./nvidia-installer --accept-license --silent \
            --no-questions --ui=none --no-x-check --no-nouveau-check \
            --no-cc-version-check)
    fi
    DRIVER_STATUS=$?
    set -e
    if [ "$DRIVER_STATUS" -ne 0 ]; then
        echo "[warn] nvidia-installer exited $DRIVER_STATUS" >&2
        echo "       files may still be staged; reboot after this script finishes" >&2
    else
        ok "patched driver installed"
    fi
else
    info "skipping driver install"
    if [ ! -f "$SCRIPT_DIR/nvperm/vendor/nvpermissive-core.o" ]; then
        "$SCRIPT_DIR/nvperm/fetch-core.sh"
    fi
fi

info "building NVPermissive helper for $(uname -r)"
(cd "$SCRIPT_DIR/nvperm" && python3 verify_core.py vendor/nvpermissive-core.o)
(cd "$SCRIPT_DIR/nvperm" && make nvperm_run kmod)
[ -x "$SCRIPT_DIR/nvperm/nvperm_run" ] || die "nvperm_run did not build"
[ -f "$SCRIPT_DIR/nvperm/kmod/nvperm_host.ko" ] || die "nvperm_host.ko did not build"

info "installing helper to $PREFIX"
rm -rf "$PREFIX"
mkdir -p "$PREFIX"
install -m 0755 "$SCRIPT_DIR/run_90hx_nvperm.sh" "$PREFIX/run_90hx_nvperm.sh"
cp -a "$SCRIPT_DIR/nvperm" "$PREFIX/nvperm"
cat > "$PREFIX/nvperm.conf" <<EOF
# generated by install_90hx.sh
FORCE_SBR=$FORCE_SBR
EOF
chmod 0644 "$PREFIX/nvperm.conf"

install -m 0644 "$SCRIPT_DIR/systemd/cmp90hx-nvperm.service" "$SERVICE_DST"
rm -rf /etc/systemd/system/cmp90hx-nvperm.service.d

systemctl daemon-reload
systemctl enable cmp90hx-nvperm.service
ok "enabled cmp90hx-nvperm.service (hardware pass on every boot)"

cat <<EOF

Installed:
  patched NVIDIA 610.43.02 (GR + GSP off)   persist across reboot
  $PREFIX                                   NVPermissive helper
  cmp90hx-nvperm.service                    runs 'full' after udev/nvidia

The driver is already on disk. The SM/GR hardware override is volatile;
the service re-applies it each boot. Do not power off after that pass
if you need the override for the session — a reboot is the next pass.

Reboot now so the patched driver loads, then the service will unlock.
  sudo reboot

Remove later with:
  sudo $SCRIPT_DIR/remove_90hx.sh
  sudo $SCRIPT_DIR/remove_90hx.sh --purge-driver
EOF

if [ "$ASSUME_YES" -eq 0 ] && [ -t 0 ]; then
    printf "reboot now? [y/N] "
    read -r reply
    case "$reply" in
        y|Y|yes|YES)
            info "rebooting"
            reboot
            ;;
        *)
            info "reboot skipped; run: sudo reboot"
            ;;
    esac
fi
