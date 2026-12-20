// SPDX-License-Identifier: GPL-2.0+
/*
 * USB role switch for the Type-C port of Intel Alder Lake-P, for firmware which
 * does not describe it in ACPI (written for the Lenovo 82RF).
 *
 * The mux is owned by the PMC/IOM firmware and is controlled with PMC IPC command
 * 0xa7, as done by drivers/usb/typec/mux/intel_pmc_mux.c and by coreboot's
 * soc/intel/common/block/tcss. In the device role the USB2 lines of the port go
 * to the device controller in the PCH, 00:14.1. Both that one and 00:0d.1 in the
 * CPU are powered up: 14.1 only sees a host after 0d.1 was started (xdci.sh).
 *
 * Probing only reads registers. Hardware is modified when a role is written.
 * The version with the other controllers and switches is in research/.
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
#define  PMC_RESP2_FAILURE		BIT(0)
#define  PMC_RESP2_FATAL		BIT(1)

#define SWITCH_TIMEOUT_US		(1000 * USEC_PER_MSEC)

static bool force;
module_param(force, bool, 0444);
MODULE_PARM_DESC(force, "Load on machines other than the Lenovo 82RF");

static unsigned int usb3_port = 1;
module_param(usb3_port, uint, 0444);
MODULE_PARM_DESC(usb3_port, "TCSS SuperSpeed port of the connector, 1-4 (default: 1)");

static unsigned int usb2_port = 7;
module_param(usb2_port, uint, 0444);
MODULE_PARM_DESC(usb2_port, "PCH USB2 port of the same connector, 1-10 (default: 7)");

struct adl_role {
	struct device *dev;
	struct pci_dev *xhci;		/* 00:0d.0, powers the port */
	struct pci_dev *xdci;		/* 00:14.1 */
	struct pci_dev *cpu_xdci;	/* 00:0d.1 */
	struct usb_role_switch *sw;
	struct intel_scu_ipc_dev *ipc;
	void __iomem *iom;
	bool touched;
	bool powered;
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
 * The Type-C port is powered by an ACPI power resource of the xHCI in the CPU.
 * Keep that awake in device mode.
 */
static int tcss_power_get(struct adl_role *ar)
{
	int ret;

	if (ar->powered)
		return 0;

	ret = pm_runtime_resume_and_get(&ar->xhci->dev);
	if (ret)
		return ret;

	ar->powered = true;
	return 0;
}

static void tcss_power_put(struct adl_role *ar)
{
	if (ar->powered)
		pm_runtime_put(&ar->xhci->dev);
	ar->powered = false;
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

		ar->touched = true;
		ret = tcss_disconnect(ar);
		if (ret)
			return ret;
	}

	if (role == USB_ROLE_NONE)
		return 0;

	ar->touched = true;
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
		xdci_pmu_d0(ar, ar->cpu_xdci);
		xdci_pmu_d0(ar, ar->xdci);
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

	ret = tcss_map_iom(ar);
	if (ret)
		return ret;

	ret = tcss_get_ipc(ar);
	if (ret)
		return ret;

	sw = usb_role_switch_register(ar->dev, &desc);
	if (IS_ERR(sw))
		return PTR_ERR(sw);

	ar->sw = sw;
	return 0;
}

static void tcss_exit(struct adl_role *ar)
{
	u32 sts;

	if (!ar->sw)
		return;

	usb_role_switch_unregister(ar->sw);

	/* Do not leave the port in device mode; replugging connects it again */
	sts = tcss_status(ar);
	if (ar->touched && sts != ~0U &&
	    (sts & IOM_PORT_CONNECTED) && (sts & IOM_PORT_UFP))
		tcss_disconnect(ar);

	tcss_power_put(ar);
}

/* ------------------------------------------------------------------------ */

static void xdci_show(struct seq_file *s, struct pci_dev *xdci)
{
	u32 state, req, cfg5;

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

	for (i = 0; i < 4; i++) {
		u32 sts = readl(ar->iom + IOM_PORT_STATUS(i));

		seq_printf(s, "iom port %d: %#010x connected %d ufp %d activity %lu\n",
			   i + 1, sts, !!(sts & IOM_PORT_CONNECTED),
			   !!(sts & IOM_PORT_UFP),
			   FIELD_GET(IOM_PORT_ACTIVITY, sts));
	}
	xdci_show(s, ar->cpu_xdci);
	xdci_show(s, ar->xdci);

	return 0;
}

static struct dentry *adl_role_debugfs;

static void adl_role_put_pci(void *data)
{
	pci_dev_put(data);
}

static int adl_role_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct adl_role *ar;
	int ret;

	ar = devm_kzalloc(dev, sizeof(*ar), GFP_KERNEL);
	if (!ar)
		return -ENOMEM;

	ar->dev = dev;
	ar->xhci = to_pci_dev(dev->parent);
	platform_set_drvdata(pdev, ar);

	ar->xdci = pci_get_device(PCI_VENDOR_ID_INTEL,
				  PCI_DEVICE_ID_ADL_P_PCH_XDCI, NULL);
	if (!ar->xdci)
		return dev_err_probe(dev, -ENODEV, "PCH xDCI is disabled\n");
	ret = devm_add_action_or_reset(dev, adl_role_put_pci, ar->xdci);
	if (ret)
		return ret;

	ar->cpu_xdci = pci_get_device(PCI_VENDOR_ID_INTEL,
				      PCI_DEVICE_ID_ADL_P_TCSS_XDCI, NULL);
	if (!ar->cpu_xdci)
		return dev_err_probe(dev, -ENODEV,
				     "CPU xDCI (00:0d.1) is disabled, the port needs it\n");
	ret = devm_add_action_or_reset(dev, adl_role_put_pci, ar->cpu_xdci);
	if (ret)
		return ret;

	ret = tcss_init(ar);
	if (ret)
		return ret;

	debugfs_create_devm_seqfile(dev, "status", adl_role_debugfs,
				    adl_role_status_show);
	return 0;
}

static void adl_role_remove(struct platform_device *pdev)
{
	tcss_exit(platform_get_drvdata(pdev));
}

static struct platform_driver adl_role_driver = {
	.driver = {
		.name = DRV_NAME,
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

	xhci = pci_get_device(PCI_VENDOR_ID_INTEL, PCI_DEVICE_ID_ADL_P_TCSS_XHCI, NULL);
	if (!xhci) {
		pr_err("the CPU xHCI (00:0d.0) is disabled\n");
		return -ENODEV;
	}

	adl_role_debugfs = debugfs_create_dir(DRV_NAME, NULL);

	ret = platform_driver_register(&adl_role_driver);
	if (ret)
		goto err_debugfs;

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

MODULE_DESCRIPTION("Intel Alder Lake-P USB role switch");
MODULE_LICENSE("GPL");
