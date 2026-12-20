#!/bin/bash
# Does switching the role really move the Thunderbolt port's data lines?
# Plug a USB 3 HUB (no drives in it) into the Thunderbolt port, then:
#   sudo ./test-mux.sh
# The hub has a USB 2 half (3-7) and a SuperSpeed half (2-1). Each half must
# vanish from the host when its lines are handed to the device controller.

cd "$(dirname "$(readlink -f "$0")")" || exit 1
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
exec > >(tee -a test-mux.log) 2>&1
echo; echo "######## $(date) uptime $(cut -d' ' -f1 /proc/uptime)"

ROLE=/sys/class/usb_role/adl-tcss-role-switch/role
REV=/sys/module/adl_usb_role_switch/parameters/reversed
STATUS=/sys/kernel/debug/adl_usb_role_switch/status

show() {
	local u2=no u3=no
	[ -e /sys/bus/usb/devices/3-7 ] && u2=yes
	[ -e /sys/bus/usb/devices/2-1 ] && u3=yes
	echo "$1: usb2(3-7)=$u2 usb3(2-1)=$u3 | $(sed -n 1p $STATUS)"
	eval "$2_u2=$u2 $2_u3=$u3"
}

# Always test the current build
[ -d /sys/module/adl_usb_role_switch ] && rmmod adl_usb_role_switch
insmod ./adl_usb_role_switch.ko || exit 1
[ -e $ROLE ] || { echo "no TCSS switch, see dmesg"; exit 1; }

show "plugged" a
if [ $a_u2 = no ] && [ $a_u3 = no ]; then
	echo "No hub seen. Unplug it, plug it in again and rerun."
	echo "If it still is not seen, this is not the Thunderbolt port. USB now:"
	lsusb -t
	exit 1
fi

# Keep the plug orientation that the firmware used (bit 11 of the status)
sts=$(sed -n 's/.*: \(0x[0-9a-f]*\) .*/\1/p;q' $STATUS)
[ $((sts & 0x800)) != 0 ] && echo Y > $REV || echo N > $REV

echo device > $ROLE || { echo "switch failed, see dmesg"; exit 1; }
sleep 3
show "device " b
echo host > $ROLE
sleep 5
show "host   " c

echo "USB 2 lines:      $a_u2 -> $b_u2 -> $c_u2"
echo "SuperSpeed lines: $a_u3 -> $b_u3 -> $c_u3"
dmesg | grep -E 'adl_usb_role|usb (3-7|2-1)' | tail -12
echo "(yes -> no -> yes means that the lines are switched)"
