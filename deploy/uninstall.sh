#!/bin/sh
# Stop, disable and remove the plantsense service. Leaves logs/ and state/ alone.
# Usage:  sudo deploy/uninstall.sh
set -eu

UNIT=/etc/systemd/system/plantsense.service

if [ "$(id -u)" -ne 0 ]; then
    echo "uninstall.sh: run with sudo" >&2
    exit 1
fi
systemctl disable --now plantsense.service 2>/dev/null || true
rm -f "$UNIT"
rm -rf /etc/systemd/system/plantsense.service.d  # fault-injection drop-in, if any
systemctl daemon-reload
systemctl reset-failed plantsense.service 2>/dev/null || true
echo "Removed plantsense.service."
