/*
 * @Author: gaodi
 * @Date: 2020-10-15 14:43:04
 * @LastEditTime: 
 * @LastEditors: gaodi
 * @Description: 用于处理gpu指令传出操作的驱动
 * @FilePath: /kernel/drivers/express_gpu/express_gpu.c
 */
// #define DEBUG

#include <linux/virtio.h>
// #include "../virtio/virtio_pci_common.h"

#include <linux/version.h>

#include <linux/workqueue.h>
// #include <linux/delay.h>
// #include <linux/slab.h>

#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/mm.h>

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/virtio_ring.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/device.h>
// #include <linux/pci.h>

#include <linux/cdev.h>

#include <linux/time64.h>
#include <linux/timer.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/kthread.h>
// #include <linux/timekeeping.h>
#include <linux/fs.h>

#include <linux/slab.h>
#include <asm/ioctl.h>
#include <uapi/asm-generic/ioctl.h>
#include <asm/compat.h>

#include <linux/umh.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/security.h>

#include <linux/uio.h>

#include <linux/ktime.h>
#include <linux/timekeeping.h>

#include <linux/timer.h>
#include <linux/jiffies.h>

// #include <linux/pm_wakeup.h>
// #include <linux/pm_wakeirq.h>

#define DEBUG_HEAD "teleport_express "

//把这个注释取消就能在dmesg的输出里打印消息
// #define STD_DEBUG_LOG

#include <linux/teleport_express.h>

#define TELEPORT_EXPRESS_DEVICE_ID 32

#define MAX_PARA_NUM 32

#define MAX_MEM_BUF_SIZE (1024 * 1024 * 512)

// #define MAX_USED_SG_NUM 1024

#define ARRAY_INVOKE(ptr, num, fun, i)                                         \
	for (i = 0; i < num; i++) {                                            \
		if (*(ptr + i) != NULL && *(ptr + i) != null_ptr_page)         \
			fun(*(ptr + i));                                       \
	}

typedef struct {
	struct virtio_device *vdev;
	struct virtqueue *out_express_virtqueue;
	struct virtqueue *in_express_virtqueue;

	// int device_major;

	//queue的自旋锁，使用自旋锁是因为virtqueue_add理论上应该会添加的很快
	//注意：virtqueue_add内有kmalloc函数，可能存在休眠的情况，实际上不应该用自旋锁，但是参考virtgpu决定还是用自旋锁
	//spinlock_t queue_lock;
	//实践证明，在并发量大的时候，kmalloc因为被调度出去导致持有自旋锁的情况下休眠，直接导致其他线程也在自旋锁上死锁，所以只能用信号量
	// struct semaphore queue_lock;
	//但是用信号量又会严重影响并发性能，因为信号量导致休眠，因此还是使用自旋锁，但是使用提前申请内存+申请原子内存来保证不出现休眠也能申请到
	spinlock_t queue_lock[2];

	//等待virt queue处理后返回的等待队列
	wait_queue_head_t ack_queue;

	//用于中断下半部处理的工作任务
	struct work_struct queue_work[2];

	struct timer_list ack_timer;

	//用于记录irq的标号，保证相关被阻塞的队列能正常运行
	// int irq_cnt;
	// int irq_now;

} Teleport_Express;

typedef struct {
	bool save_in_kernel;
	int pages_mem_type;
	int sgs_mem_type;
	int mem_type;
	void *data;
	u64 data_len;
	void **data_pages;
	u64 page_num;
	struct scatterlist *sgs;
	u64 sgs_num;
} Para_Data;

typedef struct {
	//通道用flag来快速返回：（1）中断设置flag为1→内核函数被中断唤醒检查flag为1→内核函数返回 （2）qemu修改flag为1→内核函数定时唤醒检查flag为1→内核函数返回
	volatile u64 flag;
	volatile int64_t mem_spend_time;
	volatile uint64_t ret_data;
	u64 id;
	u64 para_num;
	u64 thread_id;
	u64 process_id;
	u64 unique_id;

	//这个touch不要注释掉，它的作用很重要
	//由于flag的使用，使得中断和内核函数返回谁先谁后不确定，因此使用touch作为原子量来确定中断和内核函数返回谁先谁后
	//第一个会设置touch为1，但不会释放flag_buf，第二个发现touch为1就会释放flag_buf，防止出现先内核函数返回并释放了flag_buf，然后中断到达设置已经被释放了的flag_buf->flag的情况出现
	int touch;

	// int is_send;

	int need_sync;

	// 增加一个is_interrupt是因为，某些情况下，同步调用的等待会被中断（例如强制退出），导致程序继续执行后面逻辑，例如释放掉status_info
	// 因此需要加这个标志位，告诉相应的处理函数，不要访问status_info（不过一般来说，只有最后需要terminate的时候，才需要释放status_info
	// 所以也加入了id判断
	int is_interrupt;

	struct timespec64 send_time;

	void **header_pages;
	struct page *self_page;

	u64 header_page_num;

	Express_Status_Info *status_info;

	void *private;

	Para_Data para_data[MAX_PARA_NUM];

	// //这四个参数都是用于资源释放的，pages用于put_page操作，para_buf是用于保存存储在内核中的用户数据，在ack收到后需要free
	// int head_page_num;
	// void **pages;
	// u64 *para_buf;
	// u64 para_buf_len;
} Teleport_Express_Flag_Buf;

static Teleport_Express teleport_express_singleton;

static struct device *teleport_express_device;

static __u32 host_mem_speed = 0;

static void *null_ptr = &host_mem_speed;

static struct page *null_ptr_page = NULL;

static u64 cpy_size_origin;
static u64 cpy_time_origin;
static u64 mem_avg_speed_origin;

static spinlock_t latency_lock;
static u64 last_latency_avg;
static u64 latency_all;
static u64 latency_history[50];
static int latency_loc;

static int mem_in_use = 0;

static struct kmem_cache *flag_buf_cache;
// static struct kmem_cache *buf_cache_1k;

static int vq_is_notifying = 0;

static char *express_device_names = NULL;
static int express_device_num = 0;

