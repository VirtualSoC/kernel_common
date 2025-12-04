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
#include <linux/vmalloc.h>
#include <linux/kfifo.h>
#include <linux/wait.h>
#include <linux/list.h>
#include <linux/poll.h>

#define DEBUG_HEAD "express_gpu "
// #define STD_DEBUG_LOG

#include <linux/teleport_express.h>

#include "express_device.h"

typedef struct {
	Express_Status_Info status_info;

	u64 device_id;
	u64 thread_id;
	u64 unique_id;

	u8 has_sent;
	bool is_display;
	bool closing;
	struct kfifo event_fifo;
	spinlock_t event_lock;
	wait_queue_head_t event_wq;
	struct list_head list;
} Dev_File_Info;

#define EXPRESS_DISPLAY_EVENT_FIFO_LEN 128

static LIST_HEAD(express_display_clients);
static DEFINE_SPINLOCK(express_display_clients_lock);

#define IOC_MAGIC 0xE6

// 由于内存是按页给用户态程序分配的，所以只要前几个字节访问ok，那后面也是ok的
#define IOC_GET_DEBUG_SETTING _IOW(IOC_MAGIC, 1, int)
#define IOC_SET_UNIQUE_ID _IOW(IOC_MAGIC, 2, uint64_t)

#define IOC_MAXNR 2

static int express_device_major;
static struct cdev express_gpu_dev;
static struct cdev express_display_dev;

static struct class *express_gpu_cls;
static struct class *express_display_cls;

static const struct Express_Dev express_gpu_driver;

/**
 * @brief 字符设备的打开函数，直接调用了noseekable_open函数，表示该文件不支持seek操作
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_gpu_open(struct inode *inode, struct file *filp)
{
	// 这里使用vmalloc来分配实际上比较浪费空间（因为它分配至少一个页面），但是为了为了与vrit_addr兼容的传递gbuffer_info，故而修改为一致的虚拟地址
	// Dev_File_Info *file_info = kzalloc(sizeof(Dev_File_Info), GFP_KERNEL);
	Dev_File_Info *file_info = vzalloc(sizeof(Dev_File_Info));
	struct page *page;

	if (!file_info)
		return -ENOMEM;

	page = vmalloc_to_page(file_info);
	if (!page) {
		vfree(file_info);
		return -ENOMEM;
	}

	get_page(page);

	express_status_info_init(&(file_info->status_info),
				 &express_gpu_driver);

	file_info->is_display = (iminor(inode) == 1);
	file_info->closing = false;
	if (file_info->is_display) {
		int ret;
		spin_lock_init(&file_info->event_lock);
		init_waitqueue_head(&file_info->event_wq);
		INIT_LIST_HEAD(&file_info->list);
		ret = kfifo_alloc(&file_info->event_fifo,
				   EXPRESS_DISPLAY_EVENT_FIFO_LEN * sizeof(u64),
				   GFP_KERNEL);
		if (ret) {
			put_page(page);
			vfree(file_info);
			return ret;
		}

		spin_lock(&express_display_clients_lock);
		list_add_tail(&file_info->list, &express_display_clients);
		spin_unlock(&express_display_clients_lock);
	}

	pr_debug(DEBUG_HEAD "file %llx open by %d %d", (u64)file_info,
	       current->pid, current->tgid);

	file_info->thread_id = (u64)current->pid;
	file_info->unique_id = (u64)filp;
	file_info->device_id = 0;
	// file_info->should_free = 0;
	// file_info->ref_counter = 0;

	file_info->status_info.unique_id = file_info->unique_id;

	filp->private_data = (void *)file_info;

	return nonseekable_open(inode, filp);
}

/**
 * @brief 释放用户态在之前被pin住的内存，用于解除内存映射关系，不再影响内存块的管理，一般不允许直接调用，
 * 只允许在长时映射过后才能调用，否则直接调用会出错（当然是程序出错，系统不会崩溃）
 * 
 * @param filp 文件指针，标识设备
 * @param buf 实际需要释放的用户态内存指针
 * @param len buf的长度
 * @param off 偏移值，应该为0
 * @return ssize_t
 */
static ssize_t express_gpu_read(struct file *filp, char __user *buf, size_t len,
				loff_t *off)
{
	//暂时抛弃read

	return len;
}

