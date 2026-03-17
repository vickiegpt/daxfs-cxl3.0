# DaxFS Kernel Module Makefile

obj-m += daxfs.o
daxfs-objs := daxfs_main.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

# Default target
all: module tools

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

tools: tools/mkdaxfs tools/daxfs-inspect tools/daxfs-test

tools/mkdaxfs: tools/mkdaxfs.c daxfs.h
	gcc -O2 -Wall -mno-avx -mno-avx2 -o $@ $<

tools/daxfs-inspect: tools/daxfs-inspect.c daxfs.h
	gcc -O2 -Wall -mno-avx -mno-avx2 -o $@ $<

tools/daxfs-test: tools/daxfs-test.c daxfs.h
	gcc -O2 -Wall -mno-avx -mno-avx2 -o $@ $< -lpthread

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f tools/mkdaxfs tools/daxfs-inspect tools/daxfs-test

install: module
	$(MAKE) -C $(KDIR) M=$(PWD) modules_install
	depmod -a

load: module
	insmod daxfs.ko

unload:
	rmmod daxfs 2>/dev/null || true

.PHONY: all module tools clean install load unload
