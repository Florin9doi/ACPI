// SPDX-License-Identifier: GPL-2.0+
/*
 * USB role switches for Intel Alder Lake-P, for firmware which does not
 * describe them in ACPI (written for the Lenovo 82RF).
 *
 * Two independent muxes are exposed, each as a usb_role class device:
 *
 *  adl-tcss  Type-C port in the CPU (TCSS). The mux is owned by the PMC/IOM
 *            firmware and is controlled with PMC IPC command 0xa7, as done by
 *            drivers/usb/typec/mux/intel_pmc_mux.c and by coreboot's
 *            soc/intel/common/block/tcss. SuperSpeed goes to 00:0d.0 (host)
 *            or 00:0d.1 (device).
 *
 *  adl-pch   OTG port of the PCH, 00:14.0 (host) or 00:14.1 (device).
 *            Controlled with DUAL_ROLE_CFG0/1 in the xHCI MMIO space, as done
 *            by drivers/usb/roles/intel-xhci-usb-role-switch.c. On the 82RF
 *            these registers read as 0 and ignore writes, so this switch is
 *            off by default.
 *
 * Selecting the device role on adl-tcss also powers up the xDCI controllers
 * which are enabled. 00:0d.1 may be disabled in the firmware setup; the port is
 * then USB2 only.
 *
 * Probing only reads registers. Hardware is modified when a role is written.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/acpi.h>
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/platform_data/x86/intel_scu_ipc.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/seq_file.h>
#include <linux/usb/role.h>

#define DRV_NAME			"adl_usb_role_switch"

#define PCI_DEVICE_ID_ADL_P_PCH_XHCI	0x51ed
#define PCI_DEVICE_ID_ADL_P_PCH_XDCI	0x51ee
#define PCI_DEVICE_ID_ADL_P_TCSS_XDCI	0x460e
#define PCI_DEVICE_ID_ADL_P_TCSS_XHCI	0x461e

/*
 * xDCI power management unit. The _DSM is the one that dwc3-pci runs on BXT
 * and EHL only; the registers are named after the ACPI tables of the 82RF.
 */
#define XDCI_DSM_FUNC_PMU_PWR		4
#define  XDCI_DSM_PMU_D0		0
#define XDCI_PMU_STATE			0x10f810
#define  XDCI_PMU_U2CP			GENMASK(9, 8)	/* USB2 power state */
#define  XDCI_PMU_U3CP			GENMASK(11, 10)	/* USB3 power state */
#define XDCI_PMU_REQ			0x10f818
#define  XDCI_PMU_PUPS			GENMASK(1, 0)	/* requested state */
#define XDCI_PMU_CFG5			0x10f81c

/* xHCI extended capabilities */
#define XHCI_HCCPARAMS1			0x10
#define XHCI_EXT_CAP_VENDOR_INTEL	192
/* Offsets from the Intel vendor capability */
#define DUAL_ROLE_CFG0			0x68
#define  SW_VBUS_VALID			BIT(24)
#define  SW_IDPIN_EN			BIT(21)
#define  SW_IDPIN			BIT(20)
#define  SW_SWITCH_EN			BIT(16)
#define  DRD_CONFIG_MASK		GENMASK(1, 0)
#define  DRD_CONFIG_DYNAMIC		0
#define  DRD_CONFIG_STATIC_HOST		1
#define  DRD_CONFIG_STATIC_DEVICE	2
#define DUAL_ROLE_CFG1			0x6c
#define  HOST_MODE			BIT(29)

/* System agent; used to locate the IOM registers */
#define SA_MCHBAR			0x48	/* 00:00.0 config space */
#define  MCHBAR_ADDR_MASK		GENMASK_ULL(41, 17)
#define MCH_REGBAR			0x5420
#define  REGBAR_DEFAULT			0xfb000000
#define  REGBAR_ADDR_MASK		GENMASK_ULL(41, 24)
#define  BAR_ENABLED			BIT(0)
#define PID_IOM				0xc1
#define IOM_SIZE			0x1000
#define IOM_TYPEC_STATUS_1		0x50
#define  IOM_READY			BIT(30)
#define IOM_PORT_STATUS(tcp)		(0x160 + (tcp) * 4)
#define  IOM_PORT_ACTIVITY		GENMASK(9, 6)
#define   IOM_PORT_ACTIVITY_DP		0x5
#define   IOM_PORT_ACTIVITY_DP_MFD	0x6
#define   IOM_PORT_ACTIVITY_TBT		0x7
#define   IOM_PORT_ACTIVITY_ALT_USB	0xc
#define   IOM_PORT_ACTIVITY_ALT_TBT_USB	0xd
#define  IOM_PORT_UFP			BIT(10)
#define  IOM_PORT_HPD			BIT(12)
#define  IOM_PORT_CONNECTED		BIT(31)

