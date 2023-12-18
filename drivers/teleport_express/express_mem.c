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

#define DEBUG_HEAD "express_mem "
#define STD_DEBUG_LOG

#include <linux/teleport_express.h>

/**
 * Simple fix-sized map implementation.
 * Keys should be non-zero.
*/
#define MAX_MAP_ENTRIES 16
typedef struct SimpleMap {
	int k[MAX_MAP_ENTRIES];
	int v[MAX_MAP_ENTRIES];
};

int simplemap_get(struct SimpleMap *map, int key, int *value) {
	int i = 0;
	if (!key) return -EINVAL;
	for (i = 0; i < MAX_MAP_ENTRIES; i++) {
		if (map->k[i] == key) {
			*value = map->v[i];
			return 0;
		}
	}
	return -ENOENT;
}

int simplemap_set(struct SimpleMap *map, int key, int value) {
	int i = 0, next_empty = -1;
	if (!key) return -EINVAL;
	for (i = 0; i < MAX_MAP_ENTRIES; i++) {
		if (map->k[i] == key) {
			map->v[i] = value;
			return 0;
		}
		if (next_empty == -1 && map->k[i] == 0) {
			next_empty = i;
		}
	}
	if (next_empty == -1) {
		return -ENOMEM;
	}
	map->k[next_empty] = key;
	map->v[next_empty] = value;
	return 0;
}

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

	u64 thread_id;
	u64 unique_id;

	u8 is_mapped;
	u8 has_sent;
	u8 is_alloced;
	u8 host_has_data;
	u32 virt_size;
	u32 page_num;
	u64 gbuffer_id;
	u8 *virt_addr;
	struct page **virt_addr_pages;
	struct SimpleMap loc_map;
	int write_pid;
	u8 has_prefetch;

	Gralloc_Gbuffer_Info gbuffer_info;
} Dev_File_Info;

#define IOC_MAGIC 0xE6

#define MEMIOC_GET_ID _IOW(IOC_MAGIC, 1, int)
#define MEMIOC_FLUSH _IO(IOC_MAGIC, 2)
#define MEMIOC_PUT_INFO _IOWR(IOC_MAGIC, 3, int)
#define MEMIOC_INVALIDATE _IO(IOC_MAGIC, 4)
#define MEMIOC_SIGNAL_SYNC _IOR(IOC_MAGIC, 5, int)
#define MEMIOC_WAIT_SYNC _IOR(IOC_MAGIC, 6, int)
#define MEMIOC_UPDATE_LOCATION _IOR(IOC_MAGIC, 7, int)
#define MEMIOC_PREFETCH _IOR(IOC_MAGIC, 8, int)
#define MEMIOC_FLUSH_TO_GUEST _IOR(IOC_MAGIC, 9, int)
#define MEMIOC_FLUSH_TO_HOST _IO(IOC_MAGIC, 10)

#define IOC_MAXNR 10

#define GBUFFER_HOST_TO_GUEST (1 << 0)
#define GBUFFER_GUEST_TO_HOST (1 << 1)

#define HBM_USE_CPU_READ (1ULL << 0) /**< CPU read buffer */
#define HBM_USE_CPU_WRITE (1ULL << 1) /**< CPU write memory */
#define HBM_USE_HW_RENDER (1ULL << 8)
#define HBM_USE_HW_TEXTURE (1ULL << 9)

#define FUNID_Terminate_Gbuffer (DEVICE_FUN_ID(EXPRESS_MEM_DEVICE_ID, SYNC_FUN_ID(1)))
#define FUNID_Alloc_Gbuffer (DEVICE_FUN_ID(EXPRESS_MEM_DEVICE_ID, HOST_SYNC_FUN_ID(2)))
#define FUNID_Gbuffer_Host_To_Guest (DEVICE_FUN_ID(EXPRESS_MEM_DEVICE_ID, SYNC_FUN_ID(3)))
#define FUNID_Gbuffer_Guest_To_Host (DEVICE_FUN_ID(EXPRESS_MEM_DEVICE_ID, 4))
#define FUNID_Mem_Signal_Sync (DEVICE_FUN_ID(EXPRESS_MEM_DEVICE_ID, 5))
#define FUNID_Mem_Wait_Sync (DEVICE_FUN_ID(EXPRESS_MEM_DEVICE_ID, 6))
#define FUNID_Update_Gbuffer_Location (DEVICE_FUN_ID(EXPRESS_MEM_DEVICE_ID, 7))