static ssize_t express_display_read(struct file *filp, char __user *buf,
				     size_t len, loff_t *off)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);
	u64 display_id;
	unsigned long flags;
	int ret;

	if (file_info == NULL || !file_info->is_display)
		return -EINVAL;

	if (len < sizeof(display_id))
		return -EINVAL;

	while (kfifo_is_empty(&file_info->event_fifo)) {
		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(file_info->event_wq,
					       !kfifo_is_empty(&file_info->event_fifo) ||
					       file_info->closing);
		if (ret)
			return ret;

		if (file_info->closing && kfifo_is_empty(&file_info->event_fifo))
			return -EPIPE;
	}

	spin_lock_irqsave(&file_info->event_lock, flags);
	ret = kfifo_out(&file_info->event_fifo, &display_id, sizeof(display_id));
	spin_unlock_irqrestore(&file_info->event_lock, flags);
	if (ret != sizeof(display_id))
		return -EFAULT;

	if (copy_to_user(buf, &display_id, sizeof(display_id)))
		return -EFAULT;

	return sizeof(display_id);
}

static __poll_t express_display_poll(struct file *filp,
			       struct poll_table_struct *wait)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);

	if (file_info == NULL || !file_info->is_display)
		return POLLERR;

	poll_wait(filp, &file_info->event_wq, wait);

	if (file_info->closing)
		return POLLHUP;

	return kfifo_is_empty(&file_info->event_fifo) ? 0 : (POLLIN | POLLRDNORM);
}

static long express_gpu_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
	// struct page *now_one_page;
	// int page_num;
	int err;
	u64 t_buf[4];
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);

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

	// if (_IOC_DIR(cmd) & _IOC_READ) {
	// 	if (!access_ok(VERIFY_READ, (void __user *)arg,
	// 		       _IOC_SIZE(cmd))) {
	// 		printk(DEBUG_HEAD "error! access read failed!");
	// 		return -EFAULT;
	// 	}
	// }

	if (_IOC_DIR(cmd) & _IOC_WRITE) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
		if (!access_ok(VERIFY_WRITE, (void __user *)arg,
			       _IOC_SIZE(cmd))) {
#else
		if (!access_ok((void __user *)arg, _IOC_SIZE(cmd))) {
#endif
			printk(DEBUG_HEAD "error! access write failed!");
			return -EFAULT;
		}
	}

	switch (cmd) {
	case IOC_GET_DEBUG_SETTING: {
		t_buf[0] = DEVICE_FUN_ID(
			EXPRESS_CTRL_DEVICE_ID,
			SYNC_FUN_ID(EXPRESS_GET_DEVICE_LOG_SETTING_FUN_ID));
		t_buf[1] = 1;
		t_buf[2] = sizeof(int) * 4;
		t_buf[3] = (u64)arg;

		err = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
						   VKERNEL_DATA_TYPE,
						   USER_DATA_TYPE);
		if (err < 0) {
			pr_err("IOC_GET_DEBUG_SETTING error %d", err);
			return err;
		}
	} break;
	case IOC_SET_UNIQUE_ID: {
		file_info->unique_id = (u64)arg;
		file_info->status_info.unique_id = file_info->unique_id;
	} break;
	default:
		printk(DEBUG_HEAD "ENOTTY cmd %u arg %llx", cmd,
		       (unsigned long long)arg);
		return -ENOTTY;
	}

	return 0;
}

static long express_gpu_compat_ioctl(struct file *filp, unsigned int cmd,
				     unsigned long arg)
{
	void __user *arg64 = compat_ptr(arg);
	return express_gpu_ioctl(filp, cmd, (unsigned long)arg64);
}

/**
 * @brief 阻塞/非阻塞函数，向设备写入一定数据，进行相关函数的调用，数据格式为
 * 调用类型（8）|参数数目（8）|数据长度（8）|数据指针（8）|数据长度（8）|数据指针（8）|·····
 * 8位的是u64
 * 第一个调用类型表示需要调用的ID，第二个参数数目表示调用的函数的参数数目（不包括最末尾的返回值），之后是各个参数，每个参数先是一个8个字节的长度，然后是8个字节的指针，指向真实的数据
 * 
 * 
 * 
 * 最后一个数据指针指向的地方表示最后保存返回值的位置，但是需要设置FUN_HAS_RETURN位
 * 
 * 
 * @param filp 
 * @param buf 
 * @param len 
 * @param off 
 * @return ssize_t 
 */