/* PMC IPC mailbox, at the start of PWRMBASE */
#define PWRM_DEFAULT_BASE		0xfe000000
#define PWRM_ALIGN			0x10000
#define PMC_IPC_SIZE			0x100
#define PMC_IPC_STS			0x4
#define PMC_USBC_CMD			0xa7
#define  PMC_USB_CONNECT		0
#define  PMC_USB_DISCONNECT		1
#define  PMC_MSG0_USB3_PORT		GENMASK(7, 4)
#define  PMC_MSG1_USB2_PORT		GENMASK(3, 0)
#define  PMC_MSG1_UFP			BIT(4)
#define  PMC_MSG1_ORI_HSL		BIT(5)
#define  PMC_MSG1_ORI_SBU		BIT(6)
#define  PMC_RESP2_FAILURE		BIT(0)
#define  PMC_RESP2_FATAL		BIT(1)

#define SWITCH_TIMEOUT_US		(1000 * USEC_PER_MSEC)

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Load on machines other than the Lenovo 82RF");

static bool enable_tcss = true;
module_param_named(tcss, enable_tcss, bool, 0444);
MODULE_PARM_DESC(tcss, "Register the CPU Type-C port switch (default: true)");

static bool enable_pch;
module_param_named(pch, enable_pch, bool, 0444);
MODULE_PARM_DESC(pch, "Register the PCH OTG port switch (default: false, registers are read-only on 82RF)");

static unsigned int usb3_port = 1;
module_param(usb3_port, uint, 0444);
MODULE_PARM_DESC(usb3_port, "TCSS SuperSpeed port of the connector, 1-4 (default: 1)");

static unsigned int usb2_port = 7;
module_param(usb2_port, uint, 0444);
MODULE_PARM_DESC(usb2_port, "PCH USB2 port of the same connector, 1-10 (default: 7)");

static bool reversed;
module_param(reversed, bool, 0644);
MODULE_PARM_DESC(reversed, "Type-C plug is flipped (CC2); only matters for SuperSpeed");

struct adl_role {
	struct device *dev;
	struct pci_dev *xhci;

	/* PCH switch */
	struct usb_role_switch *pch_sw;
	void __iomem *drd;		/* Intel vendor capability */
	u32 drd_offset;
	u32 saved_cfg0;
	u32 wanted_cfg0;
	bool pch_touched;

	/* TCSS switch */
	struct usb_role_switch *tcss_sw;
	struct intel_scu_ipc_dev *ipc;
	void __iomem *iom;
	bool tcss_touched;
	struct pci_dev *tcss_xhci;
	bool tcss_powered;

	/* Device controllers: USB3 in the CPU, USB2 in the PCH */
	struct pci_dev *tcss_xdci;
	struct pci_dev *pch_xdci;
};

/* 732b85d5-b7a7-4a1b-9ba0-4bbd00ffd511 */
static const guid_t xdci_dsm_guid =
	GUID_INIT(0x732b85d5, 0xb7a7, 0x4a1b,
		  0x9b, 0xa0, 0x4b, 0xbd, 0x00, 0xff, 0xd5, 0x11);

/* ------------------------------------------------------------------------ */
/* xDCI power                                                                */

static void xdci_read_pmu(struct pci_dev *xdci, u32 *state, u32 *req, u32 *cfg5)
{
	void __iomem *regs;

	*state = *req = *cfg5 = ~0U;

	regs = ioremap(pci_resource_start(xdci, 0) + XDCI_PMU_STATE, 0x10);
	if (!regs)
		return;
	*state = readl(regs);
	*req = readl(regs + XDCI_PMU_REQ - XDCI_PMU_STATE);
	*cfg5 = readl(regs + XDCI_PMU_CFG5 - XDCI_PMU_STATE);
	iounmap(regs);
}

static void xdci_pmu_d0(struct adl_role *ar, struct pci_dev *xdci)
{
	union acpi_object arg = {
		.integer = { ACPI_TYPE_INTEGER, XDCI_DSM_PMU_D0 },
	};
	union acpi_object argv4 = ACPI_INIT_DSM_ARGV4(1, &arg);
	u32 state, req, cfg5, state2, req2, cfg52;
	union acpi_object *obj;

	if (!xdci)
		return;

	xdci_read_pmu(xdci, &state, &req, &cfg5);

	obj = acpi_evaluate_dsm(ACPI_HANDLE(&xdci->dev), &xdci_dsm_guid, 1,
				XDCI_DSM_FUNC_PMU_PWR, &argv4);
	if (!obj) {
		dev_warn(ar->dev, "xdci %s: PMU _DSM failed\n", pci_name(xdci));
		return;
	}
	ACPI_FREE(obj);

	xdci_read_pmu(xdci, &state2, &req2, &cfg52);
	dev_dbg(ar->dev,
		"xdci %s: PMU D0: state %#010x -> %#010x, req %#010x -> %#010x, cfg5 %#010x -> %#010x\n",
		pci_name(xdci), state, state2, req, req2, cfg5, cfg52);
}

