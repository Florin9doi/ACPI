# USB device mode on the Lenovo 82RF (Alder Lake-P)

Makes the Thunderbolt port of this laptop a USB 2 device port, so that Linux
gadgets (configfs, raw-gadget, ...) can be used on it.

Gadgets run on the device controller in the PCH, `00:14.1`. The one in the CPU,
`00:0d.1`, carries no data but **must be enabled in the firmware setup too**:
`00:14.1` does not see a host until `00:0d.1` was started once.

## Use

    make
    sudo ./xdci.sh start
    sudo ./xdci.sh status
    sudo ./xdci.sh stop

`start` prints the name of the device controller (UDC), for example `dwc3.1.auto`.
Give that name to the gadget program. It can change between boots, and the other
UDC is `00:0d.1`, which does not work, so always use the printed one.

The port stays in device mode until `stop`. Gadgets can be started and stopped in
between. `start` and `stop` refuse to run while a gadget is active. After `stop`,
replug the cable to use the port normally again. `start` is needed again after a
reboot.

Cables: A-to-C to a USB-A port of the other computer, or C-to-C without
Thunderbolt. Plug the cable in before `start`. If the other computer sees nothing,
replug the cable and run `sudo ./xdci.sh restart`. The other end can also be a
USB-A port of this laptop.

## How it works

1. `adl_usb_role_switch.ko` sets the device role of the port through the PMC (IPC
   command 0xa7). This moves the USB 2 lines to `00:14.1`. The role must be written
   once only: writing it again disconnects the port.
2. `00:0d.0`, which powers the port, is kept awake.
3. `00:0d.1` is restarted and a SuperSpeed gadget runs on it for 1 second. The host
   does not see it. Why this is needed is not known.
4. `00:14.1` is restarted. It is now usable.

Tested 2026-12-20 with an A-to-C cable to a USB-A port of the same laptop
(`research/test-pch-only.sh`): without step 3, also with a 3 s wait or with the
SuperSpeed gadget on `00:14.1` instead, `00:14.1` stays `Disconnected`. The port
status is the same in all cases.

The switch is `/sys/class/usb_role/adl-tcss-role-switch`. Loading the module only
reads registers. State: `/sys/kernel/debug/adl_usb_role_switch/status`.

Module parameters:

- `usb3_port=1 usb2_port=7`: ports of the connector.
- `force=1`: skip the DMI check.

## Limits

- USB 2 only.
- Only the data mux is switched, not VBUS or the Type-C CC role. Those belong
  to the EC/PD controller, which may also override the mux on a replug.
- Do not connect two hosts with an A-to-A cable.
- The switch refuses to change a port in Thunderbolt mode or with a display
  attached. A dock loses DisplayPort mode until it is replugged.

## Research

`research/` has the full driver (with the PCH role switch, which does nothing on
the 82RF), the test scripts and the ACPI findings.
