# Makefile for SW831 PCIe Audio Driver
# 可通过 EXTRA_CFLAGS 定义 GAIN_POLL_MODE 启用轮询模式
# 例如：make EXTRA_CFLAGS=-DGAIN_POLL_MODE
obj-m := sw831_audio.o
sw831_audio-objs := sw831_pcie_audio.o sw831_pcm.o sw831_control.o sw831_es8311_mgr.o sw831_serial.o

KERNEL_DIR := /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

all:
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) clean

install:
	$(MAKE) -C $(KERNEL_DIR) M=$(PWD) modules_install
	depmod -a