/*
 * The CPU Type-C subsystem is powered by an ACPI power resource of the xHCI
 * and Thunderbolt functions, not of the xDCI. Keep the xHCI awake in device
 * mode, or else the xDCI may lose its power too. Powering up also runs the AML
 * which programs the interrupt of the xDCI.
 */
static int tcss_power_get(struct adl_role *ar)
{
	int ret;

	if (ar->tcss_powered)
		return 0;

	ret = pm_runtime_resume_and_get(&ar->tcss_xhci->dev);
	if (ret)
		return ret;

	ar->tcss_powered = true;
	return 0;
}

static void tcss_power_put(struct adl_role *ar)
{
	if (ar->tcss_powered)
		pm_runtime_put(&ar->tcss_xhci->dev);
	ar->tcss_powered = false;
}

/* ------------------------------------------------------------------------ */
/* PCH: DUAL_ROLE_CFG0/1                                                     */

static int pch_write_cfg0(struct adl_role *ar, u32 val)
{
	acpi_status status;
	u32 glk;

	/* Firmware may read-modify-write this register from AML */
	status = acpi_acquire_global_lock(ACPI_WAIT_FOREVER, &glk);
	if (ACPI_FAILURE(status) && status != AE_NOT_CONFIGURED)
		return -EIO;

	writel(val, ar->drd + DUAL_ROLE_CFG0);

	if (ACPI_SUCCESS(status))
		acpi_release_global_lock(glk);

	return 0;
}

static int pch_set_role(struct usb_role_switch *sw, enum usb_role role)
{
	struct adl_role *ar = usb_role_switch_get_drvdata(sw);
	bool host = role == USB_ROLE_HOST;
	u32 val, cfg1, old_cfg1, readback;
	int ret;

	ret = pm_runtime_resume_and_get(&ar->xhci->dev);
	if (ret)
		return ret;

	old_cfg1 = readl(ar->drd + DUAL_ROLE_CFG1);
	val = readl(ar->drd + DUAL_ROLE_CFG0);
	if (val == ~0U) {
		ret = -EIO;
		goto out;
	}

	val &= ~(SW_VBUS_VALID | SW_IDPIN | DRD_CONFIG_MASK);
	val |= SW_IDPIN_EN | SW_SWITCH_EN;

	switch (role) {
	case USB_ROLE_HOST:
		val |= DRD_CONFIG_STATIC_HOST;
		break;
	case USB_ROLE_DEVICE:
		val |= SW_IDPIN | SW_VBUS_VALID | DRD_CONFIG_STATIC_DEVICE;
		break;
	case USB_ROLE_NONE:
		val |= SW_IDPIN | DRD_CONFIG_DYNAMIC;
		break;
	}

	ret = pch_write_cfg0(ar, val);
	if (ret)
		goto out;

	/*
	 * HOST_MODE alone cannot prove a switch to device mode: it also reads
	 * as 0 if the mux is not implemented. Check that the write was taken.
	 */
	readback = readl(ar->drd + DUAL_ROLE_CFG0);
	if ((readback ^ val) & (SW_VBUS_VALID | SW_IDPIN_EN | SW_IDPIN |
				SW_SWITCH_EN | DRD_CONFIG_MASK)) {
		dev_err(ar->dev, "pch: cfg0 write ignored, wrote %#010x read %#010x\n",
			val, readback);
		pch_write_cfg0(ar, ar->saved_cfg0);
		ar->pch_touched = false;
		ret = -EIO;
		goto out;
	}

	ar->wanted_cfg0 = val;
	ar->pch_touched = true;

	ret = read_poll_timeout(readl, cfg1, !!(cfg1 & HOST_MODE) == host,
				5000, SWITCH_TIMEOUT_US, false,
				ar->drd + DUAL_ROLE_CFG1);
	if (ret)
		dev_warn(ar->dev, "pch: role switch timed out, cfg0 %#010x cfg1 %#010x\n",
			 readl(ar->drd + DUAL_ROLE_CFG0), cfg1);
	else
		dev_info(ar->dev, "pch: %s: cfg0 %#010x cfg1 %#010x -> %#010x%s\n",
			 usb_role_string(role), val, old_cfg1, cfg1,
			 !host && !(old_cfg1 & HOST_MODE) ?
			 " (was not in host mode, switch unconfirmed)" : "");
out:
	pm_runtime_put(&ar->xhci->dev);
	return ret;
}

