#!/bin/bash
# Wait until the firmware itself puts the Thunderbolt port in device mode (C-to-C
# cable, other computer is the USB host), then try every device controller.
#   sudo ./try-attached.sh
# The Thunderbolt port role is never written; the last step tries the PCH mux.
# Results are appended to attached.log.

cd "$(dirname "$(readlink -f "$0")")" || exit 1
[ "$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
if [ $(($(cat /proc/sys/kernel/tainted) & 128)) != 0 ]; then
	echo "The kernel has crashed since boot (oops). Reboot first."
	exit 1
fi
exec > >(tee -a attached.log) 2>&1
echo; echo "######## $(date) uptime $(cut -d' ' -f1 /proc/uptime)"

TROLE=/sys/class/usb_role/adl-tcss-role-switch/role
PROLE=/sys/class/usb_role/adl-pch-role-switch/role
STATUS=/sys/kernel/debug/adl_usb_role_switch/status
G=/sys/kernel/config/usb_gadget/g1
DRV=/sys/bus/pci/drivers/dwc3-pci
PM=/sys/bus/pci/devices/0000:00:0d.0/power/control
OLDPM=$(cat $PM)
CPU=0000:00:0d.1
PCH=0000:00:14.1

iom() { grep '^iom port 1:' $STATUS; }
is_device() { iom | grep -q 'connected 1 ufp 1'; }
find_udc() { ls /sys/bus/pci/devices/$1/dwc3.*/udc 2>/dev/null | head -1; }
stop_gadget() {
	[ -d /sys/module/xdci_irq_poll ] && rmmod xdci_irq_poll
	[ -n "$(cat $G/UDC)" ] && printf '\n' > $G/UDC
}
finish() { stop_gadget; echo "$OLDPM" > $PM; }

restart() {	# $1: PCI device
	stop_gadget
	echo "restarting $1"
	echo $1 > $DRV/unbind
	sleep 1
	echo $1 > $DRV/bind
	sleep 1
}

try() {		# $1: PCI device, $2: speed
	local udc state i
	stop_gadget
	is_device || { echo "port left device mode: $(iom)"; exit 1; }
	udc=$(find_udc $1)
	# Binding a gadget to a dwc3 without endpoints crashes the kernel
	if [ -z "$udc" ] || [ ! -d /sys/kernel/debug/usb/$udc/ep0out ] ||
	   [ ! -d /sys/kernel/debug/usb/$udc/ep2in ]; then
		echo "--- $1 $2: controller not usable, skipped"
		return
	fi
	echo $2 > $G/max_speed
	echo $udc > $G/UDC || return
	[ $1 = $CPU ] && insmod ./xdci_irq_poll.ko
	for i in $(seq 12); do
		state=$(cat /sys/class/udc/$udc/state)
		[ "$state" = configured ] && break
		sleep 0.5
	done
	echo "--- $1 $2: $state, link $(cat /sys/kernel/debug/usb/$udc/link_state)," \
		"$(grep '^DSTS ' /sys/kernel/debug/usb/$udc/regdump)"
	if [ "$state" = configured ]; then
		echo "WORKS: $1 $2. The gadget stays up until you press Enter."
		read -r
		exit 0
	fi
}

# Reload without touching the port: forget roles written earlier
[ -d /sys/module/xdci_irq_poll ] && rmmod xdci_irq_poll
[ -d /sys/module/adl_usb_role_switch ] && rmmod adl_usb_role_switch
insmod ./adl_usb_role_switch.ko pch=1 || exit 1
[ -e $TROLE ] || { echo "no TCSS switch, see dmesg"; exit 1; }
modprobe libcomposite
mkdir -p $G/strings/0x409 $G/configs/c.1 $G/functions/acm.0 || exit 1
trap finish EXIT
trap 'exit 0' INT TERM
echo on > $PM
stop_gadget
echo 0x1d6b > $G/idVendor
echo 0x0104 > $G/idProduct
[ -e $G/configs/c.1/acm.0 ] || ln -s $G/functions/acm.0 $G/configs/c.1/

echo "Unplug the C-to-C cable, wait 3 seconds and plug it in again."
echo "Waiting up to 2 minutes for the firmware to select device mode..."
for i in $(seq 600); do iom | grep -q 'connected 0' && break; sleep 0.2; done
echo "unplugged: $(iom)"
for i in $(seq 600); do is_device && break; sleep 0.2; done
is_device || { echo "never became a device: $(iom)"; exit 1; }
echo "device mode set by the firmware. Leave the cable alone for a minute."
sleep 1
cat $STATUS

echo "=== controllers as they are"
try $CPU high-speed
try $PCH high-speed
try $CPU super-speed
echo "=== controllers restarted while attached"
restart $CPU
try $CPU high-speed
try $CPU super-speed
restart $PCH
try $PCH high-speed

if [ -e $PROLE ]; then
	echo "=== PCH mux written while attached"
	if echo device > $PROLE; then
		try $PCH high-speed
		echo host > $PROLE
	fi
fi
echo "=== end"
cat $STATUS
dmesg | grep -E 'dwc3|adl_usb_role|xdci|usb 3-7|thunderbolt' | tail -20
