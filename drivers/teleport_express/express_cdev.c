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

#include <linux/timer.h>
#include <linux/jiffies.h>

#define DEBUG_HEAD "express_cdev "
// #define STD_DEBUG_LOG

#include <linux/teleport_express.h>

typedef struct Gralloc_Gbuffer_Info {
	uint64_t gbuffer_id;
	int width;
	int height;
	int format;
	int pixel_size;
	int size;
	int stride;
	int usage;
} __attribute__((packed, aligned(4))) Gralloc_Gbuffer_Info;

typedef struct {
	Express_Status_Info status_info;

	u64 device_id;
	u64 thread_id;
	u64 unique_id;

	// u32 should_free;
	// u32 ref_counter;

	u8 is_mapped;
	u8 has_sent;
	u8 is_alloced;
	u8 host_has_data;
	u32 virt_size;
	u32 page_num;
	u64 gbuffer_id;
	u8 *virt_addr;
	struct page **virt_addr_pages;

	Gralloc_Gbuffer_Info gbuffer_info;

	// volatile int32_t should_sync;
	// //下面这几个参数都是用于计算时延的

} Dev_File_Info;

#define IOC_MAGIC 0xE6

// 由于内存是按页给用户态程序分配的，所以只要前几个字节访问ok，那后面也是ok的
#define IOC_PIN_ONE_PAGE _IOW(IOC_MAGIC, 1, int)
#define IOC_PUT_ONE_PAGE _IOW(IOC_MAGIC, 2, int)
#define IOC_GET_GBUFFER_ID _IOW(IOC_MAGIC, 3, int)
#define IOC_FLUSH_GBUFFER _IO(IOC_MAGIC, 4)
#define IOC_PUT_GBUFFER_INFO _IOWR(IOC_MAGIC, 5, int)
#define IOC_RELEASE_GBUFFER _IO(IOC_MAGIC, 6)
#define IOC_GPU_THREAD_FLUSH_GBUFFER _IO(IOC_MAGIC, 7)
#define IOC_SYNC_GBUFFER _IO(IOC_MAGIC, 8)
#define IOC_GET_DEBUG_SETTING _IOW(IOC_MAGIC, 9, int)

#define IOC_MAXNR 9

#define GBUFFER_DOWNLOAD (1 << 0)
#define GBUFFER_UPLOAD (2 << 0)

#define HBM_USE_CPU_READ (1ULL << 0) /**< CPU read buffer */
#define HBM_USE_CPU_WRITE (1ULL << 1) /**< CPU write memory */
#define HBM_USE_HW_RENDER (1ULL << 8)

#define FUNID_Terminate_Gbuffer                                                \
	(DEVICE_FUN_ID(EXPRESS_DISPLAY_DEVICE_ID, SYNC_FUN_ID(1)))

#define FUNID_Alloc_Gbuffer                                                    \
	(DEVICE_FUN_ID(EXPRESS_DISPLAY_DEVICE_ID, HOST_SYNC_FUN_ID(2)))

#define FUNID_Gbuffer_Download                                                 \
	(DEVICE_FUN_ID(EXPRESS_DISPLAY_DEVICE_ID, SYNC_FUN_ID(3)))

#define FUNID_Gbuffer_Upload (DEVICE_FUN_ID(EXPRESS_DISPLAY_DEVICE_ID, 4))

#define FUNID_Sync_Gbuffer                                                     \
	(DEVICE_FUN_ID(EXPRESS_DISPLAY_DEVICE_ID, HOST_SYNC_FUN_ID(5)))



#define FUNID_GPU_Gbuffer_Download                                             \
	(DEVICE_FUN_ID(EXPRESS_GPU_DEVICE_ID, SYNC_FUN_ID(5001)))

#define FUNID_GPU_Gbuffer_Upload (DEVICE_FUN_ID(EXPRESS_GPU_DEVICE_ID, 5002))

#define FUNID_GPU_Alloc_Gbuffer                                                \
	(DEVICE_FUN_ID(EXPRESS_GPU_DEVICE_ID, HOST_SYNC_FUN_ID(5003)))

static int express_device_major;
static struct cdev express_char_dev;
static struct cdev express_display_dev;

static struct class *teleport_express_cls;
static struct class *express_display_cls;

