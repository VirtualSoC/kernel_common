// #define DEBUG
#include <linux/version.h>
#include <linux/cdev.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/ioctl.h>
#include <uapi/asm-generic/ioctl.h>
#include <asm/compat.h>
#include <linux/compat.h>
#include <linux/ioctl.h>
#include <linux/mm.h>
#include <linux/poll.h>
#include <linux/delay.h>
#include <asm/atomic.h>
// #include <asm/ptrace.h>

#define DEBUG_HEAD "express_sync "
#include <linux/printk.h>
#include <linux/teleport_express.h>
// #define pr_debug(fmt,__VA_ARGS__...) printk(KERN_DEBUG pr_fmt(fmt), ## __VA_ARGS__)

#define MAX_SYNC_NUM 512

typedef struct Sync_Flag_Data {
	volatile uint32_t guest_waitting_cnt;
	uint32_t sync_status_id[MAX_SYNC_NUM];
} __attribute__((packed, aligned(4))) Sync_Flag_Data;

typedef struct {
	Express_Status_Info status_info;

	wait_queue_head_t event_queue;

	Sync_Flag_Data flag_data;

	int now_guest_sync_id;
	int avail_sync_num;

	uint32_t sync_used_flag[MAX_SYNC_NUM];

} Sync_Dev_Info;

static const struct Express_Dev express_sync_driver;

static Sync_Dev_Info static_sync_info;

static int express_device_major;
static struct cdev express_sync_dev;
static struct class *express_cls;

#define IOC_MAGIC 0xE6

#define IOC_GET_SYNC_ID _IOW(IOC_MAGIC, 1, uint64_t)
#define IOC_GET_SYNC_STATUS _IOW(IOC_MAGIC, 2, uint64_t)
// #define IOC_SET_GPU_WAIT _IO(IOC_MAGIC, 2)
#define IOC_SET_SYNC _IO(IOC_MAGIC, 3)
#define IOC_WAIT_SYNC _IO(IOC_MAGIC, 4)
#define IOC_RESET_SYNC _IOW(IOC_MAGIC, 5, uint64_t)

#define IOC_MAXNR 5

#define FUNID_Set_Sync_Flag (DEVICE_FUN_ID(EXPRESS_DISPLAY_DEVICE_ID, 6))

#define FUNID_Wait_Sync (DEVICE_FUN_ID(EXPRESS_DISPLAY_DEVICE_ID, 7))

#define SYNC_FLAG_IS_SET(sync_array, sync_id)                                  \
	((sync_id < MAX_SYNC_NUM * 32 && sync_id >= 0) ?                       \
		 ((sync_array[sync_id / 32]) & (1L << (sync_id % 32))) :       \
		 0)

#define RESET_SYNC_ID(sync_array, sync_id)                                     \
	do {                                                                   \
		if (sync_id < MAX_SYNC_NUM * 32 && sync_id >= 0) {             \
			uint32_t temp_sync_status = sync_array[sync_id / 32];  \
			atomic_cmpxchg(                                        \
				(atomic_t *)&(sync_array[sync_id / 32]),       \
				temp_sync_status,                              \
				(temp_sync_status &                            \
				 (~(1L << (sync_id % 32)))));                  \
		}                                                              \
	} while (SYNC_FLAG_IS_SET(sync_array, sync_id))

