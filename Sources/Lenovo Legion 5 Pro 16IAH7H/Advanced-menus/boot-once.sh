#!/bin/bash
# Copy unlock.efi to the EFI partition and start it on the next boot only.
# BootOrder is not changed. Run with sudo. "remove" undoes everything.
set -euo pipefail
LABEL="Legion Setup unlock"
ESP=/boot/efi
DIR=$ESP/EFI/legion-unlock
HERE=$(dirname "$(readlink -f "$0")")

[ "$(id -u)" = 0 ] || { echo "Run with sudo."; exit 1; }
mountpoint -q "$ESP" || { echo "$ESP is not mounted."; exit 1; }
entry() { efibootmgr | sed -n "s/^Boot\([0-9A-Fa-f]\{4\}\)[* ] $LABEL.*/\1/p" | head -n1; }

if [ "${1:-}" = remove ]; then
    n=$(entry)
    if [ -n "$n" ]; then efibootmgr -q -b "$n" -B; fi
    rm -f "$DIR/unlock.efi"
    if [ -d "$DIR" ]; then rmdir "$DIR"; fi
    echo "Removed."
    exit 0
fi

[ "$(cat /sys/class/dmi/id/product_name)" = 82RF ] || { echo "Not a Legion 5 Pro 16IAH7H (82RF)."; exit 1; }
if mokutil --sb-state 2>/dev/null | grep -q 'SecureBoot enabled'; then
    echo "Secure Boot is on; the unsigned unlock.efi would be refused."; exit 1
fi

install -D -m 644 "$HERE/unlock.efi" "$DIR/unlock.efi"
n=$(entry)
if [ -z "$n" ]; then
    src=$(findmnt -no SOURCE "$ESP")
    disk=/dev/$(lsblk -no PKNAME "$src")
    part=$(cat "/sys/class/block/$(basename "$src")/partition")
    efibootmgr -q -C -d "$disk" -p "$part" -L "$LABEL" -l '\EFI\legion-unlock\unlock.efi'
    n=$(entry)
fi
[ -n "$n" ] || { echo "Could not create the boot entry."; exit 1; }
efibootmgr -q -n "$n"
efibootmgr | grep -E '^Boot(Next|Order)|unlock'
echo "Ready. Reboot, then press Y at the prompt."