static ssize_t express_gpu_write(struct file *filp, const char __user *buf,
				 size_t len, loff_t *off)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);
	u64 invoke_id = 0;
	int write_cnt;

	if (len < 16) {
		return -EINVAL;
	}

	__get_user(invoke_id, (u64 __user *)buf);

	if (file_info->device_id == 0) {
		file_info->device_id = GET_DEVICE_ID(invoke_id);
	} else if (file_info->device_id != GET_DEVICE_ID(invoke_id) ||
		   // file_info->thread_id != ((u64)current->pid) ||
		   GET_FUN_ID(invoke_id) == 0) {
		return -EINVAL;
	}

	if (GET_DEVICE_ID(invoke_id) != EXPRESS_GPU_DEVICE_ID &&
	    GET_DEVICE_ID(invoke_id) != EXPRESS_LOG_DEVICE_ID) {
		return -EINVAL;
	}

	write_cnt =
		exchange_with_serialize_data((Express_Status_Info *)file_info,
					     (char *)buf, len, USER_DATA_TYPE,
					     USER_DATA_TYPE);
	// if (write_cnt > 0) {
	// 	atomic_add(write_cnt, (atomic_t *)&(file_info->ref_counter));
	// }
	file_info->has_sent = 1;

	return write_cnt;

	// return (ssize_t)end.tv_nsec-ini.tv_nsec;
	// return 1;
}

static ssize_t express_display_write(struct file *filp, const char __user *buf,
				     size_t len, loff_t *off)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);
	u64 invoke_id = 0;
	int write_cnt;

	if (len < 16) {
		return -EINVAL;
	}

	__get_user(invoke_id, (u64 __user *)buf);

	if (file_info->device_id == 0) {
		file_info->device_id = GET_DEVICE_ID(invoke_id);
	} else if (file_info->device_id != GET_DEVICE_ID(invoke_id) ||
		   // file_info->thread_id != ((u64)current->pid) ||
		   GET_FUN_ID(invoke_id) == 0) {
		return -EINVAL;
	}

	if (GET_DEVICE_ID(invoke_id) != EXPRESS_DISPLAY_DEVICE_ID) {
		return -EINVAL;
	}

	write_cnt =
		exchange_with_serialize_data((Express_Status_Info *)file_info,
					     (char *)buf, len, USER_DATA_TYPE,
					     USER_DATA_TYPE);
	// if (write_cnt > 0) {
	// 	atomic_add(write_cnt, (atomic_t *)&(file_info->ref_counter));
	// }
	file_info->has_sent = 1;

	return write_cnt;

	// return (ssize_t)end.tv_nsec-ini.tv_nsec;
	// return 1;
}

/**
 * @brief 字符设备关闭时会调用的函数，字符设备关闭时，会往pipeline内写入一个fun_id为0的调用，假如Qemu端有设置remove_context函数指针的话，这个调用会触发相应的处理线程的退出和资源的清理
 * 这个调用实际调用时，会往pipeline中写入一个FUN_ID为0的调用，表示调用的终结。qemu收到后，发现这是个终结调用，假如相应的设备有设置remove_context函数的话，就会调用这个remove_context函数，
 * 并设置call的is_end。后续处理线程处理到这个call，就会直接退出处理循环。因为这个终结call也是加到队列里的，所以前面的其他有效调用仍然会执行。
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_gpu_release(struct inode *inode, struct file *filp)
{
	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;

	u64 t_buf[4];
	int err = 0;

	if (info == NULL) {
		return -EFAULT;
	}

	if (info->is_display) {
		unsigned long flags;

		spin_lock(&express_display_clients_lock);
		if (!list_empty(&info->list))
			list_del_init(&info->list);
		spin_unlock(&express_display_clients_lock);

		spin_lock_irqsave(&info->event_lock, flags);
		info->closing = true;
		spin_unlock_irqrestore(&info->event_lock, flags);
		wake_up_interruptible(&info->event_wq);

		kfifo_free(&info->event_fifo);
	}

	filp->private_data = NULL;

	// 干脆等10s后释放，避免有调用还在host那边的情况
	// 一般情况下，以系统能够跑起来的速度，10s也应该够了
	// 除非传到host端的异步调用极其费时间，导致延迟超过了10s

	if (info->has_sent) {
		t_buf[0] = DEVICE_FUN_ID(info->device_id,
					 EXPRESS_TERMINATE_FUN_ID);
		t_buf[1] = 0;

		// 已经修改了exchange_with_serialize_data的逻辑，假如调用是EXPRESS_TERMINATE_FUN_ID，则会彻底等待调用的完全返回，从源头上杜绝了还有调用在路上的可能
		err = exchange_with_serialize_data((Express_Status_Info *)info,
						   (char *)t_buf, 16,
						   VKERNEL_DATA_TYPE,
						   KERNEL_DATA_TYPE);

		// 使用timer来解决被中断情况下的，info释放问题
		if (err < 0) {
			printk(DEBUG_HEAD
			       "terminate with error %d (try free with timer)",
			       err);

			// 被中断的情况下，要等20s
			delay_free(info, 20000, VKERNEL_DATA_TYPE);
			return 0;
		}
	}

	express_printf(DEBUG_HEAD "release ok info %llx thread_id %llx", (u64)info, (u64)info->thread_id);

	delay_free(info, 10000, VKERNEL_DATA_TYPE);

	return err;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations gpu_fops = {
	.owner = THIS_MODULE,
	.open = express_gpu_open,
	.read = express_gpu_read,
	.write = express_gpu_write,
	.unlocked_ioctl = express_gpu_ioctl,
	.compat_ioctl = express_gpu_compat_ioctl,
	.llseek = no_llseek,
	.release = express_gpu_release,
};

static struct file_operations display_fops = {
	.owner = THIS_MODULE,
	.open = express_gpu_open,
	.read = express_display_read,
	.write = express_display_write,
	.unlocked_ioctl = express_gpu_ioctl,
	.compat_ioctl = express_gpu_compat_ioctl,
	.llseek = no_llseek,
	.release = express_gpu_release,
	.poll = express_display_poll,
};

void handle_display_hotplug(u64 display_id)
{
	Dev_File_Info *info;
	unsigned long flags;

	spin_lock(&express_display_clients_lock);
	list_for_each_entry(info, &express_display_clients, list) {
		spin_lock_irqsave(&info->event_lock, flags);
		if (kfifo_is_full(&info->event_fifo)) {
			u64 tmp;
			kfifo_out(&info->event_fifo, &tmp, sizeof(tmp));
			printk(DEBUG_HEAD
			       "warning: display event fifo full, drop event %llx!", tmp);
		}
		kfifo_in(&info->event_fifo, &display_id, sizeof(display_id));
		spin_unlock_irqrestore(&info->event_lock, flags);
		wake_up_interruptible(&info->event_wq);
	}
	spin_unlock(&express_display_clients_lock);
}
EXPORT_SYMBOL(handle_display_hotplug);

/**
 * @brief 初始化用于对外提供交互的字符设备
 * 
 */
