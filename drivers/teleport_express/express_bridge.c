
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
#include <linux/poll.h>
// #include <asm/ptrace.h>

#define DEBUG_HEAD "express_bridge "
#define DEBUG
#include <linux/printk.h>
#include <linux/teleport_express.h>

typedef struct Bridge_Read_Data {
	volatile int host_write_loc;
	volatile int guest_read_loc;
	int data_size;
	int connected_id;
	char data[];
} __attribute__((packed, aligned(4))) Bridge_Read_Data;

typedef struct {
	Express_Status_Info status_info;

	wait_queue_head_t read_queue;

	int status_id;
	int connect_id;

	int f_flags;

	struct Bridge_Read_Data *read_data;

} Dev_File_Info;

static int now_opening_num = 0;

static int express_device_major;
static struct cdev express_bridge_dev;
static struct class *express_cls;

static int read_buf_size_conf = 1024 * 1025;

static const struct Express_Dev express_bridge_driver;

#define HAS_COMMING_DATA(read_data)                                            \
	((read_data)->guest_read_loc != (read_data)->host_write_loc)

#define GET_READ_DATA_LEN(read_data)                                           \
	(((read_data)->host_write_loc - (read_data)->guest_read_loc +          \
	  (read_data)->data_size) %                                            \
	 (read_data)->data_size)

#define BRIDGE_FUN_BIND 1
#define BRIDGE_FUN_ACCEPT 2
#define BRIDGE_FUN_CONNECT 3
#define BRIDGE_FUN_OUTPUT 4
#define BRIDGE_FUN_END 5

#define IOC_MAGIC 0xE6

#define IOC_BIND _IOW(IOC_MAGIC, 1, int)
#define IOC_CONNECT _IOW(IOC_MAGIC, 2, int)

#define IOC_MAXNR 2

#define NONE_STATUS 0
#define BIND_STATUS 1
#define CONNECTED_STATUS 2
#define CLOSED_STATUS 3

static int express_bridge_bind(Dev_File_Info *bridge_dev_file_info, int bind_id)
{
	int err;
	u64 t_buf[4];

	int bind_id_end = bind_id;

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_BRIDGE_DEVICE_ID,
				 SYNC_FUN_ID(BRIDGE_FUN_BIND));
	t_buf[1] = 1;
	t_buf[2] = 4;
	t_buf[3] = (u64)(&bind_id_end);

	err = exchange_with_serialize_data(
		(Express_Status_Info *)&bridge_dev_file_info->status_info,
		(char *)t_buf, 4 * 8, VKERNEL_DATA_TYPE, VKERNEL_DATA_TYPE);

	if (err < 0) {
		return err;
	}

	if (bind_id_end == bind_id) {
		return bind_id;
	} else {
		return -EIO;
	}
}

static int express_bridge_connect(Dev_File_Info *bridge_dev_file_info,
				  int connect_id)
{
	int err;
	u64 t_buf[4];
	int connect_id_end = connect_id;

	bridge_dev_file_info->read_data = kzalloc(
		read_buf_size_conf + sizeof(Bridge_Read_Data), GFP_KERNEL);
	bridge_dev_file_info->read_data->data_size = read_buf_size_conf;
	bridge_dev_file_info->read_data->connected_id = connect_id;

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_BRIDGE_DEVICE_ID,
				 SYNC_FUN_ID(BRIDGE_FUN_CONNECT));
	t_buf[1] = 1;
	t_buf[2] = 4;
	t_buf[3] = (u64)(&connect_id_end);

	err = exchange_with_serialize_data(
		(Express_Status_Info *)(&bridge_dev_file_info->status_info),
		(char *)t_buf, 4 * 8, VKERNEL_DATA_TYPE, VKERNEL_DATA_TYPE);
	if (err < 0) {
		return err;
	}

	if (connect_id_end != connect_id) {
		// printk("express_bridge_connect exit with -EPERM %d %d",connect_id_end, connect_id);

		return -EPERM;
	}

	register_teleport_DMA_buffer(
		&(bridge_dev_file_info->status_info),
		(char *)bridge_dev_file_info->read_data,
		bridge_dev_file_info->read_data->data_size +
			sizeof(Bridge_Read_Data),
		KERNEL_DATA_TYPE);

	bridge_dev_file_info->status_info.irq_enable = true;
	register_teleport_irq(&(bridge_dev_file_info->status_info), NULL);

	return connect_id_end;
}