static enum usb_role pch_get_role(struct usb_role_switch *sw)
{
	struct adl_role *ar = usb_role_switch_get_drvdata(sw);
	u32 cfg0, cfg1;

	if (pm_runtime_resume_and_get(&ar->xhci->dev))
		return USB_ROLE_NONE;
	cfg0 = readl(ar->drd + DUAL_ROLE_CFG0);
	cfg1 = readl(ar->drd + DUAL_ROLE_CFG1);
	pm_runtime_put(&ar->xhci->dev);

	if (cfg0 == ~0U)
		return USB_ROLE_NONE;
	if (cfg1 & HOST_MODE)
		return USB_ROLE_HOST;
	/* Not host: device only if a (software) VBUS is present */
	if ((cfg0 & SW_IDPIN_EN) && (cfg0 & SW_VBUS_VALID))
		return USB_ROLE_DEVICE;
	return USB_ROLE_NONE;
}

/* Returns the offset of the Intel vendor capability, or 0 */
static u32 pch_find_intel_cap(struct adl_role *ar, void __iomem *base,
			      resource_size_t len)
{
	u32 val, off;
	int i;

	val = readl(base + XHCI_HCCPARAMS1);
	if (val == ~0U)
		return 0;

	off = (val >> 16) << 2;
	for (i = 0; off && off + DUAL_ROLE_CFG1 + 4 <= len && i < 64; i++) {
		val = readl(base + off);
		if (val == ~0U)
			return 0;
		dev_dbg(ar->dev, "pch: xHCI ext cap %u at %#x\n", val & 0xff, off);
		if ((val & 0xff) == XHCI_EXT_CAP_VENDOR_INTEL)
			return off;
		if (!((val >> 8) & 0xff))
			return 0;
		off += ((val >> 8) & 0xff) << 2;
	}

	return 0;
}

static int pch_init(struct adl_role *ar)
{
	struct usb_role_switch_desc desc = {
		.set = pch_set_role,
		.get = pch_get_role,
		.allow_userspace_control = true,
		.driver_data = ar,
		.name = "adl-pch",
	};
	resource_size_t len = pci_resource_len(ar->xhci, 0);
	struct usb_role_switch *sw;
	void __iomem *base;
	u32 cfg1;
	int ret;

	if (!ar->pch_xdci)
		return dev_err_probe(ar->dev, -ENODEV, "pch: xDCI is disabled\n");

	/* The BAR is claimed by xhci_hcd, so map it without requesting it */
	base = devm_ioremap(ar->dev, pci_resource_start(ar->xhci, 0), len);
	if (!base)
		return -ENOMEM;

	ret = pm_runtime_resume_and_get(&ar->xhci->dev);
	if (ret)
		return ret;

	ar->drd_offset = pch_find_intel_cap(ar, base, len);
	if (ar->drd_offset) {
		ar->drd = base + ar->drd_offset;
		ar->saved_cfg0 = readl(ar->drd + DUAL_ROLE_CFG0);
		cfg1 = readl(ar->drd + DUAL_ROLE_CFG1);
	}
	pm_runtime_put(&ar->xhci->dev);

	if (!ar->drd_offset)
		return dev_err_probe(ar->dev, -ENODEV,
				     "pch: xHCI has no Intel vendor capability\n");
	if (ar->saved_cfg0 == ~0U) {
		ar->drd = NULL;
		return dev_err_probe(ar->dev, -EIO, "pch: registers not accessible\n");
	}

	dev_info(ar->dev, "pch: DUAL_ROLE_CFG0 at %#x, cfg0 %#010x cfg1 %#010x\n",
		 ar->drd_offset + DUAL_ROLE_CFG0, ar->saved_cfg0, cfg1);

	sw = usb_role_switch_register(ar->dev, &desc);
	if (IS_ERR(sw))
		return PTR_ERR(sw);

	ar->pch_sw = sw;
	return 0;
}

static void pch_exit(struct adl_role *ar)
{
	if (!ar->pch_sw)
		return;

	usb_role_switch_unregister(ar->pch_sw);

	if (ar->pch_touched && !pm_runtime_resume_and_get(&ar->xhci->dev)) {
		pch_write_cfg0(ar, ar->saved_cfg0);
		pm_runtime_put(&ar->xhci->dev);
	}
}