static const struct Express_Dev express_cdev_driver;

static u32 static_gbuffer_id = 1;

static vm_fault_t express_mmap_fault(struct vm_fault *vmf)
{
	Dev_File_Info *file_info = vmf->vma->vm_private_data;

	u64 offset = vmf->pgoff << PAGE_SHIFT;

	file_info->is_mapped = 1;

	if (vmf->pgoff > file_info->page_num) {
		printk(DEBUG_HEAD
		       "error offset %d size %d page_num %d gpoff %ld",
		       offset, file_info->virt_size, file_info->page_num,
		       vmf->pgoff);
		return VM_FAULT_SIGBUS;
	}

	vmf->page = file_info->virt_addr_pages[vmf->pgoff];

	get_page(vmf->page);

	express_printf(
		DEBUG_HEAD
		"express_fault gbuffer_id %llx offset %lld pgoff %ld virt_addr %llx",
		file_info->gbuffer_id, offset, vmf->pgoff,
		file_info->virt_addr);

	return 0;
}

static void express_mmap_close(struct vm_area_struct *vma)
{
	Dev_File_Info *file_info = vma->vm_private_data;

	file_info->is_mapped = 0;
	printk(DEBUG_HEAD "gbuffer_id %llx is mmap close",
	       file_info->gbuffer_id);
}

static const struct vm_operations_struct express_vm_ops = {
	.fault = express_mmap_fault,
	.close = express_mmap_close,
};

