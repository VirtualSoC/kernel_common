/**
 * @file express_battery.c
 * @author gaodi (gaodi.sec@qq.com)
 * @brief 
 * @version 0.1
 * @date 2022-11-17
 * 
 * @copyright Copyright (c) 2022
 * 
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/err.h>
#include <linux/device.h>
#include <linux/power_supply.h>
#include <linux/types.h>

#include <linux/slab.h>

#define DEBUG_HEAD "express_touchscreen "

#include <linux/teleport_express.h>

#define BATTERY_STATUS_CHANGED (1 << 0)
#define AC_STATUS_CHANGED (1 << 1)

static const struct Express_Dev express_battery_driver;

typedef struct Express_Battery_Data {
	int status_changed;
	int online;
	int status;
	int health;
	int present;
	int capacity;
	int voltage_now;
	int temperature;
	int technology;
	int cycle_count;
	int current_now;
	int charge_full;
	int charge_counter;
} __attribute__((packed, aligned(4))) Express_Battery_Data;

typedef struct Express_Battery_Dev_Info {
	Express_Status_Info status_info;

	struct power_supply *battery;
	struct power_supply *ac;

	Express_Battery_Data *battery_data;
} Express_Battery_Dev_Info;

static Express_Battery_Dev_Info static_dev_info;

static int express_ac_get_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	Express_Battery_Dev_Info *dev_info = power_supply_get_drvdata(psy);
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = dev_info->battery_data->online;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	return ret;
}

// POWER_SUPPLY_TECHNOLOGY_LION

static int express_battery_get_property(struct power_supply *psy,
					enum power_supply_property psp,
					union power_supply_propval *val)
{
	Express_Battery_Dev_Info *dev_info = power_supply_get_drvdata(psy);
	int ret = 0;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = dev_info->battery_data->status;
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = dev_info->battery_data->health;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = dev_info->battery_data->present;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = dev_info->battery_data->technology;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = dev_info->battery_data->capacity;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = dev_info->battery_data->voltage_now;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = dev_info->battery_data->temperature;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		val->intval = dev_info->battery_data->cycle_count;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = dev_info->battery_data->current_now;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = dev_info->battery_data->charge_full;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = dev_info->battery_data->charge_counter;
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

static enum power_supply_property express_battery_props[] = {
	POWER_SUPPLY_PROP_STATUS,	  POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,	  POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY,	  POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_TEMP,		  POWER_SUPPLY_PROP_CYCLE_COUNT,
	POWER_SUPPLY_PROP_CURRENT_NOW,	  POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,

};

static enum power_supply_property express_ac_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static const struct power_supply_desc express_battery_desc = {
	.properties = express_battery_props,
	.num_properties = ARRAY_SIZE(express_battery_props),
	.get_property = express_battery_get_property,
	.name = "express_battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
};

static const struct power_supply_desc express_ac_desc = {
	.properties = express_ac_props,
	.num_properties = ARRAY_SIZE(express_ac_props),
	.get_property = express_ac_get_property,
	.name = "express_ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
};

static void express_battery_probe(struct device *parent)
{
	struct power_supply_config psy_cfg = {};

	express_status_info_init(&(static_dev_info.status_info),
				 &express_battery_driver);

	static_dev_info.battery_data =
		kzalloc(sizeof(Express_Battery_Data), GFP_KERNEL);

	psy_cfg.drv_data = &static_dev_info;

	static_dev_info.ac =
		power_supply_register(parent, &express_ac_desc, &psy_cfg);
	if (IS_ERR(static_dev_info.ac))
		return;
	// return PTR_ERR(static_dev_info.ac);

	static_dev_info.battery =
		power_supply_register(parent, &express_battery_desc, &psy_cfg);
	if (IS_ERR(static_dev_info.battery)) {
		power_supply_unregister(static_dev_info.ac);
		return;
		// return PTR_ERR(static_dev_info.battery);
	}

	register_teleport_DMA_buffer(&(static_dev_info.status_info),
				     (char *)static_dev_info.battery_data,
				     sizeof(Express_Battery_Data),
				     KERNEL_DATA_TYPE);

	static_dev_info.status_info.irq_enable = true;
	register_teleport_irq(&(static_dev_info.status_info), NULL);

	printk("express battery install ok");

	return;
}

static void express_battery_remove(void)
{
	static_dev_info.status_info.irq_enable = false;

	release_teleport_DMA_buffer((char *)static_dev_info.battery_data,
				    sizeof(Express_Battery_Data),
				    KERNEL_DATA_TYPE);

	release_all_teleport_irq(&(static_dev_info.status_info), NULL);

	power_supply_unregister(static_dev_info.battery);
	power_supply_unregister(static_dev_info.ac);
	kfree(static_dev_info.battery_data);

	return;
}

static void express_battery_irq_handle(Express_Status_Info *info, int buf_index,
				       int buf_len, void *private_data)
{
	if (!static_dev_info.status_info.irq_enable) {
		return;
	}

	if (static_dev_info.battery_data->status_changed &
	    BATTERY_STATUS_CHANGED) {
		power_supply_changed(static_dev_info.battery);
		printk("battery changed");
	}

	if (static_dev_info.battery_data->status_changed & AC_STATUS_CHANGED) {
		power_supply_changed(static_dev_info.ac);
		printk("ac changed");
	}

	static_dev_info.battery_data->status_changed = 0;

	return;
}

static const struct Express_Dev express_battery_driver = {
	.device_id = EXPRESS_BATTERY_DEVICE_ID,
	.type = 1,
	.name = "express_battery",
	.probe = express_battery_probe,
	.remove = express_battery_remove,
	.irq_handle = express_battery_irq_handle,

};

module_express_driver(express_battery_driver);

MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DESCRIPTION("express battery driver");
MODULE_LICENSE("GPL");