/* ------------------------------------------------------------------------ */
/* TCSS: PMC IPC + IOM port status                                           */

static u32 tcss_status(struct adl_role *ar)
{
	return readl(ar->iom + IOM_PORT_STATUS(usb3_port - 1));
}

static int tcss_command(struct adl_role *ar, const u8 *msg, size_t len)
{
	u8 resp[4];
	int tries = 3;
	int ret;

	do {
		ret = intel_scu_ipc_dev_command(ar->ipc, PMC_USBC_CMD, 0, msg, len,
						resp, sizeof(resp));
		if (ret)
			return ret;

		dev_dbg(ar->dev, "tcss: msg %*ph resp %*ph\n",
			(int)len, msg, (int)sizeof(resp), resp);

		if (!(resp[2] & PMC_RESP2_FAILURE))
			return 0;
		if (resp[2] & PMC_RESP2_FATAL) {
			dev_err(ar->dev, "tcss: PMC rejected message %*ph\n",
				(int)len, msg);
			return -EIO;
		}
	} while (--tries);

	return -EBUSY;
}

static int tcss_disconnect(struct adl_role *ar)
{
	u8 msg[2];
	u32 sts;
	int ret;

	msg[0] = PMC_USB_DISCONNECT | FIELD_PREP(PMC_MSG0_USB3_PORT, usb3_port);
	msg[1] = FIELD_PREP(PMC_MSG1_USB2_PORT, usb2_port);

	ret = tcss_command(ar, msg, sizeof(msg));
	if (ret)
		return ret;

	return read_poll_timeout(tcss_status, sts, !(sts & IOM_PORT_CONNECTED),
				 5000, SWITCH_TIMEOUT_US, false, ar);
}

static int tcss_connect(struct adl_role *ar, bool ufp)
{
	u8 msg[2];
	u32 sts;
	int ret;

	msg[0] = PMC_USB_CONNECT | FIELD_PREP(PMC_MSG0_USB3_PORT, usb3_port);
	msg[1] = FIELD_PREP(PMC_MSG1_USB2_PORT, usb2_port);
	if (ufp)
		msg[1] |= PMC_MSG1_UFP;
	if (READ_ONCE(reversed))
		msg[1] |= PMC_MSG1_ORI_HSL | PMC_MSG1_ORI_SBU;

	ret = tcss_command(ar, msg, sizeof(msg));
	if (ret)
		return ret;

	ret = read_poll_timeout(tcss_status, sts,
				(sts & IOM_PORT_CONNECTED) &&
				!!(sts & IOM_PORT_UFP) == ufp,
				5000, SWITCH_TIMEOUT_US, false, ar);
	if (ret)
		dev_warn(ar->dev, "tcss: PMC accepted the request but IOM status is %#010x\n",
			 sts);
	else
		dev_info(ar->dev, "tcss: connected as %s, usb2 port %u, IOM status %#010x\n",
			 ufp ? "device" : "host", usb2_port, sts);
	return ret;
}

static int tcss_switch(struct adl_role *ar, enum usb_role role)
{
	bool ufp = role == USB_ROLE_DEVICE;
	u32 sts = tcss_status(ar);
	int ret;

	if (sts == ~0U)
		return -EIO;

	if (sts & IOM_PORT_CONNECTED) {
		if (role != USB_ROLE_NONE && !!(sts & IOM_PORT_UFP) == ufp)
			return 0;

		/* Do not pull the port from under a display or TBT tunnel */
		switch (FIELD_GET(IOM_PORT_ACTIVITY, sts)) {
		case IOM_PORT_ACTIVITY_DP:
		case IOM_PORT_ACTIVITY_DP_MFD:
			/* A dock without a display attached is fine */
			if (!(sts & IOM_PORT_HPD))
				break;
			fallthrough;
		case IOM_PORT_ACTIVITY_TBT:
		case IOM_PORT_ACTIVITY_ALT_USB:
		case IOM_PORT_ACTIVITY_ALT_TBT_USB:
			dev_err(ar->dev, "tcss: port is in use by a display or Thunderbolt (IOM status %#010x)\n",
				sts);
			return -EBUSY;
		}

		ar->tcss_touched = true;
		ret = tcss_disconnect(ar);
		if (ret)
			return ret;
	}

	if (role == USB_ROLE_NONE)
		return 0;

	ar->tcss_touched = true;
	return tcss_connect(ar, ufp);
}

