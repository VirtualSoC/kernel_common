#include <linux/kernel.h>
#include <linux/version.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/of.h>
#include <linux/pm.h>
#include <linux/pm_runtime.h>
#include <linux/iio/iio.h>
#include <linux/iio/triggered_buffer.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/iio/buffer.h>
#include <linux/iio/sysfs.h>

#define DEBUG_HEAD "express_accel "
#include <linux/teleport_express.h>

enum {
	AXIS_X = 0,
	AXIS_Y,
	AXIS_Z,
	TEMPERATURE,
	VOLTAGE,
	ACCEL_TIMESTAMP,
};

static const struct Express_Dev express_accel_driver;

#define EXPRESS_ACCEL_CHANNEL(reg, axis)                                       \
	{                                                                      \
		.type = IIO_ACCEL, .address = reg, .modified = 1,              \
		.channel2 = IIO_MOD_##axis,                                    \
		.info_mask_separate =                                          \
			BIT(IIO_CHAN_INFO_RAW) | BIT(IIO_CHAN_INFO_CALIBBIAS), \
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE) |         \
					    BIT(IIO_CHAN_INFO_SAMP_FREQ),      \
		.scan_index = reg,                                             \
		.scan_type = {                                                 \
			.sign = 's',                                           \
			.realbits = 32,                                        \
			.storagebits = 32,                                     \
			.endianness = IIO_LE,                                  \
		},                                                             \
	}

#define EXPRESS_ACCEL_SUPPORT_CHAN(support_type, reg)                          \
	{                                                                      \
		.type = support_type, .indexed = 1, .channel = 0,              \
		.info_mask_separate =                                          \
			BIT(IIO_CHAN_INFO_RAW) | BIT(IIO_CHAN_INFO_SCALE),     \
		.info_mask_shared_by_all = 0, .address = (reg),                \
		.scan_index = (reg),                                           \
		.scan_type = {                                                 \
			.sign = 's',                                           \
			.realbits = 32,                                        \
			.storagebits = 32,                                     \
			.endianness = IIO_LE,                                  \
		},                                                             \
	}

static const struct iio_chan_spec express_accel_channels[] = {
	EXPRESS_ACCEL_CHANNEL(AXIS_X, X),
	EXPRESS_ACCEL_CHANNEL(AXIS_Y, Y),
	EXPRESS_ACCEL_CHANNEL(AXIS_Z, Z),
	EXPRESS_ACCEL_SUPPORT_CHAN(IIO_TEMP, TEMPERATURE),
	EXPRESS_ACCEL_SUPPORT_CHAN(IIO_VOLTAGE, VOLTAGE),
	IIO_CHAN_SOFT_TIMESTAMP(ACCEL_TIMESTAMP),
};

static const unsigned long express_accel_scan_masks[] = {
	BIT(AXIS_X) | BIT(AXIS_Y) | BIT(AXIS_Z) | BIT(TEMPERATURE) |
		BIT(VOLTAGE),
	0
};

typedef struct Express_Accel_Data {
	int x;
	int y;
	int z;
	int scale;
	int sample_hz;
	int temperature;
	int voltage;
	int enable;
} __attribute__((packed, aligned(4))) Express_Accel_Data;

typedef struct Express_Accel_Dev_Info {
	Express_Status_Info status_info;

	struct iio_dev *accel_dev;
	struct mutex lock;

	Express_Accel_Data *accel_dma_data;
	/*
	 * Ensure natural alignment for timestamp if present.
	 * Max length needed: 5 channels * 4 bytes each + 4 bytes padding + 8 byte ts.
	 * If fewer channels are enabled, less space may be needed, as
	 * long as the timestamp is still aligned to 8 bytes.
	 */
	__le32 buf[8] __aligned(8);
} Express_Accel_Dev_Info;

static Express_Accel_Dev_Info static_dev_info;

static void express_accel_read_worker(struct work_struct *private);

static DECLARE_WORK(express_accel_wq, express_accel_read_worker);

