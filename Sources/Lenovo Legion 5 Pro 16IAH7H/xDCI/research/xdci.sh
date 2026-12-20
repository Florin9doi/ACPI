#!/bin/bash
# Put the Thunderbolt port of the Lenovo 82RF in USB device mode, and keep it there.
#   sudo ./xdci.sh start     device mode; prints the UDC name for gadget programs
#   sudo ./xdci.sh stop      give the port back
#   sudo ./xdci.sh restart   prepare the controllers again, if a host is not seen
#   sudo ./xdci.sh status
# Gadget programs can be started and stopped at will between start and stop.

HERE=$(dirname "$(readlink -f "$0")")
USB3=0000:00:0d.1	# may be disabled in the firmware setup
USB2=0000:00:14.1	# the controller for gadgets
DRV=/sys/bus/pci/drivers/dwc3-pci
STATUS=/sys/kernel/debug/adl_usb_role_switch/status
ROLE=/sys/class/usb_role/adl-tcss-role-switch/role
PM=/sys/bus/pci/devices/0000:00:0d.0/power/control
G=/sys/kernel/config/usb_gadget/xdci-prepare
STARTED=/run/xdci.started

die() { echo "$*" >&2; exit 1; }
is_device() { grep -qs '^iom port 1:.*connected 1 ufp 1' $STATUS; }

# Set UDC to the name of a controller. Starting a gadget on a dwc3 without
# endpoints crashes the kernel, so check for them.
find_udc() {
	UDC=$(ls /sys/bus/pci/devices/$1/dwc3.*/udc 2>/dev/null | head -1)
	[ -n "$UDC" ] && [ -d /sys/kernel/debug/usb/$UDC/ep0out ] &&
		[ -d /sys/kernel/debug/usb/$UDC/ep2in ]
}

check_unused() {
	local f
	for f in /sys/class/udc/*/function; do
		[ -e "$f" ] && [ -n "$(cat "$f")" ] &&
			die "a gadget is running ($(cat "$f")), stop it first"
	done
}

restart() {	# $1: PCI device
	local i
	[ -e $DRV/$1 ] && echo $1 > $DRV/unbind
	sleep 0.2
	echo $1 > $DRV/bind
	for i in $(seq 20); do
		find_udc $1 && { sleep 0.2; return; }
		sleep 0.1
	done
	die "$1 did not start correctly, try again or reboot"
}

remove_gadget() {
	[ -d $G ] || return
	[ -n "$(cat $G/UDC)" ] && printf '\n' > $G/UDC
	rm -f $G/configs/c.1/acm.0
	rmdir $G/configs/c.1 $G/functions/acm.0 $G
}

# 14.1 only sees a host if a SuperSpeed gadget was started on 0d.1 before. The
# host does not see that gadget, as 0d.1 never connects. If 0d.1 is disabled in
# the firmware setup this step is impossible; only 14.1 is restarted,
# which does not work (see test-pch-only.sh).
prepare() {
	if [ ! -e /sys/bus/pci/devices/$USB3 ]; then
		echo "$USB3 is disabled, using only $USB2"
		restart $USB2
		return
	fi

	trap remove_gadget EXIT
	modprobe libcomposite || exit 1
	mkdir -p $G/configs/c.1 $G/functions/acm.0 || exit 1
	ln -s $G/functions/acm.0 $G/configs/c.1/ || exit 1
	echo 0x1d6b > $G/idVendor
	echo 0x0104 > $G/idProduct
	echo super-speed > $G/max_speed

	restart $USB3
	echo $UDC > $G/UDC || die "cannot use $USB3"
	sleep 1
	remove_gadget
	trap - EXIT
	restart $USB2
}

start() {
	if [ -e $STARTED ] && is_device && find_udc $USB2; then
		echo "already started, UDC: $UDC"
		return
	fi
	[ $(($(cat /proc/sys/kernel/tainted) & 128)) = 0 ] ||
		die "The kernel has crashed since boot (oops). Reboot first."
	check_unused
	[ -e /sys/bus/pci/devices/$USB2 ] || die "$USB2 is disabled in the firmware setup"
	# Loaded by hand without the switch of this port, for example with tcss=0
	if [ -d /sys/module/adl_usb_role_switch ] && [ ! -e $ROLE ]; then
		rmmod adl_usb_role_switch || exit 1
	fi
	if [ ! -d /sys/module/adl_usb_role_switch ]; then
		[ -e "$HERE/adl_usb_role_switch.ko" ] || die "run make first"
		insmod "$HERE/adl_usb_role_switch.ko" || exit 1
	fi
	echo on > $PM		# keep the port powered
	# Write the role only once: writing it later disconnects the port
	is_device || echo device > $ROLE || die "cannot set device mode, see dmesg"
	prepare
	touch $STARTED
	echo "started, UDC: $UDC"
}

stop() {
	check_unused
	rm -f $STARTED
	[ -e $ROLE ] && is_device && echo none > $ROLE
	[ -d /sys/module/adl_usb_role_switch ] && rmmod adl_usb_role_switch
	echo auto > $PM
	echo "stopped"
}

status() {
	[ -e $STARTED ] && is_device && echo "port: device mode" || echo "port: not started"
	find_udc $USB2 || return
	echo "UDC: $UDC"
	echo "host: $(cat /sys/class/udc/$UDC/state), $(cat /sys/class/udc/$UDC/current_speed)"
	echo "gadget: $(cat /sys/class/udc/$UDC/function)"
}

[ "$(id -u)" = 0 ] || die "run with sudo"
case $1 in
start|stop|status) $1 ;;
restart) check_unused; rm -f $STARTED; start ;;
*) sed -n '2,7s/^# //p' "$0"; exit 1 ;;
esac
