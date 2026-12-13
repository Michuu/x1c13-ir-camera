# Build and install the X1 Carbon Gen 13 camera modules for the running kernel (or KVER=...).
#   make            build
#   sudo make install       modules -> /lib/modules/$(KVER)/updates/x1c13-ir-camera, firmware, depmod
#   sudo make install-tools tools/x1c13_ir.py -> /usr/local/lib/x1c13-ir-camera (used by howdy/)
#   sudo make uninstall
KVER   ?= $(shell uname -r)
KDIR   ?= /lib/modules/$(KVER)/build
MODDIR ?= /lib/modules/$(KVER)/updates/x1c13-ir-camera
FWDIR  ?= /lib/firmware
LIBDIR ?= /usr/local/lib/x1c13-ir-camera
DEPMOD ?= depmod
SERIES := $(shell echo $(KVER) | cut -d. -f1-2)

# drivers/ipu6 and drivers/ipu-bridge are copies of the 6.18 in-tree drivers and replace them;
# loading them into another kernel series would mix 6.18 code into it. See README, "Kernel versions".
ifneq ($(SERIES),6.18)
ifeq ($(FORCE),)
$(error these drivers are based on Linux 6.18, the kernel is $(KVER); see README "Kernel versions" (FORCE=1 to try anyway))
endif
endif

MODULES := vd55g/vd55g.ko ipu-bridge/ipu-bridge.ko ipu6/intel-ipu6.ko ipu6/intel-ipu6-isys.ko cvs/intel_cvs.ko

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR)/drivers/vd55g modules
	$(MAKE) -C $(KDIR) M=$(CURDIR)/drivers/ipu-bridge modules
	$(MAKE) -C $(KDIR) M=$(CURDIR)/drivers/ipu6 CONFIG_VIDEO_INTEL_IPU6=m modules
	$(MAKE) -C $(KDIR) M=$(CURDIR)/drivers/cvs modules

install: all
	install -d $(MODDIR)
	install -m 644 $(addprefix drivers/,$(MODULES)) $(MODDIR)/
	install -d $(FWDIR)
	install -m 644 firmware/vd55g0-cut1.bin firmware/vd55g0-cut2.bin $(FWDIR)/
	$(DEPMOD) -a $(KVER)

install-tools:
	install -d $(LIBDIR)
	install -m 644 tools/x1c13_ir.py $(LIBDIR)/

uninstall:
	rm -rf $(MODDIR) $(LIBDIR)
	rm -f $(FWDIR)/vd55g0-cut1.bin $(FWDIR)/vd55g0-cut2.bin
	$(DEPMOD) -a $(KVER)

clean:
	for d in vd55g ipu-bridge ipu6 cvs; do $(MAKE) -C $(KDIR) M=$(CURDIR)/drivers/$$d clean; done

.PHONY: all install install-tools uninstall clean
