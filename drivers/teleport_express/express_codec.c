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
// #include <asm/ptrace.h>

#define DEBUG_HEAD "express_codec "
// #define STD_DEBUG_LOG
#include <linux/printk.h>
#include <linux/teleport_express.h>
#include <linux/dcodec_shared.h>

typedef struct {
	Express_Status_Info status_info;
	wait_queue_head_t read_queue;
	int f_flags;
    CodecDMABuffer *dma_buf;
} Dev_File_Info;

static int next_unique_id = 0;

static int express_device_major;
static struct cdev express_codec_dev;
static struct class *express_cls;

static const struct Express_Dev express_codec_driver;

/**
 * @brief 字符设备的打开函数，直接调用了noseekable_open函数，表示该文件不支持seek操作
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_codec_open(struct inode *inode, struct file *filp)
{
	Dev_File_Info *codec_dev_file_info;
	int unique_id;

	express_printf(DEBUG_HEAD "file open by %d %d file %llx", current->pid,
		 current->tgid, (u64)filp);

	codec_dev_file_info = kzalloc(sizeof(Dev_File_Info), GFP_KERNEL);

	express_status_info_init(&(codec_dev_file_info->status_info),
				 &express_codec_driver);

	unique_id = atomic_fetch_inc((atomic_t *)&next_unique_id);

	codec_dev_file_info->status_info.unique_id = (u64)unique_id;

	codec_dev_file_info->f_flags = filp->f_flags;

	init_waitqueue_head(&codec_dev_file_info->read_queue);

	filp->private_data = (void *)codec_dev_file_info;

	express_printf("uid %d: express_codec_open called", unique_id);

	return nonseekable_open(inode, filp);
}

/**
 * @brief read a callback. blocks until a callback has arrived.
 * 
 * @param filp 文件指针，标识设备
 * @param buf 实际需要释放的用户态内存指针
 * @param len buf的长度
 * @param off 偏移值，应该为0
 * @return ssize_t
 */
static ssize_t express_codec_read(struct file *filp, char __user *buf,
				   size_t len, loff_t *off)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);
	CodecDMABuffer *dma_buf = file_info->dma_buf;
	CodecCallbackData *callback;
	int err;

	if (file_info == NULL || dma_buf == NULL) {
		return 0;
	}

	while (dma_buf->guest_idx >= dma_buf->host_idx) {
		// wait until a callback becomes available
		wait_event_interruptible_timeout(file_info->read_queue,
				file_info->dma_buf == NULL || (dma_buf->guest_idx < dma_buf->host_idx), 1);
		if (file_info->dma_buf == NULL) {
			return 0;
		}
	}

	// great, callback is available

	if (len < sizeof(CodecCallbackData)) {
		pr_err(DEBUG_HEAD "uid %lld: read buffer too small! len %zu required %lu", file_info->status_info.unique_id,
		       len, sizeof(CodecCallbackData));
		return -ENOMEM;
	}

	if (dma_buf->host_idx - dma_buf->guest_idx > CODEC_CALLBACK_BUFFER_LEN) {
		printk(DEBUG_HEAD "uid %lld: dma_buf corrupt! guest idx %d host %d", file_info->status_info.unique_id,
		       dma_buf->guest_idx, dma_buf->host_idx);
		return -EFAULT;
	}

	callback = &dma_buf->callbacks[dma_buf->guest_idx % CODEC_CALLBACK_BUFFER_LEN];

	express_printf(DEBUG_HEAD "uid %lld: read callback guest idx %d host %d event 0x%x data1 %d data2 %d data 0x%llx flags 0x%x", file_info->status_info.unique_id, dma_buf->guest_idx, dma_buf->host_idx, callback->event, callback->data1, callback->data2, callback->data, callback->flags);

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
	if (!access_ok(VERIFY_WRITE, (void __user *)buf, sizeof(CodecCallbackData))) {
#else
	if (!access_ok((void __user *)buf, sizeof(CodecCallbackData))) {
#endif
		printk(DEBUG_HEAD "uid %lld: cannot access user memory!", file_info->status_info.unique_id);
		return -EPERM;
	}

	err = copy_to_user(
		buf, callback,
		sizeof(CodecCallbackData));
	if (err != 0) {
		pr_err(DEBUG_HEAD
				"read copy_to_user error %llx",
				(u64)file_info);
		return -EFAULT;
	}

	atomic_add(1, (atomic_t *)&(dma_buf->guest_idx));

	return sizeof(CodecCallbackData);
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
static ssize_t express_codec_write(struct file *filp, const char __user *buf,
				  size_t len, loff_t *off)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);
	int write_cnt;

	if (file_info == NULL) {
		return 0;
	}

	if (len < 16) {
		return -EINVAL;
	}

	write_cnt =
		exchange_with_serialize_data(&file_info->status_info,
					     (char *)buf, len, USER_DATA_TYPE,
					     USER_DATA_TYPE);

	return write_cnt;
}