static struct virtio_device_id id_table[] = {
	{ TELEPORT_EXPRESS_DEVICE_ID, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

// static int null_printf(const char *a, ...)
// {
// 	return 0;
// }

static void teleport_express_out_ack_work_fun(struct work_struct *work);
static void teleport_express_in_ack_work_fun(struct work_struct *work);
static int out_ack_handle(Teleport_Express_Flag_Buf *flag_buf);
static int in_ack_handle(Teleport_Express_Flag_Buf *flag_buf);

static void *kernel_mem_alloc(u64 size, int *type, int must_alloc)
{
	void *ret_ptr = NULL;
	// if(size <= 1024){
	// 	ret_ptr=kmem_cache_alloc(buf_cache_1k,GFP_KERNEL);
	// 	*type=EXPRESS_CACHE_TYPE;
	// }else
	if (!must_alloc) {
		while (mem_in_use >= MAX_MEM_BUF_SIZE) {
			wait_event_interruptible_timeout(
				teleport_express_singleton.ack_queue,
				mem_in_use < MAX_MEM_BUF_SIZE, 1);
		}
	}

	atomic_add((int)size, (atomic_t *)&mem_in_use);
	// if(size <= 1024){
	// 	ret_ptr=kmem_cache_alloc(buf_cache_1k,GFP_KERNEL);
	// 	*type=EXPRESS_CACHE_TYPE;
	// }else

	if (size <= KMALLOC_MAX_CACHE_SIZE) {
		ret_ptr = kmalloc(size, GFP_KERNEL);
		*type = KERNEL_DATA_TYPE;
	}

	if (ret_ptr == NULL) {
		ret_ptr = vmalloc(size);
		*type = VKERNEL_DATA_TYPE;
	}

	express_printf(DEBUG_HEAD
		       "get kernel mem size %llu type %d all_size %d",
		       size, *type, mem_in_use);

	return ret_ptr;
}

static void kernel_mem_free(void *ptr, int type, size_t size)
{
	// if(type==EXPRESS_CACHE_TYPE){
	// 	kmem_cache_free(buf_cache_1k,ptr);
	// }else
	if (type == KERNEL_DATA_TYPE) {
		kfree(ptr);
	} else if (type == VKERNEL_DATA_TYPE) {
		vfree(ptr);
	}
	atomic_sub((int)size, (atomic_t *)&mem_in_use);

	express_printf(DEBUG_HEAD
		       "free kernel mem size %d type %d now_in_use_size %d",
		       (int)size, (int)type, (int)mem_in_use);

	return;
}

int ensure_data_in_page(char *buf, size_t len, int data_type)
{
	char a;
	int ret = 0;
	if (data_type == USER_DATA_TYPE) {
		char __user *t_buf = buf;
		while (t_buf < buf + len) {
			__get_user(a, t_buf);
			__put_user(a, t_buf);
			t_buf += PAGE_SIZE;
			ret += a;
		}
		t_buf = buf + len - 1;
		__get_user(a, t_buf);
		__put_user(a, t_buf);
		ret += a;
	} else {
		char *t_buf = buf;
		while (t_buf < buf + len) {
			a = *t_buf;
			*t_buf = a;
			t_buf += PAGE_SIZE;
			ret += a;
		}
		t_buf = buf + len - 1;
		a = *t_buf;
		*t_buf = a;
		ret += a;
	}

	return ret;
}
EXPORT_SYMBOL(ensure_data_in_page);

/**
 * @brief 将用户态的数据对应的内存页表号提取出来存放到pages中，同时利用这些page生成scatterlist数组然后返回
 * 
 * @param buf 将要添加到sg中的用户态数据指针
 * @param buf_len 用户态数据的长度
 * @param pages 将要存放这些用户态数据指针页表号的数组空间
 * @param page_num 页表数目
 * @param sg_num 返回的sg的數目
 * @param data_type 数据的类型，到底是保存在内核中的数据，还是直接的内核指针数据，还是直接的用户指针数据
 * @return struct scatterlist* 返回一个scatterlist数组的指针，注意这个内存之后需要主动释放
 */
static struct scatterlist *add_buf_to_sgs(u64 buf, size_t buf_len,
					  struct page **pages, size_t page_num,
					  size_t *sg_num, int data_type,
					  int *sg_mem_type)
{
	int i;
	int type;
	struct kvec *kiov;
	u64 t_buf;
	struct scatterlist *sgs;
	struct scatterlist *t_sgs;

	dma_addr_t page_pre_addr = 0;
	dma_addr_t page_now_addr = 0;
	int real_sg_num = 0;

	int get_page_num;
	unsigned int remain_buf_len = buf_len;
	unsigned int page_data_len = PAGE_SIZE - offset_in_page(buf);
	page_data_len =
		remain_buf_len < page_data_len ? remain_buf_len : page_data_len;

	//将内存数据放到sgs中，其中在连续区块上的数据会放到同一个sg中。同时会pin住这些区块的内存防止交换或者发生其他事情使得内存不可用

	if (buf_len == 4 && buf == (u64)null_ptr) {
		//为空指针时,会有一个专门的page来表示空指针
		pages[0] = null_ptr_page;
	} else if (data_type == KERNEL_SAVE_DATA_TYPE ||
		   data_type == KERNEL_DATA_TYPE ||
		   data_type == VKERNEL_DATA_TYPE) {
		kiov = kernel_mem_alloc(sizeof(struct kvec) * page_num, &type,
					1);

		memset(kiov, 0, sizeof(struct kvec) * page_num);
		t_buf = buf & PAGE_MASK;
		for (i = 0; i < page_num; i++) {
			kiov[i].iov_base = (void *)t_buf;
			kiov[i].iov_len = PAGE_SIZE;
			t_buf += PAGE_SIZE;
		}
		// 内核内存不再需要调用ensure_data_in_page以节约cpu资源，但是需要调用方保证内存都在
		// if (data_type == KERNEL_DATA_TYPE ||
		//     data_type == VKERNEL_DATA_TYPE) {
		// 	ensure_data_in_page((char *)buf, buf_len, data_type);
		// }

		if ((buf_len <= KMALLOC_MAX_CACHE_SIZE &&
		     data_type == KERNEL_SAVE_DATA_TYPE) ||
		    data_type == KERNEL_DATA_TYPE) {
			if (get_kernel_pages(kiov, page_num, 1, pages) !=
			    page_num) {
				express_printf(DEBUG_HEAD
					       "get kernel page error\n");
				return NULL;
			}
		} else {
			for (i = 0; i < page_num; i++) {
				pages[i] = vmalloc_to_page(kiov[i].iov_base);
				get_page(pages[i]);
			}
		}

		// kfree(kiov);
		kernel_mem_free(kiov, type, sizeof(struct kvec) * page_num);
	} else if (data_type == USER_DATA_TYPE) {
		ensure_data_in_page((char *)buf, buf_len, USER_DATA_TYPE);
		get_page_num = get_user_pages_fast(((u64)buf) & PAGE_MASK,
						   page_num, false, pages);
		if (get_page_num != page_num) {
			express_printf(DEBUG_HEAD
				       "get user page error %llu %d %llu\n",
				       (u64)page_num, get_page_num, (u64)buf);
			return NULL;
		}
	}

	sgs = kernel_mem_alloc(page_num * sizeof(struct scatterlist),
			       sg_mem_type, 1);

	if (sgs == NULL) {
		return NULL;
	}
	sg_init_table(sgs, page_num);

	t_sgs = sgs - 1;

	//只有第一个sg（也就是地址在那个page）需要设置offset，后面的都从0开始
	sgs->offset = offset_in_page(buf);
	for (i = 0; i < page_num; i++) {
		page_now_addr = page_to_phys(pages[i]);
		if (page_pre_addr + PAGE_SIZE != page_now_addr) {
			//内存区块物理上不连续，再添加到一个新的sg中
			real_sg_num++;
			t_sgs++;
			t_sgs->page_link = (u64)pages[i];
			// set_page_dirty(pages[i]);
			// & SG_CHAIN
		}
		//有可能会添加多个，长度超过一个页面
		t_sgs->length += page_data_len;

		//之后一个页上的数据大小要么等于页面大小，要么等于剩下的数据大小
		remain_buf_len -= page_data_len;
		page_data_len =
			remain_buf_len < PAGE_SIZE ? remain_buf_len : PAGE_SIZE;
		page_pre_addr = page_now_addr;
	}

	//page_num不一定等于sg的数目
	//最后一个sg显示标记下为最后一个sg
	sg_mark_end(t_sgs);
	*sg_num = real_sg_num;
	return sgs;
}

/**
 * @brief 给参数数据填充上page和sgs，用于之后的传输，传输之后会通过release函数释放
 * 
 * @param flag_buf 
 * @return int 成功则返回0，否则返回一个负数的错误代码
 */
static int fill_pages_sgs(Teleport_Express_Flag_Buf *flag_buf)
{
	u64 para_num = flag_buf->para_num;
	int i;
	int data_type;

	for (i = 0; i < para_num + 1; i++) {
		if (flag_buf->para_data[i].data_len == 0 ||
		    flag_buf->para_data[i].data == NULL) {
			flag_buf->para_data[i].page_num = 1;
			flag_buf->para_data[i].data_len = 4;
			flag_buf->para_data[i].data = null_ptr;

		} else {
			flag_buf->para_data[i].page_num =
				(((((u64)(flag_buf->para_data[i].data) +
				    flag_buf->para_data[i].data_len - 1) &
				   PAGE_MASK) -
				  ((u64)(flag_buf->para_data[i].data) &
				   PAGE_MASK)) >>
				 PAGE_SHIFT) +
				1;
		}

		flag_buf->para_data[i].data_pages = kernel_mem_alloc(
			flag_buf->para_data[i].page_num * sizeof(struct page *),
			&(flag_buf->para_data[i].pages_mem_type), 1);

		if (flag_buf->para_data[i].data_pages == NULL) {
			return -EFAULT;
		}

		memset(flag_buf->para_data[i].data_pages, 0,
		       flag_buf->para_data[i].page_num * sizeof(struct page *));

		data_type = USER_DATA_TYPE;
		if (flag_buf->para_data[i].save_in_kernel) {
			data_type = KERNEL_SAVE_DATA_TYPE;
		} else {
			data_type = flag_buf->para_data[i].mem_type;
		}
		flag_buf->para_data[i].sgs = add_buf_to_sgs(
			(u64)flag_buf->para_data[i].data,
			(size_t)flag_buf->para_data[i].data_len,
			(struct page **)flag_buf->para_data[i].data_pages,
			(size_t)flag_buf->para_data[i].page_num,
			(size_t *)&(flag_buf->para_data[i].sgs_num), data_type,
			&(flag_buf->para_data[i].sgs_mem_type));

		if (flag_buf->para_data[i].sgs == NULL) {
			return -EFAULT;
		}
	}
	return 0;
}

/**
 * @brief 根据当前的host端内存处理速度以及本地的内存复制速度，来判断当前大小是否过大，是否需要同步传输
 * 
 * @param size 
 * @return int 
 */
static int size_should_sync(u64 size, Express_Status_Info *info)
{
	u64 last_latency = last_latency_avg;
	u64 mem_avg_speed;
	u64 host_mem_avg_speed;

	if (info == NULL) {
		// info为空，按照固定阈值来判断
		if (size > KMALLOC_MAX_CACHE_SIZE) {
			return 1;
		} else {
			return 0;
		}
	}

	mem_avg_speed = info->mem_avg_speed;
	host_mem_avg_speed = info->host_mem_avg_speed;

	if (host_mem_avg_speed == 0) {
		//特殊情况下，也就是调用延迟比较大的情况下，host_mem_speed可能计算为0，这种情况下需要使其为1，这样不至于异常
		host_mem_avg_speed = 1;
	}

	if (host_mem_avg_speed < mem_avg_speed / 2) {
		//host端计算的复制速度失真太严重的话，就按照固定阈值来判断
		if (size > KMALLOC_MAX_CACHE_SIZE) {
			return 1;
		} else {
			return 0;
		}
	}

	express_printf(
		DEBUG_HEAD
		"size %llu latency %llu host_speed %llu mem_speed %llu\n",
		size, last_latency, host_mem_avg_speed, mem_avg_speed);
	if (mem_avg_speed == 0) {
		mem_avg_speed = 1;
	}

	if ((u64)host_mem_avg_speed > mem_avg_speed * 2) {
		if (size / (u64)host_mem_avg_speed + last_latency <
		    size / mem_avg_speed) {
			express_printf(
				DEBUG_HEAD
				"large size guest limit should sync speed %llu host %llu\n",
				mem_avg_speed, host_mem_avg_speed);
			return 1;
		} else {
			express_printf("should async 1");
			return 0;
		}
	} else {
		if (size < (u64)max(host_mem_avg_speed, mem_avg_speed) *
				   last_latency) {
			express_printf("should async 2");
			return 0;
		} else {
			express_printf(
				DEBUG_HEAD
				"large size host limit should sync speed %llu host %llu\n",
				mem_avg_speed, host_mem_avg_speed);
			return 1;
		}
	}
}

// static int32_t write_count = 0;

static int save_para_data(void *buf, size_t len, int type, Para_Data *p_data,
			  Express_Status_Info *info)
{
	struct timespec64 start_time, end_time;
	unsigned char *temp;
	u64 spend_time;

	if (len >= 512 * 1024 && info != NULL) {
		ktime_get_boottime_ts64(&start_time);
	}

	temp = kernel_mem_alloc(len, &(p_data->mem_type), 0);
	if (temp == NULL) {
		return -ENOMEM;
	}

	if (type == USER_DATA_TYPE) {
		if (copy_from_user(temp, buf, len)) {
			//@todo:这里是有一个复制不全就返回错误，不知道有没有可能是数量比较大导致没复制全，需要修复
			kernel_mem_free(temp, p_data->mem_type, len);
			return -ENOMEM;
		}
	} else {
		memcpy(temp, buf, len);
	}

	//每次计算512K大小以上的数据时，都要更新下复制速度
	if (len >= 512 * 1024 && info != NULL) {
		ktime_get_boottime_ts64(&end_time);

		//计算花费的时间——微妙级别
		spend_time = (end_time.tv_sec - start_time.tv_sec) * 1000000 +
			     (end_time.tv_nsec - start_time.tv_nsec) / 1000;
		if (spend_time != 0) {
			// pr_debug("size %llu time %llu",t_buf_len[i - 1], spend_time);
			//得到的速度为1微妙能复制多少字节数据
			info->cpy_size_all +=
				len - info->cpy_size[info->cpy_loc];
			info->cpy_time_all +=
				spend_time - info->cpy_time[info->cpy_loc];
			info->cpy_size[info->cpy_loc] = len;
			info->cpy_time[info->cpy_loc] = spend_time;
			info->cpy_loc = (info->cpy_loc + 1) % 5;
			info->mem_avg_speed =
				info->cpy_size_all / info->cpy_time_all;
		}
	}
	p_data->data = temp;
	p_data->data_len = len;

	return 0;
}

/**
 * @brief 从buf中解析得到指针数据，并存入flag_buf中
 * 
 * @param flag_buf 
 * @param buf 
 * @param len 
 * @param mem_type buf指向的数据空间的内存类型
 * @param ptr_mem_type  buf里存放的指针指向的数据空间的内存类型
 * @return int64_t 
 */
static int64_t resolve_para_data(Teleport_Express_Flag_Buf *flag_buf, char *buf,
				 size_t len, int mem_type, int ptr_mem_type)
{
	//取出调用类型

	char *origin_buf = buf;

	u64 invoke_id_t = 0;
	// 取出para_num这个参数，并且判断当前写入的数据量是否满足要求
	u64 para_num_t = 0;

	//将buff上的数据都取出来，并且验证数据指针是否可以正确访问，buff的组成结构是(这里的u64都是8字节因为是64位程序)
	//数据长度（u64）|数据指针（u64）|数据长度（u64）|数据指针（u64）|·····
	u64 t_buf_len[MAX_PARA_NUM];
	u64 t_buf_ptr[MAX_PARA_NUM];
	u64 all_len = 0;
	int success = 0;

	int i = 0;

	int err = 0;

	if (mem_type == USER_DATA_TYPE) {
		__get_user(invoke_id_t, (u64 __user *)buf);
		buf += sizeof(u64);
		__get_user(para_num_t, (u64 __user *)buf);
		buf += sizeof(u64);
	} else {
		invoke_id_t = *((u64 *)buf);
		buf += sizeof(u64);
		para_num_t = *((u64 *)buf);
		buf += sizeof(u64);
	}

	flag_buf->id = invoke_id_t;
	flag_buf->para_num = para_num_t;

	// @todo : 将MAX_PARA_NUM的数目限制改为无限制，这点可能非常难实现，因为vring的大小只有1024
	if (para_num_t > MAX_PARA_NUM - 1 ||
	    (para_num_t * 2 * sizeof(u64)) > len) {
		return -EINVAL;
	}

	// buf += sizeof(u64);

	for (i = 0; i < para_num_t; i++) {
		if (mem_type == USER_DATA_TYPE) {
			__get_user(t_buf_len[i], (u64 __user *)buf);
			buf += sizeof(u64);
			__get_user(t_buf_ptr[i], (u64 __user *)buf);
			buf += sizeof(u64);
		} else {
			t_buf_len[i] = *((u64 *)buf);
			buf += sizeof(u64);
			t_buf_ptr[i] = *((u64 *)buf);
			buf += sizeof(u64);
		}
		express_printf(DEBUG_HEAD "buf-%d %llx %lld\n", i, t_buf_ptr[i],
			       t_buf_len[i]);

		if (t_buf_len[i] == 0 || t_buf_ptr[i] == 0) {
			t_buf_len[i] = 0;
			t_buf_ptr[i] = 0;
			continue;
		}

		//vring的限制，由于next指针为16位，所以最多能支持65535个desc，也就是这么多个页
		if (t_buf_len[i] > 65535 * PAGE_SIZE) {
			express_printf(DEBUG_HEAD "too large mem ptr %llu\n",
				       t_buf_len[i]);
			return -ENOMEM;
		}
		if (ptr_mem_type == USER_DATA_TYPE) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
			success = access_ok(VERIVY_WRITE,
					    (const void __user *)t_buf_ptr[i],
					    t_buf_len[i]);
#else
			success = access_ok((const void __user *)t_buf_ptr[i],
					    t_buf_len[i]);
#endif
			if (!success) {
				express_printf(DEBUG_HEAD
					       "buf access error %d\n",
					       success);
				return -EFAULT;
			}
		}
		all_len += t_buf_len[i];
	}

