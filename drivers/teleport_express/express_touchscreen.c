/**
 * @file express_touchscreen.c
 * @author gaodi (gaodi.sec@qq.com)
 * @brief 
 * @version 0.1
 * @date 2022-11-04
 * 
 * @copyright Copyright (c) 2022
 * 
 */
// #define DEBUG

#include <linux/kernel.h>
#include <linux/input.h>
#include <linux/input/mt.h>

#include <linux/delay.h>

#include <linux/slab.h>

#define DEBUG_HEAD "express_touchscreen "

#include <linux/teleport_express.h>

#include "express_device.h"

typedef struct Touchscreen_Prop
{
    int count;
    int width;
    int height;
} __attribute__((packed, aligned(4))) Touchscreen_Prop;

typedef struct Touchscreen_Data {
	int touch_x[10];
	int touch_y[10];
	int is_touched[10];
	int touch_cnt;
} __attribute__((packed, aligned(4))) Touchscreen_Data;

typedef struct Touchscreen_Dev_Info {
	Express_Status_Info status_info;
	char name[32];
	char phys[32];
	struct input_dev *input;
	Touchscreen_Data *data;
} Touchscreen_Dev_Info;

static Touchscreen_Prop static_prop;

static const struct Express_Dev express_touchscreen_driver;

static int express_touchscreen_open(struct input_dev *dev)
{
	Touchscreen_Dev_Info *dev_info = (Touchscreen_Dev_Info *)input_get_drvdata(dev);

	if (dev_info->status_info.irq_enable) {
		pr_err("open touchscreen error : open again! %d",
		       dev_info->status_info.irq_is_set);
		return 0;
	}

	dev_info->status_info.irq_enable = true;
	if (dev_info->status_info.irq_is_set == 1) {
		pr_err("open touchscreen warning: irq_is_set == 1! Was the previous close unclean?");
	}

	atomic_set((atomic_t *)&(dev_info->status_info.irq_is_set), 1);

	pr_debug("open touchscreen id %lld", dev_info->status_info.unique_id);

	register_teleport_irq(&(dev_info->status_info), NULL);

	return 0;
}

static void express_touchscreen_close(struct input_dev *dev)
{
	Touchscreen_Dev_Info *dev_info = (Touchscreen_Dev_Info *)input_get_drvdata(dev);

	if (!dev_info->status_info.irq_enable) {
		pr_err("close touchscreen error : close again!");
		return;
	}
	dev_info->status_info.irq_enable = false;
	release_all_teleport_irq(&(dev_info->status_info), NULL);

	int sleep_cnt = 0;
	while (dev_info->status_info.irq_is_set == 1 &&
	       sleep_cnt < 100) {
		msleep(10);
		sleep_cnt++;
	}

	if (sleep_cnt >= 100) {
		pr_err("warning: close touchscreen wait for irq_is_set == 0 too long!");
		atomic_set((atomic_t *)&(dev_info->status_info.irq_is_set), 0);
	}

	pr_debug("close touchscreen id %lld irq %d",
		 dev_info->status_info.unique_id, dev_info->status_info.irq_is_set);
}

static void add_touchscreen_driver(struct device *parent, int id)
{
	struct input_dev *input = input_allocate_device();
	int err = -ENOMEM;
	Touchscreen_Dev_Info *dev_info;

	dev_info = kzalloc(sizeof(Touchscreen_Dev_Info), GFP_KERNEL);

	express_status_info_init(&(dev_info->status_info),
				 &express_touchscreen_driver);

	pr_debug(DEBUG_HEAD "create device idx %d", id);

	dev_info->status_info.unique_id = id;

	snprintf(dev_info->name, sizeof(dev_info->name), "Express Touchscreen %d", id);
	snprintf(dev_info->phys, sizeof(dev_info->phys), "teleport-express/touch%d", id);

	input->name = dev_info->name;
	input->phys = dev_info->phys;
	input->uniq = dev_info->phys;
	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x1234;
	input->id.product = 0x0001;
	input->id.version = 0x0100;
	input->dev.parent = parent;

	input->open = express_touchscreen_open;
	input->close = express_touchscreen_close;

	if (static_prop.count == 0) {
		get_teleport_input_device_prop(&(dev_info->status_info),
					       (char *)&static_prop,
					       sizeof(Touchscreen_Prop),
					       VKERNEL_DATA_TYPE);

		pr_debug(DEBUG_HEAD "id %d count %d width %d height %d", 
					id,
					static_prop.count, 
					static_prop.width,
					static_prop.height);

		if (static_prop.count == 0) {
			pr_err(DEBUG_HEAD "touchscreen get static_prop error");
		}
	}

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, static_prop.width, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, static_prop.height, 0, 0);

	input_mt_init_slots(input, 10, INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);

	input_set_drvdata(input, dev_info);
	err = input_register_device(input);

	pr_debug(DEBUG_HEAD "register device err %d", err);

	dev_info->input = input;
	dev_info->data = kzalloc(sizeof(Touchscreen_Data), GFP_KERNEL);

	register_teleport_DMA_buffer(&(dev_info->status_info),
				     (char *)dev_info->data,
				     sizeof(Touchscreen_Data),
				     KERNEL_DATA_TYPE);
}

