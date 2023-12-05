#ifndef _LINUX_TELEPORT_EXPRESS_H
#define _LINUX_TELEPORT_EXPRESS_H

#include <linux/kernel.h>
#include <asm/compat.h>

#include <linux/types.h>

#include <linux/module.h>
#include <linux/kmod.h>

// typedef struct {
// 	u64 device_id;
// 	u64 thread_id;
// 	u64 unique_id;

// 	u32 is_close;
// 	u32 ref_counter;

// 	int cpy_loc;
// 	u64 cpy_size[5];
// 	u64 cpy_time[5];
// 	u64 cpy_size_all;
// 	u64 cpy_time_all;
// 	u64 mem_avg_speed;

// 	int host_cpy_loc;
// 	u64 host_cpy_size[5];
// 	u64 host_cpy_time[5];
// 	u64 host_cpy_size_all;
// 	u64 host_cpy_time_all;
// 	u64 host_mem_avg_speed;

// 	// volatile int32_t should_sync;
// 	// //下面这几个参数都是用于计算时延的

// } Express_Dev;

#define USER_DATA_TYPE 0
#define CACHE_DATA_TYPE 1

//kmalloc生成地址
#define KERNEL_DATA_TYPE 2

//包括vmalloc生成地址，内核栈地址，全局静态变量地址
#define VKERNEL_DATA_TYPE 3

#define KERNEL_SAVE_DATA_TYPE 4

#ifdef STD_DEBUG_LOG
#define express_printf(...) printk(__VA_ARGS__)
#else
#define express_printf(...)
#endif

#define GET_DEVICE_ID(id) ((id) >> 32)
#define GET_FUN_ID(id) ((id)&0xffffff)

// 表示guest端的行为需要同步，且该调用会立即返回，数据不要额外复制保存
#define FUN_NEED_SYNC(id) (((id) >> 24) & 0x1)

// 表示guest端的行为可以是异步的，而且数据不需要额外复制保存，
// 但是host操作数据的过程是同步进行的，会直接修改相应数据，因此需要采取其他方式来保证数据能访问到（不会被换出或压缩）
#define FUN_HAS_HOST_SYNC(id) (((id) >> 24) & 0x2)

// 表示guest端的行为需要同步，但是该调用不会立即返回，需要等待较长时间
#define FUN_HAS_LONG_WAIT(id) (((id) >> 24) & 0x4)


#define SYNC_FUN_ID(id) ((u64)(1L << 24) | id)
#define HOST_SYNC_FUN_ID(id) ((u64)(1L << 25) | id)
#define LONG_WAIT_FUN_ID(id) ((u64)(1L << 26) | id)


#define DEVICE_FUN_ID(device_id, id) (((u64)device_id << 32) | id)


#define EXPRESS_CTRL_DEVICE_ID ((uint64_t)0)
#define EXPRESS_GPU_DEVICE_ID ((uint64_t)1)
#define EXPRESS_LOG_DEVICE_ID ((uint64_t)2)

#define EXPRESS_TOUCHSCREEN_DEVICE_ID ((uint64_t)3)
#define EXPRESS_KEYBOARD_DEVICE_ID ((uint64_t)4)
#define EXPRESS_BATTERY_DEVICE_ID ((uint64_t)5)
#define EXPRESS_ACCELEROMTETER_DEVICE_ID ((uint64_t)6)
#define EXPRESS_GYROSCOPE_DEVICE_ID ((uint64_t)7)
#define EXPRESS_GPS_DEVICE_ID ((uint64_t)8)
#define EXPRESS_MICROPHONE_DEVICE_ID ((uint64_t)9)
#define EXPRESS_DISPLAY_DEVICE_ID ((uint64_t)10)
#define EXPRESS_CAMERA_DEVICE_ID ((uint64_t)11)
#define EXPRESS_MODEM_DEVICE_ID ((uint64_t)12)
#define EXPRESS_CODEC_DEVICE_ID ((uint64_t)13)

#define EXPRESS_WIFI_DEVICE_ID ((u64)20)

#define EXPRESS_NET_DEVICE_ID ((u64)30)

#define EXPRESS_BRIDGE_DEVICE_ID ((uint64_t)40)

#define EXPRESS_SYNC_DEVICE_ID ((uint64_t)50)