static int tcss_set_role(struct usb_role_switch *sw, enum usb_role role)
{
	struct adl_role *ar = usb_role_switch_get_drvdata(sw);
	int ret;

	if (role == USB_ROLE_DEVICE) {
		ret = tcss_power_get(ar);
		if (ret)
			return ret;
	}

	ret = tcss_switch(ar, role);
	if (ret) {
		if (role == USB_ROLE_DEVICE)
			tcss_power_put(ar);
		return ret;
	}

	if (role == USB_ROLE_DEVICE) {
		xdci_pmu_d0(ar, ar->tcss_xdci);
		xdci_pmu_d0(ar, ar->pch_xdci);
	} else {
		tcss_power_put(ar);
	}

	return 0;
}

static enum usb_role tcss_get_role(struct usb_role_switch *sw)
{
	struct adl_role *ar = usb_role_switch_get_drvdata(sw);
	u32 sts = tcss_status(ar);

	if (sts == ~0U || !(sts & IOM_PORT_CONNECTED))
		return USB_ROLE_NONE;

	return sts & IOM_PORT_UFP ? USB_ROLE_DEVICE : USB_ROLE_HOST;
}

/* There is no INTC1079 ACPI device, so follow 00:00.0 MCHBAR -> REGBAR -> IOM */
static int tcss_map_iom(struct adl_role *ar)
{
	struct pci_dev *sa;
	void __iomem *mch;
	u32 lo, hi, sts;
	u64 bar;

	sa = pci_get_domain_bus_and_slot(0, 0, PCI_DEVFN(0, 0));
	if (!sa)
		return -ENODEV;
	pci_read_config_dword(sa, SA_MCHBAR, &lo);
	pci_read_config_dword(sa, SA_MCHBAR + 4, &hi);
	pci_dev_put(sa);

	bar = (u64)hi << 32 | lo;
	if (bar == ~0ULL || !(bar & BAR_ENABLED))
		return dev_err_probe(ar->dev, -ENODEV, "tcss: MCHBAR is disabled\n");

	mch = ioremap((bar & MCHBAR_ADDR_MASK) + MCH_REGBAR, 8);
	if (!mch)
		return -ENOMEM;
	lo = readl(mch);
	hi = readl(mch + 4);
	iounmap(mch);

	bar = (u64)hi << 32 | lo;
	if (bar == ~0ULL || !(bar & BAR_ENABLED) || !(bar & REGBAR_ADDR_MASK)) {
		/*
		 * Reads as 0 on the 82RF. Try the address that coreboot uses on
		 * all Alder Lake boards; IOM_READY below tells if it is right.
		 */
		dev_info(ar->dev, "tcss: REGBAR reads %#llx, trying %#x\n",
			 bar, REGBAR_DEFAULT);
		bar = REGBAR_DEFAULT;
	}

	bar = (bar & REGBAR_ADDR_MASK) + (PID_IOM << 16);
	ar->iom = devm_ioremap(ar->dev, bar, IOM_SIZE);
	if (!ar->iom)
		return -ENOMEM;

	sts = readl(ar->iom + IOM_TYPEC_STATUS_1);
	if (sts == ~0U || !(sts & IOM_READY))
		return dev_err_probe(ar->dev, -ENODEV,
				     "tcss: IOM at %#llx is not ready (%#010x)\n",
				     bar, sts);

	dev_info(ar->dev, "tcss: IOM at %#llx, port %u status %#010x\n",
		 bar, usb3_port, tcss_status(ar));
	return 0;
}

static int tcss_get_ipc(struct adl_role *ar)
{
	struct intel_scu_ipc_data data = {};
	struct intel_scu_ipc_dev *ipc;
	void __iomem *regs;
	u64 base;
	u32 sts;

	/* Use the mailbox if firmware did describe it (INTC1026) */
	ar->ipc = devm_intel_scu_ipc_dev_get(ar->dev);
	if (ar->ipc)
		return 0;

	/* Same method as intel_pmc_core: LPIT points into PWRMBASE */
	if (lpit_read_residency_count_address(&base))
		base = PWRM_DEFAULT_BASE;
	base = ALIGN_DOWN(base, PWRM_ALIGN);
	if (base != PWRM_DEFAULT_BASE)
		return dev_err_probe(ar->dev, -ENODEV,
				     "tcss: unexpected PWRMBASE %#llx\n", base);

	regs = ioremap(base, PMC_IPC_SIZE);
	if (!regs)
		return -ENOMEM;
	sts = readl(regs + PMC_IPC_STS);
	iounmap(regs);
	if (sts == ~0U)
		return dev_err_probe(ar->dev, -ENODEV,
				     "tcss: PMC IPC is not accessible\n");

	data.mem = (struct resource)DEFINE_RES_MEM(base, PMC_IPC_SIZE);
	ipc = devm_intel_scu_ipc_register(ar->dev, &data);
	if (IS_ERR_OR_NULL(ipc))
		return dev_err_probe(ar->dev, ipc ? PTR_ERR(ipc) : -ENOMEM,
				     "tcss: cannot register PMC IPC\n");

	ar->ipc = ipc;
	return 0;
}

