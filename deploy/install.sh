#!/bin/sh
# Install plantsense as a systemd service that starts at boot.
# Usage, from your normal account (not a root shell):  sudo deploy/install.sh
set -eu

UNIT=/etc/systemd/system/plantsense.service

if [ "$(id -u)" -ne 0 ]; then
    echo "install.sh: run with sudo" >&2
    exit 1
fi
if [ -z "${SUDO_USER:-}" ] || [ "$SUDO_USER" = root ]; then
    echo "install.sh: run via sudo from the account that should own the service" >&2
    exit 1
fi

WORKDIR=$(cd "$(dirname "$0")/.." && pwd -P)
case "$WORKDIR" in
    *[!A-Za-z0-9_./-]*)
        echo "install.sh: repo path '$WORKDIR' has characters a unit file can't hold safely" >&2
        exit 1 ;;
esac
if [ ! -x "$WORKDIR/build/plantsense" ]; then
    echo "install.sh: $WORKDIR/build/plantsense not found; run 'make' first (as $SUDO_USER)" >&2
    exit 1
fi

sed -e "s|@USER@|$SUDO_USER|g" -e "s|@WORKDIR@|$WORKDIR|g" \
    "$WORKDIR/deploy/plantsense.service.in" > "$UNIT"
chmod 644 "$UNIT"
systemctl daemon-reload
systemctl enable --now plantsense.service
echo "Installed $UNIT (User=$SUDO_USER, WorkingDirectory=$WORKDIR)."
echo "Status:  systemctl status plantsense      Logs:  journalctl -u plantsense -f"