	//当客户要求同步的时候，不能使用异步的，所有数据都不能放到内核里
	if (size_should_sync(all_len, flag_buf->status_info) ||
	    FUN_NEED_SYNC(invoke_id_t) || FUN_HAS_HOST_SYNC(invoke_id_t) ||
	    mem_in_use >= MAX_MEM_BUF_SIZE) {
		flag_buf->need_sync = 1;
		for (i = 1; i < para_num_t + 1; i++) {
			flag_buf->para_data[i].save_in_kernel = 0;
			flag_buf->para_data[i].data = (void *)t_buf_ptr[i - 1];
			flag_buf->para_data[i].data_len = t_buf_len[i - 1];
			flag_buf->para_data[i].mem_type = ptr_mem_type;
		}
	} else {
		for (i = 1; i < para_num_t + 1; i++) {
			if (t_buf_len[i - 1] != 0) {
				err = save_para_data((void *)t_buf_ptr[i - 1],
						     (size_t)t_buf_len[i - 1],
						     ptr_mem_type,
						     &(flag_buf->para_data[i]),
						     flag_buf->status_info);
				if (err != 0) {
					return err;
				}

			} else {
				flag_buf->para_data[i].data = NULL;
			}

			flag_buf->para_data[i].save_in_kernel = 1;
			flag_buf->para_data[i].data_len = t_buf_len[i - 1];
		}
	}

	err = fill_pages_sgs(flag_buf);
	if (err != 0) {
		return err;
	}
	return (int64_t)(buf - origin_buf);
}

void refresh_mem_speed(Teleport_Express_Flag_Buf *flag_buf)
{
	int64_t all_data_len = 0;
	int i = 0;
	Express_Status_Info *info = flag_buf->status_info;

	if (info == NULL) {
		return;
	}

	for (i = 0; i < flag_buf->para_num + 1; i++) {
		all_data_len += flag_buf->para_data[i].data_len;
	}

	if (flag_buf->mem_spend_time > 0 && all_data_len >= 512 * 1024) {
		info->host_cpy_size_all +=
			all_data_len - info->host_cpy_size[info->host_cpy_loc];
		info->host_cpy_time_all +=
			flag_buf->mem_spend_time -
			info->host_cpy_time[info->host_cpy_loc];
		info->host_cpy_size[info->host_cpy_loc] = all_data_len;
		info->host_cpy_time[info->host_cpy_loc] =
			flag_buf->mem_spend_time;
		info->host_cpy_loc = (info->host_cpy_loc + 1) % 5;
		info->host_mem_avg_speed =
			info->host_cpy_size_all / info->host_cpy_time_all;
	}
}

/**
 * @brief 更新当前的通道状态，指示下一次传输应该使用同步还是异步
 * 
 * @param flag_buf 
 */
void refresh_situation(Teleport_Express_Flag_Buf *flag_buf)
{
	struct timespec64 now_time;
	int64_t now_rtt;
	int64_t all_data_len = 0;
	int i = 0;
	int64_t real_latency;

	ktime_get_boottime_ts64(&now_time);

	//这里获得的是微妙
	now_rtt = (now_time.tv_sec - flag_buf->send_time.tv_sec) * 1000000 +
		  now_time.tv_nsec / 1000 - flag_buf->send_time.tv_nsec / 1000;

	if (now_rtt > 16238585814325) {
		express_printf(
			"error send time flag %llu thread_id %llu touch %d need_sync %d",
			flag_buf->flag, flag_buf->thread_id, flag_buf->touch,
			flag_buf->need_sync);
	}

	for (i = 0; i < flag_buf->para_num + 1; i++) {
		all_data_len += flag_buf->para_data[i].data_len;
	}

	real_latency = now_rtt - flag_buf->mem_spend_time;

	express_printf(
		DEBUG_HEAD
		"size %lld now_rtt %lld real_latency %lld host mem spend time %lld start_nsec %ld end_nsec %ld",
		all_data_len, now_rtt, real_latency, flag_buf->mem_spend_time,
		now_time.tv_nsec / 1000, flag_buf->send_time.tv_nsec / 1000);

	if (real_latency > 0 && real_latency < 10000 &&
	    all_data_len <= 128 * 1024) {
		spin_lock(&latency_lock);
		latency_all = latency_all - latency_history[latency_loc] +
			      (u64)real_latency;
		last_latency_avg = latency_all / 50;
		latency_history[latency_loc] = real_latency;
		latency_loc = (latency_loc + 1) % 50;
		spin_unlock(&latency_lock);
	}
}

Teleport_Express_Flag_Buf *alloc_flag_buf(Express_Status_Info *info)
{
	Teleport_Express_Flag_Buf *flag_buf =
		kmem_cache_alloc(flag_buf_cache, GFP_KERNEL);
	// kmalloc(sizeof(Teleport_Express_Flag_Buf), GFP_KERNEL);

	struct kvec kiov[1];
	kiov[0].iov_base = (void *)(((u64)flag_buf) & PAGE_MASK);
	kiov[0].iov_len = PAGE_SIZE;
	flag_buf->self_page = NULL;
	get_kernel_pages(kiov, 1, 1, &(flag_buf->self_page));

	if (flag_buf == NULL) {
		express_printf(DEBUG_HEAD "kmem_cache_alloc error\n");
		return NULL;
	}

	memset(flag_buf, 0, sizeof(Teleport_Express_Flag_Buf));
	//单独将id数据和flag放在一起
	//这里单独用一个flag_buf来保存id和flag是因为，ack函数是在中断处理函数中，没有进程上下文，
	//根据地址无法确定用户空间所处的页面，因此只能放到内核空间中，这样能够直接获得flag，从而进行设置

	flag_buf->touch = 0;
	flag_buf->is_interrupt = 0;

	// flag_buf->dev_info = device_info;
	flag_buf->status_info = info;

	//内核态时pid就是线程id，而不是process id,tgid is process_id
	flag_buf->thread_id = (u64)current->pid;
	flag_buf->process_id = (u64)current->tgid;
	if (info != NULL) {
		flag_buf->unique_id = info->unique_id;
	} else {
		flag_buf->unique_id = flag_buf->thread_id;
	}

	flag_buf->para_data[0].data = flag_buf;
	flag_buf->para_data[0].data_len = sizeof(Teleport_Express_Flag_Buf);
	flag_buf->para_data[0].save_in_kernel = 1;

	return flag_buf;
}

static void release_flag_buf(Teleport_Express_Flag_Buf *flag_buf, bool need_put)
{
	u64 para_num = flag_buf->para_num;
	int i, j;

	express_printf(DEBUG_HEAD "release flag_buf %llx", (u64)flag_buf);
	for (i = 0; i < para_num + 1; i++) {
		if (flag_buf->para_data[i].sgs != NULL) {
			kernel_mem_free(flag_buf->para_data[i].sgs,
					flag_buf->para_data[i].sgs_mem_type,
					flag_buf->para_data[i].page_num *
						sizeof(struct scatterlist));
		}
		if (flag_buf->para_data[i].data_pages != NULL) {
			if (need_put || i == 0) {
				ARRAY_INVOKE(
					(flag_buf->para_data[i].data_pages),
					(flag_buf->para_data[i].page_num),
					put_page, j);
			}

			kernel_mem_free(flag_buf->para_data[i].data_pages,
					flag_buf->para_data[i].pages_mem_type,
					flag_buf->para_data[i].page_num *
						sizeof(struct page *));
		}
		if (flag_buf->para_data[i].save_in_kernel && i != 0) {
			kernel_mem_free(flag_buf->para_data[i].data,
					flag_buf->para_data[i].mem_type,
					flag_buf->para_data[i].data_len);
		}
	}

	if (flag_buf->self_page != NULL) {
		put_page(flag_buf->self_page);
	}

	kmem_cache_free(flag_buf_cache, flag_buf);
}

/**
 * @brief 把flag_buf中的参数数据发送到host，flag_buf需要初始化完成，失败的话flag_buf会被释放
 * 假如为同步发送的话，函数会阻塞直到对方处理完数据，否则就直接返回了
 * 
 * @param flag_buf 
 * @return int64_t 成功的话返回0，不成功返回负数的错误代码
 */
static int64_t send_to_host(Teleport_Express_Flag_Buf *flag_buf,
			    struct virtqueue *vq)
{
	//设置flag=0，flag是为了保证之后的中断处理能够唤醒该线程,flag=1则唤醒

