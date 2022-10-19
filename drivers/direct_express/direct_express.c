/*
 * @Author: gaodi
 * @Date: 2020-10-15 14:43:04
 * @LastEditTime: 
 * @LastEditors: gaodi
 * @Description: 用于处理gpu指令传出操作的驱动
 * @FilePath: /kernel/drivers/express_gpu/express_gpu.c
 */
#include <linux/virtio.h>

#include <linux/workqueue.h>
// #include <linux/delay.h>
// #include <linux/slab.h>
#include <linux/module.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/mm.h>

#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/virtio_ring.h>
#include <linux/virtio.h>
#include <linux/virtio_config.h>
#include <linux/device.h>



#include <linux/cdev.h>

#include <linux/time.h>

#include <linux/timekeeping.h>

#include <linux/slab.h>
#include <asm/ioctl.h>
#include <uapi/asm-generic/ioctl.h>
#include <asm/compat.h>


//把这个注释取消就能在dmesg的输出里打印消息
// #define STD_DEBUG_LOG

#define DIRECT_EXPRESS_DEVICE_ID 32

#define MAX_PARA_NUM 60

#define MAX_MEM_BUF_SIZE (1024 * 1024 * 512)

#define EXPRESS_CACHE_TYPE 1
#define EXPRESS_KMALLOC_TYPE 2
#define EXPRESS_VMALLOC_TYPE 3

// #define MAX_USED_SG_NUM 1024

#define DEBUG_HEAD "direct_express "

#define ARRAY_INVOKE(ptr, num, fun, i)                                         \
	for (i = 0; i < num; i++) {                                            \
		if (*(ptr + i) != NULL && *(ptr + i) != null_ptr_page)         \
			fun(*(ptr + i));                                       \
	}

#define GET_DEVICE_ID(id) ((id) >> 32)
#define GET_FUN_ID(id) ((id)&0xffffff)

#define FUN_NEED_SYNC(id) (((id) >> 24) & 0x1)
#define FUN_HAS_HOST_SYNC(id) (((id) >> 24) & 0x2)

// #define FUN_NEED_SAVE(id) (((id) >> 24) & 0x2)
// #define FUN_NEED_SPEED(id) (((id) >> 24) & 0x4)
// #define FUN_HAS_RETURN(id) (((id) >> 24) & 0x8)


#define IOC_MAGIC  0xE6

#define IOC_PIN_ONE_PAGE   _IOW(IOC_MAGIC, 1, int)
#define IOC_PUT_ONE_PAGE    _IOW(IOC_MAGIC, 2, int)

#define IOC_MAXNR  2


#ifdef STD_DEBUG_LOG
#define express_printf printk
#else
#define express_printf null_printf
#endif

typedef struct {
	struct virtio_device *vdev;
	struct virtqueue *express_virt_queue;
	int device_major;

	//queue的自旋锁，使用自旋锁是因为virtqueue_add理论上应该会添加的很快
	//注意：virtqueue_add内有kmalloc函数，可能存在休眠的情况，实际上不应该用自旋锁，但是参考virtgpu决定还是用自旋锁
	//spinlock_t queue_lock;
	//实践证明，在并发量大的时候，kmalloc因为被调度出去导致持有自旋锁的情况下休眠，直接导致其他线程也在自旋锁上死锁，所以只能用信号量
	// struct semaphore queue_lock;
	//但是用信号量又会严重影响并发性能，因为信号量导致休眠，因此还是使用自旋锁，但是使用提前申请内存+申请原子内存来保证不出现休眠也能申请到
	spinlock_t queue_lock;

	//等待virt queue处理后返回的等待队列
	wait_queue_head_t ack_queue;

	//用于中断下半部处理的工作任务
	struct work_struct queue_work;

	//用于记录irq的标号，保证相关被阻塞的队列能正常运行
	int irq_cnt;
	int irq_now;

	//用于交互的字符设备
	struct cdev char_dev;
	struct class *cls;
} Direct_Express;

typedef struct {
	bool is_kernel;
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
	u64 device_id;
	u64 thread_id;
	u64 unique_id;

	u32 is_close;
	u32 ref_counter;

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

	// volatile int32_t should_sync;
	// //下面这几个参数都是用于计算时延的

} Dev_File_Info;

typedef struct {
	//通道用flag来快速返回：（1）中断设置flag为1→内核函数被中断唤醒检查flag为1→内核函数返回 （2）qemu修改flag为1→内核函数定时唤醒检查flag为1→内核函数返回
	volatile u64 flag;
	volatile int64_t mem_spend_time;
	u64 id;
	u64 para_num;
	u64 thread_id;
	u64 process_id;
	u64 unique_id;

	//这个touch不要注释掉，它的作用很重要
	//由于flag的使用，使得中断和内核函数返回谁先谁后不确定，因此使用touch作为原子量来确定中断和内核函数返回谁先谁后
	//第一个会设置touch为1，但不会释放ret_buf，第二个发现touch为1就会释放ret_buf，防止出现先内核函数返回并释放了ret_buf，然后中断到达设置已经被释放了的ret_buf->flag的情况出现
	int touch;

	// int is_send;

	int need_sync;

	struct timespec send_time;

	void **header_pages;
	struct page *self_page;

	u64 header_page_num;

	Para_Data para_data[MAX_PARA_NUM];

	Dev_File_Info *dev_info;

	// //这四个参数都是用于资源释放的，pages用于put_page操作，para_buf是用于保存存储在内核中的用户数据，在ack收到后需要free
	// int head_page_num;
	// void **pages;
	// u64 *para_buf;
	// u64 para_buf_len;
} Direct_Express_Flag_Buf;

static Direct_Express direct_express;

static u32 host_mem_speed = 0;

static void *null_ptr = &host_mem_speed;

static struct pages *null_ptr_page = NULL;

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


static struct virtio_device_id id_table[] = {
	{ DIRECT_EXPRESS_DEVICE_ID, VIRTIO_DEV_ANY_ID },
	{ 0 },
};

static int null_printf(const char *a, ...)
{
	return 0;
}

static void direct_express_ack_work_fun(struct work_struct *work);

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
				direct_express.ack_queue,
				mem_in_use < MAX_MEM_BUF_SIZE, 1);
		}
	}

	atomic_add(size, &mem_in_use);
	// if(size <= 1024){
	// 	ret_ptr=kmem_cache_alloc(buf_cache_1k,GFP_KERNEL);
	// 	*type=EXPRESS_CACHE_TYPE;
	// }else

	if (size <= KMALLOC_MAX_CACHE_SIZE) {
		ret_ptr = kmalloc(size, GFP_KERNEL);
		*type = EXPRESS_KMALLOC_TYPE;
	}

	if (ret_ptr == NULL) {
		ret_ptr = vmalloc(size);
		*type = EXPRESS_VMALLOC_TYPE;
	}

	express_printf(DEBUG_HEAD
		       "get kernel mem size %llu type %d all_size %d",
		       size, *type, mem_in_use);

	return ret_ptr;
}

