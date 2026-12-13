# SPDX-License-Identifier: GPL-2.0-only
# Intel CVS driver from the linux-media series "media: i2c: cvs: Add Intel CVS driver" (v5,
# 2026-05-27), with several sensors per bridge (video mux) for designs like the Lattice NX33.
obj-m := intel_cvs.o
intel_cvs-y := core.o v4l2.o
# our ipu-bridge.h (shared-bridge fields) instead of the kernel's
NOSTDINC_FLAGS += -I$(src)/../include