	u64 para_num = flag_buf->para_num;

	// u64 thread_id = flag_buf->thread_id;
	int i;
	int queue_index = 0;

	void *desc_prepare[MAX_PARA_NUM];

	int sync_t = 0;

	int wait_us = 1;

	volatile unsigned int *num_free_ptr;

	int err = 0;

	bool is_terminate = false;

	flag_buf->flag = 0;

	if (vq == teleport_express_singleton.in_express_virtqueue) {
		queue_index = 1;
	}

	//这里通过提前申请，然后用的时候释放，保证那个时候不会因为kmalloc获取不到而陷入休眠（kmalloc同时也设置为原子的保证不休眠）
	for (i = 0; i < para_num + 1; i++) {
		desc_prepare[i] =
			kmalloc_array(flag_buf->para_data[0].sgs_num,
				      sizeof(struct vring_desc), GFP_KERNEL);
	}

	//保证缓冲区内有足够空间
	spin_lock(&teleport_express_singleton.queue_lock[queue_index]);

	num_free_ptr = &(vq->num_free);
	express_printf(DEBUG_HEAD "vring number free %u thread_id %llu",
		       *num_free_ptr, flag_buf->thread_id);

	while (para_num + 1 > *num_free_ptr) {
		//vring空间满了，notify外面赶紧开始处理 @todo 需要测试是否合理

		if (atomic_cmpxchg((atomic_t *)&vq_is_notifying, 0, 1) == 0) {
			virtqueue_notify(vq);
			atomic_set((atomic_t *)&vq_is_notifying, 0);
		}

		spin_unlock(
			&teleport_express_singleton.queue_lock[queue_index]);
		// up(&teleport_express_singleton.queue_lock);

		if (wait_event_interruptible(
			    teleport_express_singleton.ack_queue,
			    *num_free_ptr >= para_num + 1) < 0) {
			express_printf(DEBUG_HEAD
				       "release when wait vring no full");

			release_flag_buf(flag_buf, true);
			return -ERESTARTSYS;
		}

		spin_lock(&teleport_express_singleton.queue_lock[queue_index]);
	}

	if ((*num_free_ptr % 128 == 0 || *num_free_ptr % 128 == 1) &&
	    *num_free_ptr < 1000) {
		if (atomic_cmpxchg((atomic_t *)&vq_is_notifying, 0, 1) == 0) {
			virtqueue_notify(vq);
			atomic_set((atomic_t *)&vq_is_notifying, 0);
		}
	}

	express_printf(DEBUG_HEAD "enter add buf %u\n", *num_free_ptr);

	//将第一个参数设置为in的模式，用来表示一个调用的开始，结合着para_num来分隔不同调用
	//同时给data设置为1也是为了区分调用的返回和普通返回
	//由于使用了indirect模式，所以这些添加的buf之后都需要push回来，用来free
	//那个传入的flag_buf和下面out时设置的1是ack处理函数那边get_buf函数调用的返回值

	kfree(desc_prepare[0]);
	err = virtqueue_add_inbuf(vq, flag_buf->para_data[0].sgs,
				  flag_buf->para_data[0].sgs_num, flag_buf,
				  GFP_ATOMIC);

	if (unlikely(err != 0)) {
		// express_printf(DEBUG_HEAD "add sg outbuf %d\n", err);
		express_printf(DEBUG_HEAD "release when add in");

		release_flag_buf(flag_buf, true);
		spin_unlock(
			&teleport_express_singleton.queue_lock[queue_index]);
		// up(&teleport_express_singleton.queue_lock);

		return -EFAULT;
	}

	for (i = 1; i < para_num + 1; i++) {
		kfree(desc_prepare[i]);
		err |= virtqueue_add_outbuf(vq, flag_buf->para_data[i].sgs,
					    flag_buf->para_data[i].sgs_num,
					    (void *)1, GFP_ATOMIC);
	}
	spin_unlock(&teleport_express_singleton.queue_lock[queue_index]);
	// up(&teleport_express_singleton.queue_lock);

	// ktime_get_boottime_ts64(&(flag_buf->send_time));
	//由于上面的up操作可能会导致线程调度，在极端情况下up醒来后，发送到qemu端的数据已经处理完成返回删除，因此下面的各种判断操作会导致内核崩溃
	//因此无论异步同步，在最下面都要进行一次删除数据的判断，都要更新一次原子值，只有当是最后一个接触的时候才会更新

	if ((flag_buf->need_sync && !FUN_HAS_HOST_SYNC(flag_buf->id)) ||
	    GET_FUN_ID(flag_buf->id) == EXPRESS_IRQ_FUN_ID) {
		ktime_get_boottime_ts64(&(flag_buf->send_time));
	}

	if (GET_FUN_ID(flag_buf->id) == EXPRESS_TERMINATE_FUN_ID) {
		is_terminate = true;
	}

	if (unlikely(err != 0)) {
		express_printf(DEBUG_HEAD "add sg outbuf %d\n", err);
		if (atomic_cmpxchg((atomic_t *)&(flag_buf->touch), 0, 1) == 1) {
			express_printf(DEBUG_HEAD "release when add out");

			release_flag_buf(flag_buf, true);
		}
		return -EFAULT;
	}
	if (flag_buf->flag) {
		express_printf(DEBUG_HEAD
			       "error fun has return before get time");
	}

	// EXPRESS_TERMINATE_FUN_ID也设定为同步调用
	if ((flag_buf->need_sync && !FUN_HAS_HOST_SYNC(flag_buf->id)) ||
	    is_terminate) {
		sync_t = 1;
		if (atomic_cmpxchg((atomic_t *)&vq_is_notifying, 0, 1) == 0) {
			virtqueue_notify(vq);
			atomic_set((atomic_t *)&vq_is_notifying, 0);
		}
		express_printf(DEBUG_HEAD "sync wait return thread_id %llu",
			       flag_buf->thread_id);
		// int cnt = 0;
		while ((!is_terminate && flag_buf->flag == 0) ||
		       (is_terminate && flag_buf->flag != 2)) {
			// ini=current_kernel_time();
			// cnt += 1;
			// if (cnt % 1000 == 0) {
			// 	pr_debug(DEBUG_HEAD
			// 	       "sync wait return flag %llu thread_id %llu",
			// 	       flag_buf->flag, flag_buf->thread_id);
			// }
			pr_debug(
				DEBUG_HEAD
				"sync wait return flag %llu thread_id %llu id %llx %llx err %d us %d",
				flag_buf->flag, flag_buf->thread_id,
				(u64)flag_buf->id,
				(u64)FUN_HAS_LONG_WAIT(flag_buf->id), err,
				wait_us);

			if (FUN_HAS_LONG_WAIT(flag_buf->id)) {
				wait_us = 1000;
			}

			// 假如fun_id是EXPRESS_TERMINATE_FUN_ID的话，则必须要中断返回之后，这里才能退出
			if (wait_event_interruptible_timeout(
				    teleport_express_singleton.ack_queue,
				    (!is_terminate && flag_buf->flag != 0) ||
					    (is_terminate &&
					     flag_buf->flag == 2),
				    wait_us) < 0) {
				//这里用原子操作是为了保证当前这个函数和中断处理的ack函数中，只有其中一个能够释放这些数据

				// 设置interrupt保证之后不会访问到status_info
				flag_buf->is_interrupt = 1;

				if (atomic_cmpxchg(
					    (atomic_t *)&(flag_buf->touch), 0,
					    1) == 1) {
					printk(DEBUG_HEAD
					       "release when wait interrupt thread_id %llu",
					       flag_buf->thread_id);

					release_flag_buf(flag_buf, true);
				}

				return -ETIMEDOUT;
			}
			// end=current_kernel_time();
			// express_printf(DEBUG_HEAD"spend time %ld\n",end.tv_nsec-ini.tv_nsec);
		}
		express_printf(DEBUG_HEAD "sync has return thread_id %llu",
			       flag_buf->thread_id);
	}

	if (atomic_cmpxchg((atomic_t *)&(flag_buf->touch), 0, 1) == 1) {
		//只有非用户设置的同步模式的数据才能用于计算时延
		express_printf(DEBUG_HEAD
			       "release after wait interrupt thread_id %llu",
			       flag_buf->thread_id);

		if (queue_index == 0) {
			out_ack_handle(flag_buf);
		} else {
			in_ack_handle(flag_buf);
		}
	}

