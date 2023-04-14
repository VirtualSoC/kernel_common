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

typedef struct Touchscreen_Prop {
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

	struct input_dev *input;

	Touchscreen_Data *data;

} Touchscreen_Dev_Info;

static Touchscreen_Dev_Info static_dev_info;

static Touchscreen_Prop static_prop;

static const struct Express_Dev express_touchscreen_driver;

static int express_touchscreen_open(struct input_dev *dev)
{
	int sleep_cnt = 0;
	if (static_dev_info.status_info.irq_enable) {
		pr_err("open touchscreen error : open again! %d",
	       static_dev_info.status_info.irq_is_set);
		return 0;
	}

	static_dev_info.status_info.irq_enable = true;
	while (atomic_cmpxchg((atomic_t *)&(static_dev_info.status_info.irq_is_set),
			      0, 1) != 0 &&
	       sleep_cnt < 1000) {
		msleep(10);
		sleep_cnt++;
	}

	pr_debug("open touchscreen %d sleep_cnt %d",
	       static_dev_info.status_info.irq_is_set, sleep_cnt);
	if (sleep_cnt >= 1000) {
		pr_err("open touchscreen error : wait for irq_is_set==0 too long !");
		return -EFAULT;
	}

	register_teleport_irq(&(static_dev_info.status_info), NULL);

	return 0;
}

static void express_touchscreen_close(struct input_dev *dev)
{
	if (!static_dev_info.status_info.irq_enable) {
		pr_err("open touchscreen error : close again!");
		return;
	}
	static_dev_info.status_info.irq_enable = false;
	release_all_teleport_irq(&(static_dev_info.status_info), NULL);
	pr_debug("close touchscreen %d", static_dev_info.status_info.irq_is_set);
}

/**
 * @brief 初始化触摸屏设备 
 * 
 * @param parent 挂载触摸屏的设备
 */
static void express_touchscreen_init(struct device *parent)
{
	struct input_dev *input = input_allocate_device();
	int err = -ENOMEM;

	express_status_info_init(&(static_dev_info.status_info),
				 &express_touchscreen_driver);

	pr_debug(DEBUG_HEAD "register device start");

	input->name = "Express Touchscreen";

	// input->id.bustype = BUS_VIRTUAL;
	// input->id.vendor = 0x56a;
	// input->id.version = features.fw_version;
	// input->dev.parent = &client->dev;
	input->open = express_touchscreen_open;
	input->close = express_touchscreen_close;

	// input->evbit[0] |= BIT_MASK(EV_KEY) | BIT_MASK(EV_ABS);
	// __set_bit(EV_KEY, input->evbit);
	// __set_bit(EV_ABS, input->evbit);

	// __set_bit(INPUT_PROP_DIRECT, input->propbit);
	// __set_bit(BTN_TOUCH, input->keybit);

	//静态全局地址为虚拟地址
	get_teleport_input_device_prop(&(static_dev_info.status_info),
				       (char *)&static_prop,
				       sizeof(Touchscreen_Prop),
				       VKERNEL_DATA_TYPE);

	// input->keybit[BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH);

	pr_debug(DEBUG_HEAD "width %d height %d", static_prop.width,
	       static_prop.height);

	input_set_abs_params(input, ABS_MT_POSITION_X, 0, static_prop.width, 0,
			     0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, static_prop.height, 0,
			     0);

	// input_set_abs_params(input, ABS_X, 0, static_prop.width, 0, 0);
	// input_set_abs_params(input, ABS_Y, 0, static_prop.height, 0, 0);
	// input_set_abs_params(input, ABS_PRESSURE,
	// 		     0, features.pressure_max, 0, 0);

	input_mt_init_slots(input, 10, INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);

	err = input_register_device(input);

	pr_debug(DEBUG_HEAD "register device err %d", err);

	static_dev_info.input = input;
	static_dev_info.data = kzalloc(sizeof(Touchscreen_Data), GFP_KERNEL);

	register_teleport_DMA_buffer(&(static_dev_info.status_info),
				     (char *)static_dev_info.data,
				     sizeof(Touchscreen_Data),
				     KERNEL_DATA_TYPE);
	register_teleport_sync();
}

static void express_touchscreen_remove(void)
{
	input_unregister_device(static_dev_info.input);
	input_free_device(static_dev_info.input);

	release_teleport_DMA_buffer((char *)static_dev_info.data,
				    sizeof(Touchscreen_Data), KERNEL_DATA_TYPE);

	kfree(static_dev_info.data);
	static_dev_info.data = NULL;
	static_dev_info.input = NULL;

	pr_debug(DEBUG_HEAD "express_keyboard_remove");
}

static void express_touchscreen_irq_handle(Express_Status_Info *info,
					   int buf_index, int buf_len,
					   void *private_data)
{
	int i = 0;
	pr_debug(DEBUG_HEAD
	       "get touch data x %d y %d is_touched %d index %d buf_len %d",
	       static_dev_info.data->touch_x[0],
	       static_dev_info.data->touch_y[0],
	       static_dev_info.data->is_touched[0], buf_index, buf_len);

	if (!static_dev_info.status_info.irq_enable) {
		return;
	}

	for (i = 0; i < static_dev_info.data->touch_cnt; i++) {
		if (!static_dev_info.data->is_touched[i])
			continue;

		input_mt_slot(static_dev_info.input, i);
		input_mt_report_slot_state(static_dev_info.input,
					   MT_TOOL_FINGER, true);
		input_event(static_dev_info.input, EV_ABS, ABS_MT_POSITION_X,
			    static_dev_info.data->touch_x[i]);
		input_event(static_dev_info.input, EV_ABS, ABS_MT_POSITION_Y,
			    static_dev_info.data->touch_y[i]);
	}

	input_mt_sync_frame(static_dev_info.input);
	input_sync(static_dev_info.input);

	// input_report_key(static_dev_info.input, BTN_TOUCH,
	// 		 static_dev_info.data->is_touched[0]);

	// input_report_abs(static_dev_info.input, ABS_X,
	// 		 static_dev_info.data->touch_x[0]);
	// input_report_abs(static_dev_info.input, ABS_Y,
	// 		 static_dev_info.data->touch_y[0]);

	// if (type->max_press)
	// 	input_report_abs(usbtouch->input, ABS_PRESSURE, usbtouch->press);
	// input_sync(static_dev_info.input);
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