/**
 * Express codec driver ioctl
 * IOC_ENABLE_CALLBACK: enable host-side callbacks.
*/
static long express_codec_ioctl(struct file *filp, unsigned int cmd,
				 unsigned long arg)
{
	Dev_File_Info *file_info = (Dev_File_Info *)filp->private_data;
	if (file_info == NULL) {
		return 0;
	}
	express_printf("uid %lld: express_codec_ioctl with cmd %d", file_info->status_info.unique_id, cmd);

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
	case IOC_ENABLE_CALLBACK: {
		if (file_info->dma_buf != NULL) {
			printk(DEBUG_HEAD "uid %lld: callback already enabled", file_info->status_info.unique_id);
			break;
		}

		file_info->dma_buf = (CodecDMABuffer *)kzalloc(sizeof(CodecDMABuffer), GFP_KERNEL);

		file_info->dma_buf->size = sizeof(CodecDMABuffer);

		printk(DEBUG_HEAD "uid %lld: register dma buffer", file_info);
		register_teleport_DMA_buffer(
			&(file_info->status_info),
			(char *)file_info->dma_buf,
			sizeof(CodecDMABuffer),
			KERNEL_DATA_TYPE);

		express_printf(DEBUG_HEAD "uid %lld:  enable interrupt", file_info->status_info.unique_id);
		atomic_set((atomic_t *)&(file_info->status_info.irq_enable), 1);
		register_teleport_irq(&(file_info->status_info), NULL);
	} break;

	case IOC_DISABLE_CALLBACK: {
		if (file_info->dma_buf == NULL) {
			break;
		}

		printk(DEBUG_HEAD "uid %lld: unregister dma buffer", file_info);

		atomic_set((atomic_t *)&(file_info->status_info.irq_enable), 0);

		release_teleport_DMA_buffer((char *)file_info->dma_buf,
							sizeof(CodecDMABuffer),
							KERNEL_DATA_TYPE);

		// make blocking reads exit
		void *_buf = file_info->dma_buf;
		file_info->dma_buf = NULL;
		wake_up_all(&file_info->read_queue);

		// need to delay, since a blocking read might be in progress
		delay_free(_buf, 10000, KERNEL_DATA_TYPE);
	} break;

	default:
		pr_err("ENOTTY %u arg %llx", cmd, (unsigned long long)arg);
		return -ENOTTY;
	}

	return 0;
}


static long express_codec_compat_ioctl(struct file *filp, unsigned int cmd,
					unsigned long arg)
{
	void __user *arg64 = compat_ptr(arg);
	return express_codec_ioctl(filp, cmd, (unsigned long)arg64);
}