	// 因为有定时器，所以以下功能不再需要
	// 每个调用返回前都试着回收下，看有没有数据，争取最快的速度收到数据
	// if (queue_index == 0) {
	// 	teleport_express_out_ack_work_fun(NULL);
	// }

	express_printf(DEBUG_HEAD "invoke end sync %d", sync_t);

	return 0;
}

/**
 * @brief  * 当消息从host到guest时，会触发系统中断，中断函数一路调用会调用到该函数，所以该函数运行是在中断函数里的
 * 因此该函数内不能进行过多的操作，直接将任务抛到工作队列
 * 
 * @param vq 
 */
static void teleport_express_out_ack(struct virtqueue *vq)
{
	express_printf(DEBUG_HEAD "recv ack ok\n");
	// return;
	schedule_work(&(teleport_express_singleton.queue_work[0]));
}

static int out_ack_handle(Teleport_Express_Flag_Buf *flag_buf)
{
	Express_Status_Info *info = NULL;

	if (!flag_buf->is_interrupt) {
		// if(!FUN_NEED_SYNC(flag_buf->id)){
		if (flag_buf->need_sync && !FUN_HAS_HOST_SYNC(flag_buf->id) &&
		    GET_FUN_ID(flag_buf->id) != EXPRESS_TERMINATE_FUN_ID) {
			refresh_situation(flag_buf);
		}
		// }

		express_printf("out_ack_handle info %llx fun_id %llu",
			       (u64)flag_buf->status_info,
			       (u64)GET_FUN_ID(flag_buf->id));

		// express_printf(DEBUG_HEAD
		// 	       "ack release %llu %llx",
		// 	       flag_buf->thread_id,
		// 	       (u64)flag_buf);
		// release_cnt++;

		info = flag_buf->status_info;
		express_printf("ready ack_hancle");

		if (!flag_buf->is_interrupt && info != NULL &&
		    GET_FUN_ID(flag_buf->id) != EXPRESS_TERMINATE_FUN_ID) {
			express_printf("%s ack_handle callback",
				       info->dev->name);

			refresh_mem_speed(flag_buf);

			if (info->dev != NULL &&
			    info->dev->ack_handle != NULL) {
				info->dev->ack_handle(info, flag_buf->private);
			}
		}
	}

	release_flag_buf(flag_buf, true);

	express_printf("end out_ack_handle");

	return 0;
}

/**
 * @brief teleport_express_out_ack函数抛到工作队列中的函数，主要是用来更新irq_now，唤醒队列，并解除write的阻塞
 * 
 * @param vq 
 */
static void teleport_express_out_ack_work_fun(struct work_struct *work)
{
	//注意：能从work指针的位置减少一定数量里掏出原先的teleport_express结构体（假如没有全局变量的话）

	// //express_printf(DEBUG_HEADER" enter work fun\n");

	// 收到数据，更新irq_now，由于work是单线程执行，因此不会出现并发问题，直接更新
	// 收到的数据就是之前发送过去的数据的第一个sg
	unsigned int len = 0;
	Teleport_Express_Flag_Buf *flag_buf = NULL;

	//由于使用了indirect的机制，因此数据基本都要传送回来，以方便进行desc的free
	//buf来自自己之前设置，要么是1要么flag_buf

	static int recycle_cnt = 0;
	static int release_cnt = 0;
	// int work_is_null = (work == NULL);

	spin_lock(&teleport_express_singleton.queue_lock[0]);

	while ((flag_buf = virtqueue_get_buf(
			teleport_express_singleton.out_express_virtqueue,
			&len)) != NULL) {
		// f++;
		recycle_cnt++;
		spin_unlock(&teleport_express_singleton.queue_lock[0]);

		express_printf(DEBUG_HEAD "get buf %llx,len %d recycle cnt %d",
			       (u64)flag_buf, len, recycle_cnt);

		// up(&teleport_express_singleton.queue_lock);
		if (flag_buf != (void *)1) {
			// int i = 0;
			express_printf(DEBUG_HEAD
				       "flag_buf flag %llu null %d %d %d\n",
				       flag_buf->flag, (work == NULL),
				       recycle_cnt, release_cnt);
			// if(flag_buf->flag == 1)
			// {
			// 	pr_debug("express get ack with flag 1 touch %d",flag_buf->touch);
			// }

			flag_buf->flag = 1;

			if (atomic_cmpxchg((atomic_t *)&(flag_buf->touch), 0,
					   1) == 1) {
				release_cnt++;
				out_ack_handle(flag_buf);
			}

			// 这里等于2，是为了让那些terminate_id的调用能够等到这个函数用完status_info，保证它们的write函数返回时，status_info是可以释放的状态
			flag_buf->flag = 2;
		}
		spin_lock(&teleport_express_singleton.queue_lock[0]);
	}
	express_printf(DEBUG_HEAD
		       "virtqueue_get_buf buf null %d len %d null %d\n",
		       flag_buf == NULL, len, (work == NULL));

	express_printf(DEBUG_HEAD "recycle cnt %d release cnt %d", recycle_cnt,
		       release_cnt);

	spin_unlock(&teleport_express_singleton.queue_lock[0]);

	//然后唤醒所有ack_queue上休眠的线程
	wake_up_interruptible(&teleport_express_singleton.ack_queue);
	return;
}

static void teleport_express_in_ack(struct virtqueue *vq)
{
	// pm_wakeup_event(teleport_express_device, 0);
	express_printf(DEBUG_HEAD "recv in ack ok\n");
	// return;
	schedule_work(&(teleport_express_singleton.queue_work[1]));
}

static int in_ack_handle(Teleport_Express_Flag_Buf *flag_buf)
{
	Express_Status_Info *info = NULL;
	struct timespec64 now_time;
	uint64_t spend_time;

	int err = 0;

	info = flag_buf->status_info;

	express_printf(DEBUG_HEAD
		       "in ack release %llu %llx fun_id %llu info %llx",
		       flag_buf->thread_id, (u64)flag_buf,
		       GET_FUN_ID(flag_buf->id), (u64)info);

	if (info != NULL && GET_FUN_ID(flag_buf->id) == EXPRESS_IRQ_FUN_ID &&
	    info->dev != NULL &&
	    atomic_read((atomic_t *)&(info->irq_enable)) == 1 &&
	    info->dev->irq_handle != NULL) {
		info->dev->irq_handle(info, (int)(flag_buf->ret_data >> 32),
				      (int)flag_buf->ret_data,
				      flag_buf->private);

		// struct timespec64 now_time;
		ktime_get_boottime_ts64(&now_time);
		// uint64_t spend_time;
		spend_time =
			(now_time.tv_sec - flag_buf->send_time.tv_sec) *
				1000000 +
			(now_time.tv_nsec - flag_buf->send_time.tv_nsec) / 1000;
		pr_debug(
			"get irq ack device_id %llu fun_id %llu spend_time %llu",
			GET_DEVICE_ID(flag_buf->id), GET_FUN_ID(flag_buf->id),
			spend_time);

		flag_buf->touch = 0;
		flag_buf->flag = 0;
		err = (int)send_to_host(
			flag_buf,
			teleport_express_singleton.in_express_virtqueue);

		if (err >= 0) {
			virtqueue_notify(
				teleport_express_singleton.in_express_virtqueue);
		}

	} else {
		if (GET_FUN_ID(flag_buf->id) == EXPRESS_IRQ_FUN_ID) {
			pr_debug(
				"get irq release %d device_id %llu enable %d %llx",
				info->irq_is_set, GET_DEVICE_ID(flag_buf->id),
				(int)info->irq_enable, (u64)flag_buf);
			atomic_set((atomic_t *)&(info->irq_is_set), 0);
		}
		release_flag_buf(flag_buf, false);
	}
	return err;
}

static void teleport_express_in_ack_work_fun(struct work_struct *work)
{
	unsigned int len = 0;
	Teleport_Express_Flag_Buf *flag_buf = NULL;

	spin_lock(&teleport_express_singleton.queue_lock[1]);

	while ((flag_buf = virtqueue_get_buf(
			teleport_express_singleton.in_express_virtqueue,
			&len)) != NULL) {
		// f++;
		spin_unlock(&teleport_express_singleton.queue_lock[1]);

		// up(&teleport_express_singleton.queue_lock);
		if (flag_buf != (void *)1) {
			// int i = 0;

			flag_buf->flag = 1;
			if (atomic_cmpxchg((atomic_t *)&(flag_buf->touch), 0,
					   1) == 1) {
				in_ack_handle(flag_buf);
			}
		}
		spin_lock(&teleport_express_singleton.queue_lock[1]);
	}

	spin_unlock(&teleport_express_singleton.queue_lock[1]);

	return;
}

static void teleport_express_timer(struct timer_list *timer)
{
	teleport_express_in_ack(NULL);
	teleport_express_out_ack(NULL);

	express_printf(DEBUG_HEAD " timer check HZ %d", HZ);

	timer->expires = jiffies + msecs_to_jiffies(1);
	add_timer(timer);
}

/**
 * 初始化队列，并且设置中断回调的函数
 */
static int init_vqs(Teleport_Express *de)
{
	struct virtqueue *vqs[2];
	vq_callback_t *callbacks[] = { teleport_express_out_ack,
				       teleport_express_in_ack };
	static const char *const names[] = { "teleport_express_out",
					     "teleport_express_in" };
	int err, nvqs;

	//只使用了2个1024长度的queue
	nvqs = 2;
	err = virtio_find_vqs(de->vdev, nvqs, vqs, callbacks, names, NULL);
	if (err) {
		pr_err("direct express cannot find vqs err %d\n", err);
		return err;
	}

	de->out_express_virtqueue = vqs[0];
	de->in_express_virtqueue = vqs[1];

	return 0;
}

/**
 * @brief 这个函数调用是为了初始化null指针，当用户传入null指针时，通道无法传输null指针。为了解决这一问题，在发现null指针时，会将指针值改为一个内核态的数据指针，
 * qemu遇到这个指针时，就会认为这个指针是null指针。因此在设备刚开始初始化时，就要设置下这个指针，告知qemu以后遇到这个指针就当null指针
 * 
 */
static void null_ptr_init(void)
{
	struct kvec kiov[1];
	struct scatterlist sgs[1];
	int err = 0;

	kiov[0].iov_base = (void *)(((u64)null_ptr) & PAGE_MASK);
	kiov[0].iov_len = PAGE_SIZE;

	express_printf(
		DEBUG_HEAD
		"teleport_express null_ptr_init null_ptr %llx kiov %llx null_ptr_page %llx host_mem_speed %llx iov_base %llx\n",
		(u64)null_ptr, (u64)kiov, (u64)&null_ptr_page,
		(u64)&host_mem_speed, (u64)kiov[0].iov_base);

	null_ptr_page = vmalloc_to_page(kiov[0].iov_base);
	get_page(null_ptr_page);

	express_printf(DEBUG_HEAD "get kernel pages ok");

	// kiov[0].iov_base = (void *)null_ptr;
	// kiov[0].iov_len = PAGE_SIZE;

	// if (get_kernel_pages(kiov, 1, 0, &null_ptr_page) != 1) {
	// 	pr_err(DEBUG_HEAD "get null_ptr kernel page error\n");
	// 	return;
	// }

	sg_init_table(sgs, 1);

	sgs->page_link = (u64)null_ptr_page;
	sgs->length = 4;
	sgs->offset = offset_in_page(null_ptr);

	// //标记下为最后一个sg
	sg_mark_end(sgs);

	err = virtqueue_add_outbuf(
		teleport_express_singleton.out_express_virtqueue, sgs, 1,
		(void *)1, GFP_KERNEL);
	if (err != 0) {
		pr_err(DEBUG_HEAD "null_ptr add sg error %d\n", err);
	}

	return;
}

static void slab_mem_alloc(void)
{
	flag_buf_cache = kmem_cache_create("teleport_express_flag_buf",
					   sizeof(Teleport_Express_Flag_Buf), 0,
					   SLAB_HWCACHE_ALIGN, NULL);
	// buf_cache_1k=kmem_cache_create("teleport_express_buf_1k",1024,0,SLAB_HWCACHE_ALIGN,NULL);
}

/**
 * @brief 用于设备初始化加载的时候测量内存复制的代码，代码会申请两个10M内存数据测试复制需要的时间，速度会保存在mem_cpy_speed全局变量中，表示1微妙能复制多少数据
 * 
 */
static void mem_cpy_speed_calc(void)
{
	struct timespec64 start_time, end_time, temp_time;
	char *temp_src;
	char *temp_dst;
	u64 spend_time;
	u64 spend_time1;

	temp_src = vmalloc(10 * 1000 * 1000);

	memset(temp_src, 0, 10 * 1000 * 1000);

	ktime_get_boottime_ts64(&start_time);

	temp_dst = vmalloc(10 * 1000 * 1000);
	ktime_get_boottime_ts64(&temp_time);

	memcpy(temp_dst, temp_src, 10 * 1000 * 1000);

	ktime_get_boottime_ts64(&end_time);

	//计算花费的时间——微妙级别
	spend_time = (end_time.tv_sec - start_time.tv_sec) * 1000000 +
		     (end_time.tv_nsec - start_time.tv_nsec) / 1000;

	spend_time1 = (end_time.tv_sec - temp_time.tv_sec) * 1000000 +
		      (end_time.tv_nsec - temp_time.tv_nsec) / 1000;

	//得到的速度为1微妙能复制多少字节数据
	mem_avg_speed_origin = 10 * 1000 * 1000 / spend_time;
	cpy_time_origin = spend_time;
	cpy_size_origin = 10 * 1000 * 1000;

	express_printf(DEBUG_HEAD "mem_cpy_speed %llu %llu %llu", spend_time,
		       spend_time1, mem_avg_speed_origin);

	vfree(temp_src);
	vfree(temp_dst);
}

static void express_free_argv(struct subprocess_info *info)
{
	int i = 0;
	while (info->argv[i] != NULL) {
		kfree(info->argv[i]);
		i++;
	}
	kfree(info->argv);
}

static int call_user_bin(const char *bin_name, bool wait, int argv_num, ...)
{
	va_list args;
	char **argv;
	int i = 0;
	char *arg;

	struct subprocess_info *info;
	static char *envp[] = { "HOME=/", "TERM=linux",
				"PATH=/sbin:/usr/sbin:/bin:/usr/bin", NULL };

	argv = kmalloc(sizeof(char *) * (argv_num + 2), GFP_KERNEL);

	if (argv == NULL) {
		printk(DEBUG_HEAD " error kmalloc get null");
		goto argv_null_loc;
	}

	argv[0] = kstrdup(bin_name, GFP_KERNEL);
	va_start(args, argv_num);
	for (i = 0; i < argv_num; i++) {
		arg = va_arg(args, char *);
		argv[i + 1] = kstrdup(arg, GFP_KERNEL);
		if (argv[i + 1] == NULL) {
			printk(DEBUG_HEAD
			       " error kmalloc get null when kstrdup arg %s",
			       arg);
			goto free_argv_loc;
		}
	}
	argv[argv_num + 1] = NULL;
	va_end(args);

	info = call_usermodehelper_setup(argv[0], argv, envp, GFP_KERNEL, NULL,
					 express_free_argv, NULL);

	if (!info) {
		printk(DEBUG_HEAD " error call_usermodehelper_setup");
		goto free_argv_loc;
	}

	return call_usermodehelper_exec(
		info, (wait ? UMH_WAIT_PROC : UMH_WAIT_EXEC) | UMH_KILLABLE);

free_argv_loc:
	i = 0;
	while (argv[i] != NULL) {
		kfree(argv[i]);
		i++;
	}
	kfree(argv);
argv_null_loc:
	return -ENOMEM;
}

static int express_module_probe(char *mod_name)
{
	static char *modprobe_name = "/bin/modprobe";
	int ret = security_kernel_module_request(mod_name);
	if (ret)
		return ret;

	return call_user_bin(modprobe_name, true, 1, mod_name);
}

static int teleport_express_request_module(void *data)
{
	u64 t_buf[4];
	u64 num_ptr[1];
	int err = 0;
	uint32_t express_module_name_len;
	// int i = 0;

	char *temp;
	char *name;

	struct file *filp = NULL;

	int cnt;
	int try_cnt;

	int request_ret;

	num_ptr[0] = 0;
	// device_id is 0
	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CTRL_DEVICE_ID,
				 SYNC_FUN_ID(EXPRESS_GET_DEVICE_NUM_FUN_ID));
	t_buf[1] = 1;
	t_buf[2] = 8;
	t_buf[3] = (u64)num_ptr;

