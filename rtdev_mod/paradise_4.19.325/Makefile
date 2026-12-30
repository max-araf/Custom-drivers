# SPDX-License-Identifier: GPL-2.0
# Paradise driver — Linux 4.19.325 ARM64 (Non-GKI) out-of-tree module
#
# Mirrors the working Custom-drivers invocation:
#   make -C <kernel> O=<out> ARCH=arm64 CC=<clang> M=<this dir> modules
KDIR       ?= /home/runner/work/Custom-drivers/Custom-drivers/kernel
OUT        ?= /home/runner/work/Custom-drivers/Custom-drivers/out
ARCH       ?= arm64
CC_TOOL    ?= clang
LD_TOOL    ?= ld.lld
AR_TOOL    ?= llvm-ar
NM_TOOL    ?= llvm-nm
OBJCOPY_TOOL ?= llvm-objcopy
OBJDUMP_TOOL ?= llvm-objdump
STRIP_TOOL ?= llvm-strip

all:
	$(MAKE) -C $(KDIR) O=$(OUT) ARCH=$(ARCH) \
		CC=$(CC_TOOL) LD=$(LD_TOOL) AR=$(AR_TOOL) NM=$(NM_TOOL) \
		OBJCOPY=$(OBJCOPY_TOOL) OBJDUMP=$(OBJDUMP_TOOL) STRIP=$(STRIP_TOOL) \
		M=$(CURDIR) modules

modules: all

clean:
	$(MAKE) -C $(KDIR) O=$(OUT) ARCH=$(ARCH) M=$(CURDIR) clean

.PHONY: all modules clean