/**
 * @brief 初始化触摸屏设备 
 * 
 * @param parent 挂载触摸屏的设备
 */
static void express_touchscreen_init(struct device *parent)
{
	int i;

	// at least one touchscreen
	add_touchscreen_driver(parent, 0);

	for (i = 1; i < static_prop.count; i++) {
		add_touchscreen_driver(parent, i);
	}

	register_teleport_sync();
}

static void express_touchscreen_remove(void)
{
	pr_debug(DEBUG_HEAD "express_keyboard_remove");
}

void handle_touchscreen_hotplug(int id)
{
	if (id >= static_prop.count) {
		// only add at most one device
		add_touchscreen_driver(NULL, static_prop.count);
		static_prop.count++;
	}
}
EXPORT_SYMBOL(handle_touchscreen_hotplug);

void display_hotplug_notify(int id)
{
	handle_touchscreen_hotplug(id);
	handle_keyboard_hotplug(id);

	handle_display_hotplug(id);
}
EXPORT_SYMBOL(display_hotplug_notify);

static void express_touchscreen_irq_handle(Express_Status_Info *info,
					   int buf_index, int buf_len,
					   void *private_data)
{
	Touchscreen_Dev_Info *dev_info;

	if (info == NULL) {
		return;
	}

	dev_info = container_of(info, Touchscreen_Dev_Info, status_info);

	int i = 0;
	pr_debug(DEBUG_HEAD
		 "get touch data id %lld x %d y %d is_touched %d index %d buf_len %d",
		 dev_info->status_info.unique_id,
		 dev_info->data->touch_x[0],
		 dev_info->data->touch_y[0],
		 dev_info->data->is_touched[0], buf_index, buf_len);

	if (buf_index >= static_prop.count) {
		display_hotplug_notify(buf_index);
		return;
	}

	if (!dev_info->status_info.irq_enable) {
		return;
	}

	for (i = 0; i < dev_info->data->touch_cnt; i++) {
		if (!dev_info->data->is_touched[i])
			continue;

		input_mt_slot(dev_info->input, i);
		input_mt_report_slot_state(dev_info->input,
					   MT_TOOL_FINGER, true);
		input_event(dev_info->input, EV_ABS, ABS_MT_POSITION_X,
			    dev_info->data->touch_x[i]);
		input_event(dev_info->input, EV_ABS, ABS_MT_POSITION_Y,
			    dev_info->data->touch_y[i]);
	}

	input_mt_sync_frame(dev_info->input);
	input_sync(dev_info->input);

	// input_report_key(dev_info->input, BTN_TOUCH,
	// 		 dev_info->data->is_touched[0]);

	// input_report_abs(dev_info->input, ABS_X,
	// 		 dev_info->data->touch_x[0]);
	// input_report_abs(dev_info->input, ABS_Y,
	// 		 dev_info->data->touch_y[0]);

	// if (type->max_press)
	// 	input_report_abs(usbtouch->input, ABS_PRESSURE, usbtouch->press);
	// input_sync(dev_info->input);
}

static const struct Express_Dev express_touchscreen_driver = {
	.device_id = EXPRESS_TOUCHSCREEN_DEVICE_ID,
	.type = 1,
	.name = "express_touchscreen",
	.probe = express_touchscreen_init,
	.remove = express_touchscreen_remove,
	.irq_handle = express_touchscreen_irq_handle,

};

module_express_driver(express_touchscreen_driver);
MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DESCRIPTION("express touchscreen driver");
MODULE_LICENSE("GPL");