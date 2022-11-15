#include <linux/cdev.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <asm/ioctl.h>
#include <uapi/asm-generic/ioctl.h>
#include <asm/compat.h>
#include <linux/ioctl.h>
#include <linux/mm.h>

#define DEBUG_HEAD "express_cdev "

#include <linux/teleport_express.h>

typedef struct {
	Express_Status_Info status_info;

	u64 device_id;
	u64 thread_id;
	u64 unique_id;

	u32 should_free;
	u32 ref_counter;

	// volatile int32_t should_sync;
	// //下面这几个参数都是用于计算时延的

} Dev_File_Info;

#define IOC_MAGIC 0xE6

#define IOC_PIN_ONE_PAGE _IOW(IOC_MAGIC, 1, int)
#define IOC_PUT_ONE_PAGE _IOW(IOC_MAGIC, 2, int)

#define IOC_MAXNR 2

static int express_device_major;
static struct cdev express_char_dev;
static struct class *express_cls;

static const struct Express_Dev express_cdev_driver;

/**
 * @brief 字符设备的打开函数，直接调用了noseekable_open函数，表示该文件不支持seek操作
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_cdev_open(struct inode *inode, struct file *filp)
{
	Dev_File_Info *file_info = kmalloc(sizeof(Dev_File_Info), GFP_KERNEL);
	express_status_info_init(&(file_info->status_info));

	express_printf(DEBUG_HEAD "file open by %d %d", current->pid,
		       current->tgid);

	file_info->thread_id = (u64)current->pid;
	file_info->unique_id = (u64)filp;
	file_info->device_id = 0;
	file_info->should_free = 0;
	file_info->ref_counter = 0;

	file_info->status_info.dev = &express_cdev_driver;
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
static ssize_t express_cdev_read(struct file *filp, char __user *buf,
				 size_t len, loff_t *off)
{
	//暂时抛弃read

	return len;
}

static int express_cdev_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
	struct page *now_one_page;
	int page_num;
	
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

	if (_IOC_DIR(cmd) & _IOC_WRITE) {
		if (!access_ok(VERIFY_WRITE, (void __user *)arg,
			       _IOC_SIZE(cmd))) {
			printk(DEBUG_HEAD "error! access failed!");
			return -EFAULT;
		}
	}

	switch (cmd) {
	case IOC_PIN_ONE_PAGE: {
		page_num = get_user_pages_fast(((u64)arg) & PAGE_MASK, 1,
						   false, &now_one_page);
		if (page_num == 1) {
			return 0;
		} else {
			printk(DEBUG_HEAD "error! IOC_PIN_ONE_PAGE %d",
			       page_num);
			return -EFAULT;
		}
	} break;
	case IOC_PUT_ONE_PAGE: {
		
		page_num = get_user_pages_fast(((u64)arg) & PAGE_MASK, 1,
						   false, &now_one_page);
		if (page_num == 1) {
			put_page(now_one_page);
			put_page(now_one_page);
			return 0;
		} else {
			printk(DEBUG_HEAD "error! IOC_PIN_ONE_PAGE %d",
			       page_num);
			return -EFAULT;
		}
	} break;

	default:
		printk("ENOTTY cmd %u arg %llx", cmd, (unsigned long long)arg);
		return -ENOTTY;
	}

	return 0;
}

static int express_cdev_compat_ioctl(struct file *filp, unsigned int cmd,
				     unsigned long arg)
{
	void __user *arg64 = compat_ptr(arg);
	return express_cdev_ioctl(filp, cmd, (unsigned long)arg64);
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
static ssize_t express_cdev_write(struct file *filp, const char __user *buf,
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

	write_cnt = exchange_with_serialize_data(
		(Express_Status_Info *)file_info, buf, len, USER_DATA_TYPE);
	if (write_cnt > 0) {
		atomic_add(write_cnt, (atomic_t *)&(file_info->ref_counter));
	}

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
static int express_cdev_release(struct inode *inode, struct file *filp)
{
	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;

	u64 t_buf[2];
	int err = 0;

	if (info == NULL) {
		return -EFAULT;
	}

	if(info->device_id == 0)
	{
		kfree(info);
		return 0;
	}

	t_buf[0] = DEVICE_FUN_ID(info->device_id, EXPRESS_TERMINATE_FUN_ID);
	t_buf[1] = 0;

	err = exchange_with_serialize_data((Express_Status_Info *)info,
					       (char *)t_buf, 16, KERNEL_DATA_TYPE);

	atomic_add(1, (atomic_t *)&(info->ref_counter));
	info->should_free = 1;

	filp->private_data = NULL;

	return err;

	// Teleport_Express_Flag_Buf *flag_buf =
	// 	kmem_cache_alloc(flag_buf_cache, GFP_KERNEL);

	// // kmalloc(sizeof(Teleport_Express_Flag_Buf), GFP_KERNEL);

	// if (flag_buf == NULL) {
	// 	express_printf(DEBUG_HEAD "kmem_cache_alloc error\n");
	// 	return -EFAULT;
	// }

	// // printk("ret_buf %llu\n",(u64)ret_buf);
	// memset(flag_buf, 0, sizeof(Teleport_Express_Flag_Buf));
	// //单独将id数据和flag放在一起
	// //这里单独用一个ret_buf来保存id和flag是因为，ack函数是在中断处理函数中，没有进程上下文，
	// //根据地址无法确定用户空间所处的页面，因此只能放到内核空间中，这样能够直接获得flag，从而进行设置

	// flag_buf->touch = 0;

	// flag_buf->dev_info = info;
	// atomic_add(1, &(info->ref_counter));

	// express_printf("file close now %llu %llu %llu %lx", (u64)current->pid,
	// 	       info->thread_id, (u64)current->tgid, info);

	// //内核态时pid就是线程id，而不是process id,tgid is process_id
	// flag_buf->thread_id = (u64)current->pid;
	// flag_buf->process_id = (u64)current->tgid;
	// flag_buf->unique_id = info->unique_id;

	// flag_buf->para_data[0].data = flag_buf;
	// flag_buf->para_data[0].data_len = sizeof(Teleport_Express_Flag_Buf);
	// flag_buf->para_data[0].is_kernel = 1;

	// flag_buf->id = invoke_id;
	// flag_buf->para_num = 0;

	// int64_t err = fill_pages_sgs(flag_buf);
	// if (err != 0) {
	// 	return err;
	// }
	// //通道关闭的终结调用不能是同步的，不然假如出现啥问题导致阻塞，会直接导致系统崩溃
	// flag_buf->need_sync = 0;
	// err = send_to_host(flag_buf);

	// info->is_close = 1;

	// filp->private_data = NULL;

	// return err;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations fops = {
	.owner = THIS_MODULE,
	.open = express_cdev_open,
	.read = express_cdev_read,
	.write = express_cdev_write,
	.unlocked_ioctl = express_cdev_ioctl,
	.compat_ioctl = express_cdev_compat_ioctl,
	.llseek = no_llseek,
	.release = express_cdev_release,
};

// static int my_uevent(struct device *dev, struct kobj_uevent_env *env){
// 	//express_printf("mygpu add mode\n");
// 	add_uevent_var(env,"DEVMODE=%#o",0660);
// 	return 0;
// }
// static char * my_devnode(struct device *dev,umode_t *mode){
// 	if(mode){
// 		*mode=0660;

// 	}
// 	return NULL;
// }

/**
 * @brief 初始化用于对外提供交互的字符设备
 * 
 */
