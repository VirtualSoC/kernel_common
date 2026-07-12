/**
 * @file express_keyboard.c
 * @author gaodi (gaodi.sec@qq.com)
 * @brief 
 * @version 0.1
 * @date 2022-11-14
 * 
 * @copyright Copyright (c) 2022
 * 
 */

// #define DEBUG

#include <linux/kernel.h>
#include <linux/input.h>

#include <linux/delay.h>

#include <linux/slab.h>

#define DEBUG_HEAD "express_keyboard "

#include <linux/teleport_express.h>
#include "express_device.h"

#define MAX_KEY_CODE 249

typedef struct Keyboard_Data {
	bool key[MAX_KEY_CODE];
	bool key_is_refresh[MAX_KEY_CODE];
} __attribute__((packed, aligned(4))) Keyboard_Data;

typedef struct Keyboard_Dev_Info {
	Express_Status_Info status_info;

	struct input_dev *input;
	char name[32];
	char phys[32];
	Keyboard_Data *data;

} Keyboard_Dev_Info;

static const struct Express_Dev express_keyboard_driver;
static int express_keyboard_count;

static int express_keyboard_open(struct input_dev *dev)
{
	Keyboard_Dev_Info *dev_info = (Keyboard_Dev_Info *)input_get_drvdata(dev);

	int sleep_cnt = 0;
	if (dev_info->status_info.irq_enable) {
		return 0;
	}

	dev_info->status_info.irq_enable = true;
	while (atomic_cmpxchg(
		       (atomic_t *)&(dev_info->status_info.irq_is_set), 0,
		       1) != 0 &&
	       sleep_cnt < 1000) {
		msleep(10);
		sleep_cnt++;
	}

	pr_debug("open keyboard %d sleep_cnt %d",
		 dev_info->status_info.irq_is_set, sleep_cnt);
	if (sleep_cnt >= 1000) {
		return -EFAULT;
	}

	register_teleport_irq(&(dev_info->status_info), NULL);

	return 0;
}

static void express_keyboard_close(struct input_dev *dev)
{
	Keyboard_Dev_Info *dev_info = (Keyboard_Dev_Info *)input_get_drvdata(dev);

	dev_info->status_info.irq_enable = false;
	release_all_teleport_irq(&(dev_info->status_info), NULL);
	pr_debug("close keyboard");
}

static void add_keyboard_driver(struct device *parent, int id)
{
	struct input_dev *input = input_allocate_device();
	Keyboard_Dev_Info *dev_info = kzalloc(sizeof(Keyboard_Dev_Info), GFP_KERNEL);
	int err = -ENOMEM;
	int i = 1;

	express_status_info_init(&(dev_info->status_info),
				 &express_keyboard_driver);

	dev_info->status_info.unique_id = id;

	snprintf(dev_info->name, sizeof(dev_info->name), "Express Keyboard %d", id);
	snprintf(dev_info->phys, sizeof(dev_info->phys), "teleport-express/keyboard%d", id);

	input->name = dev_info->name;
	input->phys = dev_info->phys;
	input->uniq = dev_info->phys;
	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x1234;
	input->id.product = 0x0002;
	input->id.version = 0x0100;
	input->dev.parent = parent;

	input->open = express_keyboard_open;
	input->close = express_keyboard_close;

	if (express_keyboard_count == 0) {
		get_teleport_input_device_prop(&(dev_info->status_info),
					       (char *)&express_keyboard_count,
					       sizeof(express_keyboard_count),
					       VKERNEL_DATA_TYPE);

		pr_debug(DEBUG_HEAD "id %d count %d", 
					id,
					express_keyboard_count);

		if (express_keyboard_count == 0) {
			pr_err(DEBUG_HEAD "keyboard get static_prop error");
		}
	}

	__set_bit(EV_KEY, input->evbit);
	__set_bit(EV_REP, input->evbit);

	for (i = 1; i < MAX_KEY_CODE; i++) {
		__set_bit(i, input->keybit);
	}

	input_set_drvdata(input, dev_info);
	err = input_register_device(input);

	pr_debug(DEBUG_HEAD "register keyboard device err %d", err);

	dev_info->input = input;
	dev_info->data = kzalloc(sizeof(Keyboard_Data), GFP_KERNEL);

	register_teleport_DMA_buffer(&(dev_info->status_info),
				     (char *)dev_info->data,
				     sizeof(Keyboard_Data), KERNEL_DATA_TYPE);
}

static void express_keyboard_init(struct device *parent)
{
	int i;

	// at least one keyboard
	add_keyboard_driver(parent, 0);

	for (i = 1; i < express_keyboard_count; i++) {
		add_keyboard_driver(parent, i);
	}

	register_teleport_sync();
}

static void express_keyboard_remove(void)
{
	pr_debug(DEBUG_HEAD "express_keyboard_remove");
}

void handle_keyboard_hotplug(int id)
{
	if (id >= express_keyboard_count) {
		// only add at most one device
		add_keyboard_driver(NULL, express_keyboard_count);
		express_keyboard_count++;
	}
}
EXPORT_SYMBOL(handle_keyboard_hotplug);

static void express_keyboard_irq_handle(Express_Status_Info *info,
					int buf_index, int buf_len,
					void *private_data)
{
	Keyboard_Dev_Info *dev_info;
	int i = 0;

	if (info == NULL) {
		return;
	}

	dev_info = container_of(info, Keyboard_Dev_Info, status_info);

	if (!dev_info->status_info.irq_enable) {
		return;
	}

	for (i = 1; i < MAX_KEY_CODE; i++) {
		if (dev_info->data->key_is_refresh[i]) {
			input_event(dev_info->input, EV_KEY, i,
				    dev_info->data->key[i]);
		}
	}
	input_sync(dev_info->input);
}

static const struct Express_Dev express_keyboard_driver = {
	.device_id = EXPRESS_KEYBOARD_DEVICE_ID,
	.type = 1,
	.name = "express_keyboard",
	.probe = express_keyboard_init,
	.remove = express_keyboard_remove,
	.irq_handle = express_keyboard_irq_handle,
};

module_express_driver(express_keyboard_driver);
MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DESCRIPTION("express keyboard driver");
MODULE_LICENSE("GPL");