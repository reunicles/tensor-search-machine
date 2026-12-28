# SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause
# make                      build for the running kernel
# make KDIR=/path/to/linux  build for another one (6.19 or later)
obj-m := tensor_search.o
KDIR ?= /lib/modules/$(shell uname -r)/build
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