/**
 * @brief 字符设备的打开函数，直接调用了noseekable_open函数，表示该文件不支持seek操作
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_cdev_open(struct inode *inode, struct file *filp)
{
	// 这里使用vmalloc来分配实际上比较浪费空间（因为它分配至少一个页面），但是为了为了与vrit_addr兼容的传递gbuffer_info，故而修改为一致的虚拟地址
	// Dev_File_Info *file_info = kzalloc(sizeof(Dev_File_Info), GFP_KERNEL);
	Dev_File_Info *file_info = vzalloc(sizeof(Dev_File_Info));
	get_page(vmalloc_to_page(file_info));

	express_status_info_init(&(file_info->status_info),
				 &express_cdev_driver);

	printk(DEBUG_HEAD "file %llx open by %d %d", (u64)file_info,
	       current->pid, current->tgid);

	file_info->thread_id = (u64)current->pid;
	file_info->unique_id = (u64)filp;
	file_info->device_id = 0;
	// file_info->should_free = 0;
	// file_info->ref_counter = 0;

	file_info->status_info.unique_id = file_info->unique_id;

	filp->private_data = (void *)file_info;

	return nonseekable_open(inode, filp);
	// return 0;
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

static int create_gbuffer_vmem(Dev_File_Info *info, u64 map_size)
{
	u64 page_num;
	u8 *virt_addr = NULL;
	struct page **all_pages = NULL;
	int err;

	printk(DEBUG_HEAD "gbuffer_id %llx create_gbuffer_vmem %llu",
	       info->gbuffer_id, map_size);

	virt_addr = (u8 *)vmalloc(map_size);

	ensure_data_in_page(virt_addr, map_size, VKERNEL_DATA_TYPE);

	if (virt_addr == NULL) {
		printk(DEBUG_HEAD "vmalloc error nomem size %d %dGB", map_size,
		       map_size / 1024 / 1024);
		return -ENOMEM;
	}

	page_num = (((((u64)(virt_addr) + map_size - 1) & PAGE_MASK) -
		     ((u64)(virt_addr)&PAGE_MASK)) >>
		    PAGE_SHIFT) +
		   1;

	if (info->virt_addr_pages == NULL) {
		if (page_num * sizeof(struct page *) <=
		    KMALLOC_MAX_CACHE_SIZE) {
			all_pages = kzalloc(page_num * sizeof(struct page *),
					    GFP_KERNEL);
		} else {
			all_pages = vzalloc(page_num * sizeof(struct page *));
		}
	} else {
		all_pages = info->virt_addr_pages;
	}

	if (all_pages == NULL) {
		vfree(virt_addr);
		return -ENOMEM;
	}

	err = get_data_pages(virt_addr, map_size, VKERNEL_DATA_TYPE, all_pages,
			     page_num);

	if (err < 0) {
		if (page_num * sizeof(struct page *) <=
		    KMALLOC_MAX_CACHE_SIZE) {
			kfree(all_pages);
		} else {
			vfree(all_pages);
		}
		vfree(virt_addr);

		return err;
	}

	info->page_num = page_num;
	info->virt_size = map_size;
	info->virt_addr = virt_addr;
	info->virt_addr_pages = all_pages;
	info->is_alloced = 1;

	return 0;
}

static void destroy_gbuffer_vmem(Dev_File_Info *info)
{
	int i = 0;
	if (info->virt_addr_pages != NULL) {
		for (i = 0; i < info->page_num; i++) {
			if (info->virt_addr_pages[i] != NULL) {
				put_page(info->virt_addr_pages[i]);
			}
		}

		if (info->page_num * sizeof(struct page *) <=
		    KMALLOC_MAX_CACHE_SIZE) {
			kfree(info->virt_addr_pages);
		} else {
			vfree(info->virt_addr_pages);
		}

		printk(DEBUG_HEAD "gbuffer_id %llx release put_page",
		       info->gbuffer_id);
		info->virt_addr_pages = NULL;
	}

	if (info->virt_addr != NULL) {
		vfree(info->virt_addr);
		info->virt_addr = NULL;
	}

	info->is_alloced = 0;

	return;
}

static void sync_gbuffer_data(Dev_File_Info *file_info, u64 sync_param,
			      bool is_display)
{
	u64 t_buf[6];
	int err = 0;

	// @todo 确认以下逻辑是否与系统内保持一致
	if (file_info->is_mapped == 0) {
		if (sync_param == GBUFFER_UPLOAD) {
			return;
		}
		if (file_info->is_alloced == 0) {
			if (sync_param == GBUFFER_DOWNLOAD) {
				err = create_gbuffer_vmem(file_info,
							  file_info->virt_size);
				if (err < 0) {
					printk(DEBUG_HEAD
					       "error %d when create_gbuffer_vmem (sync_gbuffer_data)",
					       err);
				}
			} else {
				return;
			}
		}
	}
	express_printf("sync_gbuffer_data sync_param %llu", sync_param);

	if (file_info->host_has_data == 0) {
		if (is_display) {
			t_buf[0] = FUNID_Alloc_Gbuffer;
		} else {
			t_buf[0] = FUNID_GPU_Alloc_Gbuffer;
		}
		t_buf[1] = 2;

		t_buf[2] = sizeof(Gralloc_Gbuffer_Info);
		t_buf[3] = (u64) & (file_info->gbuffer_info);

		// size是没有进行内存4k对齐的，比virt_size稍小
		t_buf[4] = (u64)file_info->gbuffer_info.size;
		t_buf[5] = (u64)file_info->virt_addr;

		err = exchange_with_serialize_data(
			(Express_Status_Info *)(is_display ? NULL : file_info),
			(char *)t_buf, 8 * 6, VKERNEL_DATA_TYPE,
			VKERNEL_DATA_TYPE);
		if (err < 0) {
			printk(DEBUG_HEAD
			       "err! sync_gbuffer_data send big data exchange_with_serialize_data return err %d data_size %d",
			       err, file_info->gbuffer_info.size);
		}
		if (is_display == 0) {
			// atomic_add(1, (atomic_t *)&(file_info->ref_counter));
			file_info->has_sent = 1;
		}

		file_info->host_has_data = 1;
	}

	if (is_display) {
		if (sync_param == GBUFFER_UPLOAD) {
			t_buf[0] = FUNID_Gbuffer_Upload;
		} else {
			t_buf[0] = FUNID_Gbuffer_Download;
		}
	} else {
		if (sync_param == GBUFFER_UPLOAD) {
			t_buf[0] = FUNID_GPU_Gbuffer_Upload;
		} else {
			t_buf[0] = FUNID_GPU_Gbuffer_Download;
		}
	}
	t_buf[1] = 1;

	t_buf[2] = sizeof(Gralloc_Gbuffer_Info);
	t_buf[3] = (u64) & (file_info->gbuffer_info);

	err = exchange_with_serialize_data(
		(Express_Status_Info *)(is_display ? NULL : file_info),
		(char *)t_buf, 8 * 4, VKERNEL_DATA_TYPE, VKERNEL_DATA_TYPE);

	if (err < 0) {
		printk(DEBUG_HEAD
		       "err! sync_gbuffer_data send info exchange_with_serialize_data return err %d",
		       err);
	}
	if (is_display == 0) {
		// atomic_add(1, (atomic_t *)&(file_info->ref_counter));
		file_info->has_sent = 1;
	}

	return;
}

static long express_cdev_ioctl(struct file *filp, unsigned int cmd,
			       unsigned long arg)
{
	struct page *now_one_page;
	int page_num, ret_num, err;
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
		if (!access_ok(VERIFY_WRITE, (void __user *)arg, _IOC_SIZE(cmd))) {
#else
		if (!access_ok((void __user *)arg, _IOC_SIZE(cmd))) {
#endif
			printk(DEBUG_HEAD "error! access write failed!");
			return -EFAULT;
		}
	}

	switch (cmd) {
	case IOC_PIN_ONE_PAGE: {
		// page_num = get_user_pages_fast(((u64)arg) & PAGE_MASK, 1, false,
		// 			       &now_one_page);
		// if (page_num == 1) {
		// 	return 0;
		// } else {
		// 	printk(DEBUG_HEAD "error! IOC_PIN_ONE_PAGE %d",
		// 	       page_num);
		// 	return -EFAULT;
		// }
	} break;
	case IOC_PUT_ONE_PAGE: {
		// page_num = get_user_pages_fast(((u64)arg) & PAGE_MASK, 1, false,
		// 			       &now_one_page);
		// if (page_num == 1) {
		// 	put_page(now_one_page);
		// 	put_page(now_one_page);
		// 	return 0;
		// } else {
		// 	printk(DEBUG_HEAD "error! IOC_PIN_ONE_PAGE %d",
		// 	       page_num);
		// 	return -EFAULT;
		// }
	} break;
	case IOC_GET_GBUFFER_ID: {
		ret_num = copy_to_user((void __user *)arg,
				       &(file_info->gbuffer_id), sizeof(u64));
		if (ret_num != 0) {
			return -EFAULT;
		}
	} break;
	case IOC_FLUSH_GBUFFER: {
		if (file_info->gbuffer_id == 0) {
			return -EPERM;
		}
		if (file_info->virt_addr == NULL) {
			return -ENXIO;
		}
		if ((u64)arg == GBUFFER_UPLOAD &&
		    (file_info->gbuffer_info.usage & HBM_USE_CPU_WRITE) == 0) {
			return -EFAULT;
		}
		if ((u64)arg == GBUFFER_DOWNLOAD &&
		    ((file_info->gbuffer_info.usage & HBM_USE_CPU_READ) == 0 ||
		     (file_info->gbuffer_info.usage & HBM_USE_HW_RENDER) ==
			     0)) {
			return -EFAULT;
		}
		sync_gbuffer_data(file_info, (u64)arg, true);
	} break;
	case IOC_PUT_GBUFFER_INFO: {
		if (file_info->gbuffer_id != 0) {
			return -EPERM;
		}
		ret_num = copy_from_user(&(file_info->gbuffer_info),
					 (void __user *)arg,
					 sizeof(Gralloc_Gbuffer_Info));
		if (ret_num != 0) {
			return -EFAULT;
		}
		if (file_info->gbuffer_info.width == 0 ||
		    file_info->gbuffer_info.height == 0 ||
		    file_info->gbuffer_info.pixel_size == 0 ||
		    file_info->gbuffer_info.size == 0 ||
		    file_info->gbuffer_info.stride == 0 ||
		    file_info->gbuffer_info.usage == 0) {
			return -EINVAL;
		}

		file_info->gbuffer_id =
			((file_info->thread_id) << 32) +
			(u64)atomic_add_return(1,
					       (atomic_t *)&static_gbuffer_id);

		printk(DEBUG_HEAD
		       "put gbuffer info id %llx w %d h %d pixel %d size %d",
		       file_info->gbuffer_id, file_info->gbuffer_info.width,
		       file_info->gbuffer_info.height,
		       file_info->gbuffer_info.pixel_size,
		       file_info->gbuffer_info.size);

		file_info->gbuffer_info.gbuffer_id = file_info->gbuffer_id;

		ret_num = copy_to_user((void __user *)arg,
				       &(file_info->gbuffer_info),
				       sizeof(Gralloc_Gbuffer_Info));
		if (ret_num != 0) {
			return -EFAULT;
		}

		// printk(DEBUG_HEAD "IOC_PUT_GBUFFER_INFO ok");

	} break;
	case IOC_RELEASE_GBUFFER: {
		if (file_info->gbuffer_id != 0 || file_info->is_mapped ||
		    file_info->host_has_data) {
			printk(DEBUG_HEAD
			       "release mapped gbuffer is_mapped %d host_has_data %d\n",
			       file_info->is_mapped, file_info->host_has_data);
			return -EPERM;
		}
		destroy_gbuffer_vmem(file_info);
	} break;
	case IOC_GPU_THREAD_FLUSH_GBUFFER: {
		if (file_info->gbuffer_id != 0) {
			return -EPERM;
		}
		if (file_info->virt_addr == NULL) {
			return -ENXIO;
		}
		if ((u64)arg == GBUFFER_UPLOAD &&
		    (file_info->gbuffer_info.usage & HBM_USE_CPU_WRITE) == 0) {
			return -EFAULT;
		}
		if ((u64)arg == GBUFFER_DOWNLOAD &&
		    ((file_info->gbuffer_info.usage & HBM_USE_CPU_READ) == 0 ||
		     (file_info->gbuffer_info.usage & HBM_USE_HW_RENDER) ==
			     0)) {
			return -EFAULT;
		}
		sync_gbuffer_data(file_info, (u64)arg, false);
	} break;
	case IOC_SYNC_GBUFFER: {
		if (file_info->gbuffer_id != 0) {
			return -EPERM;
		}
		t_buf[0] = FUNID_Sync_Gbuffer;
		t_buf[1] = 0;
		err = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 2,
						   VKERNEL_DATA_TYPE,
						   VKERNEL_DATA_TYPE);
		if (err < 0) {
			printk(DEBUG_HEAD "IOC_SYNC_GBUFFER fail! err %d", err);
			return err;
		}
	} break;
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
	default:
		printk(DEBUG_HEAD "ENOTTY cmd %u arg %llx", cmd,
		       (unsigned long long)arg);
		return -ENOTTY;
	}

	return 0;
}

static long express_cdev_compat_ioctl(struct file *filp, unsigned int cmd,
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

struct timer_list_data {
	struct timer_list timer;
	void *free_ptr;
};

static void auto_free_timer(struct timer_list *timer)
{
	struct timer_list_data *timer_data = (struct timer_list_data *)timer;
	printk(DEBUG_HEAD "auto_free_timer free %llx", timer_data->free_ptr);
	vfree(timer_data->free_ptr);
	kfree(timer_data);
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
	struct timer_list_data *free_timer;

	u64 t_buf[4];
	int err = 0;

	if (info == NULL) {
		return -EFAULT;
	}

	filp->private_data = NULL;

	if (info->gbuffer_id != 0 && info->host_has_data) {
		t_buf[0] = FUNID_Terminate_Gbuffer;
		t_buf[1] = 1;
		t_buf[2] = sizeof(Gralloc_Gbuffer_Info);
		t_buf[3] = (u64) & (info->gbuffer_info);

		err = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
						   VKERNEL_DATA_TYPE,
						   VKERNEL_DATA_TYPE);
		if (err < 0) {
			return -EFAULT;
		}
	}

	destroy_gbuffer_vmem(info);
	put_page(vmalloc_to_page(info));

	printk(DEBUG_HEAD
	       "release gbuffer %llx ptr %llx has_sent %d device_id %llu tid %d pid %d",
	       info->gbuffer_id, (u64)info, (int)info->has_sent,
	       info->device_id, (int)current->pid, (int)current->tgid);


	// 干脆等10s后释放，避免有调用还在host那边的情况
	// 一般情况下，以系统能够跑起来的速度，10s也应该够了
	// 除非传到host端的异步调用极其费时间，导致延迟超过了10s
	free_timer = kmalloc(sizeof(struct timer_list_data), GFP_KERNEL);
	timer_setup(&(free_timer->timer), auto_free_timer, 0);
	free_timer->timer.expires = jiffies + msecs_to_jiffies(10000);
	free_timer->free_ptr = info;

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
			printk(DEBUG_HEAD "terminate with error %d (try free with timer)", err);
			
			// 被中断的情况下，要等20s
			free_timer->timer.expires = jiffies + msecs_to_jiffies(20000);
			add_timer(&(free_timer->timer));
			return 0;
		}
	}

	add_timer(&(free_timer->timer));
	// vfree(info);

	// info->should_free = 1;

	// // display和gpu都得调用这个，因为不调用这个就没法确定什么时候该释放info
	// // 因为两者都可能有还在路上未返回的调用，可能会出现双重释放的问题
	// if (info->has_sent) {
	// 	t_buf[0] = DEVICE_FUN_ID(info->device_id,
	// 				 EXPRESS_TERMINATE_FUN_ID);
	// 	t_buf[1] = 0;

	// 	err = exchange_with_serialize_data((Express_Status_Info *)info,
	// 					   (char *)t_buf, 16,
	// 					   VKERNEL_DATA_TYPE,
	// 					   KERNEL_DATA_TYPE);

	// 	if (atomic_add_return(1, (atomic_t *)&(info->ref_counter)) ==
	// 	    0) {
	// 		vfree(info);
	// 	}
	// } else {
	// 	// 没有write过，没有ioctl，FUNID_GPU_Alloc...等过，就一定不会有路上的调用，调用到回调函数
	// 	vfree(info);
	// }

	// if(info->device_id != EXPRESS_GPU_DEVICE_ID && atomic_read((atomic_t *)&(info->ref_counter)) == 0) {
	// 	vfree(info);
	// }
	printk(DEBUG_HEAD "relase ok %llx", (u64)info);

	return err;
}

static int express_cdev_mmap(struct file *filp, struct vm_area_struct *vma)
{
	u64 map_size = vma->vm_end - vma->vm_start;
	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;
	int err = 0;

	if (map_size < 0) {
		return -EFAULT;
	}

	// if (info->gbuffer_id == 0) {
	// 	return -EPERM;
	// }

	if (map_size > 255 * 1024 * 1024) {
		printk(DEBUG_HEAD "map size is over 255M: %d", map_size);
		return -ENOMEM;
	}

	if (info->gbuffer_id != 0 &&
	    (info->gbuffer_info.size < map_size - PAGE_SIZE ||
	     info->gbuffer_info.size > map_size)) {
		printk(DEBUG_HEAD
		       "map_size %d is not equal to gbuffer size %d id %llx\n",
		       info->gbuffer_info.size, map_size, info->gbuffer_id);
		return -EFAULT;
	}

	if (info->is_alloced) {
		if (info->virt_size < map_size) {
			return -ENOMEM;
		}
		goto mmapped_ok;
	}

	err = create_gbuffer_vmem(info, map_size);

	if (err < 0) {
		return err;
	}

mmapped_ok:
	printk(DEBUG_HEAD
	       "gbuffer_id %llx info %llx tid %d pid %d mm:%p mmap size %d page_num %d pgoff %ld prot %ld addr %llx start %llx",
	       info->gbuffer_id, (u64)info, (int)current->pid,
	       (int)current->tgid, vma->vm_mm, map_size, info->page_num,
	       vma->vm_pgoff, vma->vm_page_prot, (u64)info->virt_addr,
	       (u64)vma->vm_start);

	vma->vm_private_data = info;

	vma->vm_flags |= VM_SHARED | VM_DONTEXPAND | VM_DONTDUMP;
	vma->vm_ops = &express_vm_ops;
	return 0;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations cdev_fops = {
	.owner = THIS_MODULE,
	.open = express_cdev_open,
	.read = express_cdev_read,
	.write = express_cdev_write,
	.mmap = express_cdev_mmap,
	.unlocked_ioctl = express_cdev_ioctl,
	.compat_ioctl = express_cdev_compat_ioctl,
	.llseek = no_llseek,
	.release = express_cdev_release,
};

static struct file_operations display_fops = {
	.owner = THIS_MODULE,
	.open = express_cdev_open,
	.read = express_cdev_read,
	.write = express_display_write,
	// .unlocked_ioctl = express_cdev_ioctl,
	// .compat_ioctl = express_cdev_compat_ioctl,
	.llseek = no_llseek,
	.release = express_cdev_release,
};

// 下面这两个函数没有作用
// static int my_uevent(struct device *dev, struct kobj_uevent_env *env){
// 	printk(DEBUG_HEAD "express add mode\n");
// 	add_uevent_var(env,"Express_Dsiplay=%#o",0660);
// 	return 0;
// }
// static char *my_devnode(struct device *dev,umode_t *mode){
// 	if(mode){
// 	printk(DEBUG_HEAD "express my_devnode mode 777\n");
// 		*mode=0777;
// 	}
// 	printk(DEBUG_HEAD "express my_devnode\n");
// 	return NULL;
// }

/**
 * @brief 初始化用于对外提供交互的字符设备
 * 
 */