	pr_debug(DEBUG_HEAD "start request_module");

	//栈上地址由vmalloc产生
	err = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
					   VKERNEL_DATA_TYPE,
					   VKERNEL_DATA_TYPE);
	if (err < 0) {
		pr_err("request_module host len error %d", err);
		return err;
	}

	express_module_name_len = (uint32_t)((num_ptr[0]) & 0xffffff);
	num_ptr[0] = (num_ptr[0] >> 32);

	express_device_num = (int)num_ptr[0];

	pr_debug(DEBUG_HEAD "request_module num %d len %u", (int)num_ptr[0],
		 express_module_name_len);

	express_device_names =
		kzalloc(express_module_name_len + 10, GFP_KERNEL);

	// device_id is 0
	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CTRL_DEVICE_ID,
				 SYNC_FUN_ID(EXPRESS_GET_DEVICE_NAMES_FUN_ID));
	t_buf[1] = 1;
	t_buf[2] = express_module_name_len;
	t_buf[3] = (u64)express_device_names;

	err = exchange_with_serialize_data(NULL, (char *)t_buf, 8 * 4,
					   VKERNEL_DATA_TYPE, KERNEL_DATA_TYPE);
	if (err < 0) {
		pr_err("request_module host name error %d", err);
		return err;
	}

	pr_debug("request_module num %d len %d", (int)num_ptr[0],
		 express_module_name_len);

	// express_device_num = 1;
	// express_module_name_len = strlen("express_cdev ");
	// express_device_names =
	// 	kmalloc(express_module_name_len + 10, GFP_KERNEL);
	// strcpy(express_device_names,"express_cdev ");

	temp = express_device_names;
	name = express_device_names;
	pr_debug(DEBUG_HEAD "origin request_module %s", name);
	express_printf(DEBUG_HEAD "origin request_module %s", name);
	printk("enter modprobe %s", name);

	if (express_module_name_len == 0) {
		return 0;
	}

	//最多等待10s挂载
	cnt = 1000;
	while (cnt--) {
		// printk("open modprobe %s", name);

		filp = filp_open("/bin/modprobe", O_RDONLY, 0);

		if (IS_ERR(filp)) {
			// pr_debug("waiting for modprobe\n");
		} else {
			filp_close(filp, NULL);
			break;
		}
		msleep(10);
	}
	if (cnt == 0) {
		pr_err("error! cannot find /bin/modprobe");
		return 0;
	}

	try_cnt = 0;
	while (temp - express_device_names < express_module_name_len) {
		if (*temp == ' ') {
			*temp = 0;
			pr_debug("express request_module %s", name);

			request_ret = express_module_probe(name);
			printk("express request_module %s ret %d", name,
			       request_ret);

			while (request_ret == 256 && try_cnt < 1000) {
				msleep(10);
				// pr_debug("try request_module %s", name);
				request_ret = express_module_probe(name);
				try_cnt++;

				// printk("express request_module %s ret %d", name, request_ret);

				if (try_cnt % 100 == 0) {
					pr_err("request_module %s failed try %d",
					       name, try_cnt);
				}
			}

			if (request_ret != 0) {
				pr_err("request_module %s failed return %d",
				       name, request_ret);
			}

			name = temp + 1;
		}
		temp++;
	}

	return 0;
}

/**
 * @brief 设备被扫描到后的初始化，包括了字符设备的创建
 * 
 * @param vdev 
 * @return int 
 */