#define EXPRESS_MEM_DEVICE_ID ((uint64_t)60)

#define EXPRESS_TERMINATE_FUN_ID (0)
#define EXPRESS_GET_DEVICE_NUM_FUN_ID (1)
#define EXPRESS_GET_DEVICE_NAMES_FUN_ID (2)
#define EXPRESS_GET_DEVICE_LOG_SETTING_FUN_ID (3)

#define EXPRESS_REGISTER_BUFFER_FUN_ID ((u64)999999)
#define EXPRESS_IRQ_FUN_ID ((u64)1000000)
#define EXPRESS_GET_PROP_FUN_ID ((u64)1000001)
#define EXPRESS_RELEASE_IRQ_FUN_ID ((u64)1000002)




// #define FUN_NEED_SAVE(id) (((id) >> 24) & 0x2)
// #define FUN_NEED_SPEED(id) (((id) >> 24) & 0x4)
// #define FUN_HAS_RETURN(id) (((id) >> 24) & 0x8)

struct Express_Status_Info;

typedef struct Express_Dev {
	int device_id;
	int type;
	const char *name;
	void (*probe)(struct device *parent);
	void (*remove)(void);
	
	//这两个handle都算模拟的中断上下文里，不允许做耗时操作（例如复制、加锁）
	void (*ack_handle)(struct Express_Status_Info *info, void *private_data);

	void (*irq_handle)(struct Express_Status_Info *info, int buf_index, int buf_len, void *private_data);
} Express_Dev;

typedef struct Express_Status_Info {

	bool irq_enable;

	bool ack_enable;

	int irq_is_set;

	int cpy_loc;
	u64 cpy_size[5];
	u64 cpy_time[5];
	u64 cpy_size_all;
	u64 cpy_time_all;
	u64 mem_avg_speed;

	int host_cpy_loc;
	u64 host_cpy_size[5];
	u64 host_cpy_time[5];
	u64 host_cpy_size_all;
	u64 host_cpy_time_all;
	u64 host_mem_avg_speed;

	u64 unique_id;

	const Express_Dev *dev;

} Express_Status_Info;

int64_t exchange_with_serialize_data(Express_Status_Info *info, char *buf,
				     size_t len, int data_type, int ptr_mem_type);

void express_status_info_init(Express_Status_Info *info, const Express_Dev *dev_info);

int get_teleport_input_device_prop(Express_Status_Info *info, char *prop_buf,
				   size_t len, int data_type);

int register_teleport_DMA_buffer(Express_Status_Info *info, char *buf, size_t len,
			      int data_type);

int release_teleport_DMA_buffer(char *buf, size_t len, int data_type);

int register_teleport_irq(Express_Status_Info *info, void *private_data);

int release_all_teleport_irq(Express_Status_Info *info, void *private_data);

void send_fun_id_with_explicit_notify(Express_Status_Info *info, void *private_data, u64 id);

void register_teleport_sync(void);

void delay_free(void *ptr, int delay_time, int data_type);

int put_mem_data_page(char *buf, size_t len, int data_type);

int pin_mem_data_page(char *buf, size_t len, int data_type);

int ensure_data_in_page(char *buf, size_t len, int data_type);

int get_data_pages(char *buf, size_t len, int data_type, struct page **pages, int page_num);

// int64_t send_to_host_with_user_data(Express_Dev *dev, char __user *buf, size_t len);

// int64_t send_to_host_with_kernel_data(Express_Dev *dev, char *buf, size_t len);

// int64_t recv_from_host_with_user_data(Express_Dev *dev, char __user *buf, size_t len);

// int64_t recv_from_host_with_kernel_data(Express_Dev *dev, char *buf, size_t len);

// int64_t prepare_for_waitting_data(Express_Dev *dev, char *buf, size_t len);

int register_express_driver(const struct Express_Dev *drv);
void unregister_express_driver(const struct Express_Dev *drv);

/* module_express_driver() - Helper macro for drivers that don't do
 * anything special in module init/exit.  This eliminates a lot of
 * boilerplate.  Each module may only use this macro once, and
 * calling it replaces module_init() and module_exit()
 */
#define module_express_driver(__express_driver)                                \
	module_driver(__express_driver, register_express_driver,               \
		      unregister_express_driver)
#endif /* _LINUX_TELEPORT_EXPRESS_H */
