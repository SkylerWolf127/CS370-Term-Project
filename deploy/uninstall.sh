#!/bin/sh
# Stop and remove the plantsense user unit. Leaves logs/, state/ and
# lingering alone (turn lingering off with: sudo loginctl disable-linger $USER).
# Run as your normal user:   deploy/uninstall.sh
set -eu

UNIT_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
systemctl --user disable --now plantsense.service 2>/dev/null || true
rm -f "$UNIT_DIR/plantsense.service"
rm -rf "$UNIT_DIR/plantsense.service.d"  # fault-injection drop-in, if any
systemctl --user daemon-reload
systemctl --user reset-failed plantsense.service 2>/dev/null || true
echo "Removed the plantsense user unit. ./build/plantsense now monitors in its own window."
