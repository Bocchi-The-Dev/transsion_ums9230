# SPDX-License-Identifier: GPL-2.0
subdir-ccflags-y += -I$(src)

obj-$(CONFIG_SPRD_MODEM_DEBUG) += mipiserdes_base.o
mipiserdes_base-objs := core.o \
			sysfs.o \
			serdes.o

obj-$(CONFIG_SPRD_MIPI_LOG_R5P1) += qogirl6/
