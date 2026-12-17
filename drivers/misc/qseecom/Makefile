# SPDX-License-Identifier: GPL-2.0-only
obj-$(CONFIG_QSEECOM) += qseecom_drv.o
qseecom_drv-y := qseecom.o mem_buf_compat.o
qseecom_drv-$(CONFIG_QSEECOM_COMPAT) += qseecom_32bit_impl.o
ccflags-y += -I$(srctree)/include/uapi/linux