static void express_cdev_init(void)
{
	dev_t my_dev;
	int major;
	struct class *cls;


	//动态申请字符设备主设备号
	alloc_chrdev_region(&my_dev, 0, 1, "teleport_express");

	major = MAJOR(my_dev);
	express_device_major = major;

	//使用主设备号添加设备，只添加一个次设备
	cdev_init(&express_char_dev, &fops);
	cdev_add(&express_char_dev, MKDEV(major, 0), 1);

	//下面是替代mknod的操作，在/dev目录下添加一个my_gpu设备
	cls = class_create(THIS_MODULE, "teleport_express");
	// cls->dev_uevent=my_uevent;
	// cls->devnode=my_devnode;

	express_cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "teleport_express");

	printk("create express chardev");

	//express_printf(DEBUG_HEAD"device ready ok\n");
}

static void express_cdev_remove(void)
{
	//remove操作需要移除设备，释放设备号
	device_destroy(express_cls, MKDEV(express_device_major, 0));
	class_destroy(express_cls);
	cdev_del(&express_char_dev);
	unregister_chrdev_region(MKDEV(express_device_major, 0), 1);
	express_cls = NULL;
}

static void express_cdev_release_callback(Express_Status_Info *info)
{
	Dev_File_Info *file_info = (Dev_File_Info *)info;
	if (file_info != NULL &&
	    atomic_sub_return(1, (atomic_t *)&(file_info->ref_counter)) == 0) {
		if (file_info->should_free) {
			kfree(file_info);
			printk(DEBUG_HEAD "file success close");
		}
	}
	return;
}

static const struct Express_Dev express_cdev_driver = {
	.device_id = 0,
	.type = 1,
	.name = "express_cdev",
	.probe = express_cdev_init,
	.remove = express_cdev_remove,
	.ack_handle = express_cdev_release_callback,
	// .irq_handle = NULL,

};

module_express_driver(express_cdev_driver);
MODULE_DESCRIPTION("express chardev driver");
MODULE_LICENSE("GPL");