static int teleport_express_probe(struct virtio_device *vdev)
{
	Teleport_Express *de = &teleport_express_singleton;
	int err;
	int i;
	// int irq;
	// struct virtio_pci_device *vp_dev;

	vdev->priv = &teleport_express_singleton;
	de->vdev = vdev;
	teleport_express_device = &(vdev->dev);

	//初始化virtio_queue
	err = init_vqs(de);
	if (err) {
		printk(DEBUG_HEAD "teleport_express_probe init vqs error\n");
		return -EFAULT;
	}

	//初始化自旋锁和工作队列,等待队列
	spin_lock_init(&(teleport_express_singleton.queue_lock[0]));
	spin_lock_init(&(teleport_express_singleton.queue_lock[1]));

	init_waitqueue_head(&teleport_express_singleton.ack_queue);

	INIT_WORK(&(teleport_express_singleton.queue_work[0]),
		  teleport_express_out_ack_work_fun);
	INIT_WORK(&(teleport_express_singleton.queue_work[1]),
		  teleport_express_in_ack_work_fun);

	timer_setup(&(teleport_express_singleton.ack_timer),
		    teleport_express_timer, 0);

	teleport_express_singleton.ack_timer.expires =
		jiffies + msecs_to_jiffies(1);

	mem_cpy_speed_calc();
	slab_mem_alloc();
	//这里用于告知对方空指针使用的地址值，这个值应该不会变
	null_ptr_init();

	spin_lock_init(&latency_lock);

	last_latency_avg = 200;
	latency_all = 200 * 50;

	for (i = 0; i < 50; i++) {
		latency_history[i] = 200;
	}
	latency_loc = 0;

	virtio_device_ready(vdev);

	// 原本是想实现freeze状态下的唤醒，但是后来发现，实在是醒不过来，属于是power按键都无效，所以暂时放弃
	// device_init_wakeup(&(vdev->dev), true);
	// vp_dev = to_vp_device(vdev);
	// if(vp_dev->per_vq_vectors)
	// {
	// 	irq = pci_irq_vector(vp_dev->pci_dev, vp_dev->msix_used_vectors + 1);
	// }
	// else if(vp_dev->msix_used_vectors > 0){
	// 	irq = pci_irq_vector(vp_dev->pci_dev, vp_dev->msix_used_vectors - 1);
	// }else{
	// 	irq = vp_dev->pci_dev->irq;
	// }
	// printk(DEBUG_HEAD " set wake teleport_express_in irq %d %d %d", irq, vp_dev->msix_used_vectors, (int)vp_dev->per_vq_vectors);
	// if(irq > 0)
	// {
	// 	dev_pm_set_wake_irq(&(vdev->dev), irq);
	// }

	express_printf(DEBUG_HEAD "express gpu init null ptr\n");

	virtqueue_notify(teleport_express_singleton.out_express_virtqueue);

	kthread_run(teleport_express_request_module, NULL,
		    "request_express_module");

	add_timer(&(teleport_express_singleton.ack_timer));

	express_printf(DEBUG_HEAD "express gpu ready ok\n");

	return 0;
}

static int teleport_express_validate(struct virtio_device *vdev)
{
	//    __virtio_clear_bit(vdev, VIRTIO_F_IOMMU_PLATFORM);
	return 0;
}

static void teleport_express_remove(struct virtio_device *vdev)
{
	vdev->config->reset(vdev);
	vdev->config->del_vqs(vdev);
	return;
}

int get_teleport_input_device_prop(Express_Status_Info *info, char *prop_buf,
				   size_t len, int data_type)
{
	int err;
	int success;
	Teleport_Express_Flag_Buf *flag_buf;

	if (data_type == USER_DATA_TYPE) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
		success = access_ok(VERIFY_WRITE, (const void __user *)prop_buf,
				    len);
#else
		success = access_ok((const void __user *)prop_buf, len);
#endif
		if (!success) {
			pr_err(DEBUG_HEAD
			       "access address error %d or len %d error\n",
			       success, (int)len);
			return -EFAULT;
		}
	}

	flag_buf = alloc_flag_buf(info);

	flag_buf->id = DEVICE_FUN_ID(info->dev->device_id,
				     SYNC_FUN_ID(EXPRESS_GET_PROP_FUN_ID));

	flag_buf->para_num = 1;
	flag_buf->need_sync = 1;

	flag_buf->para_data[1].save_in_kernel = 0;
	flag_buf->para_data[1].data = prop_buf;
	flag_buf->para_data[1].data_len = len;
	flag_buf->para_data[1].mem_type = data_type;

	err = fill_pages_sgs(flag_buf);

	if (err < 0) {
		release_flag_buf(flag_buf, false);
		return err;
	}

	err = (int)send_to_host(
		flag_buf, teleport_express_singleton.in_express_virtqueue);
	//send_to_host返回错误会自动release flag_buf
	pr_debug("get prop buffer ok");
	return err;
}
EXPORT_SYMBOL(get_teleport_input_device_prop);

int get_data_pages(char *buf, size_t len, int data_type, struct page **pages,
		   int page_num)
{
	int i;
	int err = 0;
	int alloc_type;
	u64 t_buf;

	if (data_type == KERNEL_SAVE_DATA_TYPE ||
	    data_type == KERNEL_DATA_TYPE || data_type == VKERNEL_DATA_TYPE) {
		struct kvec *kiov = kernel_mem_alloc(
			sizeof(struct kvec) * page_num, &alloc_type, 1);

		memset(kiov, 0, sizeof(struct kvec) * page_num);
		t_buf = (u64)(buf)&PAGE_MASK;
		for (i = 0; i < page_num; i++) {
			kiov[i].iov_base = (void *)t_buf;
			kiov[i].iov_len = PAGE_SIZE;
			t_buf += PAGE_SIZE;
		}

		if ((len <= KMALLOC_MAX_CACHE_SIZE &&
		     data_type == KERNEL_SAVE_DATA_TYPE) ||
		    data_type == KERNEL_DATA_TYPE) {
			if (get_kernel_pages(kiov, page_num, 1, pages) !=
			    page_num) {
				express_printf(DEBUG_HEAD
					       "get kernel page error\n");
				err = -ENOMEM;
			}
		} else {
			for (i = 0; i < page_num; i++) {
				pages[i] = vmalloc_to_page(kiov[i].iov_base);
				get_page(pages[i]);
			}
		}

		// kfree(kiov);
		kernel_mem_free(kiov, alloc_type,
				sizeof(struct kvec) * page_num);
	} else if (data_type == USER_DATA_TYPE) {
		int get_page_num = get_user_pages_fast(((u64)buf) & PAGE_MASK,
						       page_num, false, pages);
		if (get_page_num != page_num) {
			express_printf(DEBUG_HEAD
				       "get user page error %d %d %llu\n",
				       page_num, get_page_num, (u64)buf);
			err = -EFAULT;
		}
	}

	return err;
}
EXPORT_SYMBOL(get_data_pages);

int pin_mem_data_page(char *buf, size_t len, int data_type)
{
	int page_num = (((((u64)(buf) + len - 1) & PAGE_MASK) -
			 ((u64)(buf)&PAGE_MASK)) >>
			PAGE_SHIFT) +
		       1;
	int page_type;
	int err;
	struct page **pages = kernel_mem_alloc(page_num * sizeof(struct page *),
					       &page_type, 1);

	err = get_data_pages(buf, len, data_type, pages, page_num);

	kernel_mem_free(pages, page_type, page_num * sizeof(struct page *));

	return err;
}
EXPORT_SYMBOL(pin_mem_data_page);

int put_mem_data_page(char *buf, size_t len, int data_type)
{
	int page_num = (((((u64)(buf) + len - 1) & PAGE_MASK) -
			 ((u64)(buf)&PAGE_MASK)) >>
			PAGE_SHIFT) +
		       1;
	int page_type;
	int err, i;
	struct page **pages = kernel_mem_alloc(page_num * sizeof(struct page *),
					       &page_type, 1);

	err = get_data_pages(buf, len, data_type, pages, page_num);

	if (err == 0) {
		for (i = 0; i < page_num; i++) {
			put_page(pages[i]);
			put_page(pages[i]);
		}
	}

	kernel_mem_free(pages, page_type, page_num * sizeof(struct page *));

	return err;
}
EXPORT_SYMBOL(put_mem_data_page);

int register_teleport_DMA_buffer(Express_Status_Info *info, char *buf,
				 size_t len, int data_type)
{
	int err;
	int success;
	Teleport_Express_Flag_Buf *flag_buf;

	if (data_type == USER_DATA_TYPE) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
		success =
			access_ok(VERIFY_WRITE, (const void __user *)buf, len);
#else
		success = access_ok((const void __user *)buf, len);
#endif
		if (!success) {
			pr_err(DEBUG_HEAD
			       "access address error %d or len %d error\n",
			       success, (int)len);
			return -EFAULT;
		}
	}

	ensure_data_in_page(buf, len, data_type);

	err = pin_mem_data_page(buf, len, data_type);

	if (err < 0) {
		return err;
	}

	flag_buf = alloc_flag_buf(info);

	flag_buf->id = DEVICE_FUN_ID(info->dev->device_id,
				     EXPRESS_REGISTER_BUFFER_FUN_ID);

	flag_buf->para_num = 1;
	flag_buf->need_sync = 0;

	flag_buf->para_data[1].save_in_kernel = 0;
	flag_buf->para_data[1].data = buf;
	flag_buf->para_data[1].data_len = len;
	flag_buf->para_data[1].mem_type = data_type;

	err = fill_pages_sgs(flag_buf);

	if (err < 0) {
		release_flag_buf(flag_buf, false);
		return err;
	}

	err = (int)send_to_host(
		flag_buf, teleport_express_singleton.in_express_virtqueue);
	//send_to_host返回错误会自动release flag_buf
	pr_debug("registe buffer ok");
	return err;
}
EXPORT_SYMBOL(register_teleport_DMA_buffer);

int release_teleport_DMA_buffer(char *buf, size_t len, int data_type)
{
	return put_mem_data_page(buf, len, data_type);
}
EXPORT_SYMBOL(release_teleport_DMA_buffer);

int register_teleport_irq(Express_Status_Info *info, void *private_data)
{
	int err;
	// int success;

	Teleport_Express_Flag_Buf *flag_buf = alloc_flag_buf(info);

	flag_buf->id = DEVICE_FUN_ID(info->dev->device_id, EXPRESS_IRQ_FUN_ID);

	flag_buf->para_num = 0;
	flag_buf->need_sync = 0;
	flag_buf->private = private_data;

	err = fill_pages_sgs(flag_buf);

	if (err < 0) {
		release_flag_buf(flag_buf, true);
		return err;
	}

	err = (int)send_to_host(
		flag_buf, teleport_express_singleton.in_express_virtqueue);
	//send_to_host返回错误会自动release flag_buf

	virtqueue_notify(teleport_express_singleton.in_express_virtqueue);

	atomic_set((atomic_t *)&(info->irq_is_set), 1);

	pr_debug("register sync ok device_id %d flag_buf %llx",
		 info->dev->device_id, (u64)flag_buf);
	return err;
}
EXPORT_SYMBOL(register_teleport_irq);

