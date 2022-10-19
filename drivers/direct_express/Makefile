obj-y := direct_express.o

KERNELDIR := /home/yoda/volume/x86-q/out/target/product/x86_64/obj/kernel/
PWD :=$(shell pwd)
ARCH=x86_64
CROSS_COMPILE=/home/yoda/volume/x86-q/prebuilts/gcc/linux-x86/x86/x86_64-linux-android-4.9/bin/x86_64-linux-android-
CC=$(CROSS_COMPILE)gcc
LD=$(CROSS_COMPILE)ld
CFLAGS_MODULE=-fno-pic

all:
	make -C $(KERNELDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) M=$(PWD) modules
clean:
	rm *.o *.ko *.mod.c *.order *.symvers
