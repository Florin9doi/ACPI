#!/bin/bash
# Test device mode on the Thunderbolt port. Connect it to a USB-A port of
# another computer, then:
#   sudo ./test-device-mode.sh
# Forces device mode, then restarts each device controller (dwc3) so that it
# initialises while it owns the port, and tries it at high and super speed.
# With --firmware it first watches what the firmware does on plug-in.
# Results are appended to test.log next to this script.

cd "$(dirname "$(readlink -f "$0")")" || exit 1
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
if [ $(($(cat /proc/sys/kernel/tainted) & 128)) != 0 ]; then
	echo "The kernel has crashed since boot (oops). Reboot first."
	exit 1
fi
exec > >(tee -a test.log) 2>&1
echo; echo "######## $(date) uptime $(cut -d' ' -f1 /proc/uptime)"

ROLE=/sys/class/usb_role/adl-tcss-role-switch/role
REV=/sys/module/adl_usb_role_switch/parameters/reversed
STATUS=/sys/kernel/debug/adl_usb_role_switch/status
G=/sys/kernel/config/usb_gadget/g1

iom() { sed -n 1p $STATUS; }
unbind() { [ -n "$(cat $G/UDC)" ] && printf '\n' > $G/UDC; }
OLDPM=$(cat /sys/bus/pci/devices/0000:00:0d.0/power/control)
stop_poll() { [ -d /sys/module/xdci_irq_poll ] && rmmod xdci_irq_poll; }
finish() {
	stop_poll
	unbind
	[ -n "$FORCED" ] && [ -e $ROLE ] && echo none > $ROLE
	echo "$OLDPM" > /sys/bus/pci/devices/0000:00:0d.0/power/control
}
polled() { cat /sys/module/xdci_irq_poll/parameters/delivered; }
find_udc() { ls /sys/bus/pci/devices/$1/dwc3.*/udc 2>/dev/null | head -1; }

# Wait up to 5 s for the host to configure the gadget, then show the state
check() {
	local state i
	for i in $(seq 10); do
		state=$(cat /sys/class/udc/$1/state)
		[ "$state" = configured ] && break
		sleep 0.5
	done
	echo "state: $state, speed: $(cat /sys/class/udc/$1/current_speed)"
	echo "iom:   $(iom)"
	grep '^xdci' $STATUS
	grep -E '^ *1[67]:' /proc/interrupts | awk '{n=0; for(i=2;i<=17;i++) n+=$i; print "irq", $1, n, $NF}'
	echo "link:  $(cat /sys/kernel/debug/usb/$1/link_state 2>&1)"
	grep -E '^(GSTS|DCTL|DSTS) ' /sys/kernel/debug/usb/$1/regdump | tr '\n' ' '
	echo
	if [ "$state" = configured ]; then
		echo "WORKS: $1 ($2). Press Enter to stop."
		read -r
		exit 0
	fi
}

# Always test the current build
[ -d /sys/module/adl_usb_role_switch ] && rmmod adl_usb_role_switch
insmod ./adl_usb_role_switch.ko || exit 1
[ -e $ROLE ] || { echo "no TCSS switch, see dmesg"; exit 1; }

# Never leave it running while a controller is restarted
stop_poll

# The xDCI shares its power with the idle xHCI, so keep that awake throughout
echo on > /sys/bus/pci/devices/0000:00:0d.0/power/control

modprobe libcomposite
mkdir -p $G/strings/0x409 $G/configs/c.1 $G/functions/acm.0 || exit 1
unbind
echo 0x1d6b > $G/idVendor
echo 0x0104 > $G/idProduct
[ -e $G/configs/c.1/acm.0 ] || ln -s $G/functions/acm.0 $G/configs/c.1/
trap finish EXIT

UDCS="$(find_udc 0000:00:0d.1) $(find_udc 0000:00:14.1)"

if [ "$1" = --firmware ]; then
echo "=== firmware only"
echo "Unplug the cable from the Thunderbolt port, then press Enter."
read -r
sleep 1
echo "unplugged: $(iom)"
echo "Now plug it in, and press Enter right after."
read -r
for i in 1 2 3 4 5; do
	echo "plugged:   $(iom)"
	sleep 1
done
for udc in $UDCS; do
	echo "--- $udc"
	unbind
	echo $udc > $G/UDC && check $udc "firmware only"
done
fi

echo "=== forced device mode (leave the cable in)"
FORCED=1
DRV=/sys/bus/pci/drivers/dwc3-pci
set_device() {	# $1: reversed
	stop_poll
	unbind
	echo none > $ROLE || { echo "cannot disconnect the port"; exit 1; }
	echo $1 > $REV
	echo device > $ROLE || { echo "cannot set device mode"; exit 1; }
	sleep 0.5
}

for pci in 0000:00:0d.1 0000:00:14.1; do
	set_device N
	# Restart the controller once, now that it owns the port
	echo $pci > $DRV/unbind
	sleep 1
	echo $pci > $DRV/bind
	sleep 1
	udc=$(find_udc $pci)
	[ -n "$udc" ] || { echo "$pci: no UDC after restart"; continue; }

	# dwc3 can come up without endpoints; binding a gadget would then crash
	if [ ! -d /sys/kernel/debug/usb/$udc/ep0out ] ||
	   [ ! -d /sys/kernel/debug/usb/$udc/ep2in ]; then
		echo "$pci: $udc has no endpoints after restart, skipped"
		continue
	fi

	for mode in "high-speed N" "super-speed N" "super-speed Y"; do
		set -- $mode
		echo "--- $pci $1 reversed=$2"
		set_device $2
		echo $1 > $G/max_speed
		echo $udc > $G/UDC || continue

		# Deliver the interrupts of 0d.1 which the CPU never receives
		if [ $pci = 0000:00:0d.1 ]; then
			insmod ./xdci_irq_poll.ko || exit 1
		fi
		check $udc "$1 reversed=$2"
		[ $pci = 0000:00:0d.1 ] && echo "interrupts delivered by polling: $(polled)"
	done
done
stop_poll
echo "not detected by the other computer"
dmesg | grep -E 'dwc3|adl_usb_role|xdci|irq 1[67]|nobody cared' | tail -25
