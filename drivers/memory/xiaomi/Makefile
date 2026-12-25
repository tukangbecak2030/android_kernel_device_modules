# SPDX-License-Identifier: GPL-2.0
ccflags-y += -I$(DEVICE_MODULES_PATH)/drivers/ufs/
ccflags-y += -I$(DEVICE_MODULES_PATH)/drivers/ufs/vendor/

obj-$(CONFIG_XIAOMI_MI_MEMORY) += mi-memory.o

mi-memory-y += memory_debugfs.o
mi-memory-y += ufs_info.o
mi-memory-y += dram_info.o