static void kernel_mem_free(void *ptr, int type, int size)
{
	// if(type==EXPRESS_CACHE_TYPE){
	// 	kmem_cache_free(buf_cache_1k,ptr);
	// }else
	if (type == EXPRESS_KMALLOC_TYPE) {
		kfree(ptr);
	} else if (type == EXPRESS_VMALLOC_TYPE) {
		vfree(ptr);
	}
	atomic_sub(size, &mem_in_use);

	express_printf(DEBUG_HEAD
		       "free kernel mem size %d type %d now_in_use_size %d",
		       size, type, mem_in_use);

	return;
}

void ensure_data_in_page(char __user *buf, size_t len)
{
	char a;
	char __user *t_buf = buf;
	while (t_buf < buf + len) {
		__get_user(a, t_buf);
		__put_user(a, t_buf);
		t_buf += 4096;
	}
	t_buf = buf + len - 1;
	__get_user(a, t_buf);
	__put_user(a, t_buf);

	return;
}

/**
 * @brief 将用户态的数据对应的内存页表号提取出来存放到pages中，同时利用这些page生成scatterlist数组然后返回
 * 
 * @param buf 将要添加到sg中的用户态数据指针
 * @param buf_len 用户态数据的长度
 * @param pages 将要存放这些用户态数据指针页表号的数组空间
 * @param page_num 页表数目
 * @param sg_num 返回的sg的數目
 * @param is_kernel 是否是kernel申请的内存
 * @return struct scatterlist* 返回一个scatterlist数组的指针，注意这个内存之后需要主动释放
 */
