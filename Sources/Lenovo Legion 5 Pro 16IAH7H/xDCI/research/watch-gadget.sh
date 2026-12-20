#!/bin/bash
# Start a serial gadget and watch the Thunderbolt port while the other computer
# asks for a USB PD data role swap.
#   sudo ./watch-gadget.sh usb2            USB 2 controller (00:14.1)
#   sudo ./watch-gadget.sh usb3            USB 3 controller (00:0d.1)
#   add "force" to also set device mode here once the cable is detected
# Stops after 3 minutes, on Ctrl-C, or with "WORKS". Appends to watch.log.

cd "$(dirname "$(readlink -f "$0")")" || exit 1
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
case "$1" in
usb2) PCI=0000:00:14.1 SPEED=high-speed ;;
usb3) PCI=0000:00:0d.1 SPEED=super-speed ;;
*) echo "usage: $0 usb2|usb3 [force]"; exit 1 ;;
esac
if [ $(($(cat /proc/sys/kernel/tainted) & 128)) != 0 ]; then
	echo "The kernel has crashed since boot (oops). Reboot first."
	exit 1
fi
exec > >(tee -a watch.log) 2>&1
echo; echo "######## $(date) uptime $(cut -d' ' -f1 /proc/uptime) $*"

ROLE=/sys/class/usb_role/adl-tcss-role-switch/role
STATUS=/sys/kernel/debug/adl_usb_role_switch/status
G=/sys/kernel/config/usb_gadget/g1
PM=/sys/bus/pci/devices/0000:00:0d.0/power/control
OLDPM=$(cat $PM)

unbind() { [ -n "$(cat $G/UDC)" ] && printf '\n' > $G/UDC; }
finish() {
	[ -d /sys/module/xdci_irq_poll ] && rmmod xdci_irq_poll
	unbind
	[ -n "$FORCED" ] && echo none > $ROLE
	echo "$OLDPM" > $PM
}

[ -d /sys/module/xdci_irq_poll ] && rmmod xdci_irq_poll
[ -d /sys/module/adl_usb_role_switch ] && rmmod adl_usb_role_switch
insmod ./adl_usb_role_switch.ko || exit 1
[ -e $ROLE ] || { echo "no TCSS switch, see dmesg"; exit 1; }
modprobe libcomposite
mkdir -p $G/strings/0x409 $G/configs/c.1 $G/functions/acm.0 || exit 1
trap finish EXIT
trap 'exit 0' INT TERM
echo on > $PM
unbind
echo 0x1d6b > $G/idVendor
echo 0x0104 > $G/idProduct
[ -e $G/configs/c.1/acm.0 ] || ln -s $G/functions/acm.0 $G/configs/c.1/

UDC=$(ls /sys/bus/pci/devices/$PCI/dwc3.*/udc 2>/dev/null | head -1)
if [ -z "$UDC" ] || [ ! -d /sys/kernel/debug/usb/$UDC/ep0out ]; then
	echo "$PCI: no usable device controller, reboot and retry"
	exit 1
fi
echo $SPEED > $G/max_speed
echo $UDC > $G/UDC || exit 1
[ "$1" = usb3 ] && insmod ./xdci_irq_poll.ko

echo "watching $UDC: plug in the C-to-C cable now"
last=
for i in $(seq 900); do
	now="$(sed -n 1p $STATUS) | link $(cat /sys/kernel/debug/usb/$UDC/link_state) | $(cat /sys/class/udc/$UDC/state)"
	if [ "$now" != "$last" ]; then
		echo "$(date +%T) $now"
		last=$now
	fi
	case "$now" in
	*"| configured")
		echo "WORKS. The gadget stays up until you press Enter."
		read -r
		exit 0 ;;
	*"connected 1 ufp 0"*)
		if [ "$2" = force ] && [ -z "$FORCED" ]; then
			sleep 3
			echo "forcing device mode"
			FORCED=1
			echo device > $ROLE
		fi ;;
	esac
	sleep 0.2
done
echo "time is up"
