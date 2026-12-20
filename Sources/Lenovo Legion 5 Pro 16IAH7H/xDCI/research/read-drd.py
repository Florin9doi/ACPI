#!/usr/bin/python3 -I
"""Read (never write) the dual-role registers of both xHCI controllers, with
the Thunderbolt port disconnected and in device mode.
Run with the cable to the other computer plugged in: sudo ./read-drd.py
Output is appended to read-drd.log."""
import mmap, os, struct, sys, time

HERE = os.path.dirname(os.path.realpath(__file__))
ROLE = "/sys/class/usb_role/adl-tcss-role-switch/role"
PCI = "/sys/bus/pci/devices/"
LOG = open(os.path.join(HERE, "read-drd.log"), "a")

def say(text):
    print(text)
    LOG.write(text + "\n")

def put(path, text):
    with open(path, "w") as f:
        f.write(text)

def dump(dev):
    control = PCI + dev + "/power/control"
    with open(control) as f:
        old = f.read().strip()
    put(control, "on")          # wake it, registers are off in D3
    time.sleep(0.3)
    fd = os.open(PCI + dev + "/resource0", os.O_RDONLY | os.O_SYNC)
    try:
        bar = mmap.mmap(fd, 0x10000, mmap.MAP_SHARED, mmap.PROT_READ)
        view = memoryview(bar).cast("I")
        rd = lambda off: view[off // 4]         # one 32-bit access
        caps, off = [], (rd(0x10) >> 16) << 2
        while off and off < 0x10000 and len(caps) < 64:
            val = rd(off)
            if val == 0xffffffff:
                break
            caps.append("%d@%#x" % (val & 0xff, off))
            step = (val >> 8 & 0xff) << 2
            off = off + step if step else 0
        say("  %s caps: %s" % (dev, " ".join(caps)))
        say("  %s 80d8=%#010x 80dc=%#010x" % (dev, rd(0x80d8), rd(0x80dc)))
        view.release()
        bar.close()
    finally:
        os.close(fd)
        put(control, old)

if os.geteuid():
    sys.exit("run with sudo")
if not os.path.exists(ROLE):
    if os.system("insmod '%s/adl_usb_role_switch.ko'" % HERE) or not os.path.exists(ROLE):
        sys.exit("cannot load the role switch, see dmesg")
say("######## " + time.ctime())
try:
    for role in ("none", "device"):
        put(ROLE, role)
        time.sleep(1)
        say("role " + role)
        for dev in ("0000:00:0d.0", "0000:00:14.0"):
            dump(dev)
finally:
    put(ROLE, "none")