static struct scatterlist *add_buf_to_sgs(u64 buf, size_t buf_len,
					  struct page **pages, size_t page_num,
					  size_t *sg_num, int is_kernel,
					  int *sg_mem_type)
{
	int i;

	//将内存数据放到sgs中，其中在连续区块上的数据会放到同一个sg中。同时会pin住这些区块的内存防止交换或者发生其他事情使得内存不可用

	if (buf_len == 4 && buf == null_ptr) {
		//为空指针时,会有一个专门的page来表示空指针
		*pages = null_ptr_page;
	} else if (is_kernel) {
		int type;
		struct kvec *kiov = kernel_mem_alloc(
			sizeof(struct kvec) * page_num, &type, 1);

		memset(kiov, 0, sizeof(struct kvec) * page_num);
		u64 t_buf = buf & PAGE_MASK;
		for (i = 0; i < page_num; i++) {
			kiov[i].iov_base = (void *)t_buf;
			kiov[i].iov_len = PAGE_SIZE;
			t_buf += PAGE_SIZE;
		}
		if (buf_len <= KMALLOC_MAX_CACHE_SIZE) {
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
	} else {
		ensure_data_in_page((char __user *)buf, buf_len);
		int get_page_num = get_user_pages_fast(((u64)buf) & PAGE_MASK,
						       page_num, false, pages);
		if (get_page_num != page_num) {
			express_printf(DEBUG_HEAD
				       "get user page error %llu %d %llu\n",
				       page_num, get_page_num, (u64)buf);
			return NULL;
		}
	}

	struct scatterlist *sgs = kernel_mem_alloc(
		page_num * sizeof(struct scatterlist), sg_mem_type, 1);

	if (sgs == NULL) {
		return NULL;
	}
	sg_init_table(sgs, page_num);

	struct scatterlist *t_sgs = sgs - 1;

	unsigned int remain_buf_len = buf_len;
	unsigned int page_data_len = PAGE_SIZE - offset_in_page(buf);
	page_data_len =
		remain_buf_len < page_data_len ? remain_buf_len : page_data_len;

	dma_addr_t page_pre_addr = 0;
	dma_addr_t page_now_addr = 0;

	//只有第一个sg（也就是地址在那个page）需要设置offset，后面的都从0开始
	sgs->offset = offset_in_page(buf);
	int real_sg_num = 0;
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
static int fill_pages_sgs(Direct_Express_Flag_Buf *flag_buf)
{
	u64 para_num = flag_buf->para_num;
	int i;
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


		memset(flag_buf->para_data[i].data_pages, 0,
		       flag_buf->para_data[i].page_num * sizeof(struct page *));

		if (flag_buf->para_data[i].data_pages == NULL) {
			return -EFAULT;
		}

		flag_buf->para_data[i].sgs =
			add_buf_to_sgs(flag_buf->para_data[i].data,
				       flag_buf->para_data[i].data_len,
				       flag_buf->para_data[i].data_pages,
				       flag_buf->para_data[i].page_num,
				       &(flag_buf->para_data[i].sgs_num),
				       flag_buf->para_data[i].is_kernel,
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
static int size_should_sync(u64 size, Dev_File_Info *info)
{

	u64 last_latency = last_latency_avg;
	u64 mem_avg_speed = info->mem_avg_speed;
	u64 host_mem_avg_speed = info->host_mem_avg_speed;
	if (host_mem_avg_speed == 0) {
		//特殊情况下，也就是调用延迟比较大的情况下，host_mem_speed可能计算为0，这种情况下需要使其为1，这样不至于异常
		host_mem_avg_speed = 1;
	}


	express_printf(DEBUG_HEAD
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
				"large size guest limit should sync speed %llu host %lu\n",
				mem_avg_speed, host_mem_avg_speed);
			return 1;
		} else {
			express_printf("should async 1");
			return 0;
		}
	} else {
		if (size < (u64) max(host_mem_avg_speed, mem_avg_speed) * last_latency) {
			express_printf("should async 2");
			return 0;
		} else {
			express_printf(
				DEBUG_HEAD
				"large size host limit should sync speed %llu host %lu\n",
				mem_avg_speed, host_mem_avg_speed);
			return 1;
		}
	}
}

static int32_t write_count = 0;

/**
 * @brief 从用户态数据中解析出参数数据，并根据参数数据量的大小，来决定是否采用异步模式，should_sync原先是根据延迟的大小选择是否异步，现弃用
 * 
 * @param buf 用户传入的数据
 * @param len 数据的长度
 * @param flag_buf 用于保存参数的结构体
 * @param should_sync 
 * @return int64_t 成功则返回读取的buf字节数，否则返回一个负数的错误代码
 */
static int64_t resolve_para_data(char __user *buf, size_t len,
				 Direct_Express_Flag_Buf *flag_buf)
{
	//取出调用类型

	char *origin_buf = buf;

	u64 invoke_id_t = 0;
	__get_user(invoke_id_t, (u64 __user *)buf);
	buf += sizeof(u64);

	// 取出para_num这个参数，并且判断当前写入的数据量是否满足要求
	u64 para_num_t = 0;
	__get_user(para_num_t, (u64 __user *)buf);
	buf += sizeof(u64);


	flag_buf->id = invoke_id_t;
	flag_buf->para_num = para_num_t;

	//目前设置了参数的最大数目为MAX_PARA_NUM，但是这可能会有一些问题，因为在OpenGL的某些函数会传入一个二维数组，目前是将二维数组拍扁了后传入，例如传入了一个字符串数组
	//会导致参数数目增加字符串的数目个数，可能会超过参数数目，可能需要修复
	// @todo : 将MAX_PARA_NUM的数目限制改为无限制，这点可能非常难实现，因为vring的大小只有1024
	if (para_num_t > MAX_PARA_NUM - 1 ||
	    (para_num_t * 2 * sizeof(u64)) > len) {
		return -EINVAL;
	}

	//将buff上的数据都取出来，并且验证数据指针是否可以正确访问，buff的组成结构是(这里的u64都是8字节因为是64位程序)
	//数据长度（u64）|数据指针（u64）|数据长度（u64）|数据指针（u64）|·····
	u64 t_buf_len[MAX_PARA_NUM];
	u64 t_buf_ptr[MAX_PARA_NUM];
	u64 all_len = 0;
	// buf += sizeof(u64);
	int i = 0;
	for (i = 0; i < para_num_t; i++) {
		__get_user(t_buf_len[i], (u64 __user *)buf);
		buf += sizeof(u64);
		__get_user(t_buf_ptr[i], (u64 __user *)buf);
		buf += sizeof(u64);
		express_printf(DEBUG_HEAD "buf %lx %ld\n", t_buf_ptr[i],
			       t_buf_len[i]);

		if (t_buf_len[i] == 0 || t_buf_ptr[i] == NULL) {
			t_buf_len[i] = 0;
			t_buf_ptr[i] = NULL;
			continue;
		}

		//vring的限制，由于next指针为16位，所以最多能支持65535个desc，也就是这么多个页
		if (t_buf_len[i] > 65535 * 4096) {
			express_printf(DEBUG_HEAD "too large mem ptr %llu\n",
				       t_buf_len[i]);
			return -ENOMEM;
		}

		int success =
			access_ok(VERIFY_WRITE, t_buf_ptr[i], t_buf_len[i]);
		if (!success) {
			express_printf(DEBUG_HEAD "buf access error %d\n",
				       success);
			return -EFAULT;
		}
		all_len += t_buf_len[i];
	}

	//当客户要求同步的时候，不能使用异步的，所有数据都不能放到内核里
	if (size_should_sync(all_len, flag_buf->dev_info) ||
	    FUN_NEED_SYNC(invoke_id_t) || FUN_HAS_HOST_SYNC(invoke_id_t) ||
	    mem_in_use >= MAX_MEM_BUF_SIZE) {
		flag_buf->need_sync = 1;
		for (i = 1; i < para_num_t + 1; i++) {
			flag_buf->para_data[i].is_kernel = 0;
			flag_buf->para_data[i].data = t_buf_ptr[i - 1];
			flag_buf->para_data[i].data_len = t_buf_len[i - 1];
		}
	} else {
		for (i = 1; i < para_num_t + 1; i++) {
			if (t_buf_len[i - 1] != 0) {
				struct timespec start_time, end_time;

				if (t_buf_len[i - 1] >= 512 * 1024) {
					getnstimeofday(&start_time);
				}

				unsigned char *temp = kernel_mem_alloc(
					t_buf_len[i - 1],
					&(flag_buf->para_data[i].mem_type), 0);
				if (temp == NULL ||
				    copy_from_user(temp,
						   (void *)t_buf_ptr[i - 1],
						   t_buf_len[i - 1])) {
					//@todo:这里是有一个复制不全就返回错误，不知道有没有可能是数量比较大导致没复制全，需要修复
					return -EFAULT;
				}


				//每次计算512K大小以上的数据时，都要更新下复制速度
				if (t_buf_len[i - 1] >= 512 * 1024) {
					getnstimeofday(&end_time);

					//计算花费的时间——微妙级别
					u64 spend_time = (end_time.tv_sec -
							  start_time.tv_sec) *
								 1000000 +
							 (end_time.tv_nsec -
							  start_time.tv_nsec) /
								 1000;
					if (spend_time != 0) {
						// printk("size %llu time %llu",t_buf_len[i - 1], spend_time);
						//得到的速度为1微妙能复制多少字节数据
						Dev_File_Info *info =
							flag_buf->dev_info;
						info->cpy_size_all +=
							t_buf_len[i - 1] -
							info->cpy_size
								[info->cpy_loc];
						info->cpy_time_all +=
							spend_time -
							info->cpy_time
								[info->cpy_loc];
						info->cpy_size[info->cpy_loc] =
							t_buf_len[i - 1];
						info->cpy_time[info->cpy_loc] =
							spend_time;
						info->cpy_loc =
							(info->cpy_loc + 1) % 5;
						info->mem_avg_speed =
							info->cpy_size_all /
							info->cpy_time_all;

					}
				}

				flag_buf->para_data[i].data = temp;

			} else {
				flag_buf->para_data[i].data = NULL;
			}

			flag_buf->para_data[i].is_kernel = 1;
			flag_buf->para_data[i].data_len = t_buf_len[i - 1];
		}
	}

	int err = fill_pages_sgs(flag_buf);
	if (err != 0) {
		return err;
	}
	return (int64_t)(buf - origin_buf);
}

void refresh_mem_speed(Direct_Express_Flag_Buf *flag_buf)
{
	int64_t all_data_len = 0;
	int i = 0;
	for (i = 0; i < flag_buf->para_num + 1; i++) {
		all_data_len += flag_buf->para_data[i].data_len;
	}
	Dev_File_Info *info = flag_buf->dev_info;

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
void refresh_situation(Direct_Express_Flag_Buf *flag_buf)
{
	struct timespec now_time;
	getnstimeofday(&now_time);

	//这里获得的是微妙
	int64_t now_rtt =
		(now_time.tv_sec - flag_buf->send_time.tv_sec) * 1000000 +
		now_time.tv_nsec / 1000 - flag_buf->send_time.tv_nsec / 1000;

	if (now_rtt > 16238585814325) {
		express_printf(
			"error send time flag %llu thread_id %llu touch %d need_sync %d",
			flag_buf->flag, flag_buf->thread_id, flag_buf->touch,
			flag_buf->need_sync);
	}

	int64_t all_data_len = 0;
	int i = 0;
	for (i = 0; i < flag_buf->para_num + 1; i++) {
		all_data_len += flag_buf->para_data[i].data_len;
	}

	int64_t real_latency = now_rtt - flag_buf->mem_spend_time;

	express_printf(
		DEBUG_HEAD
		"size %lld now_rtt %lld real_latency %lld host mem spend time %lld start_nsec %lld end_nsec %lld",
		all_data_len, now_rtt, real_latency, flag_buf->mem_spend_time,
		now_time.tv_nsec / 1000, flag_buf->send_time.tv_nsec / 1000);

	Dev_File_Info *info = flag_buf->dev_info;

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



void release_flag_buf(Direct_Express_Flag_Buf *flag_buf)
{
	express_printf(DEBUG_HEAD "release flag_buf %lx", flag_buf);

	u64 para_num = flag_buf->para_num;
	int i, j;
	for (i = 0; i < para_num + 1; i++) {
		if (flag_buf->para_data[i].sgs != NULL) {
			kernel_mem_free(flag_buf->para_data[i].sgs,
					flag_buf->para_data[i].sgs_mem_type,
					flag_buf->para_data[i].page_num *
						sizeof(struct scatterlist));
		}
		if (flag_buf->para_data[i].data_pages != NULL) {
			ARRAY_INVOKE((flag_buf->para_data[i].data_pages),
				     (flag_buf->para_data[i].page_num),
				     put_page, j);

			kernel_mem_free(flag_buf->para_data[i].data_pages,
					flag_buf->para_data[i].pages_mem_type,
					flag_buf->para_data[i].page_num *
						sizeof(struct page *));

		}
		if (flag_buf->para_data[i].is_kernel && i != 0) {
			kernel_mem_free(flag_buf->para_data[i].data,
					flag_buf->para_data[i].mem_type,
					flag_buf->para_data[i].data_len);

		}
	}

	Dev_File_Info *info = flag_buf->dev_info;
	if (atomic_sub_return(1, &(info->ref_counter)) == 0) {
		if (info->is_close) {
			kfree(info);
			express_printf(DEBUG_HEAD "file success close");
		}
	}

	if(flag_buf->self_page != NULL)
	{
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
int64_t send_to_host(Direct_Express_Flag_Buf *flag_buf)
{
	//设置flag=0，flag是为了保证之后的中断处理能够唤醒该线程,flag=1则唤醒
	flag_buf->flag = 0;

	u64 para_num = flag_buf->para_num;

	u64 thread_id = flag_buf->thread_id;
	int i;

	void *desc_prepare[MAX_PARA_NUM];

	//这里通过提前申请，然后用的时候释放，保证那个时候不会因为kmalloc获取不到而陷入休眠（kmalloc同时也设置为原子的保证不休眠）
	for (i = 0; i < para_num + 1; i++) {
		desc_prepare[i] =
			kmalloc_array(flag_buf->para_data[0].sgs_num,
				      sizeof(struct vring_desc), GFP_KERNEL);
	}

	//保证缓冲区内有足够空间
	spin_lock(&direct_express.queue_lock);


	volatile unsigned int *num_free_ptr =
		&(direct_express.express_virt_queue->num_free);
	express_printf(DEBUG_HEAD "vring number free %u thread_id %llu",
		       *num_free_ptr, thread_id);

	while (para_num + 1 > *num_free_ptr) {
		//vring空间满了，notify外面赶紧开始处理 @todo 需要测试是否合理

		if(atomic_cmpxchg(&vq_is_notifying, 0, 1)==0)
		{
			virtqueue_notify(direct_express.express_virt_queue);
			atomic_set(&vq_is_notifying, 0);
		}

		spin_unlock(&direct_express.queue_lock);
		// up(&direct_express.queue_lock);
		if (wait_event_interruptible(direct_express.ack_queue,
					     *num_free_ptr >= para_num + 1) <
		    0) {
			express_printf(DEBUG_HEAD
				       "release when wait vring no full");

			release_flag_buf(flag_buf);
			return -ERESTARTSYS;
		}

		spin_lock(&direct_express.queue_lock);

	}

	if ((*num_free_ptr % 128 == 0 || *num_free_ptr % 128 == 1) &&
	    *num_free_ptr < 1000) {
		if(atomic_cmpxchg(&vq_is_notifying, 0, 1)==0)
		{
			virtqueue_notify(direct_express.express_virt_queue);
			atomic_set(&vq_is_notifying, 0);
		}
	}

	express_printf(DEBUG_HEAD "enter add buf %u\n", *num_free_ptr);

	//将第一个参数设置为in的模式，用来表示一个调用的开始，结合着para_num来分隔不同调用
	//同时给data设置为1也是为了区分调用的返回和普通返回
	//由于使用了indirect模式，所以这些添加的buf之后都需要push回来，用来free
	//那个传入的ret_buf和下面out时设置的1是ack处理函数那边get_buf函数调用的返回值

	kfree(desc_prepare[0]);
	int err = virtqueue_add_inbuf(direct_express.express_virt_queue,
				      flag_buf->para_data[0].sgs,
				      flag_buf->para_data[0].sgs_num, flag_buf,
				      GFP_ATOMIC);

	if (unlikely(err != 0)) {
		// express_printf(DEBUG_HEAD "add sg outbuf %d\n", err);
		express_printf(DEBUG_HEAD "release when add in");

		release_flag_buf(flag_buf);
		spin_unlock(&direct_express.queue_lock);
		// up(&direct_express.queue_lock);

		return -EFAULT;
	}

	for (i = 1; i < para_num + 1; i++) {
		kfree(desc_prepare[i]);
		err |= virtqueue_add_outbuf(direct_express.express_virt_queue,
					    flag_buf->para_data[i].sgs,
					    flag_buf->para_data[i].sgs_num, 1,
					    GFP_ATOMIC);
	}
	spin_unlock(&direct_express.queue_lock);
	// up(&direct_express.queue_lock);

	// getnstimeofday(&(flag_buf->send_time));
	//由于上面的up操作可能会导致线程调度，在极端情况下up醒来后，发送到qemu端的数据已经处理完成返回删除，因此下面的各种判断操作会导致内核崩溃
	//因此无论异步同步，在最下面都要进行一次删除数据的判断，都要更新一次原子值，只有当是最后一个接触的时候才会更新

	if (flag_buf->need_sync && !FUN_HAS_HOST_SYNC(flag_buf->id)) {
		getnstimeofday(&(flag_buf->send_time));
	}

	if (unlikely(err != 0)) {
		express_printf(DEBUG_HEAD "add sg outbuf %d\n", err);
		if (atomic_cmpxchg(&(flag_buf->touch), 0, 1) == 1) {
			express_printf(DEBUG_HEAD "release when add out");

			release_flag_buf(flag_buf);
		}
		return -EFAULT;
	}
	if (flag_buf->flag) {
		express_printf(DEBUG_HEAD
			       "error fun has return before get time");
	}

	int sync_t = 0;
	if (flag_buf->need_sync && !FUN_HAS_HOST_SYNC(flag_buf->id)) {
		sync_t = 1;
		if(atomic_cmpxchg(&vq_is_notifying, 0, 1)==0)
		{
			virtqueue_notify(direct_express.express_virt_queue);
			atomic_set(&vq_is_notifying, 0);
		}
		express_printf(DEBUG_HEAD "sync wait return thread_id %llu",
			       flag_buf->thread_id);

		while (flag_buf->flag != 1) {
			// ini=current_kernel_time();
			express_printf(
				DEBUG_HEAD
				"sync wait return flag %llu thread_id %llu",
				flag_buf->flag, thread_id);

			if (wait_event_interruptible_timeout(
				    direct_express.ack_queue,
				    flag_buf->flag == 1, 1) < 0) {
				//这里用原子操作是为了保证当前这个函数和中断处理的ack函数中，只有其中一个能够释放这些数据
				if (atomic_cmpxchg(&(flag_buf->touch), 0, 1) ==
				    1) {
					express_printf(
						DEBUG_HEAD
						"release when wait interrupt thread_id %llu",
						thread_id);

					release_flag_buf(flag_buf);
				}

				return -ETIMEDOUT;
			}
			// end=current_kernel_time();
			// express_printf(DEBUG_HEAD"spend time %ld\n",end.tv_nsec-ini.tv_nsec);
		}
		express_printf(DEBUG_HEAD "sync has return thread_id %llu",
			       thread_id);
	}

	if (atomic_cmpxchg(&(flag_buf->touch), 0, 1) == 1) {
		//只有非用户设置的同步模式的数据才能用于计算时延
		express_printf(DEBUG_HEAD
			       "release after wait interrupt thread_id %llu",
			       thread_id);

		// if(!FUN_NEED_SYNC(flag_buf->id)){
		if (flag_buf->need_sync && !FUN_HAS_HOST_SYNC(flag_buf->id)) {
			refresh_situation(flag_buf);
		}
		// }

		refresh_mem_speed(flag_buf);
		release_flag_buf(flag_buf);
	}

	//每个调用返回前都试着回收下，看有没有数据，争取最快的速度收到数据
	direct_express_ack_work_fun(NULL);

	express_printf(DEBUG_HEAD "invoke end sync %d thread_id %llu", sync_t,
		       thread_id);

	return 0;
}

/**
 * @brief 字符设备的打开函数，直接调用了noseekable_open函数，表示该文件不支持seek操作
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int direct_express_open(struct inode *inode, struct file *filp)
{
	express_printf(DEBUG_HEAD "file open by %d %d", current->pid,
		       current->tgid);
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
static ssize_t direct_express_read(struct file *filp, char __user *buf,
				   size_t len, loff_t *off)
{
	//暂时抛弃read

	return len;
}


static int direct_express_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{

    if(_IOC_TYPE(cmd) != IOC_MAGIC)
	{
        pr_err("[%s] command type [%c] error!\n", \
            __func__, _IOC_TYPE(cmd));
        return -ENOTTY; 
    }

    if (_IOC_NR(cmd) > IOC_MAXNR) { 
        pr_err("[%s] command numer [%d] exceeded!\n", 
            __func__, _IOC_NR(cmd));
        return -ENOTTY;
    }    


    if(_IOC_DIR(cmd) & _IOC_WRITE)
    {
		if(!access_ok(VERIFY_WRITE, (void __user *)arg, _IOC_SIZE(cmd)))
		{
			printk(DEBUG_HEAD"error! access failed!");
			return -EFAULT;
		}
				
	}
	
    switch(cmd) {
    case IOC_PIN_ONE_PAGE:
        {
			struct page *now_one_page;
			int page_num = get_user_pages_fast(((u64)arg) & PAGE_MASK, 1, false, &now_one_page);
			if(page_num == 1)
			{
				return 0;
			}
			else
			{
				printk(DEBUG_HEAD"error! IOC_PIN_ONE_PAGE %d",page_num);
				return -EFAULT;
			}
		}
        break;
    case IOC_PUT_ONE_PAGE:
		{
			struct page *now_one_page;
			int page_num = get_user_pages_fast(((u64)arg) & PAGE_MASK, 1, false, &now_one_page);
			if(page_num == 1)
			{
				put_page(now_one_page);
				put_page(now_one_page);
				return 0;
			}
			else
			{
				printk(DEBUG_HEAD"error! IOC_PIN_ONE_PAGE %d",page_num);
				return -EFAULT;
			}
		}
        break;

    default:
		printk("ENOTTY cmd %u arg %llx",cmd,(unsigned long long)arg);
        return -ENOTTY;
    }

    return 0;
}

static int direct_express_compat_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	void __user *arg64 = compat_ptr(arg);
	return direct_express_ioctl(filp, cmd, (unsigned long)arg64);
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
static ssize_t direct_express_write(struct file *filp, const char __user *buf,
				    size_t len, loff_t *off)
{
	// return 1;
	// struct timespec ini, end;
	// ini=current_kernel_time();
	//首先需要验证buf地址的正确性
	int success = access_ok(VERIFY_WRITE, buf, len);
	if (!success || len % 8 != 0) {
		//express_printf(DEBUG_HEAD "access address error %d or len %d error\n",
		//       success, len);
		return -EFAULT;
	}
	int i = 0;
	//然后将buf地址放入到queue中传到对端
	//当queue数目不够时，需要等待queue为空，这里使用了工作队列，
	//由于可用数目的增加只有当对方的返回时才有，所以这里共用ack_queue

	char *buf_origin = buf;
	int64_t remain_len = (int64_t)len;

	//是8位，能负担除了指针和结构体返回的其他所有返回值
	//之所以需要这么一个专门的返回值，是为了不影响qemu端相应函数的调用结构，当然实际仍然需要在末尾加上一个返回值保存位置的指针，但是这个指针不计入到参数数目中
	u64 ret_dat = 1;
	Dev_File_Info *device_info;

	int need_set_device_id = 0;

	//这里用文件指针中的private_data来保存device_id，用于之后文件close后，知道要告知qemu端关闭哪个device的处理线程
	if (filp->private_data == NULL) {
		device_info = kmalloc(sizeof(Dev_File_Info), GFP_KERNEL);
		filp->private_data = device_info;
		device_info->thread_id = (u64)current->pid;


		device_info->unique_id = (u64)filp;

		device_info->is_close = 0;
		device_info->ref_counter = 0;

		device_info->cpy_loc = 0;
		device_info->cpy_size_all = mem_avg_speed_origin * 5;
		device_info->cpy_time_all = 5;
		device_info->mem_avg_speed = mem_avg_speed_origin;
		device_info->cpy_size[0] = mem_avg_speed_origin;
		device_info->cpy_size[1] = mem_avg_speed_origin;
		device_info->cpy_size[2] = mem_avg_speed_origin;
		device_info->cpy_size[3] = mem_avg_speed_origin;
		device_info->cpy_size[4] = mem_avg_speed_origin;
		device_info->cpy_time[0] = 1;
		device_info->cpy_time[1] = 1;
		device_info->cpy_time[2] = 1;
		device_info->cpy_time[3] = 1;
		device_info->cpy_time[4] = 1;

		device_info->host_cpy_loc = 0;
		device_info->host_cpy_size_all =
			mem_avg_speed_origin * 15 / 10 * 5;
		device_info->host_cpy_time_all = 5;
		device_info->host_mem_avg_speed =
			mem_avg_speed_origin * 15 / 10;
		device_info->host_cpy_size[0] = mem_avg_speed_origin * 15 / 10;
		device_info->host_cpy_size[1] = mem_avg_speed_origin * 15 / 10;
		device_info->host_cpy_size[2] = mem_avg_speed_origin * 15 / 10;
		device_info->host_cpy_size[3] = mem_avg_speed_origin * 15 / 10;
		device_info->host_cpy_size[4] = mem_avg_speed_origin * 15 / 10;
		device_info->host_cpy_time[0] = 1;
		device_info->host_cpy_time[1] = 1;
		device_info->host_cpy_time[2] = 1;
		device_info->host_cpy_time[3] = 1;
		device_info->host_cpy_time[4] = 1;

		need_set_device_id = 1;

	} else {
		device_info = (Dev_File_Info *)filp->private_data;
	}

	//这里用while循环是为了能够同时发送多个异步调用
	// while (buf < buf_origin + len) {
	while (remain_len > 0) {

		//这是保证调用id和参数数目可以获取到，防止出错
		if (remain_len < 16) {
			return -EINVAL;
		}

		Direct_Express_Flag_Buf *flag_buf =
			kmem_cache_alloc(flag_buf_cache, GFP_KERNEL);
		// kmalloc(sizeof(Direct_Express_Flag_Buf), GFP_KERNEL);

		struct kvec kiov[1];
		kiov[i].iov_base = (void *)(((u64)flag_buf) & PAGE_MASK);
		kiov[i].iov_len = PAGE_SIZE;
		flag_buf->self_page = NULL;
		get_kernel_pages(kiov, 1, 1, &(flag_buf->self_page));
	

		if (flag_buf == NULL) {
			express_printf(DEBUG_HEAD "kmem_cache_alloc error\n");
			return -EFAULT;
		}

		// printk("ret_buf %llu\n",(u64)ret_buf);
		memset(flag_buf, 0, sizeof(Direct_Express_Flag_Buf));
		//单独将id数据和flag放在一起
		//这里单独用一个ret_buf来保存id和flag是因为，ack函数是在中断处理函数中，没有进程上下文，
		//根据地址无法确定用户空间所处的页面，因此只能放到内核空间中，这样能够直接获得flag，从而进行设置

		flag_buf->touch = 0;

		flag_buf->dev_info = device_info;
		atomic_add(1, &(device_info->ref_counter));

		//内核态时pid就是线程id，而不是process id,tgid is process_id
		flag_buf->thread_id = (u64)current->pid;
		flag_buf->process_id = (u64)current->tgid;
		flag_buf->unique_id = device_info->unique_id;

		flag_buf->para_data[0].data = flag_buf;
		flag_buf->para_data[0].data_len =
			sizeof(Direct_Express_Flag_Buf);
		flag_buf->para_data[0].is_kernel = 1;


		int64_t used_num = resolve_para_data(buf, remain_len, flag_buf);

		if (used_num < 0) {
			release_flag_buf(flag_buf);
			return used_num;
		}

		express_printf(DEBUG_HEAD "remain_len %llu,%lu,%llu,%lld\n",
			       remain_len, len, (u64)len, used_num);
		remain_len -= used_num;
		buf += used_num;

		//调用id
		u64 invoke_id = flag_buf->id;
		u64 para_num = flag_buf->para_num;

		if (need_set_device_id == 1) {
			device_info->device_id = GET_DEVICE_ID(invoke_id);
		} else {
			//不允许跨device_id调用，不允许传入fun_id为0的情况
			//这些不允许是因为为了close时的终结调用的传递，因此这些情况则直接返回错误
			if (device_info->device_id !=
				    GET_DEVICE_ID(invoke_id) ||
			    // device_info->thread_id != ((u64)current->pid) ||
			    GET_FUN_ID(invoke_id) == 0) {
				express_printf(
					DEBUG_HEAD
					"invoke argu error private_data thread_id %llu device_id %llu,now thread_id %llu device_id %llu fun_id %llu\n",
					device_info->thread_id,
					device_info->device_id,
					(u64)current->pid,
					GET_DEVICE_ID(invoke_id),
					GET_FUN_ID(invoke_id));
				release_flag_buf(flag_buf);
				return -EINVAL;
			}
		}

		//这句话有必要，因为假如参数数目为0，前面就不会运行到循环里的设置need_sync里了
		if (FUN_NEED_SYNC(invoke_id)) {
			flag_buf->need_sync = 1;
		}

		int64_t err = send_to_host(flag_buf);

		if (err < 0) {
			return err;
		}
	}

	// return (ssize_t)end.tv_nsec-ini.tv_nsec;
	// return 1;
	return 1;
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
static int direct_express_release(struct inode *inode, struct file *filp)
{
	u64 t_buf_len[MAX_PARA_NUM];
	u64 t_buf_ptr[MAX_PARA_NUM];

	//这个获得的invoke_id实际上是device_id，因为device_id实际位32位，所以这里不会有精度丢失

	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;

	if (info == NULL) {
		return 0;
	}

	u64 invoke_id = info->device_id;

	if (invoke_id == 0) {
		return 0;
	} else {
		invoke_id = (invoke_id << 32);
	}

	Direct_Express_Flag_Buf *flag_buf =
		kmem_cache_alloc(flag_buf_cache, GFP_KERNEL);

	// kmalloc(sizeof(Direct_Express_Flag_Buf), GFP_KERNEL);

	if (flag_buf == NULL) {
		express_printf(DEBUG_HEAD "kmem_cache_alloc error\n");
		return -EFAULT;
	}

	// printk("ret_buf %llu\n",(u64)ret_buf);
	memset(flag_buf, 0, sizeof(Direct_Express_Flag_Buf));
	//单独将id数据和flag放在一起
	//这里单独用一个ret_buf来保存id和flag是因为，ack函数是在中断处理函数中，没有进程上下文，
	//根据地址无法确定用户空间所处的页面，因此只能放到内核空间中，这样能够直接获得flag，从而进行设置

	flag_buf->touch = 0;

	flag_buf->dev_info = info;
	atomic_add(1, &(info->ref_counter));

	express_printf("file close now %llu %llu %llu %lx", (u64)current->pid,
		       info->thread_id, (u64)current->tgid, info);

	//内核态时pid就是线程id，而不是process id,tgid is process_id
	flag_buf->thread_id = (u64)current->pid;
	flag_buf->process_id = (u64)current->tgid;
	flag_buf->unique_id = info->unique_id;

	flag_buf->para_data[0].data = flag_buf;
	flag_buf->para_data[0].data_len = sizeof(Direct_Express_Flag_Buf);
	flag_buf->para_data[0].is_kernel = 1;

	flag_buf->id = invoke_id;
	flag_buf->para_num = 0;

	int64_t err = fill_pages_sgs(flag_buf);
	if (err != 0) {
		return err;
	}
	//通道关闭的终结调用不能是同步的，不然假如出现啥问题导致阻塞，会直接导致系统崩溃
	flag_buf->need_sync = 0;
	err = send_to_host(flag_buf);

	info->is_close = 1;

	filp->private_data = NULL;

	return err;
}

/**
 * @brief  * 当消息从host到guest时，会触发系统中断，中断函数一路调用会调用到该函数，所以该函数运行是在中断函数里的
 * 因此该函数内不能进行过多的操作，直接将任务抛到工作队列
 * 
 * @param vq 
 */
static void direct_express_ack(struct virtqueue *vq)
{
	//express_printf(DEBUG_HEAD"recv ack ok\n");
	// return;
	schedule_work(&direct_express.queue_work);
}

/**
 * @brief direct_express_ack函数抛到工作队列中的函数，主要是用来更新irq_now，唤醒队列，并解除write的阻塞
 * 
 * @param vq 
 */
static void direct_express_ack_work_fun(struct work_struct *work)
{
	//注意：能从work指针的位置减少一定数量里掏出原先的direct_express结构体（假如没有全局变量的话）

	// //express_printf(DEBUG_HEADER" enter work fun\n");

	// 收到数据，更新irq_now，由于work是单线程执行，因此不会出现并发问题，直接更新
	// 收到的数据就是之前发送过去的数据的第一个sg
	unsigned int len = 0;
	Direct_Express_Flag_Buf *buf = NULL;

	//由于使用了indirect的机制，因此数据基本都要传送回来，以方便进行desc的free
	//buf来自自己之前设置，要么是1要么flag_buf
	spin_lock(&direct_express.queue_lock);


	static int recycle_cnt = 0;
	static int release_cnt = 0;
	int work_is_null = (work == NULL);

	while (buf = virtqueue_get_buf(direct_express.express_virt_queue,
				       &len)) {
		// f++;
		recycle_cnt++;
		spin_unlock(&direct_express.queue_lock);

		express_printf("get buf %lx,len %d recycle cnt %d", buf, len,
			       recycle_cnt);

		// up(&direct_express.queue_lock);
		if (buf != 1) {
			// int i = 0;
			express_printf(DEBUG_HEAD
				       "ret_buf flag %llu null %d %d %d\n",
				       buf->flag, work_is_null, recycle_cnt,
				       release_cnt);

			buf->flag = 1;

			if (atomic_cmpxchg(&(buf->touch), 0, 1) == 1) {
				if (buf->need_sync &&
				    !FUN_HAS_HOST_SYNC(buf->id)) {
					refresh_situation(buf);
				}
				// }
				refresh_mem_speed(buf);

				express_printf(DEBUG_HEAD
					       "ack release %llu %lx",
					       buf->thread_id, buf);
				release_cnt++;
				release_flag_buf(buf);
			}

		}
		spin_lock(&direct_express.queue_lock);

	}
	express_printf(DEBUG_HEAD
		       "virtqueue_get_buf buf null %d len %d null %d\n",
		       buf == NULL, len, work_is_null);

	express_printf(DEBUG_HEAD "recycle cnt %d release cnt %d", recycle_cnt,
		       release_cnt);

	spin_unlock(&direct_express.queue_lock);

	//然后唤醒所有ack_queue上休眠的线程
	wake_up_interruptible(&direct_express.ack_queue);
	return;
}

/**
 * 初始化队列，并且设置中断回调的函数
 */
static int init_vqs(Direct_Express *de)
{
	struct virtqueue *vqs[1];
	vq_callback_t *callbacks[] = { direct_express_ack };
	static const char *const names[] = { "direct_express" };
	int err, nvqs;

	//只使用了一个1024长度的queue
	nvqs = 1;
	err = virtio_find_vqs(de->vdev, nvqs, vqs, callbacks, names, NULL);
	if (err) {
		//express_printf("my gpu cannot find vqs\n");
		return err;
	}

	de->express_virt_queue = vqs[0];

	return 0;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations fops = {
	.owner = THIS_MODULE,
	.open = direct_express_open,
	.read = direct_express_read,
	.write = direct_express_write,
	.unlocked_ioctl = direct_express_ioctl,
	.compat_ioctl = direct_express_compat_ioctl,
	.llseek = no_llseek,
	.release = direct_express_release,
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
static void chardev_init(void)
{
	dev_t my_dev;

	//动态申请字符设备主设备号
	alloc_chrdev_region(&my_dev, 0, 1, "direct_express");

	int major = MAJOR(my_dev);
	direct_express.device_major = major;

	//使用主设备号添加设备，只添加一个次设备
	cdev_init(&direct_express.char_dev, &fops);
	cdev_add(&direct_express.char_dev, MKDEV(major, 0), 1);

	//下面是替代mknod的操作，在/dev目录下添加一个my_gpu设备
	struct class *cls;
	cls = class_create(THIS_MODULE, "direct_express");
	// cls->dev_uevent=my_uevent;
	// cls->devnode=my_devnode;

	direct_express.cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "direct_express");
	//express_printf(DEBUG_HEAD"device ready ok\n");
}

/**
 * @brief 这个函数调用是为了初始化null指针，当用户传入null指针时，通道无法传输null指针。为了解决这一问题，在发现null指针时，会将指针值改为一个内核态的数据指针，
 * qemu遇到这个指针时，就会认为这个指针是null指针。因此在设备刚开始初始化时，就要设置下这个指针，告知qemu以后遇到这个指针就当null指针
 * 
 */
static void null_ptr_init(void)
{
	struct kvec kiov[1];
	kiov[0].iov_base = (void *)null_ptr;
	kiov[0].iov_len = PAGE_SIZE;

	if (get_kernel_pages(kiov, 1, 0, &null_ptr_page) != 1) {
		express_printf(DEBUG_HEAD "get null_ptr kernel page error\n");
		return;
	}

	struct scatterlist sgs[1];

	sg_init_table(&sgs, 1);

	sgs->page_link = (u64)null_ptr_page;
	sgs->length = 4;
	sgs->offset = offset_in_page(null_ptr);

	// //标记下为最后一个sg
	sg_mark_end(sgs);


	int err = virtqueue_add_outbuf(direct_express.express_virt_queue, sgs,
				       1, 1, GFP_KERNEL);
	if (err != 0) {
		express_printf(DEBUG_HEAD "null_ptr add sg error %d\n", err);
	}

	return;
}

static void slab_mem_alloc(void)
{
	flag_buf_cache = kmem_cache_create("direct_express_flag_buf",
					   sizeof(Direct_Express_Flag_Buf), 0,
					   SLAB_HWCACHE_ALIGN, NULL);
	// buf_cache_1k=kmem_cache_create("direct_express_buf_1k",1024,0,SLAB_HWCACHE_ALIGN,NULL);
}

/**
 * @brief 用于设备初始化加载的时候测量内存复制的代码，代码会申请两个10M内存数据测试复制需要的时间，速度会保存在mem_cpy_speed全局变量中，表示1微妙能复制多少数据
 * 
 */
static void mem_cpy_speed_calc(void)
{
	struct timespec start_time, end_time, temp_time;


	char *temp_src = vmalloc(10 * 1000 * 1000);

	memset(temp_src, 0, 10 * 1000 * 1000);

	getnstimeofday(&start_time);

	char *temp_dst = vmalloc(10 * 1000 * 1000);
	getnstimeofday(&temp_time);

	memcpy(temp_dst, temp_src, 10 * 1000 * 1000);

	getnstimeofday(&end_time);

	//计算花费的时间——微妙级别
	u64 spend_time = (end_time.tv_sec - start_time.tv_sec) * 1000000 +
			 (end_time.tv_nsec - start_time.tv_nsec) / 1000;

	u64 spend_time1 = (end_time.tv_sec - temp_time.tv_sec) * 1000000 +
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

/**
 * @brief 设备被扫描到后的初始化，包括了字符设备的创建
 * 
 * @param vdev 
 * @return int 
 */
static int direct_express_probe(struct virtio_device *vdev)
{
	Direct_Express *de = &direct_express;
	int err;

	//老版本的新建字符设备的方式，这个方式存在资源浪费，已经被逐渐的废弃了
	//int major = register_chrdev(0, "my_gpu_test", &fops);

	chardev_init();

	vdev->priv = &direct_express;
	de->vdev = vdev;
	de->irq_cnt = 1;

	//初始化virtio_queue
	err = init_vqs(de);
	if (err) {
		//express_printf(DEBUG_HEAD"my gpu init vqs error\n");
	}

	//初始化自旋锁和工作队列,等待队列
	spin_lock_init(&direct_express.queue_lock);
	// sema_init(&direct_express.queue_lock,1);
	init_waitqueue_head(&direct_express.ack_queue);
	INIT_WORK(&direct_express.queue_work, direct_express_ack_work_fun);

	mem_cpy_speed_calc();
	slab_mem_alloc();
	//这里用于告知对方空指针使用的地址值，这个值应该不会变
	null_ptr_init();

	spin_lock_init(&latency_lock);

	last_latency_avg = 200;
	latency_all = 200 * 50;
	int i;
	for (i = 0; i < 50; i++) {
		latency_history[i] = 200;
	}
	latency_loc = 0;

	virtio_device_ready(vdev);

	// express_printf(DEBUG_HEAD"my gpu init null ptr\n");

	virtqueue_notify(direct_express.express_virt_queue);

	// express_printf(DEBUG_HEAD"my gpu ready ok\n");

	return 0;
}

static int direct_express_validate(struct virtio_device *vdev)
{
	//    __virtio_clear_bit(vdev, VIRTIO_F_IOMMU_PLATFORM);
	return 0;
}

static void direct_express_remove(struct virtio_device *vdev)
{
	vdev->config->reset(vdev);
	vdev->config->del_vqs(vdev);

	//remove操作需要移除设备，释放设备号
	device_destroy(direct_express.cls,
		       MKDEV(direct_express.device_major, 0));
	class_destroy(direct_express.cls);
	cdev_del(&direct_express.char_dev);
	unregister_chrdev_region(MKDEV(direct_express.device_major, 0), 1);
	direct_express.cls = NULL;
	return;
}

static unsigned int features[] = {};

static struct virtio_driver direct_express_driver = {
	.feature_table = features,
	.feature_table_size = ARRAY_SIZE(features),
	.driver.name = "direct_express",
	.driver.owner = THIS_MODULE,
	.id_table = id_table,
	.validate = direct_express_validate,
	.probe = direct_express_probe,
	.remove = direct_express_remove,

};

module_virtio_driver(direct_express_driver);
MODULE_DEVICE_TABLE(virtio, id_table);
MODULE_DESCRIPTION("DIRECT EXPRESS DRIVER");
// MODULE_LICENSE("GPL");