static uint64_t reset_express_sync_id(struct file *filp)
{
	uint64_t temp_sync_used_status = 0;

	uint64_t sync_id = (uint64_t)filp->private_data;

	// mark the previous id as unused
	RESET_SYNC_ID(static_sync_info.sync_used_flag, sync_id);

	// find the next unused sync id from the array
	do {
		sync_id = atomic_add_return(
			1, (atomic_t *)&static_sync_info.now_guest_sync_id);

		sync_id %= (MAX_SYNC_NUM * 32);

		if (SYNC_FLAG_IS_SET(static_sync_info.sync_used_flag,
				     sync_id)) {
			continue;
		}

		temp_sync_used_status =
			static_sync_info.sync_used_flag[sync_id / 32];

		atomic_cmpxchg(
			(atomic_t *)&(
				static_sync_info.sync_used_flag[sync_id / 32]),
			temp_sync_used_status,
			(temp_sync_used_status | (1 << (sync_id % 32))));

	} while (!SYNC_FLAG_IS_SET(static_sync_info.sync_used_flag, sync_id));

	// reset the sync data asssociated with the id
	RESET_SYNC_ID(static_sync_info.flag_data.sync_status_id, sync_id);

	filp->private_data = (void *)((uint64_t)sync_id);

	return sync_id;
}

static long express_sync_ioctl(struct file *filp, unsigned int cmd,
			       unsigned long arg)
{
	int err;
	uint64_t sync_status = 0;
	u64 t_buf[6];

	uint64_t sync_id = (uint64_t)filp->private_data;
	if (_IOC_TYPE(cmd) != IOC_MAGIC) {
		pr_err("[%s] command type [%c] error!\n", __func__,
		       _IOC_TYPE(cmd));
		return -ENOTTY;
	}

	if (_IOC_NR(cmd) > IOC_MAXNR) {
		pr_err("[%s] command numer [%d] exceeded!\n", __func__,
		       _IOC_NR(cmd));
		return -ENOTTY;
	}

	switch (cmd) {
	case IOC_GET_SYNC_ID: {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
		if (!access_ok(VERIFY_WRITE, (void __user *)arg,
			       _IOC_SIZE(cmd)))
#else
		if (!access_ok((void __user *)arg, _IOC_SIZE(cmd)))
#endif
		{
			printk("error! express_sync access not ok");
			return -EFAULT;
		}
		if (arg != 0) {
			__put_user(sync_id, (uint64_t __user *)arg);
		}
	} break;
	case IOC_GET_SYNC_STATUS: {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
		if (!access_ok(VERIFY_WRITE, (void __user *)arg,
			       _IOC_SIZE(cmd)))
#else
		if (!access_ok((void __user *)arg, _IOC_SIZE(cmd)))
#endif
		{
			printk("error! express_sync access not ok");
			return -EFAULT;
		}
		sync_status = SYNC_FLAG_IS_SET(
			static_sync_info.flag_data.sync_status_id, sync_id);
		sync_status = (sync_status != 0 ? 1 : 0);
		if (arg != 0) {
			__put_user(sync_status, (uint64_t __user *)arg);
		}
	} break;
	case IOC_SET_SYNC: {
		sync_id = reset_express_sync_id(filp);

		t_buf[0] = FUNID_Set_Sync_Flag;
		t_buf[1] = 1;
		t_buf[2] = sizeof(uint64_t);
		t_buf[3] = (uint64_t)&sync_id;

		err = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
						   VKERNEL_DATA_TYPE,
						   VKERNEL_DATA_TYPE);
		if (err < 0) {
			printk(DEBUG_HEAD "IOC_SET_SYNC fail! err %d", err);
			return err;
		}

	} break;
	case IOC_WAIT_SYNC: {
		t_buf[0] = FUNID_Wait_Sync;
		t_buf[1] = 1;
		t_buf[2] = sizeof(uint64_t);
		t_buf[3] = (uint64_t)&sync_id;

		err = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
						   VKERNEL_DATA_TYPE,
						   VKERNEL_DATA_TYPE);
		if (err < 0) {
			printk(DEBUG_HEAD "IOC_WAIT_SYNC fail! err %d", err);
			return err;
		}
	} break;
	case IOC_RESET_SYNC: {
		sync_id = reset_express_sync_id(filp);
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
		if (!access_ok(VERIFY_WRITE, (void __user *)arg,
			       _IOC_SIZE(cmd)))
#else
		if (!access_ok((void __user *)arg, _IOC_SIZE(cmd)))
#endif
		{
			printk("error! express_sync access not ok");
			return -EFAULT;
		}
		if (arg != 0) {
			__put_user(sync_id, (uint64_t __user *)arg);
		}
	} break;
	default:
		pr_err("ENOTTY cmd %u arg %llx", cmd, (unsigned long long)arg);
		return -ENOTTY;
	}

	return 0;
}