static void express_cdev_init(struct device *parent)
{
	dev_t my_dev;
	int major;
	struct class *cls;

	int ret1, ret2 = 0;

	printk(DEBUG_HEAD "create express chardev");

	//动态申请字符设备主设备号
	ret1 = alloc_chrdev_region(&my_dev, 0, 2, "teleport_express");

	printk(DEBUG_HEAD "alloc_chrdev_region ret %d", ret1);

	major = MAJOR(my_dev);
	express_device_major = major;

	//使用主设备号添加设备，只添加一个次设备
	cdev_init(&express_char_dev, &cdev_fops);

	cdev_init(&express_display_dev, &display_fops);

	express_char_dev.owner = THIS_MODULE;

	express_display_dev.owner = THIS_MODULE;

	ret1 = cdev_add(&express_char_dev, MKDEV(major, 0), 1);

	ret2 = cdev_add(&express_display_dev, MKDEV(major, 1), 1);

	printk(DEBUG_HEAD "cdev_add ret %d %d major %d %d", ret1, ret2, major,
	       MINOR(my_dev));

	//下面是替代mknod的操作，在/dev目录下添加一个my_gpu设备
	cls = class_create(THIS_MODULE, "teleport_express");
	// cls->dev_uevent=my_uevent;
	// cls->devnode=my_devnode;

	teleport_express_cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "teleport_express");

	cls = class_create(THIS_MODULE, "express_display");
	// cls->dev_uevent=my_uevent;
	// cls->devnode=my_devnode;
	express_display_cls = cls;
	device_create(cls, 0, MKDEV(major, 1), 0, "express_display");

	// struct device *ret_device =
	// printk(DEBUG_HEAD "create express chardev ok %llx\n", (u64)ret_device);

	//express_printf(DEBUG_HEAD"device ready ok\n");
}