static int express_device_major;
static struct cdev express_mem_dev;
static struct class *express_cls;
static const struct Express_Dev express_mem_driver;

static u32 static_gbuffer_id = 1;

static vm_fault_t express_mmap_fault(struct vm_fault *vmf)
{
	Dev_File_Info *file_info = vmf->vma->vm_private_data;

	u64 offset = vmf->pgoff << PAGE_SHIFT;

	if (vmf->pgoff > file_info->page_num) {
		printk(DEBUG_HEAD
		       "error offset %d size %u page_num %d gpoff %llu",
		       offset, file_info->virt_size, file_info->page_num,
		       (u64)vmf->pgoff);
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
	printk(DEBUG_HEAD "gbuffer_id %llx mmap close",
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
static int express_mem_open(struct inode *inode, struct file *filp)
{
	// 这里使用vmalloc来分配实际上比较浪费空间（因为它分配至少一个页面），但是为了为了与virt_addr兼容的传递gbuffer_info，故而修改为一致的虚拟地址
	Dev_File_Info *file_info = vzalloc(sizeof(Dev_File_Info));
	get_page(vmalloc_to_page(file_info));

	express_status_info_init(&(file_info->status_info),
				 &express_mem_driver);

	printk(DEBUG_HEAD "file %llx open by %d %d", (u64)file_info,
	       current->pid, current->tgid);

	file_info->thread_id = (u64)current->pid;
	file_info->unique_id = (u64)filp;
	file_info->status_info.unique_id = file_info->unique_id;

	filp->private_data = (void *)file_info;

	return nonseekable_open(inode, filp);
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
		printk(DEBUG_HEAD "vmalloc error nomem size %llu %lluGB",
		       map_size, map_size / 1024 / 1024);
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

		info->virt_addr_pages = NULL;
	}

	if (info->virt_addr != NULL) {
		vfree(info->virt_addr);
		info->virt_addr = NULL;
	}

	printk(DEBUG_HEAD "gbuffer_id %llx release data size %u",
	       info->gbuffer_id, info->virt_size);

	info->is_alloced = 0;

	return;
}

static int sync_gbuffer_data(Dev_File_Info *file_info, u64 sync_param, u64 sync_id)
{
	u64 t_buf[6];
	int err = 0;

	if (file_info->is_alloced == 0) {
		if (sync_param == GBUFFER_HOST_TO_GUEST) {
			err = create_gbuffer_vmem(file_info,
							file_info->virt_size);
			if (err < 0) {
				printk(DEBUG_HEAD
						"error %d when create_gbuffer_vmem (sync_gbuffer_data)",
						err);
			}
		} else {
			printk(DEBUG_HEAD "request GBUFFER_GUEST_TO_HOST, but is_alloced == 0");
			return -EINVAL;
		}
	}

	if (file_info->has_prefetch) {
		express_printf("sync_gbuffer_data has prefetch, skipping");
		file_info->has_prefetch = 0;
		return 1;
	}

	express_printf("sync_gbuffer_data sync_param %llu sync_id %llu", sync_param, sync_id);

	if (file_info->host_has_data == 0) {
        t_buf[0] = FUNID_Alloc_Gbuffer;
		t_buf[1] = 2;

		t_buf[2] = sizeof(Gralloc_Gbuffer_Info);
		t_buf[3] = (u64) & (file_info->gbuffer_info);

		// size是没有进行内存4k对齐的，比virt_size稍小
		t_buf[4] = (u64)file_info->gbuffer_info.size;
		t_buf[5] = (u64)file_info->virt_addr;

		err = exchange_with_serialize_data(
			(Express_Status_Info *)NULL,
			(char *)t_buf, 8 * 6, VKERNEL_DATA_TYPE,
			VKERNEL_DATA_TYPE);
		if (err < 0) {
			printk(DEBUG_HEAD
			       "error! sync_gbuffer_data send big data exchange_with_serialize_data return err %d data_size %d",
			       err, file_info->gbuffer_info.size);
		}

		file_info->host_has_data = 1;
	}

    if (sync_param == GBUFFER_GUEST_TO_HOST) {
        t_buf[0] = FUNID_Gbuffer_Guest_To_Host;
    } else if (sync_param == GBUFFER_HOST_TO_GUEST) {
	    t_buf[0] = FUNID_Gbuffer_Host_To_Guest;
    } else {
	    printk(DEBUG_HEAD "error! sync_gbuffer_data invalid sync_param %d",
		   sync_param);
	    return -EINVAL;
    }
	t_buf[1] = 2;

	t_buf[2] = sizeof(Gralloc_Gbuffer_Info);
	t_buf[3] = (u64) &(file_info->gbuffer_info);

	t_buf[4] = sizeof(sync_id);
	t_buf[5] = (u64) &sync_id;

	err = exchange_with_serialize_data(
		(Express_Status_Info *)(NULL),
		(char *)t_buf, 6 * 8, VKERNEL_DATA_TYPE, VKERNEL_DATA_TYPE);

	if (err < 0) {
		printk(DEBUG_HEAD
		       "err! sync_gbuffer_data send info exchange_with_serialize_data return err %d",
		       err);
	}

	return 0;
}

static long express_mem_ioctl(struct file *filp, unsigned int cmd,
			      unsigned long arg)
{
	int ret, err;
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
	case MEMIOC_GET_ID: {
		ret = copy_to_user((void __user *)arg,
				       &(file_info->gbuffer_id), sizeof(u64));
		if (ret != 0) {
			return -EFAULT;
		}
	} break;
	case MEMIOC_FLUSH: {
		if (file_info->gbuffer_id == 0) {
			return -EPERM;
		}
		if (file_info->virt_addr == NULL) {
			return -ENXIO;
		}
		if ((u64)arg == GBUFFER_GUEST_TO_HOST &&
		    ((file_info->gbuffer_info.usage & HBM_USE_CPU_WRITE) == 0 ||
			 (file_info->gbuffer_info.usage & HBM_USE_HW_TEXTURE) == 0)) {
			return -EFAULT;
		}
		if ((u64)arg == GBUFFER_HOST_TO_GUEST &&
		    ((file_info->gbuffer_info.usage & HBM_USE_CPU_READ) == 0 ||
		     (file_info->gbuffer_info.usage & HBM_USE_HW_RENDER) == 0)) {
			return -EFAULT;
		}
		return sync_gbuffer_data(file_info, (u64)arg, 0xffffffff);
	} break;
	case MEMIOC_FLUSH_TO_GUEST: {
		if (file_info->gbuffer_id == 0) {
			return -EPERM;
		}
		if (file_info->virt_addr == NULL) {
			return -ENXIO;
		}
		if (((file_info->gbuffer_info.usage & HBM_USE_CPU_READ) == 0 ||
		     (file_info->gbuffer_info.usage & HBM_USE_HW_RENDER) == 0)) {
			return -EFAULT;
		}
		return sync_gbuffer_data(file_info, (u64)GBUFFER_HOST_TO_GUEST, (u64)arg);
	} break;
	case MEMIOC_FLUSH_TO_HOST: {
		if (file_info->gbuffer_id == 0) {
			return -EPERM;
		}
		if (file_info->virt_addr == NULL) {
			return -ENXIO;
		}
		if (((file_info->gbuffer_info.usage & HBM_USE_CPU_WRITE) == 0 ||
			 (file_info->gbuffer_info.usage & HBM_USE_HW_TEXTURE) == 0)) {
			return -EFAULT;
		}
		return sync_gbuffer_data(file_info, (u64)GBUFFER_GUEST_TO_HOST, (u64)arg);
	} break;
	case MEMIOC_PUT_INFO: {
		if (file_info->gbuffer_id != 0) {
			return -EPERM;
		}
		ret = copy_from_user(&(file_info->gbuffer_info),
					 (void __user *)arg,
					 sizeof(Gralloc_Gbuffer_Info));
		if (ret != 0) {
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

		express_printf(DEBUG_HEAD
		       "put gbuffer info id %llx w %d h %d pixel %d size %d",
		       file_info->gbuffer_id, file_info->gbuffer_info.width,
		       file_info->gbuffer_info.height,
		       file_info->gbuffer_info.pixel_size,
		       file_info->gbuffer_info.size);

		file_info->gbuffer_info.gbuffer_id = file_info->gbuffer_id;

		ret = copy_to_user((void __user *)arg,
				       &(file_info->gbuffer_info),
				       sizeof(Gralloc_Gbuffer_Info));
		if (ret != 0) {
			return -EFAULT;
		}
	} break;
	case MEMIOC_INVALIDATE: {
		if (file_info->is_mapped) {
			printk(DEBUG_HEAD
			       "error invalidating gbuffer: gbuffer is mapped! host_has_data %d\n",
				   file_info->host_has_data);
			return -EPERM;
		}
		file_info->host_has_data = 1;
		if (file_info->is_alloced) {
			printk(DEBUG_HEAD "invalidate gbuffer: release vmalloc");
			destroy_gbuffer_vmem(file_info);
		}
	} break;
	case MEMIOC_SIGNAL_SYNC:
	case MEMIOC_WAIT_SYNC: {
		u64 sync_id = (u64)arg;

		u64 t_buf[4];

		t_buf[0] = (cmd == MEMIOC_SIGNAL_SYNC) ? FUNID_Mem_Signal_Sync : FUNID_Mem_Wait_Sync;
		t_buf[1] = 1;
		t_buf[2] = sizeof(u64);
		t_buf[3] = (u64) &sync_id;

		ret = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
						VKERNEL_DATA_TYPE,
						VKERNEL_DATA_TYPE);
		if (ret < 0) {
			return -EFAULT;
		}
	} break;
	case MEMIOC_UPDATE_LOCATION: {
		if (file_info->gbuffer_id == 0) {
			return -EPERM;
		}

		int usage = (int)arg;

		express_printf(DEBUG_HEAD "gbuffer %llx update location usage %x pid %d\n", file_info->gbuffer_id, usage, task_pid_nr(current));
		// these two conditions are handled in kernel
		// since only the guest knows when a CPU access ends
		if (usage & HBM_USE_CPU_WRITE) {
			file_info->write_pid = task_pid_nr(current);
			break;
		} else if (usage & HBM_USE_HW_TEXTURE) {
			if (file_info->write_pid) {
				ret = simplemap_set(&file_info->loc_map, file_info->write_pid, task_pid_nr(current));
				if (ret)
					printk(DEBUG_HEAD
							"gbuffer %llx error %d setting up %d for location tracking!", file_info->gbuffer_id, ret, file_info->write_pid);
			}
			file_info->write_pid = 0;
			break;
		}

		u64 save_buf[3];
		save_buf[0] = file_info->gbuffer_id;
		save_buf[1] = (u64)task_pid_nr(current);

		// the following conditions are delegated to host
		if (usage & HBM_USE_CPU_READ) {
			save_buf[2] = 0; /* read */
		}
		else if (usage & HBM_USE_HW_RENDER) {
			save_buf[2] = 1; /* write */
			// previous CPU write is invalidated
			file_info->write_pid = 0;
		}

		u64 t_buf[4];

		t_buf[0] = FUNID_Update_Gbuffer_Location;
		t_buf[1] = 1;
		t_buf[2] = sizeof(save_buf);
		t_buf[3] = (u64)&save_buf;

		ret = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
						VKERNEL_DATA_TYPE,
						VKERNEL_DATA_TYPE);
		if (ret < 0) {
			return -EFAULT;
		}
	} break;
	case MEMIOC_PREFETCH: {
		ret = -EAGAIN;
		if (file_info->gbuffer_id == 0) {
			file_info->has_prefetch = 0;
			return -EPERM;
		}

		if (file_info->write_pid == 0) {
			express_printf(DEBUG_HEAD "? gbuffer %llx no pid information found for the current CPU write operation", file_info->gbuffer_id);
			file_info->has_prefetch = 0;
			return -EPERM;
		}

		int need_prefetch = 0;
		simplemap_get(&file_info->loc_map, file_info->write_pid, &need_prefetch);
		if (need_prefetch) {
			express_printf(DEBUG_HEAD "gbuffer %llx prefetch with sync %llu\n", file_info->gbuffer_id, (u64)arg);
			ret = sync_gbuffer_data(file_info, GBUFFER_GUEST_TO_HOST, (u64)arg);
			if (ret == 0) {
				file_info->has_prefetch = 1;
				break;
			}
		}
		// do nothing by default
		file_info->has_prefetch = 0;
		return ret;
	} break;
	default:
		printk(DEBUG_HEAD "ENOTTY cmd %u arg %llx", cmd,
		       (unsigned long long)arg);
		return -ENOTTY;
	}

	return 0;
}

