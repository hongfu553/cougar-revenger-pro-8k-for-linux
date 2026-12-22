#!/bin/bash
# Install / uninstall the hid-cougar-revenger DKMS module.
#   sudo ./install.sh            install (or reinstall)
#   sudo ./install.sh uninstall  remove
set -euo pipefail

NAME=hid-cougar-revenger
VERSION=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' "$(dirname "$0")/dkms.conf")
SRC_DIR=/usr/src/${NAME}-${VERSION}
HERE=$(cd "$(dirname "$0")" && pwd)
UDEV_RULE=71-cougar-revenger-upower.rules
UDEV_DIR=/etc/udev/rules.d

[ "$(id -u)" -eq 0 ] || { echo "Run as root: sudo $0 $*"; exit 1; }

remove_old() {
    # Unload before "dkms remove": once the .ko is deleted, modprobe -r
    # can no longer find the module and the old code stays loaded.
    if [ -d "/sys/module/${NAME//-/_}" ]; then
        modprobe -r "$NAME" 2>/dev/null || rmmod "$NAME" || true
    fi
    for v in $(dkms status -m "$NAME" 2>/dev/null | sed -n 's/^[^/]*\/\([^,:]*\).*/\1/p' | sort -u); do
        dkms remove -m "$NAME" -v "$v" --all || true
        rm -rf "/usr/src/${NAME}-${v}"
    done
    rm -f "$UDEV_DIR/$UDEV_RULE"
}

if [ "${1:-}" = "uninstall" ]; then
    remove_old
    udevadm control --reload
    echo "Uninstalled $NAME."
    exit 0
fi

for cmd in dkms make; do
    command -v "$cmd" >/dev/null || { echo "Missing '$cmd': sudo apt install dkms build-essential"; exit 1; }
done
[ -d "/lib/modules/$(uname -r)/build" ] || {
    echo "Missing kernel headers: sudo apt install linux-headers-$(uname -r)"; exit 1; }

remove_old

mkdir -p "$SRC_DIR"
install -m 0644 "$HERE/hid-cougar-revenger.c" "$HERE/Makefile" "$HERE/dkms.conf" "$SRC_DIR/"

dkms add     -m "$NAME" -v "$VERSION"
dkms build   -m "$NAME" -v "$VERSION"
dkms install -m "$NAME" -v "$VERSION"

# Make upower report the battery as a mouse, not a keyboard.
install -m 0644 "$HERE/$UDEV_RULE" "$UDEV_DIR/"
udevadm control --reload

# Secure Boot: Ubuntu's DKMS signs modules with the MOK in /var/lib/shim-signed/mok.
if command -v mokutil >/dev/null && mokutil --sb-state 2>/dev/null | grep -q enabled; then
    MOK=/var/lib/shim-signed/mok/MOK.der
    # Capture first: with pipefail, "grep -q" exiting early would SIGPIPE mokutil
    # and make an enrolled key look missing.
    MOK_STATE=$(mokutil --test-key "$MOK" 2>&1 || true)
    if [ -f "$MOK" ] && ! grep -q 'already enrolled' <<<"$MOK_STATE"; then
        echo
        echo "Secure Boot is enabled and the DKMS signing key is NOT enrolled yet."
        echo "Run:  sudo mokutil --import $MOK"
        echo "then reboot and choose 'Enroll MOK' in the blue screen. Loading will fail until then."
        exit 0
    fi
fi

# Loading the module makes the HID core rebind the dongle from hid-generic.
modprobe "$NAME"
udevadm trigger --action=change --subsystem-match=input
udevadm settle
# upower ignores a battery it saw while it had no data; restart it to re-read.
systemctl try-restart upower 2>/dev/null || true
sleep 2
echo
echo "Installed $NAME $VERSION. Battery device(s):"
ls -d /sys/class/power_supply/cougar_revenger_8k-* 2>/dev/null || echo "  (none yet — is the dongle plugged in?)"
echo "Check with: upower -d | grep -A15 -i cougar"
