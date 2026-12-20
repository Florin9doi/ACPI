# SPDX-License-Identifier: GPL-2.0
obj-m := adl_usb_role_switch.o xdci_irq_poll.o

KDIR ?= /lib/modules/$(shell uname -r)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all clean
