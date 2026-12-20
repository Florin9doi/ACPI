// SPDX-License-Identifier: GPL-2.0
/*
 * Diagnostic helper: deliver lost interrupts of the Alder Lake-P TCSS xDCI.
 *
 * On the Lenovo 82RF 00:0d.1 has events pending, but its legacy interrupt
 * never reaches the CPU, so dwc3 cannot see a host. Poll the dwc3 event
 * counter and run the interrupt handlers by hand when it is not empty.
 */

#include <linux/hrtimer.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/module.h>
#include <linux/pci.h>

#define XDCI_DEVICE_ID		0x460e

#define DWC3_GEVNTSIZ0		0xc408
#define  GEVNTSIZ_INTMASK	BIT(31)
#define DWC3_GEVNTCOUNT0	0xc40c
#define  GEVNTCOUNT_MASK	0xfffc
#define DWC3_DEVTEN		0xc708

static unsigned int interval_us = 500;
module_param(interval_us, uint, 0444);
MODULE_PARM_DESC(interval_us, "Polling interval in microseconds (default: 500)");

static unsigned long delivered;
module_param(delivered, ulong, 0444);
MODULE_PARM_DESC(delivered, "Number of interrupts delivered by polling (read only)");

static struct pci_dev *xdci;
static void __iomem *regs;
static struct hrtimer timer;

static enum hrtimer_restart xdci_poll(struct hrtimer *t)
{
	u32 devten = readl(regs + DWC3_DEVTEN);
	u32 size = readl(regs + DWC3_GEVNTSIZ0);
	u32 count = readl(regs + DWC3_GEVNTCOUNT0);

	/* Skip if powered down, no gadget, or the irq thread is running */
	if (devten && devten != ~0U && count != ~0U &&
	    (count & GEVNTCOUNT_MASK) && !(size & GEVNTSIZ_INTMASK)) {
		if (!generic_handle_irq(xdci->irq))
			delivered++;
	}

	hrtimer_forward_now(t, us_to_ktime(interval_us));
	return HRTIMER_RESTART;
}

static int __init xdci_poll_init(void)
{
	if (interval_us < 100)
		return -EINVAL;

	xdci = pci_get_device(PCI_VENDOR_ID_INTEL, XDCI_DEVICE_ID, NULL);
	if (!xdci)
		return -ENODEV;

	/* Claimed by dwc3, so map without requesting */
	regs = ioremap(pci_resource_start(xdci, 0), 0x10000);
	if (!regs) {
		pci_dev_put(xdci);
		return -ENOMEM;
	}

	pci_info(xdci, "polling events for irq %d every %u us\n",
		 xdci->irq, interval_us);

	/* Interrupt handlers must run in hard interrupt context */
	hrtimer_setup(&timer, xdci_poll, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	hrtimer_start(&timer, us_to_ktime(interval_us), HRTIMER_MODE_REL_HARD);
	return 0;
}
module_init(xdci_poll_init);

static void __exit xdci_poll_exit(void)
{
	hrtimer_cancel(&timer);
	pci_info(xdci, "delivered %lu interrupts by polling\n", delivered);
	iounmap(regs);
	pci_dev_put(xdci);
}
module_exit(xdci_poll_exit);

MODULE_DESCRIPTION("Poll for lost Alder Lake-P TCSS xDCI interrupts");
MODULE_LICENSE("GPL");