static void express_gpu_init(struct device *parent)
{
	dev_t my_dev;
	int major;
	struct class *cls;

	int ret1, ret2 = 0;

	printk(DEBUG_HEAD "create express chardev");

	//动态申请字符设备主设备号
	ret1 = alloc_chrdev_region(&my_dev, 0, 2, "express_gpu");

	express_printf(DEBUG_HEAD "alloc_chrdev_region ret %d", ret1);

	major = MAJOR(my_dev);
	express_device_major = major;

	//使用主设备号添加设备，只添加一个次设备
	cdev_init(&express_gpu_dev, &gpu_fops);

	cdev_init(&express_display_dev, &display_fops);

	express_gpu_dev.owner = THIS_MODULE;

	express_display_dev.owner = THIS_MODULE;

	ret1 = cdev_add(&express_gpu_dev, MKDEV(major, 0), 1);

	ret2 = cdev_add(&express_display_dev, MKDEV(major, 1), 1);

	printk(DEBUG_HEAD "cdev_add ret %d %d major %d %d", ret1, ret2, major,
	       MINOR(my_dev));

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	cls = class_create("express_gpu");
#else
	cls = class_create(THIS_MODULE, "express_gpu");
#endif

	express_gpu_cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "express_gpu");

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	cls = class_create("express_display");
#else
	cls = class_create(THIS_MODULE, "express_display");
#endif

	express_display_cls = cls;
	device_create(cls, 0, MKDEV(major, 1), 0, "express_display");
}

static void express_gpu_remove(void)
{
	//remove操作需要移除设备，释放设备号
	device_destroy(express_gpu_cls, MKDEV(express_device_major, 0));
	class_destroy(express_gpu_cls);
	device_destroy(express_display_cls, MKDEV(express_device_major, 1));
	class_destroy(express_display_cls);
	cdev_del(&express_gpu_dev);
	cdev_del(&express_display_dev);
	unregister_chrdev_region(MKDEV(express_device_major, 0), 1);
	express_gpu_cls = NULL;
}

static const struct Express_Dev express_gpu_driver = {
	.device_id = 0,
	.type = 1,
	.name = "express_gpu",
	.probe = express_gpu_init,
	.remove = express_gpu_remove,
};

module_express_driver(express_gpu_driver);
MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DESCRIPTION("express chardev driver");
MODULE_LICENSE("GPL");