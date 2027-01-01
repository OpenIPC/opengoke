# SPDX-License-Identifier: GPL-2.0-only
ifneq ($(KERNELRELEASE),)
obj-m := hal.o hw_crypto.o media.o
hal-y := dsp.o cmd.o isp.o log.o fw.o
media-y := main.o sys.o venc.o vi.o image.o overlay.o
else
KDIR ?= /lib/modules/$(shell uname -r)/build

modules clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) $@

.PHONY: modules clean
endif
