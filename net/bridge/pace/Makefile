# SPDX-License-Identifier: GPL-2.0
#
# PACE Driver (out-of-tree module).
# Build bridge.ko from ../ first so that br_pace_register/unregister are
# resolved from ../Module.symvers. See PACE.md at the repository root.

ifneq ($(KERNELRELEASE),)

obj-m		:= pace.o
pace-y		:= pace_driver.o
KBUILD_EXTRA_SYMBOLS := $(src)/../Module.symvers

else

KDIR	?= /lib/modules/$(shell uname -r)/build
PWD	:= $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) KBUILD_EXTRA_SYMBOLS=$(PWD)/../Module.symvers modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean

endif
