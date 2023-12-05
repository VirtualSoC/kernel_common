obj-y += teleport_express.o

obj-m += express_gpu.o

obj-m += express_touchscreen.o

obj-m += express_keyboard.o

obj-m += express_battery.o

obj-m += express_accel.o

obj-m += express_gyro.o

obj-m += express_gps.o

obj-m += express_mic.o

# obj-m += express_wifi.o
# obj-m += express_net.o

obj-m += express_bridge.o

obj-m += express_camera.o

obj-m += express_sync.o

obj-m += express_codec.o

obj-m += express_mem.o

KERNELDIR := ***


all:
	make -C $(KERNELDIR) M=$(PWD) -Wdeclaration-after-statement -Werror -Wfatal-errors modules
clean:
	make -C $(KERNELDIR) M=$(PWD) clean
