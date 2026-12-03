#!/bin/sh
# Install the plantsense background monitor as a per-user systemd unit.
# Run as your NORMAL user (not with sudo):   deploy/install.sh
# It asks for sudo once, only to turn on lingering (so the monitor can come
# back at boot after a power cut with nobody logged in) and to remove the
# old system-wide unit if an earlier version installed one.
#
# This does not start monitoring. Run ./build/plantsense to start it.
set -eu

if [ "$(id -u)" -eq 0 ]; then
    echo "install.sh: run as your normal user, not root (it asks for sudo when needed)" >&2
    exit 1
fi

WORKDIR=$(cd "$(dirname "$0")/.." && pwd -P)
case "$WORKDIR" in
    *[!A-Za-z0-9_./-]*)
        echo "install.sh: repo path '$WORKDIR' has characters a unit file can't hold safely" >&2
        exit 1 ;;
esac
if [ ! -x "$WORKDIR/build/plantsense" ]; then
    echo "install.sh: $WORKDIR/build/plantsense not found; run 'make' first" >&2
    exit 1
fi

# An earlier version installed a system unit; two monitors would fight over the lock.
OLD=/etc/systemd/system/plantsense.service
if [ -e "$OLD" ]; then
    echo "Removing the old system-wide unit $OLD (needs sudo)..."
    sudo systemctl disable --now plantsense.service || true
    sudo rm -f "$OLD"
    sudo rm -rf /etc/systemd/system/plantsense.service.d
    sudo systemctl daemon-reload
fi

if [ "$(loginctl show-user "$(id -un)" -p Linger --value 2>/dev/null)" != yes ]; then
    echo "Enabling lingering for $(id -un) so the monitor can resume at boot (needs sudo)..."
    sudo loginctl enable-linger "$(id -un)"
fi

UNIT_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
mkdir -p "$UNIT_DIR"
sed -e "s|@WORKDIR@|$WORKDIR|g" "$WORKDIR/deploy/plantsense.service.in" \
    > "$UNIT_DIR/plantsense.service"
systemctl --user daemon-reload
echo "Installed $UNIT_DIR/plantsense.service (WorkingDirectory=$WORKDIR)."
echo "Start monitoring by running:  $WORKDIR/build/plantsense"