static long express_bridge_ioctl(struct file *filp, unsigned int cmd,
				 unsigned long arg)
{
	int err;
	Dev_File_Info *file_info = (Dev_File_Info *)filp->private_data;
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

	if (arg == 0) {
		pr_err("[%s] command numer [%d] error arg\n", __func__,
		       _IOC_NR(cmd));
		return -ENOTTY;
	}

	if (file_info->status_id != NONE_STATUS) {
		pr_err("[%s] command numer [%d] error status_id %d\n", __func__,
		       _IOC_NR(cmd), file_info->status_id);
		return -ENOTTY;
	}

	switch (cmd) {
	case IOC_BIND: {
		err = express_bridge_bind(file_info, (int)arg);
		if (err < 0) {
			return err;
		} else {
			file_info->status_id = BIND_STATUS;
			file_info->connect_id = (int)arg;
			return 0;
		}
	} break;
	case IOC_CONNECT: {
		err = express_bridge_connect(file_info, (int)arg);
		if (err < 0) {
			return err;
		} else {
			file_info->status_id = CONNECTED_STATUS;
			file_info->connect_id = (int)arg;
			init_waitqueue_head(&file_info->read_queue);
		}

	} break;

	default:
		printk("ENOTTY cmd %u arg %llx", cmd, (unsigned long long)arg);
		return -ENOTTY;
	}

	return 0;
}

static long express_bridge_compat_ioctl(struct file *filp, unsigned int cmd,
					unsigned long arg)
{
	void __user *arg64 = compat_ptr(arg);
	return express_bridge_ioctl(filp, cmd, (unsigned long)arg64);
}

/**
 * @brief 字符设备的打开函数，直接调用了noseekable_open函数，表示该文件不支持seek操作
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_bridge_open(struct inode *inode, struct file *filp)
{
	Dev_File_Info *bridge_dev_file_info;

	pr_debug(DEBUG_HEAD "file open by %d %d", current->pid, current->tgid);

	if (atomic_read((atomic_t *)&now_opening_num) >= 128) {
		return -EMFILE;
	}

	bridge_dev_file_info = kzalloc(sizeof(Dev_File_Info), GFP_KERNEL);

	atomic_add(1, (atomic_t *)&now_opening_num);

	express_status_info_init(&(bridge_dev_file_info->status_info),
				 &express_bridge_driver);
	// printk(DEBUG_HEAD "file open by %d %d name %s", current->pid,
	//        current->tgid, bridge_dev_file_info->status_info.dev->name);

	bridge_dev_file_info->status_info.unique_id = (u64)filp;

	bridge_dev_file_info->status_id = NONE_STATUS;

	bridge_dev_file_info->f_flags = filp->f_flags;

	filp->private_data = (void *)bridge_dev_file_info;

	return nonseekable_open(inode, filp);
}

/**
 * @brief 
 * 
 * @param filp 文件指针，标识设备
 * @param buf 实际需要释放的用户态内存指针
 * @param len buf的长度
 * @param off 偏移值，应该为0
 * @return ssize_t
 */