int release_all_teleport_irq(Express_Status_Info *info, void *private_data)
{
	int err;
	// int success;

	Teleport_Express_Flag_Buf *flag_buf = alloc_flag_buf(info);

	flag_buf->id = DEVICE_FUN_ID(info->dev->device_id,
				     SYNC_FUN_ID(EXPRESS_RELEASE_IRQ_FUN_ID));

	flag_buf->para_num = 0;
	flag_buf->need_sync = 1;
	flag_buf->private = private_data;

	err = fill_pages_sgs(flag_buf);

	if (err < 0) {
		release_flag_buf(flag_buf, true);
		return err;
	}

	err = (int)send_to_host(
		flag_buf, teleport_express_singleton.in_express_virtqueue);
	//send_to_host返回错误会自动release flag_buf

	return err;
}
EXPORT_SYMBOL(release_all_teleport_irq);

struct timer_list_data {
	struct timer_list timer;
	void *free_ptr;
	int ptr_type;
};

static void auto_free_timer(struct timer_list *timer)
{
	struct timer_list_data *timer_data = (struct timer_list_data *)timer;
	// printk(DEBUG_HEAD "auto_free_timer free %llx", timer_data->free_ptr);
	if (timer_data->ptr_type == KERNEL_DATA_TYPE) {
		kfree(timer_data->free_ptr);
	} else {
		vfree(timer_data->free_ptr);
	}
	kfree(timer_data);
}

void delay_free(void *ptr, int delay_time, int data_type)
{
	struct timer_list_data *free_timer;
	free_timer = kmalloc(sizeof(struct timer_list_data), GFP_KERNEL);

	timer_setup(&(free_timer->timer), auto_free_timer, 0);
	free_timer->timer.expires = jiffies + msecs_to_jiffies(delay_time);
	free_timer->free_ptr = ptr;
	free_timer->ptr_type = data_type;

	add_timer(&(free_timer->timer));
}
EXPORT_SYMBOL(delay_free);

void send_fun_id_with_explicit_notify(Express_Status_Info *info,
				      void *private_data, u64 id)
{
	Teleport_Express_Flag_Buf *flag_buf = alloc_flag_buf(info);

	int err;

	flag_buf->id = DEVICE_FUN_ID(info->dev->device_id, id);

	flag_buf->para_num = 0;
	flag_buf->need_sync = 0;
	flag_buf->private = private_data;

	err = fill_pages_sgs(flag_buf);

	if (err < 0) {
		release_flag_buf(flag_buf, true);
		return;
	}

	err = (int)send_to_host(
		flag_buf, teleport_express_singleton.out_express_virtqueue);
	//send_to_host返回错误会自动release flag_buf

	pr_debug("register sync ok device_id %d flag_buf %llx",
		 info->dev->device_id, (u64)flag_buf);

	if (atomic_cmpxchg((atomic_t *)&vq_is_notifying, 0, 1) == 0) {
		virtqueue_notify(
			teleport_express_singleton.out_express_virtqueue);
		atomic_set((atomic_t *)&vq_is_notifying, 0);
	}
	return;
}
EXPORT_SYMBOL(send_fun_id_with_explicit_notify);

void register_teleport_sync(void)
{
	if (atomic_cmpxchg((atomic_t *)&vq_is_notifying, 0, 1) == 0) {
		virtqueue_notify(
			teleport_express_singleton.in_express_virtqueue);
		atomic_set((atomic_t *)&vq_is_notifying, 0);
	}
	return;
}
EXPORT_SYMBOL(register_teleport_sync);

/**
 * @brief 与host交换序列化数据，数据格式为
 * 调用ID（u64）|数据参数数目（u64）|数据长度（u64）|数据指针（u64）|数据长度（u64）|数据指针（u64）|·····
 * 后面的共有参数数目个指针
 * 
 * @param info 此时连接的status_info，用于保存此次传输的相关信息，假如host端的处理不依赖unique_id，且该传输并不是需要最大化吞吐量，则可以置空（即该info给这个传输加入了session的概念，使得之后的传输能够利用之前获得的信息）
 * @param buf 用于传递的数据
 * @param len 此序列化数据的长度
 * @param data_type 这个序列化数据的类型，可以为USER_DATA_TYPE、KERNEL_DATA_TYPE、VKERNEL_DATA_TYPE等
 * @param ptr_mem_type 序列化数据里的数据指针指向的内存类型，类型同data_type，但是需要注意的是，假如传入的是非USER_DATA_TYPE类型的数据（即内核数据），则需要保证内存已经被分配完成（需要排除惰性分配的影响）
 * @return int64_t 发送的序列化数据的个数，即传入的buf内可以有多个序列化数据。出错则返回负数，表示错误号。
 */
int64_t exchange_with_serialize_data(Express_Status_Info *info, char *buf,
				     size_t len, int data_type,
				     int ptr_mem_type)
{
	// int i = 0;
	//然后将buf地址放入到queue中传到对端
	//当queue数目不够时，需要等待queue为空，这里使用了工作队列，
	//由于可用数目的增加只有当对方的返回时才有，所以这里共用ack_queue

	// char *buf_origin = buf;
	int64_t remain_len = (int64_t)len;
	int send_cnt = 0;
	Teleport_Express_Flag_Buf *flag_buf = NULL;

	int64_t resolve_num;

	u64 invoke_id = 0;
	int success = 0;

	int err = 0;

	if (data_type == USER_DATA_TYPE) {
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
		success =
			access_ok(VERIFY_WRITE, (const void __user *)buf, len);
#else
		success = access_ok((const void __user *)buf, len);
#endif
		if (!success || len % 8 != 0) {
			express_printf(
				DEBUG_HEAD
				"access address error %d or len %d error\n",
				success, len);
			return -EFAULT;
		}
	}

	//这里用while循环是为了能够同时发送多个异步调用
	// while (buf < buf_origin + len) {
	while (remain_len > 0) {
		//这是保证调用id和参数数目可以获取到，防止出错
		if (remain_len < 16) {
			return -EINVAL;
		}

		flag_buf = alloc_flag_buf(info);

		resolve_num = resolve_para_data(flag_buf, buf, remain_len,
						data_type, ptr_mem_type);

		// 用户态程序的不允许调用到Terminate_fun_id
		if ((GET_FUN_ID(flag_buf->id) == EXPRESS_TERMINATE_FUN_ID &&
		     data_type == USER_DATA_TYPE) ||
		    resolve_num < 0) {
			release_flag_buf(flag_buf, true);
			return (int)(resolve_num < 0 ? resolve_num : -EINVAL);
		}

		express_printf(DEBUG_HEAD "remain_len %llu,%lu,%llu,%lld\n",
			       remain_len, len, (u64)len, resolve_num);
		remain_len -= resolve_num;
		buf += resolve_num;

		//调用id
		if (GET_DEVICE_ID(flag_buf->id) != GET_DEVICE_ID(invoke_id)) {
			if (invoke_id != 0) {
				release_flag_buf(flag_buf, true);
				printk("error invoke device id %llu %llu fun_id %llu %llu",
				       GET_DEVICE_ID(flag_buf->id),
				       GET_DEVICE_ID(invoke_id),
				       GET_FUN_ID(flag_buf->id),
				       GET_FUN_ID(invoke_id));
				return send_cnt;
			}
		}
		invoke_id = flag_buf->id;
		// u64 para_num = flag_buf->para_num;

		//这句话有必要，因为假如参数数目为0，前面就不会运行到循环里的设置need_sync里了
		if (FUN_NEED_SYNC(invoke_id)) {
			flag_buf->need_sync = 1;
		}

		err = (int)send_to_host(
			flag_buf,
			teleport_express_singleton.out_express_virtqueue);

		if (err < 0) {
			return err;
		}
		send_cnt++;
	}

	return send_cnt;
}
EXPORT_SYMBOL(exchange_with_serialize_data);

void express_status_info_init(Express_Status_Info *info,
			      const Express_Dev *dev_info)
{
	int i;

	if (info == NULL) {
		return;
	}

	info->cpy_loc = 0;
	info->cpy_size_all = mem_avg_speed_origin * 5;
	info->cpy_time_all = 5;
	info->mem_avg_speed = mem_avg_speed_origin;

	info->host_cpy_loc = 0;
	info->host_cpy_size_all = mem_avg_speed_origin * 15 / 10 * 5;
	info->host_cpy_time_all = 5;
	info->host_mem_avg_speed = mem_avg_speed_origin * 15 / 10;

	for (i = 0; i < 5; i++) {
		info->cpy_size[i] = mem_avg_speed_origin;
		info->cpy_time[i] = 1;
		info->host_cpy_size[i] = mem_avg_speed_origin * 15 / 10;
		info->host_cpy_time[i] = 1;
	}

	atomic_set((atomic_t *)&(info->irq_enable), 0);

	info->dev = dev_info;
	info->unique_id = 0;

	return;
}
EXPORT_SYMBOL(express_status_info_init);

int register_express_driver(const Express_Dev *dev)
{
	int i = 0;
	char *temp_name = express_device_names;

	pr_debug("register_express_driver %s", dev->name);
	while (i < express_device_num) {
		if (strcmp(dev->name, temp_name) == 0) {
			break;
		}
		temp_name += strlen(temp_name) + 1;
		i++;
	}

	if (i >= express_device_num) {
		pr_err("register %s error: no such device", dev->name);
		return -ENODEV;
	}

	if (dev != NULL && dev->probe != NULL) {
		dev->probe(teleport_express_device);
	}
	return 0;
}
EXPORT_SYMBOL(register_express_driver);

void unregister_express_driver(const Express_Dev *dev)
{
	if (dev != NULL && dev->remove != NULL) {
		dev->remove();
	}
	return;
}
EXPORT_SYMBOL(unregister_express_driver);

static unsigned int features[] = {};

static struct virtio_driver teleport_express_driver = {
	.feature_table = features,
	.feature_table_size = ARRAY_SIZE(features),
	.driver.name = "teleport_express",
	.driver.owner = THIS_MODULE,
	.id_table = id_table,
	.validate = teleport_express_validate,
	.probe = teleport_express_probe,
	.remove = teleport_express_remove,

};

module_virtio_driver(teleport_express_driver);
MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DEVICE_TABLE(virtio, id_table);
MODULE_DESCRIPTION("TELEPORT EXPRESS DRIVER");
MODULE_LICENSE("GPL");