static int tcss_init(struct adl_role *ar)
{
	struct usb_role_switch_desc desc = {
		.set = tcss_set_role,
		.get = tcss_get_role,
		.allow_userspace_control = true,
		.driver_data = ar,
		.name = "adl-tcss",
	};
	struct usb_role_switch *sw;
	int ret;

	if (usb3_port < 1 || usb3_port > 4 || usb2_port < 1 || usb2_port > 10)
		return dev_err_probe(ar->dev, -EINVAL, "tcss: invalid port number\n");

	if (!ar->tcss_xhci)
		return dev_err_probe(ar->dev, -ENODEV, "tcss: xHCI is disabled\n");
	if (!ar->tcss_xdci && !ar->pch_xdci)
		return dev_err_probe(ar->dev, -ENODEV, "tcss: both xDCIs are disabled\n");
	/* The mux belongs to the PMC, and USB2 only needs the PCH xDCI */
	if (!ar->tcss_xdci)
		dev_info(ar->dev, "tcss: CPU xDCI is disabled, USB2 only\n");

	ret = tcss_map_iom(ar);
	if (ret)
		return ret;

	ret = tcss_get_ipc(ar);
	if (ret)
		return ret;

	sw = usb_role_switch_register(ar->dev, &desc);
	if (IS_ERR(sw))
		return PTR_ERR(sw);

	ar->tcss_sw = sw;
	return 0;
}

static void tcss_exit(struct adl_role *ar)
{
	u32 sts;

	if (!ar->tcss_sw)
		return;

	usb_role_switch_unregister(ar->tcss_sw);

	/* Do not leave the port in device mode; replugging connects it again */
	sts = tcss_status(ar);
	if (ar->tcss_touched && sts != ~0U &&
	    (sts & IOM_PORT_CONNECTED) && (sts & IOM_PORT_UFP))
		tcss_disconnect(ar);

	tcss_power_put(ar);
}

/* ------------------------------------------------------------------------ */

static void xdci_show(struct seq_file *s, struct pci_dev *xdci)
{
	u32 state, req, cfg5;

	if (!xdci)
		return;

	xdci_read_pmu(xdci, &state, &req, &cfg5);
	seq_printf(s, "xdci %s: PMU usb2 D%lu usb3 D%lu requested D%lu (%#010x %#010x %#010x)\n",
		   pci_name(xdci), FIELD_GET(XDCI_PMU_U2CP, state),
		   FIELD_GET(XDCI_PMU_U3CP, state), FIELD_GET(XDCI_PMU_PUPS, req),
		   state, req, cfg5);
}

static int adl_role_status_show(struct seq_file *s, void *unused)
{
	struct adl_role *ar = dev_get_drvdata(s->private);
	int i;

	if (ar->pch_sw && !pm_runtime_resume_and_get(&ar->xhci->dev)) {
		seq_printf(s, "pch cfg0: %#010x (initially %#010x)\n",
			   readl(ar->drd + DUAL_ROLE_CFG0), ar->saved_cfg0);
		seq_printf(s, "pch cfg1: %#010x\n", readl(ar->drd + DUAL_ROLE_CFG1));
		pm_runtime_put(&ar->xhci->dev);
	}

	if (ar->tcss_sw) {
		for (i = 0; i < 4; i++) {
			u32 sts = readl(ar->iom + IOM_PORT_STATUS(i));

			seq_printf(s, "iom port %d: %#010x connected %d ufp %d activity %lu\n",
				   i + 1, sts, !!(sts & IOM_PORT_CONNECTED),
				   !!(sts & IOM_PORT_UFP),
				   FIELD_GET(IOM_PORT_ACTIVITY, sts));
		}
	}

	xdci_show(s, ar->tcss_xdci);
	xdci_show(s, ar->pch_xdci);

	return 0;
}

static struct dentry *adl_role_debugfs;

static void adl_role_put_pci(void *data)
{
	struct adl_role *ar = data;

	pci_dev_put(ar->tcss_xhci);
	pci_dev_put(ar->tcss_xdci);
	pci_dev_put(ar->pch_xdci);
}