static ssize_t express_bridge_read(struct file *filp, char __user *buf,
				   size_t len, loff_t *off)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);
	struct Bridge_Read_Data *read_data = file_info->read_data;
	size_t now_data_len;
	size_t can_copy_len;
	size_t has_copy_len;
	size_t now_copy_ret;

	int err;
	u64 t_buf[4];

	// printk("express_bridge_read status %d", file_info->status_id);

	if (file_info->status_id == NONE_STATUS) {
		// printk("express_bridge_read exit EPERM");
		return -EPERM;
	} else if (file_info->status_id == CONNECTED_STATUS) {
		if (read_data == NULL) {
			return -EIO;
		}

		// printk(DEBUG_HEAD "before read_loc %d now wirte_loc %d",
		//        read_data->guest_read_loc, read_data->host_write_loc);

		if (!HAS_COMMING_DATA(read_data)) {
			if (file_info->f_flags & O_NONBLOCK) {
				return -EAGAIN;
			} else {
				wait_event_interruptible(
					file_info->read_queue,
					HAS_COMMING_DATA(read_data) ||
						file_info->status_id !=
							CONNECTED_STATUS);
			}
			if(file_info->status_id != CONNECTED_STATUS){
				return 0;
			}
		}
		// printk(DEBUG_HEAD "now read_loc %d now wirte_loc %d",
		//        read_data->guest_read_loc, read_data->host_write_loc);

		now_data_len = GET_READ_DATA_LEN(read_data);

		can_copy_len = min(now_data_len, len);

		has_copy_len = min(can_copy_len, (read_data->data_size -
						  read_data->guest_read_loc));

		// printk(DEBUG_HEAD "now read_loc %d now wirte_loc %d has_copy_len %d can_copy_len %d",
		//        read_data->guest_read_loc, read_data->host_write_loc, (int)has_copy_len, (int)can_copy_len);

		now_copy_ret = copy_to_user(
			buf, read_data->data + read_data->guest_read_loc,
			has_copy_len);
		if (now_copy_ret != 0) {
			return -EFAULT;
		}

		if (has_copy_len != can_copy_len) {
			now_copy_ret =
				copy_to_user(buf + has_copy_len,
					     read_data->data,
					     can_copy_len - has_copy_len);
			if (now_copy_ret != 0) {
				return -EFAULT;
			}
		}

		read_data->guest_read_loc =
			(read_data->guest_read_loc + can_copy_len) %
			read_data->data_size;

		// printk(DEBUG_HEAD
		//        "read %llu, read loc %d write loc %d data_ptr %llx %llx",
		//        can_copy_len, read_data->guest_read_loc,
		//        read_data->host_write_loc,
		//        (unsigned long long)read_data->data,
		//        (unsigned long long)read_data);

		return can_copy_len;
	} else if (file_info->status_id == BIND_STATUS) {
		if (len < 4) {
			return -EIO;
		}

		t_buf[0] = DEVICE_FUN_ID(EXPRESS_BRIDGE_DEVICE_ID,
					 SYNC_FUN_ID(BRIDGE_FUN_ACCEPT));
		t_buf[1] = 1;
		t_buf[2] = 4;
		t_buf[3] = (u64)buf;

		err = exchange_with_serialize_data(
			(Express_Status_Info *)&file_info->status_info,
			(char *)t_buf, 4 * 8, VKERNEL_DATA_TYPE,
			USER_DATA_TYPE);
		if (err < 0) {
			printk("exchange_with_serialize_data return err %d",
			       err);
			return err;
		}

		return 4;
	} else if (file_info->status_id == CLOSED_STATUS) {
		// printk("bridge read get closed status");
		return -EPIPE;
	}

	return -EFAULT;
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
static ssize_t express_bridge_write(struct file *filp, const char __user *buf,
				    size_t len, loff_t *off)
{
	Dev_File_Info *file_info = (Dev_File_Info *)(filp->private_data);
	int err;
	u64 t_buf[4];

	// printk("write with status %d", file_info->status_id);

	if (file_info->status_id == CLOSED_STATUS) {
		return -EPIPE;
	}

	if (file_info->status_id != CONNECTED_STATUS) {
		// printk("express_bridge_write exit with -EPERM %d",file_info->status_id);
		return -EPERM;
	}

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_BRIDGE_DEVICE_ID, BRIDGE_FUN_OUTPUT);
	t_buf[1] = 1;
	t_buf[2] = len;
	t_buf[3] = (u64)buf;

	err = exchange_with_serialize_data(
		(Express_Status_Info *)&file_info->status_info, (char *)t_buf,
		4 * 8, VKERNEL_DATA_TYPE, USER_DATA_TYPE);
	if (err < 0) {
		return err;
	}

	return len;
}

static unsigned int express_bridge_poll(struct file *file, poll_table *wait)
{
	int mask = 0;
	Dev_File_Info *file_info = (Dev_File_Info *)(file->private_data);

	if (file_info->status_id == CONNECTED_STATUS) {
		poll_wait(file, &file_info->read_queue, wait);

		mask |= POLLOUT | POLLWRNORM;

		if (file_info->read_data != NULL &&
		    HAS_COMMING_DATA(file_info->read_data))
			mask |= POLLIN | POLLRDNORM;
	} else if (file_info->status_id == BIND_STATUS) {
		mask |= POLLIN | POLLRDNORM;
	} else {
		mask |= POLLERR;
	}

	return mask;
}

/**
 * @brief 
 * 
 * @param inode 
 * @param filp 
 * @return int 
 */