static void express_accel_read_worker(struct work_struct *private)
{
	Express_Accel_Data *data = iio_priv(static_dev_info.accel_dev);
	mutex_lock(&(static_dev_info.lock));
	data->x = static_dev_info.accel_dma_data->x;
	data->y = static_dev_info.accel_dma_data->y;
	data->z = static_dev_info.accel_dma_data->z;
	data->scale = static_dev_info.accel_dma_data->scale;
	data->sample_hz = static_dev_info.accel_dma_data->sample_hz;
	data->temperature = static_dev_info.accel_dma_data->temperature;
	data->voltage = static_dev_info.accel_dma_data->voltage;
	printk("express_accel_irq_handle::%d %d %d, %d, %d", data->x, data->y,
	       data->z, data->scale, data->sample_hz);
	mutex_unlock(&(static_dev_info.lock));
}

static void express_accel_enable(bool enable)
{
	Express_Accel_Data *data = iio_priv(static_dev_info.accel_dev);
	mutex_lock(&(static_dev_info.lock));
	data->enable = enable;
	mutex_unlock(&(static_dev_info.lock));
	return;
}

static int express_accel_read_raw(struct iio_dev *indio_dev,
				  struct iio_chan_spec const *chan, int *val,
				  int *val2, long mask)
{
	int res = -EINVAL;
	Express_Accel_Data *data = iio_priv(indio_dev);
	mutex_lock(&(static_dev_info.lock));
	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		res = IIO_VAL_INT;
		switch (chan->address) {
		case AXIS_X:
			*val = data->x;
			break;
		case AXIS_Y:
			*val = data->y;
			break;
		case AXIS_Z:
			*val = data->z;
			break;
		case TEMPERATURE:
			*val = 1;
			break;
		case VOLTAGE:
			*val = 1;
			break;
		default:
			res = -EINVAL;
			printk("express_accel_read_raw::-EINVAL");
			break;
		}
		break;
	case IIO_CHAN_INFO_SCALE:
		switch (chan->address) {
		case AXIS_X:
		case AXIS_Y:
		case AXIS_Z:
			*val = data->scale / 1000000;
			*val2 = data->scale % 1000000;
			res = IIO_VAL_INT_PLUS_MICRO;
			break;
		case TEMPERATURE:
			*val = data->temperature / 1000000;
			*val2 = data->temperature % 1000000;
			res = IIO_VAL_INT_PLUS_MICRO;
			break;
		case VOLTAGE:
			*val = data->voltage / 1000000;
			*val2 = data->voltage % 1000000;
			res = IIO_VAL_INT_PLUS_MICRO;
			break;
		default:
			res = -EINVAL;
			printk("express_accel_read_raw::-EINVAL");
			break;
		}
		break;
	case IIO_CHAN_INFO_CALIBBIAS:
		/* Calibration not supported. */
		*val = 0;
		res = IIO_VAL_INT;
		break;
	case IIO_CHAN_INFO_SAMP_FREQ:
		*val = data->sample_hz / 1000000;
		*val2 = data->sample_hz % 1000000;
		res = IIO_VAL_INT_PLUS_MICRO;
		break;
	default:
		res = -EINVAL;
		printk("express_accel_read_raw::-EINVAL");
		break;
	}
	mutex_unlock(&(static_dev_info.lock));

	return res;
}

static int express_accel_write_raw(struct iio_dev *indio_dev,
				   struct iio_chan_spec const *chan, int val,
				   int val2, long mask)
{
	/*
	 * Do nothing but don't return an error code to allow calibration
	 * script to work.
	 */
	if (mask == IIO_CHAN_INFO_CALIBBIAS)
		return 0;

	return 0;
}

static irqreturn_t express_accel_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;
	struct iio_dev *indio_dev = pf->indio_dev;
	struct Express_Accel_Data *data = iio_priv(indio_dev);
	int i, j = 0;

	for_each_set_bit (i, indio_dev->active_scan_mask,
			  indio_dev->masklength) {
		printk("express_accel_trigger_handler:: %d~~~~~~~~~", i);
		switch (i) {
		case AXIS_X:
			static_dev_info.buf[j++] = data->x;
			break;
		case AXIS_Y:
			static_dev_info.buf[j++] = data->y;
			break;
		case AXIS_Z:
			static_dev_info.buf[j++] = data->z;
			break;
		case TEMPERATURE:
			static_dev_info.buf[j++] = data->temperature;
			break;
		case VOLTAGE:
			static_dev_info.buf[j++] = data->voltage;
			break;
		default:
			goto err;
			break;
		}
	}

	iio_push_to_buffers_with_timestamp(indio_dev, static_dev_info.buf,
					   iio_get_time_ns(indio_dev));
err:
	iio_trigger_notify_done(indio_dev->trig);
	return IRQ_HANDLED;
}