static int adl_role_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct adl_role *ar;
	int tcss = -ENODEV, pch = -ENODEV;
	int ret;

	ar = devm_kzalloc(dev, sizeof(*ar), GFP_KERNEL);
	if (!ar)
		return -ENOMEM;

	ar->dev = dev;
	ar->xhci = to_pci_dev(dev->parent);
	platform_set_drvdata(pdev, ar);

	ar->tcss_xhci = pci_get_device(PCI_VENDOR_ID_INTEL,
				       PCI_DEVICE_ID_ADL_P_TCSS_XHCI, NULL);
	ar->tcss_xdci = pci_get_device(PCI_VENDOR_ID_INTEL,
				       PCI_DEVICE_ID_ADL_P_TCSS_XDCI, NULL);
	ar->pch_xdci = pci_get_device(PCI_VENDOR_ID_INTEL,
				      PCI_DEVICE_ID_ADL_P_PCH_XDCI, NULL);
	ret = devm_add_action_or_reset(dev, adl_role_put_pci, ar);
	if (ret)
		return ret;

	/* The switches are independent, keep whichever one works */
	if (enable_tcss)
		tcss = tcss_init(ar);
	if (enable_pch)
		pch = pch_init(ar);
	if (tcss && pch)
		return enable_tcss ? tcss : pch;

	debugfs_create_devm_seqfile(dev, "status", adl_role_debugfs,
				    adl_role_status_show);
	return 0;
}

static void adl_role_remove(struct platform_device *pdev)
{
	struct adl_role *ar = platform_get_drvdata(pdev);

	pch_exit(ar);
	tcss_exit(ar);
}

/* The xHCI loses its registers in S3/S4; the PMC handles TCSS by itself */
static int adl_role_resume(struct device *dev)
{
	struct adl_role *ar = dev_get_drvdata(dev);
	int ret;

	if (!ar->pch_touched)
		return 0;

	ret = pm_runtime_resume_and_get(&ar->xhci->dev);
	if (ret)
		return ret;
	ret = pch_write_cfg0(ar, ar->wanted_cfg0);
	pm_runtime_put(&ar->xhci->dev);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(adl_role_pm_ops, NULL, adl_role_resume);

static struct platform_driver adl_role_driver = {
	.driver = {
		.name = DRV_NAME,
		.pm = pm_sleep_ptr(&adl_role_pm_ops),
		/* Only bound from module init, which checks the result */
		.probe_type = PROBE_FORCE_SYNCHRONOUS,
		.suppress_bind_attrs = true,
	},
	.probe = adl_role_probe,
	.remove = adl_role_remove,
};

static const struct dmi_system_id adl_role_dmi[] = {
	{
		.matches = {
			DMI_EXACT_MATCH(DMI_SYS_VENDOR, "LENOVO"),
			DMI_EXACT_MATCH(DMI_PRODUCT_NAME, "82RF"),
		},
	},
	{ }
};

static struct platform_device *adl_role_pdev;

static int __init adl_role_init(void)
{
	struct platform_device_info info = {
		.name = DRV_NAME,
		.id = PLATFORM_DEVID_NONE,
	};
	struct pci_dev *xhci;
	int ret;

	if (!dmi_check_system(adl_role_dmi) && !force) {
		pr_err("unknown machine; check the port numbers and use force=1\n");
		return -ENODEV;
	}

	xhci = pci_get_device(PCI_VENDOR_ID_INTEL, PCI_DEVICE_ID_ADL_P_PCH_XHCI, NULL);
	if (!xhci)
		return -ENODEV;

	adl_role_debugfs = debugfs_create_dir(DRV_NAME, NULL);

	ret = platform_driver_register(&adl_role_driver);
	if (ret)
		goto err_debugfs;

	/* A child of the xHCI, so that it is resumed after it */
	info.parent = &xhci->dev;
	adl_role_pdev = platform_device_register_full(&info);
	if (IS_ERR(adl_role_pdev)) {
		ret = PTR_ERR(adl_role_pdev);
		goto err_driver;
	}

	/* Fail the modprobe when there is nothing to control */
	if (!device_is_bound(&adl_role_pdev->dev)) {
		ret = -ENODEV;
		goto err_device;
	}

	pci_dev_put(xhci);	/* the child holds its own reference */
	return 0;

err_device:
	platform_device_unregister(adl_role_pdev);
err_driver:
	platform_driver_unregister(&adl_role_driver);
err_debugfs:
	debugfs_remove(adl_role_debugfs);
	pci_dev_put(xhci);
	return ret;
}
module_init(adl_role_init);

static void __exit adl_role_exit(void)
{
	/* First, as the status file uses the device's data */
	debugfs_remove(adl_role_debugfs);
	platform_device_unregister(adl_role_pdev);
	platform_driver_unregister(&adl_role_driver);
}
module_exit(adl_role_exit);

MODULE_DESCRIPTION("Intel Alder Lake-P USB role switches");
MODULE_LICENSE("GPL");
