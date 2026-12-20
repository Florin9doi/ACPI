# Research: both device controllers

Everything used to find out how device mode works, kept for reference. It was
written with both device controllers enabled in the firmware setup: `00:0d.1` (CPU,
USB 3, never worked) and `00:14.1` (PCH, USB 2). Most scripts need `00:0d.1`.

This folder is self-contained: the driver and `xdci.sh` here are the full versions,
and the scripts load the modules built here. Run `sudo ../xdci.sh stop` and then
`make` in this folder before using them. `make clean` in the parent folder also
removes the modules built here.

The rest of this file is the original README.

---

# USB device mode on the Lenovo 82RF (Alder Lake-P)

Makes the Thunderbolt port of this laptop a USB 2 device port, so that Linux
gadgets (configfs, raw-gadget, ...) can be used on it.

## Use

    make
    sudo ./xdci.sh start
    sudo ./xdci.sh status
    sudo ./xdci.sh stop

`start` takes about 3 seconds and prints the name of the device controller (UDC),
for example `dwc3.1.auto`. Give that name to the gadget program. There is a second
UDC, `00:0d.1`, which does not work. The names can change, so use the printed one.

The port stays in device mode until `stop`. Gadgets can be started and stopped in
between without any delay. `start` and `stop` refuse to run while a gadget is
active. After `stop`, replug the cable to use the port normally again. `start` is
also needed again after a reboot.

Cables: A-to-C to a USB-A port of the other computer, or C-to-C without
Thunderbolt. Plug the cable in before `start`. If the other computer sees nothing,
replug the cable and run `sudo ./xdci.sh restart`.

## How it works

1. `adl_usb_role_switch.ko` sets the device role of the port through the PMC. The
   firmware does that by itself with a C-to-C cable, but it does not detect an
   A-to-C cable. The role must be written once only: writing it again disconnects
   the port.
2. `00:0d.0` is kept awake (`power/control` = `on`).
3. `00:0d.1` is restarted and a SuperSpeed gadget is started on it for 1 second.
   The host does not see it. Without this `00:14.1` stays `Disconnected`; only
   restarting `0d.1`, or a high-speed gadget, is not enough. Why is not known.
4. `00:14.1` is restarted. It is now usable.

Tested 2026-12-18 with both cable types: a full-speed raw-gadget device was
configured by the other computer, and connected again within 0.5 s when it was
restarted. This was done with an earlier script which had the same steps.

## Role switches

The module registers these in `/sys/class/usb_role/`:

| switch | host | device | controlled by |
|---|---|---|---|
| `adl-tcss-role-switch` | `00:0d.0` | `00:0d.1` | PMC IPC command 0xa7 |
| `adl-pch-role-switch` | `00:14.0` | `00:14.1` | xHCI `DUAL_ROLE_CFG0/1` |

Loading only reads registers. State: `/sys/kernel/debug/adl_usb_role_switch/status`.
The PCH switch is off by default and does nothing on the 82RF. The TCSS switch also
moves the USB 2 lines of the port to `00:14.1`.

## Parameters

- `usb3_port=1 usb2_port=7`: ports of the TCSS connector. A USB 3 device
  plugged into it showed up as `2-1` and `3-7`.
- `reversed=1`: plug is flipped. Can be changed in
  `/sys/module/adl_usb_role_switch/parameters/`; used on the next connect.
- `tcss=0`: do not register the TCSS switch.
- `pch=1`: register the PCH switch. Off by default: on the 82RF its registers
  read as 0 and ignore writes.
- `force=1`: skip the DMI check.

## Limits

- Only the data mux is switched, not VBUS or the Type-C CC role. Those belong
  to the EC/PD controller, which may also override the mux on a replug.
- Do not connect two hosts with an A-to-A cable.
- The TCSS switch refuses to change a port in Thunderbolt mode or with a display
  attached. A dock loses DisplayPort mode until it is replugged.

## Not working: USB 3

`00:0d.1` never sees a host, only `00:14.1` (USB 2) does.

## Lost interrupts of 00:0d.1

On the 82RF the USB 3 device controller (`0d.1`) has events pending while its
interrupt count stays at 0, so dwc3 never reacts. `xdci_irq_poll.ko` is a
diagnostic helper which polls for these events and runs the handler. It does
deliver them, but the controller still does not see a host.
`test-device-mode.sh` loads it. `0d.1` handles USB 3 and `14.1` USB 2, so
testing `0d.1` needs a USB 3 cable and a USB 3 port on the other computer.

## ACPI findings (82RF DSDT/SSDTs)

- Both xDCI devices have `_DSM 732b85d5-b7a7-4a1b-9ba0-4bbd00ffd511`; function 4
  powers their USB 2/USB 3 parts up (D0) or down (D3). dwc3-pci only calls it on
  Broxton and Elkhart Lake. The role switch now calls it in device mode.
- The TCSS power resource (`D3C`) belongs to the xHCI and Thunderbolt functions,
  not to `0d.1`. The role switch keeps `0d.0` awake in device mode.
- `TXDC.SINT` programs the interrupt of `0d.1`. It is only called from `TCON`,
  after the TCSS leaves D3cold.

## Test scripts

Used to find the above, not needed for normal use. Run `xdci.sh stop` first.

- `test-mux.sh`: shows with a USB 3 hub that the role switch moves the lines.
- `test-device-mode.sh`, `try-attached.sh`, `watch-gadget.sh`: try the controllers
  in different states, with a serial gadget.
- `read-drd.py`: reads the dual-role registers.