static int express_bridge_release(struct inode *inode, struct file *filp)
{
	Dev_File_Info *info = (Dev_File_Info *)filp->private_data;

	u64 t_buf[2];
	int err = 0;

	if (info == NULL) {
		return -EFAULT;
	}

	if(info->status_id == NONE_STATUS){
		atomic_sub(1, (atomic_t *)&now_opening_num);

		kfree(info);

		return 0;
	}

	// dump_stack();

	pr_debug(DEBUG_HEAD "file close by %d %d", current->pid, current->tgid);
	// printk(DEBUG_HEAD "file close by %d %d name %s", current->pid,
	//        current->tgid, info->status_info.dev->name);

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_BRIDGE_DEVICE_ID,
				 SYNC_FUN_ID(BRIDGE_FUN_END));
	t_buf[1] = 0;

	info->status_info.irq_enable = false;

	err = exchange_with_serialize_data(
		(Express_Status_Info *)&info->status_info, (char *)t_buf, 16,
		VKERNEL_DATA_TYPE, VKERNEL_DATA_TYPE);

	if (err < 0) {
		info->status_info.irq_enable = true;
		return err;
	}

	if (info->status_id == CONNECTED_STATUS) {
		// printk(DEBUG_HEAD "release DMA %llx",
		//        (unsigned long long)info->read_data);
		release_teleport_DMA_buffer((char *)info->read_data,
					    info->read_data->data_size +
						    sizeof(Bridge_Read_Data),
					    KERNEL_DATA_TYPE);
		// printk(DEBUG_HEAD "release DMA %llx ok",
		//        (unsigned long long)info->read_data);

		kfree(info->read_data);
	}

	atomic_sub(1, (atomic_t *)&now_opening_num);

	kfree(info);

	return 0;
}

/**
 * 需要新建的字符设备的一些系统调用函数，该设备应该不可以seek
 * 
 */
static struct file_operations fops = {
	.owner = THIS_MODULE,
	.open = express_bridge_open,
	.read = express_bridge_read,
	.write = express_bridge_write,
	.poll = express_bridge_poll,

	.unlocked_ioctl = express_bridge_ioctl,
	.compat_ioctl = express_bridge_compat_ioctl,

	.llseek = no_llseek,
	.release = express_bridge_release,
};

/**
 * @brief 初始化用于对外提供交互的字符设备
 * 
 */
static void express_bridge_init(struct device *parent)
{
	dev_t my_dev;
	int major;
	struct class *cls;

	//动态申请字符设备主设备号
	alloc_chrdev_region(&my_dev, 0, 1, "express_bridge");

	major = MAJOR(my_dev);
	express_device_major = major;

	//使用主设备号添加设备，只添加一个次设备
	cdev_init(&express_bridge_dev, &fops);
	cdev_add(&express_bridge_dev, MKDEV(major, 0), 1);

	//下面是替代mknod的操作，在/dev目录下添加一个my_gpu设备
	cls = class_create(THIS_MODULE, "express_bridge");
	// cls->dev_uevent=my_uevent;
	// cls->devnode=my_devnode;

	express_cls = cls;
	device_create(cls, 0, MKDEV(major, 0), 0, "express_bridge");
}

static void express_bridge_remove(void)
{
	//remove操作需要移除设备，释放设备号
	device_destroy(express_cls, MKDEV(express_device_major, 0));
	class_destroy(express_cls);
	cdev_del(&express_bridge_dev);
	unregister_chrdev_region(MKDEV(express_device_major, 0), 1);
	express_cls = NULL;
}

static void express_bridge_irq_handle(Express_Status_Info *info, int buf_index,
				      int buf_len, void *private_data)
{
	Dev_File_Info *file_info;

	if (info == NULL) {
		return;
	}

	file_info = container_of(info, Dev_File_Info, status_info);

	// printk(DEBUG_HEAD "info %llx file_info %llx",(unsigned long long)info, (unsigned long long)file_info);

	if (file_info->status_id == CONNECTED_STATUS) {
		if (buf_index == -1) {
			file_info->status_id = CLOSED_STATUS;
			// printk(DEBUG_HEAD "irq interrupt buf_index %d file_info %llx enter close with connect\n", buf_index, (unsigned long long)file_info);

		}
		// printk(DEBUG_HEAD "irq interrupt buf_index %d file_info %llx\n", buf_index, (unsigned long long)file_info);
		wake_up_interruptible(&file_info->read_queue);
	}

	if (buf_index == -1) {
		// printk(DEBUG_HEAD "irq interrupt buf_index %d file_info %llx enter close\n", buf_index, (unsigned long long)file_info);

		file_info->status_id = CLOSED_STATUS;
	}

	return;
}

static const struct Express_Dev express_bridge_driver = {
	.device_id = EXPRESS_BRIDGE_DEVICE_ID,
	.type = 1,
	.name = "express_bridge",
	.probe = express_bridge_init,
	.remove = express_bridge_remove,
	.irq_handle = express_bridge_irq_handle,

};

module_express_driver(express_bridge_driver);
MODULE_AUTHOR("gaodi<gaodi.sec@qq.com>");
MODULE_DESCRIPTION("express bridge chardev driver (for debug)");
MODULE_LICENSE("GPL");