obj-y += teleport_express.o


obj-m += express_cdev.o

obj-m += express_touchscreen.o

obj-m += express_keyboard.o

obj-m += express_battery.o



KERNELDIR := ***


all:
	make -C $(KERNELDIR) M=$(PWD) -Wdeclaration-after-statement -Werror -Wfatal-errors modules
clean:
	make -C $(KERNELDIR) M=$(PWD) clean
