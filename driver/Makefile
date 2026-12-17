# SPDX-License-Identifier: GPL-2.0
#
# Build rt_driver.ko against an already-prepared kernel tree.
#
#   make -C <kernel_dir> ARCH=arm64 M=$PWD modules
#
# The .ko must be built with the *same* tree + .config (+ Module.symvers) as the
# running kernel, otherwise CONFIG_MODVERSIONS and the vermagic check reject it.

obj-m += rt_driver.o

ccflags-y += -Wall
