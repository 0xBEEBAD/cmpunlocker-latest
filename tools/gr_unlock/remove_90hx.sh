#!/bin/bash
# remove_90hx.sh — undo install_90hx.sh.
#
# Default: stop the boot service and delete the NVPermissive helper.
# The patched NVIDIA driver stays until you pass --purge-driver.
#
# Usage:
#   sudo ./remove_90hx.sh
#   sudo ./remove_90hx.sh --purge-driver
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PREFIX="/opt/cmp90hx-gr-unlock"
SERVICE_DST="/etc/systemd/system/cmp90hx-nvperm.service"
PURGE_DRIVER=0

die() { echo "error: $*" >&2; exit 1; }
info() { echo "[info] $*"; }
ok() { echo "[ok]   $*"; }

for arg in "$@"; do
    case "$arg" in
        --purge-driver) PURGE_DRIVER=1 ;;
        -h|--help)
            echo "usage: $0 [--purge-driver]"
            exit 0
            ;;
        *) die "unknown argument: $arg" ;;
    esac
done

[ "$(id -u)" -eq 0 ] || die "run as root"

if command -v systemctl >/dev/null; then
    if systemctl list-unit-files cmp90hx-nvperm.service >/dev/null 2>&1; then
        info "disabling cmp90hx-nvperm.service"
        systemctl disable --now cmp90hx-nvperm.service 2>/dev/null || true
    fi
    rm -f "$SERVICE_DST"
    rm -rf /etc/systemd/system/cmp90hx-nvperm.service.d
    systemctl daemon-reload 2>/dev/null || true
    ok "boot service removed"
fi

if lsmod | grep -q '^nvperm_host'; then
    info "unloading nvperm_host"
    rmmod nvperm_host || echo "[warn] rmmod nvperm_host failed" >&2
fi

if [ -d "$PREFIX" ]; then
    info "removing $PREFIX"
    rm -rf "$PREFIX"
    ok "helper files removed"
fi

if [ "$PURGE_DRIVER" -eq 1 ]; then
    if command -v nvidia-uninstall >/dev/null; then
        info "running nvidia-uninstall"
        nvidia-uninstall --silent || \
            echo "[warn] nvidia-uninstall exited $?" >&2
        ok "NVIDIA driver uninstall requested; reboot"
    else
        echo "[warn] nvidia-uninstall not found; remove the driver yourself" >&2
    fi
else
    info "patched NVIDIA driver left in place (GR patches + GSP off still active)"
    info "pass --purge-driver to run nvidia-uninstall"
fi

cat <<EOF

Removed the boot-time hardware unlock. A cold boot will no longer run
NVPermissive. Reboot if you just purged the NVIDIA driver.

  sudo reboot
EOF
