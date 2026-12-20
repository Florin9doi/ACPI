#!/bin/bash
# Can 00:14.1 be used without 00:0d.1? Connect the Thunderbolt port to a USB-A
# port (of this laptop or of another computer), stop all gadgets, then:
#   sudo ./test-pch-only.sh
# 0d.1 is detached from its driver while the variants are tried. The last test is
# the sequence which is known to work; if that fails, the others mean nothing.
# Takes about 1 minute. Results are appended to pch-only.log.

cd "$(dirname "$(readlink -f "$0")")" || exit 1
die() { echo "$*"; exit 1; }
[ "$(id -u)" = 0 ] || die "run with sudo"
[ $(($(cat /proc/sys/kernel/tainted) & 128)) = 0 ] ||
	die "The kernel has crashed since boot (oops). Reboot first."
for f in /sys/class/udc/*/function; do
	[ -e "$f" ] && [ -n "$(cat "$f")" ] && die "a gadget is running, stop it first"
done
for f in ../adl_usb_role_switch.ko adl_usb_role_switch.ko; do
	[ -e $f ] || die "$f is missing, run make here and in the parent folder"
done
exec > >(tee -a pch-only.log) 2>&1
echo; echo "######## $(date) uptime $(cut -d' ' -f1 /proc/uptime)"

CPU=0000:00:0d.1
PCH=0000:00:14.1
DRV=/sys/bus/pci/drivers/dwc3-pci
ROLE=/sys/class/usb_role/adl-tcss-role-switch/role
STATUS=/sys/kernel/debug/adl_usb_role_switch/status
PM=/sys/bus/pci/devices/0000:00:0d.0/power/control
G=/sys/kernel/config/usb_gadget/xdci-test
SUMMARY=

unload() { [ ! -d /sys/module/adl_usb_role_switch ] || rmmod adl_usb_role_switch; }
gadget_off() { [ -z "$(cat $G/UDC)" ] || printf '\n' > $G/UDC; }
detach() { [ ! -e $DRV/$1 ] || echo $1 > $DRV/unbind; }

restart() {	# $1: PCI device; sets UDC
	local i
	detach $1
	sleep 0.2
	echo $1 > $DRV/bind
	for i in $(seq 20); do
		UDC=$(ls /sys/bus/pci/devices/$1/dwc3.*/udc 2>/dev/null | head -1)
		# Starting a gadget on a dwc3 without endpoints crashes the kernel
		if [ -n "$UDC" ] && [ -d /sys/kernel/debug/usb/$UDC/ep0out ] &&
		   [ -d /sys/kernel/debug/usb/$UDC/ep2in ]; then
			sleep 0.2
			return
		fi
		sleep 0.1
	done
	die "$1 did not start correctly, reboot"
}

pulse() {	# $1: PCI device; run a SuperSpeed gadget on it for 1 second
	restart $1
	echo super-speed > $G/max_speed
	echo $UDC > $G/UDC
	sleep 1
	gadget_off
}

begin() {	# $1: name, $2: module
	echo "--- $1"
	NAME=$1
	gadget_off
	unload
	sleep 2
	insmod $2 || exit 1
	echo device > $ROLE || die "cannot set device mode, see dmesg"
}

check() {	# restart 14.1 and wait up to 6 s for a host
	local state=failed i
	restart $PCH
	echo full-speed > $G/max_speed
	if echo $UDC > $G/UDC; then
		for i in $(seq 12); do
			state=$(cat /sys/class/udc/$UDC/state)
			[ "$state" = configured ] && break
			sleep 0.5
		done
	fi
	echo "$state, link $(cat /sys/kernel/debug/usb/$UDC/link_state)"
	grep -E '^(GSTS|DCTL|DSTS|GUSB2PHYCFG\(0\)|GUSB3PIPECTL\(0\)) ' \
		/sys/kernel/debug/usb/$UDC/regdump | tr '\n' ' '; echo
	cat $STATUS
	SUMMARY+="$(printf '%-34s %s' "$NAME" "$state")"$'\n'
	gadget_off
}

finish() {
	gadget_off
	rm -f $G/configs/c.1/acm.0
	rmdir $G/configs/c.1 $G/functions/acm.0 $G
	unload
	[ ! -e /sys/bus/pci/devices/$CPU ] || [ -e $DRV/$CPU ] || echo $CPU > $DRV/bind
	echo auto > $PM
}

modprobe libcomposite || exit 1
mkdir -p $G/configs/c.1 $G/functions/acm.0 || exit 1
trap finish EXIT
trap 'exit 1' INT TERM
[ -e $G/configs/c.1/acm.0 ] || ln -s $G/functions/acm.0 $G/configs/c.1/ || exit 1
echo 0x1d6b > $G/idVendor
echo 0x0104 > $G/idProduct
rm -f /run/xdci.started
SINCE=$(date '+%F %T')
echo on > $PM
detach $CPU

begin "PCH only" ../adl_usb_role_switch.ko
check

begin "PCH only, 3 s wait" ../adl_usb_role_switch.ko
sleep 3
check

begin "PCH only, SuperSpeed on 14.1 first" ../adl_usb_role_switch.ko
pulse $PCH
check

if [ -e /sys/bus/pci/devices/$CPU ]; then
	begin "with 0d.1 (known to work)" ./adl_usb_role_switch.ko
	pulse $CPU
	check
fi

echo "=== kernel log"
journalctl -k --no-pager -o short --since "$SINCE" |
	grep -E 'dwc3|adl_usb_role|usb [0-9]+-|cdc_acm' | tail -50
echo "=== results"
printf '%s' "$SUMMARY"
