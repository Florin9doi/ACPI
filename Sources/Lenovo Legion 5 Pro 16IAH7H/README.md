#### xDCI
1. Prepare a flash drive with UEFI Shell and [UefiVarTool](https://github.com/GeographicCone/UefiVarTool), and enable the hidden options:
```bash
# xDCI Support (PCH) = 1
uvt.efi PchSetup:0x0047=1
# TCSS xDCI Support (CPU) = 1
uvt.efi SaSetup:0x00bf=1
```
2. Build and load the driver:
```bash
cd ./xDCI/
make
sudo ./xdci.sh start
```
3. Run a gadget program on the UDC printed by `xdci.sh start`: `dwc3.1.auto` or `dwc3.2.auto`.
4. Connect a USB-C to A or USB-C to C cable between the Thunderbolt port (found on the left side, closer to the hinge) and another device, or even the same device for tests.
5. Once you're done, stop device mode and replug the cable to use the port normally again.
```bash
sudo ./xdci.sh stop
```