static void express_cdev_remove(void)
{
	//remove操作需要移除设备，释放设备号
	device_destroy(teleport_express_cls, MKDEV(express_device_major, 0));
	class_destroy(teleport_express_cls);
	device_destroy(express_display_cls, MKDEV(express_device_major, 1));
	class_destroy(express_display_cls);
	cdev_del(&express_char_dev);
	cdev_del(&express_display_dev);
	unregister_chrdev_region(MKDEV(express_device_major, 0), 1);
	teleport_express_cls = NULL;
}

// static void express_cdev_release_callback(Express_Status_Info *info,
// 					  void *private_data)
// {
// 	Dev_File_Info *file_info = (Dev_File_Info *)info;
// 	// printk(DEBUG_HEAD "express_cdev_release_callback %llx", (u64)info);
// 	if (file_info != NULL &&
// 	    atomic_sub_return(1, (atomic_t *)&(file_info->ref_counter)) == 0) {
// 		if (file_info->should_free) {
// 			vfree(file_info);
// 			printk(DEBUG_HEAD "file success close");
// 		}
// 	}
// 	return;
// }

static const struct Express_Dev express_cdev_driver = {
	.device_id = 0,
	.type = 1,
	.name = "express_cdev",
	.probe = express_cdev_init,
	.remove = express_cdev_remove,
	// .ack_handle = express_cdev_release_callback,
	// .irq_handle = NULL,

};

module_express_driver(express_cdev_driver);
MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DESCRIPTION("express chardev driver");
MODULE_LICENSE("GPL");