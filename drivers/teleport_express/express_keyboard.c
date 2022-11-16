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

#include <linux/kernel.h>
#include <linux/input.h>

#include <linux/delay.h>

#include <linux/slab.h>

#define DEBUG_HEAD "express_keyboard "

#include <linux/teleport_express.h>

#define MAX_KEY_CODE 128

typedef struct Keyboard_Data {
	bool key[MAX_KEY_CODE];
	bool key_is_refresh[MAX_KEY_CODE];
} __attribute__((packed, aligned(4))) Keyboard_Data;

typedef struct Keyboard_Dev_Info {
	Express_Status_Info status_info;

	struct input_dev *input;

	Keyboard_Data *data;

} Keyboard_Dev_Info;

static Keyboard_Dev_Info static_dev_info;

static const struct Express_Dev express_keyboard_driver;

static int express_keyboard_open(struct input_dev *dev)
{
	int sleep_cnt = 0;
	if (static_dev_info.status_info.irq_enable) {
		return 0;
	}

	static_dev_info.status_info.irq_enable = true;
	while (atomic_cmpxchg((atomic_t *)&(static_dev_info.status_info.irq_cnt),
			      0, 1) != 0 &&
	       sleep_cnt < 1000) {
		msleep(10);
		sleep_cnt++;
	}

	printk("open keyboard %d sleep_cnt %d",
	       static_dev_info.status_info.irq_cnt, sleep_cnt);
	if (sleep_cnt >= 1000) {
		return -EFAULT;
	}

	register_teleport_irq(&(static_dev_info.status_info), NULL);

	return 0;
}

static void express_keyboard_close(struct input_dev *dev)
{
	static_dev_info.status_info.irq_enable = false;
	release_all_teleport_irq(&(static_dev_info.status_info), NULL);
	printk("close keyboard");
}

/**
 * @brief 初始化用于对外提供交互的字符设备
 * 
 */
static void express_keyboard_init(void)
{
	struct input_dev *input = input_allocate_device();
	int err = -ENOMEM;
	int i = 1;

	express_status_info_init(&(static_dev_info.status_info));

	static_dev_info.status_info.dev = &express_keyboard_driver;
	static_dev_info.status_info.unique_id = 0;

	input->name = "Express Keyboard";

	// input->id.bustype = BUS_VIRTUAL;
	// input->id.vendor = 0x56a;
	// input->id.version = features.fw_version;
	// input->dev.parent = &client->dev;
	input->open = express_keyboard_open;
	input->close = express_keyboard_close;

	__set_bit(EV_KEY, input->evbit);
	__set_bit(EV_REP, input->evbit);

	for (i = 1; i < MAX_KEY_CODE; i++) {
		__set_bit(i, input->keybit);
	}

	err = input_register_device(input);

	printk(DEBUG_HEAD "register keyboard device err %d", err);

	static_dev_info.input = input;
	static_dev_info.data = kzalloc(sizeof(Keyboard_Data), GFP_KERNEL);

	register_teleport_DMA_buffer(&(static_dev_info.status_info),
				     (char *)static_dev_info.data,
				     sizeof(Keyboard_Data), KERNEL_DATA_TYPE);
}

static void express_keyboard_remove(void)
{
	input_unregister_device(static_dev_info.input);
	input_free_device(static_dev_info.input);

	release_teleport_DMA_buffer((char *)static_dev_info.data,
				    sizeof(Keyboard_Data), KERNEL_DATA_TYPE);

	kfree(static_dev_info.data);
	static_dev_info.data = NULL;
	static_dev_info.input = NULL;

	printk("express_keyboard_remove");
}

static void express_keyboard_irq_handle(Express_Status_Info *info,
					int buf_index, int buf_len,
					void *private_data)
{
	int i = 0;
	if (!static_dev_info.status_info.irq_enable) {
		return;
	}
	// printk("express_keyboard_irq_handle");

	for (i = 1; i < MAX_KEY_CODE; i++) {
		if (static_dev_info.data->key_is_refresh[i]) {
			input_event(static_dev_info.input, EV_KEY, i,
				    static_dev_info.data->key[i]);
		}
	}
	input_sync(static_dev_info.input);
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