static long express_mem_compat_ioctl(struct file *filp, unsigned int cmd,
				     unsigned long arg)
{
	void __user *arg64 = compat_ptr(arg);
	return express_mem_ioctl(filp, cmd, (unsigned long)arg64);
}

static int express_mem_release(struct inode *inode, struct file *filp)
{
	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;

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
	idr_destroy(&info->loc_map);

	printk(DEBUG_HEAD
	       "release gbuffer %llx ptr %llx tid %d pid %d",
	       info->gbuffer_id, (u64)info, (int)current->pid, (int)current->tgid);

	// 干脆等10s后释放，避免有调用还在host那边的情况
	// 一般情况下，以系统能够跑起来的速度，10s也应该够了
	// 除非传到host端的异步调用极其费时间，导致延迟超过了10s
	delay_free(info, 10000, VKERNEL_DATA_TYPE);

	printk(DEBUG_HEAD "release ok %llx", (u64)info);

	return err;
}

static int express_mmap(struct file *filp, struct vm_area_struct *vma)
{
	u64 map_size = vma->vm_end - vma->vm_start;
	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;
	int err = 0;

	if (map_size < 0) {
		return -EFAULT;
	}

	if (map_size > 255 * 1024 * 1024) {
		printk(DEBUG_HEAD "map size is over 255M: %llu", map_size);
		return -ENOMEM;
	}

	if (info->gbuffer_id != 0 &&
	    (info->gbuffer_info.size < map_size - PAGE_SIZE ||
	     info->gbuffer_info.size > map_size)) {
		printk(DEBUG_HEAD
		       "map_size %d is not equal to gbuffer size %llu id %llx\n",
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
	       "gbuffer_id %llx info %llx tid %d pid %d mm:%p mmap size %llu page_num %d addr %llx start %llx",
	       info->gbuffer_id, (u64)info, (int)current->pid,
	       (int)current->tgid, vma->vm_mm, map_size, info->page_num,
	       (u64)info->virt_addr, (u64)vma->vm_start);

	vma->vm_private_data = info;

	info->is_mapped = 1;

	vma->vm_flags |= VM_SHARED | VM_DONTEXPAND | VM_DONTDUMP;
	vma->vm_ops = &express_vm_ops;
	return 0;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations mem_fops = {
	.owner = THIS_MODULE,
	.open = express_mem_open,
	.mmap = express_mmap,
	.unlocked_ioctl = express_mem_ioctl,
	.compat_ioctl = express_mem_compat_ioctl,
	.llseek = no_llseek,
	.release = express_mem_release,
};

/**
 * @brief 初始化用于对外提供交互的字符设备
 * 
 */
static void express_mem_init(struct device *parent)
{
	dev_t my_dev;
	int major;
	struct class *cls;

	//动态申请字符设备主设备号
	alloc_chrdev_region(&my_dev, 0, 1, "express_mem");

	major = MAJOR(my_dev);
	express_device_major = major;

	cdev_init(&express_mem_dev, &mem_fops);
	express_mem_dev.owner = THIS_MODULE;

	cdev_add(&express_mem_dev, MKDEV(major, 0), 1);

	//下面是替代mknod的操作，在/dev目录下添加一个umem设备
	cls = class_create(THIS_MODULE, "express_mem");

	express_cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "express_mem");
}

static void express_mem_remove(void)
{
	//remove操作需要移除设备，释放设备号
	device_destroy(express_cls, MKDEV(express_device_major, 0));
	class_destroy(express_cls);
	cdev_del(&express_mem_dev);
	unregister_chrdev_region(MKDEV(express_device_major, 0), 1);
	express_cls = NULL;
}

static const struct Express_Dev express_mem_driver = {
	.device_id = EXPRESS_MEM_DEVICE_ID,
	.type = 1,
	.name = "express_mem",
	.probe = express_mem_init,
	.remove = express_mem_remove,
};

module_express_driver(express_mem_driver);
MODULE_AUTHOR("Jiaxing Qiu<jx.qiu@outlook.com>");
MODULE_DESCRIPTION("vsoc unified memory driver");
MODULE_LICENSE("GPL");