static long express_sync_compat_ioctl(struct file *filp, unsigned int cmd,
				      unsigned long arg)
{
	void __user *arg64 = compat_ptr(arg);
	return express_sync_ioctl(filp, cmd, (unsigned long)arg64);
}

/**
 * @brief 字符设备的打开函数，直接调用了noseekable_open函数，表示该文件不支持seek操作
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_sync_open(struct inode *inode, struct file *filp)
{
	// pr_debug(DEBUG_HEAD "file open by %d %d file %llx", current->pid,
	// 	 current->tgid, (u64)filp);

	if (atomic_sub_return(1, (atomic_t *)&static_sync_info.avail_sync_num) >
	    1) {
		filp->private_data = (void *)((uint64_t)0xffffffff);
		return nonseekable_open(inode, filp);
	} else {
		atomic_add(1, (atomic_t *)&static_sync_info.avail_sync_num);
		return -EMFILE;
	}
}

static int express_sync_release(struct inode *inode, struct file *filp)
{
	uint64_t sync_id = (uint64_t)filp->private_data;

	RESET_SYNC_ID(static_sync_info.sync_used_flag, sync_id);

	atomic_add(1, (atomic_t *)&static_sync_info.avail_sync_num);

	return 0;
}

/**
 * @brief 
 * 
 * @param filp
 * @param buf 
 * @param len 
 * @param off 
 * @return ssize_t
 */
static ssize_t express_sync_read(struct file *filp, char __user *buf,
				 size_t len, loff_t *off)
{
	uint64_t sync_id = (uint64_t)filp->private_data;
	int wait_ret = 0;

	if (sync_id < MAX_SYNC_NUM * 32 && sync_id >= 0 &&
	    !SYNC_FLAG_IS_SET(static_sync_info.flag_data.sync_status_id,
			      sync_id)) {
		if (filp->f_flags & O_NONBLOCK) {
			pr_err("express_sync_read exit EAGAIN id %lld",
			       sync_id);

			return -EAGAIN;
		} else {
			atomic_add(1, (atomic_t *)&static_sync_info.flag_data
					      .guest_waitting_cnt);
			while ((wait_ret = wait_event_interruptible_timeout(
					static_sync_info.event_queue,
					SYNC_FLAG_IS_SET(
						static_sync_info.flag_data
							.sync_status_id,
						sync_id),
					1)) == 0)
				;
			// printk(DEBUG_HEAD
			//        "waiting for sync_id %llu sync %d ret %d",
			//        sync_id,
			//        (int)SYNC_FLAG_IS_SET(
			// 	       static_sync_info.flag_data.sync_status_id,
			// 	       sync_id),
			//        ret);
		}

		if (!SYNC_FLAG_IS_SET(static_sync_info.flag_data.sync_status_id,
				      sync_id)) {
			return -EINTR;
		} else {
			return 0;
		}
	} else {
		return 0;
	}
}

/**
 * @brief
 * 
 * 
 * @param filp 
 * @param buf 
 * @param len 
 * @param off 
 * @return ssize_t 
 */
static ssize_t express_sync_write(struct file *filp, const char __user *buf,
				  size_t len, loff_t *off)
{
	return 0;
}