/**
 * @brief close express codec. destroys the host-side component as well.
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_codec_release(struct inode *inode, struct file *filp)
{
	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;
	u64 t_buf[2];
	int err = 0;

	express_printf(DEBUG_HEAD "+enter file close %llx %llx", (u64)filp,
		 (u64)info);

	if (info == NULL) {
		return -EFAULT;
	}

	// 避免文件被关闭两次
	filp->private_data = NULL;

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CODEC_DEVICE_ID,
				 SYNC_FUN_ID(DCODEC_FUN_DestroyComponent));
	t_buf[1] = 0;

	err = exchange_with_serialize_data(
		&info->status_info, (char *)t_buf, 16,
		VKERNEL_DATA_TYPE, VKERNEL_DATA_TYPE);

	express_printf(DEBUG_HEAD "uid %lld: file close by %d %d name %s file %llx", info->status_info.unique_id,
		 current->pid, current->tgid, info->status_info.dev->name,
		 (u64)filp);

	// 注意，就算此时ref_counter加1后等于0，也不能认为此时可以释放info，因为可能虚拟中断还没回收完成，得等待中断完全结束后，才能执行释放操作，否则会造成内存越界修改
	// 这里直接等irq完结后才继续下一步操作，保证不出现问题

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CODEC_DEVICE_ID,
					EXPRESS_TERMINATE_FUN_ID);
	t_buf[1] = 0;

	// 已经修改了exchange_with_serialize_data的逻辑，假如调用是EXPRESS_TERMINATE_FUN_ID，则会彻底等待调用的完全返回，从源头上杜绝了还有调用在路上的可能
	err = exchange_with_serialize_data((Express_Status_Info *)info,
						(char *)t_buf, 16,
						VKERNEL_DATA_TYPE,
						VKERNEL_DATA_TYPE);

	// 使用timer来解决被中断情况下的，info释放问题
	if (err < 0) {
		printk(DEBUG_HEAD
				"terminate with error %d (try free with timer)",
				err);

		// 被中断的情况下，要等20s
		delay_free(info, 20000, VKERNEL_DATA_TYPE);
		return 0;
	}

	delay_free(info, 10000, KERNEL_DATA_TYPE);

	return 0;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations fops = {
	.owner = THIS_MODULE,
	.open = express_codec_open,
	.read = express_codec_read,
	.write = express_codec_write,
	.unlocked_ioctl = express_codec_ioctl,
	.compat_ioctl = express_codec_compat_ioctl,

	.llseek = no_llseek,
	.release = express_codec_release,
};

/**
 * @brief 初始化用于对外提供交互的字符设备
 * 
 */
static void express_codec_init(struct device *parent)
{
	dev_t my_dev;
	int major;
	struct class *cls;

	printk("express_codec_init called. module init");

	//动态申请字符设备主设备号
	alloc_chrdev_region(&my_dev, 0, 1, "express_codec");

	major = MAJOR(my_dev);
	express_device_major = major;

	//使用主设备号添加设备，只添加一个次设备
	cdev_init(&express_codec_dev, &fops);
	cdev_add(&express_codec_dev, MKDEV(major, 0), 1);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 4, 0)
	cls = class_create("express_codec");
#else
	cls = class_create(THIS_MODULE, "express_codec");
#endif

	express_cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "express_codec");
}

static void express_codec_remove(void)
{
	printk("express_codec_remove called. module remove");
	//remove操作需要移除设备，释放设备号
	device_destroy(express_cls, MKDEV(express_device_major, 0));
	class_destroy(express_cls);
	cdev_del(&express_codec_dev);
	unregister_chrdev_region(MKDEV(express_device_major, 0), 1);
	express_cls = NULL;
}

static void express_codec_irq_handle(Express_Status_Info *info, int buf_index,
				      int buf_len, void *private_data)
{
	Dev_File_Info *file_info;

	if (info == NULL) {
		return;
	}

	file_info = container_of(info, Dev_File_Info, status_info);

	express_printf(DEBUG_HEAD "irq interrupt buf_index %d buf_len %d file_info %p\n",
			 buf_index, buf_len, file_info);

	wake_up_interruptible(&file_info->read_queue);

	return;
}

static const struct Express_Dev express_codec_driver = {
	.device_id = EXPRESS_CODEC_DEVICE_ID,
	.type = 1,
	.name = "express_codec",
	.probe = express_codec_init,
	.remove = express_codec_remove,
	.irq_handle = express_codec_irq_handle,
};

module_express_driver(express_codec_driver);
MODULE_AUTHOR("Jiaxing Qiu<jx.qiu@outlook.com>");
MODULE_DESCRIPTION("express codec chardev driver");
MODULE_LICENSE("GPL");