static const struct iio_info express_accel_info = {
	.read_raw = express_accel_read_raw,
	.write_raw = express_accel_write_raw,
};

static void express_accel_probe(struct device *parent)
{
	int ret;

	express_status_info_init(&(static_dev_info.status_info),
				 &express_accel_driver);

	static_dev_info.accel_dma_data =
		kzalloc(sizeof(Express_Accel_Data), GFP_KERNEL);

	if (!static_dev_info.accel_dma_data) {
		printk("express accel accel_dma_data alloc failed!");
		// return -ENOMEM;
		return;
	}
// allocate private memory for iio_device,
// use iio_priv() to Extract the point to the struct
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
	static_dev_info.accel_dev =
		iio_device_alloc(sizeof(Express_Accel_Data));
#else
	static_dev_info.accel_dev =
		iio_device_alloc(parent, sizeof(Express_Accel_Data));
#endif
	if (!static_dev_info.accel_dev) {
		printk("express accel iio_device_alloc failed!");
		// return -ENOMEM;
		return;
	}
	mutex_init(&(static_dev_info.lock));

	static_dev_info.accel_dev->name = "express_accel";
	static_dev_info.accel_dev->dev.parent = parent;
	static_dev_info.accel_dev->info = &express_accel_info;
	static_dev_info.accel_dev->modes = INDIO_DIRECT_MODE;
	static_dev_info.accel_dev->channels = express_accel_channels;
	static_dev_info.accel_dev->num_channels =
		ARRAY_SIZE(express_accel_channels);
	static_dev_info.accel_dev->available_scan_masks =
		express_accel_scan_masks;

	express_accel_enable(true);
	ret = iio_triggered_buffer_setup(static_dev_info.accel_dev,
					 iio_pollfunc_store_time,
					 express_accel_trigger_handler, NULL);
	if (ret < 0) {
		printk("express accel trigger buffer failed!");
		express_accel_enable(false);
		// return -ENOMEM;
		return;
	}

	ret = iio_device_register(static_dev_info.accel_dev);
	if (ret < 0) {
		printk("express accel register failed!");
		iio_triggered_buffer_cleanup(static_dev_info.accel_dev);
		express_accel_enable(false);
		// return -ENOMEM;
		return;
	}

	register_teleport_DMA_buffer(&(static_dev_info.status_info),
				     (char *)static_dev_info.accel_dma_data,
				     sizeof(Express_Accel_Data),
				     KERNEL_DATA_TYPE);

	static_dev_info.status_info.irq_enable = true;
	register_teleport_irq(&(static_dev_info.status_info), NULL);

	printk("express accel install ok");
	return;
}

static void express_accel_irq_handle(Express_Status_Info *info, int buf_index,
				     int buf_len, void *private_data)
{
	if (!static_dev_info.status_info.irq_enable) {
		return;
	}
	schedule_work(&express_accel_wq);
	return;
}

static void express_accel_remove(void)
{
	printk("express_accel_remove");
	static_dev_info.status_info.irq_enable = false;
	release_all_teleport_irq(&(static_dev_info.status_info), NULL);

	iio_triggered_buffer_cleanup(static_dev_info.accel_dev);
	iio_device_unregister(static_dev_info.accel_dev);
	iio_device_free(static_dev_info.accel_dev);

	express_accel_enable(false);
	kfree(static_dev_info.accel_dma_data);
	return;
}

static const struct of_device_id express_accel_of_match[] = {
	{ .compatible = "express_accel" },
	{}
};
MODULE_DEVICE_TABLE(of, express_accel_of_match);

const struct dev_pm_ops express_accel_pm_ops = { SET_SYSTEM_SLEEP_PM_OPS(
	NULL, NULL) SET_RUNTIME_PM_OPS(NULL, NULL, NULL) };
EXPORT_SYMBOL_GPL(express_accel_pm_ops);

static const struct Express_Dev express_accel_driver = {
	.device_id = EXPRESS_ACCELEROMTETER_DEVICE_ID,
	.type = 1,
	.name = "express_accel",
	.probe = express_accel_probe,
	.remove = express_accel_remove,
	.irq_handle = express_accel_irq_handle,

};

module_express_driver(express_accel_driver);

MODULE_AUTHOR("Cheng en Huang <diandian86@gmail.com>");
MODULE_DESCRIPTION("express accelerometer driver");
MODULE_LICENSE("GPL");