static unsigned int express_sync_poll(struct file *file, poll_table *wait)
{
	int mask = 0;
	uint64_t sync_id = (uint64_t)(file->private_data);

	if (sync_id < MAX_SYNC_NUM * 32 && sync_id >= 0 &&
	    !SYNC_FLAG_IS_SET(static_sync_info.flag_data.sync_status_id,
			      sync_id)) {
		atomic_add(1, (atomic_t *)&static_sync_info.flag_data
				      .guest_waitting_cnt);

		poll_wait(file, &static_sync_info.event_queue, wait);
		pr_debug(DEBUG_HEAD "poll CONNECTED_STATUS %llx", (u64)file);

		mask |= POLLOUT | POLLWRNORM;

		if (SYNC_FLAG_IS_SET(static_sync_info.flag_data.sync_status_id,
				     sync_id)) {
			mask |= POLLIN | POLLRDNORM;
		}
		// } else if (file_info->status_id == BIND_STATUS) {
		// 	pr_debug(DEBUG_HEAD "poll BIND_STATUS %llx", (u64)file);

		// 	mask |= POLLIN | POLLRDNORM;
	} else {
		mask = POLLIN | POLLRDNORM;
	}

	return mask;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations fops = {
	.owner = THIS_MODULE,
	.open = express_sync_open,
	.read = express_sync_read,
	.write = express_sync_write,
	.poll = express_sync_poll,

	.unlocked_ioctl = express_sync_ioctl,
	.compat_ioctl = express_sync_compat_ioctl,

	.llseek = no_llseek,
	.release = express_sync_release,
};

static void alloc_sync_cdev(void)
{
	dev_t my_dev;
	int major;
	struct class *cls;

	//动态申请字符设备主设备号
	alloc_chrdev_region(&my_dev, 0, 1, "express_sync");

	major = MAJOR(my_dev);
	express_device_major = major;

	//使用主设备号添加设备，只添加一个次设备
	cdev_init(&express_sync_dev, &fops);
	cdev_add(&express_sync_dev, MKDEV(major, 0), 1);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	cls = class_create("express_sync");
#else
	cls = class_create(THIS_MODULE, "express_sync");
#endif

	express_cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "express_sync");
	return;
}

static void free_sync_cdev(void)
{
	device_destroy(express_cls, MKDEV(express_device_major, 0));
	class_destroy(express_cls);
	cdev_del(&express_sync_dev);
	unregister_chrdev_region(MKDEV(express_device_major, 0), 1);
	express_cls = NULL;
	return;
}

static void express_sync_init(struct device *parent)
{
	express_status_info_init(&(static_sync_info.status_info),
				 &express_sync_driver);

	memset(&static_sync_info.flag_data, 0, sizeof(Sync_Flag_Data));

	register_teleport_DMA_buffer(&(static_sync_info.status_info),
				     (char *)&static_sync_info.flag_data,
				     sizeof(Sync_Flag_Data), VKERNEL_DATA_TYPE);

	static_sync_info.avail_sync_num = MAX_SYNC_NUM * 32;
	static_sync_info.now_guest_sync_id = 0;
	memset(&static_sync_info.sync_used_flag, 0,
	       MAX_SYNC_NUM * sizeof(uint32_t));

	init_waitqueue_head(&static_sync_info.event_queue);

	static_sync_info.status_info.irq_enable = true;
	register_teleport_irq(&(static_sync_info.status_info), NULL);

	alloc_sync_cdev();
}

static void express_sync_remove(void)
{
	free_sync_cdev();

	static_sync_info.status_info.irq_enable = false;

	release_teleport_DMA_buffer((char *)&static_sync_info.flag_data,
				    sizeof(Sync_Flag_Data), VKERNEL_DATA_TYPE);

	release_all_teleport_irq(&(static_sync_info.status_info), NULL);
}

static void express_sync_irq_handle(Express_Status_Info *info, int buf_index,
				    int buf_len, void *private_data)
{
	wake_up_interruptible(&static_sync_info.event_queue);

	return;
}

static const struct Express_Dev express_sync_driver = {
	.device_id = EXPRESS_SYNC_DEVICE_ID,
	.type = 1,
	.name = "express_sync",
	.probe = express_sync_init,
	.remove = express_sync_remove,
	.irq_handle = express_sync_irq_handle,

};

module_express_driver(express_sync_driver);
MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DESCRIPTION("express sync chardev driver");
MODULE_LICENSE("GPL");