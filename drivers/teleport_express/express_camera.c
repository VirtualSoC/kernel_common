#include <linux/version.h>
#include <linux/atomic.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/hashtable.h>

#include <media/videobuf2-dma-sg.h>
#include <media/media-device.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>

#define DEBUG_HEAD "express_camera "
// #define STD_DEBUG_LOG
#include <linux/printk.h>
#include <linux/teleport_express.h>

#define MAX_CAMERA_NUM 10

#define CAMERA_FUN_GET_CAMERA_COUNT 1
#define CAMERA_FUN_START_STREAM 2
#define CAMERA_FUN_STOP_STREAM 3
#define CAMERA_FUN_QUEUE_BUFFER 4
#define CAMERA_FUN_QUEUE_BUFFER_HW 5
#define CAMERA_FUN_GET_PROP 6
#define CAMERA_FUN_MAXID CAMERA_FUN_GET_PROP

// find the available cmd id from include/uapi/linux/videodev2.h
#define IOC_GET_CAMERA_ID _IOR('V', 105, int)
#define IOC_QUEUE_BUFFER _IOWR('V', 106, uint64_t)
#define IOC_DEQUEUE_BUFFER _IOW('V', 107, int)
#define IOC_REQUEST_BUFFER _IOR('V', 108, int)

#define CAMERA_OUTPUT_PIXEL_FORMAT_V4L2 V4L2_PIX_FMT_ABGR32

int stream_is_on = 0;

typedef struct CameraProp
{
	int camera_id;
    char name[64];

    union {
		int width;
		int min_width;
	};
	union {
		int height;
		int min_height;
	};
	int max_width;
	int max_height;
	int step_width;
	int step_height;
	int line_stride;
	int frame_interval_num;
	int frame_interval_den;
} __attribute__((packed, aligned(4))) CameraProp;

typedef struct {
	struct v4l2_device v4l2_dev;
	struct media_device mdev;
	struct video_device vdev;
	struct mutex v4l2_lock;
	struct vb2_queue vq;
	int camera_id;
	int pixel_format;
	int ready_buf_cnt;
	Express_Status_Info status_info;
	CameraProp prop;
} Express_Camera;

typedef struct {
	Express_Status_Info status_info;
	Express_Camera *vcam;
	Express_Camera *camera_list[MAX_CAMERA_NUM];
	int num_cameras;
} Dev_File_Info;

static long express_camera_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg);

static const struct v4l2_file_operations vcam_v4l2_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = express_camera_ioctl,
	.open = v4l2_fh_open,
	.release = vb2_fop_release,
	.poll = vb2_fop_poll,
	.mmap = vb2_fop_mmap,
	.read = vb2_fop_read,
};

static const struct Express_Dev express_camera_driver;
static Dev_File_Info static_dev_info;


static long express_camera_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);

	switch (cmd) {
		case IOC_GET_CAMERA_ID: {
			put_user(vcam->camera_id, (int __user *)arg);
			return 0;
		}

		case IOC_QUEUE_BUFFER: {
			u64 invoke_id = 0;
			u64 len = 0;

#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
			if (!access_ok(VERIFY_READ, (void __user *)arg, 16))
#else
			if (!access_ok((void __user *)arg, 16))
#endif
			{
				return -EINVAL;
			}

			__get_user(invoke_id, (u64 __user *)arg);
			__get_user(len, (u64 __user *)(arg + 8));
			// invoke_id用于传到host端并对应操作，总之就是传给host
			if (GET_DEVICE_ID(invoke_id) != EXPRESS_CAMERA_DEVICE_ID || GET_FUN_ID(invoke_id) > CAMERA_FUN_MAXID)
			{
				return -EINVAL;
			}

			express_printf(DEBUG_HEAD "IOC_QUEUE_BUFFER before write");

			int err =  exchange_with_serialize_data(
				(Express_Status_Info *)&vcam->status_info,
				(char *)arg, (len + 1) * 16, USER_DATA_TYPE, USER_DATA_TYPE);

			express_printf(DEBUG_HEAD "IOC_QUEUE_BUFFER after write");

			if (err < 0) {
				pr_err("exchange_with_serialize_data error:%d\n",err);
			}

			return 0;
		}

		case IOC_REQUEST_BUFFER: { //查询有几个buffer可以使用，将可用buffer置零并返回查询结果
			int err, cnt = (int)atomic_xchg((atomic_t *)&(vcam->ready_buf_cnt), 0);

			err = put_user(cnt,(int __user *)arg);
			if(err)
				return err;
			return 0;
		}

		case IOC_DEQUEUE_BUFFER: { //如果有可用的buffer，dequeue一个buffer然后返回0，否则返回-EAGAIN
			if (vcam->ready_buf_cnt > 0) {
				atomic_sub(1, (atomic_t *)&(vcam->ready_buf_cnt));
				return 0;
			}
			return -EAGAIN;
		}

		case VIDIOC_REQBUFS: 
		case VIDIOC_QBUF: 
		case VIDIOC_DQBUF: 
		{
			printk(DEBUG_HEAD
			       "hooked ioctl %d, ignoring.", cmd);
			return 0;
		}

		default: {
			return video_ioctl2(file, cmd, arg);
		}
	}
}

static int vcam_querycap(struct file *file, void *priv,
			 struct v4l2_capability *cap)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);

	strscpy(cap->bus_info, "platform:camera", sizeof(cap->bus_info));
	sprintf(cap->driver, "express-camera%d", vcam->camera_id);
	strscpy(cap->card, "express-config", sizeof(cap->card));

	return 0;
}

static int vcam_enum_fmt(struct file *file, void *fh, struct v4l2_fmtdesc *f)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;

	// TODO : add more format
	// should be an array of supported formats
	// But we only support RGB888 now
	if(f->index != 0)
	{
		return -EINVAL;
	}

	f->pixelformat = CAMERA_OUTPUT_PIXEL_FORMAT_V4L2;

	return 0;
}

static int vcam_enum_framesizes(struct file *file, void *fh,
				struct v4l2_frmsizeenum *fsize)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;

	// TODO add support for multiple available frame sizes
	// should set up an array of frame sizes and return the correct one
	// But for now, just return the one frame size we support
	if(fsize->index != 0)
	{
		return -EINVAL;
	}

	// TODO add multiple framesize support
	if (prop->min_width == prop->max_width && prop->min_height == prop->max_height) {
		fsize->discrete.width = prop->width;
		fsize->discrete.height = prop->height;
		fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
	} else {
		fsize->stepwise.min_width = prop->min_width;
		fsize->stepwise.max_width = prop->max_width;
		fsize->stepwise.min_height = prop->min_height;
		fsize->stepwise.max_height = prop->max_height;
		fsize->stepwise.step_width = prop->step_width;
		fsize->stepwise.step_height = prop->step_height;

		if (prop->step_width == 1 && prop->step_height == 1)
			fsize->type = V4L2_FRMSIZE_TYPE_CONTINUOUS;
		else
			fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	}

	return 0;
}

static int vcam_enum_frameintervals(struct file *file, void *fh, struct v4l2_frmivalenum *fival)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;
	if(fival->index != 0)
	{
		return -EINVAL;
	}

	fival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	fival->discrete.numerator = prop->frame_interval_num;
	fival->discrete.denominator = prop->frame_interval_den;
	return 0;
}

static int vcam_g_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;

	f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

	f->fmt.pix.flags = 0;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.width = prop->width;
	f->fmt.pix.height = prop->height;
	f->fmt.pix.pixelformat = CAMERA_OUTPUT_PIXEL_FORMAT_V4L2;
	f->fmt.pix.bytesperline = prop->line_stride;
	f->fmt.pix.sizeimage = prop->line_stride * prop->height;

	/* TODO */
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;

	return 0;
}

static int vcam_s_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;

	// the error check must be same as vcam_try_fmt
	if(CAMERA_OUTPUT_PIXEL_FORMAT_V4L2 != f->fmt.pix.pixelformat ||
		prop->width != f->fmt.pix.width ||
		prop->height != f->fmt.pix.height )
	{
		return -EINVAL;
	}

	f->fmt.pix.flags = 0;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.width = prop->width;
	f->fmt.pix.height = prop->height;
	f->fmt.pix.pixelformat = CAMERA_OUTPUT_PIXEL_FORMAT_V4L2;
	f->fmt.pix.bytesperline = prop->line_stride;
	f->fmt.pix.sizeimage = prop->line_stride * prop->height;

	/* TODO */
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;

	return 0;
}

static int vcam_try_fmt(struct file *file, void *fh, struct v4l2_format *f)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;

	if(CAMERA_OUTPUT_PIXEL_FORMAT_V4L2 != f->fmt.pix.pixelformat ||
		prop->width != f->fmt.pix.width ||
		prop->height != f->fmt.pix.height )
	{
		return -EINVAL;
	}
	f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;

	f->fmt.pix.flags = 0;
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.width = prop->width;
	f->fmt.pix.height = prop->height;
	f->fmt.pix.pixelformat = CAMERA_OUTPUT_PIXEL_FORMAT_V4L2;
	f->fmt.pix.bytesperline = prop->line_stride;
	f->fmt.pix.sizeimage = prop->line_stride * prop->height;

	/* TODO */
	f->fmt.pix.field = V4L2_FIELD_NONE;
	f->fmt.pix.colorspace = V4L2_COLORSPACE_SRGB;

	return 0;
}

static int vcam_enum_input(struct file *file, void *p,
			   struct v4l2_input *input)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	if (input->index > 0)
		return -EINVAL;
	sprintf(input->name, "express-camera%d",vcam->camera_id);

	input->type = V4L2_INPUT_TYPE_CAMERA;
	input->std = V4L2_STD_UNKNOWN;
	input->status = 0;

	return 0;
}

static int vcam_g_input(struct file *file, void *p, unsigned int *i)
{
	*i = 0;

	return 0;
}

static int vcam_s_input(struct file *file, void *p, unsigned int i)
{
	if (i)
		return -EINVAL;

	return 0;
}

static int vcam_s_parm(struct file *file, void *fh, struct v4l2_streamparm *parm)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;
	if(parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	// TODO while supporting multiple frame rates, this should be changed
	if(parm->parm.capture.timeperframe.numerator != prop->frame_interval_num ||
		parm->parm.capture.timeperframe.denominator != prop->frame_interval_den)
		return -EINVAL;
	return 0;
}

static int vcam_g_parm(struct file *file, void *fh, struct v4l2_streamparm *parm)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;
	if(parm->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	parm->parm.capture.timeperframe.numerator = prop->frame_interval_num;
	parm->parm.capture.timeperframe.denominator = prop->frame_interval_den;
	return 0;
}

static int vcam_streamon(struct file *file, void *fh, enum v4l2_buf_type type)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;
	if(stream_is_on == 0){
		stream_is_on = 1;
	}else{
		return 0;
	}
	int err;
	u64 t_buf[6];
	if(type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CAMERA_DEVICE_ID,
				 SYNC_FUN_ID(CAMERA_FUN_START_STREAM));
	t_buf[1] = 2;
	t_buf[2] = 4;
	t_buf[3] = (u64) &vcam->camera_id;
	t_buf[4] = 4;
	t_buf[5] = (u64) &vcam->pixel_format;

	printk(DEBUG_HEAD "camera %d start stream", vcam->camera_id);

	err = exchange_with_serialize_data(
		(Express_Status_Info *)&vcam->status_info,
		(char *)t_buf, 4 * 8, VKERNEL_DATA_TYPE, KERNEL_DATA_TYPE);
	if (err < 0) {
		return err;
	}
	return 0;
}

static int vcam_streamoff(struct file *file, void *fh, enum v4l2_buf_type type)
{
	Express_Camera *vcam = (Express_Camera *)video_drvdata(file);
	CameraProp *prop = &vcam->prop;
	stream_is_on = 0;
	int err;
	u64 t_buf[4];
	if(type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CAMERA_DEVICE_ID,
				 SYNC_FUN_ID(CAMERA_FUN_STOP_STREAM));
	t_buf[1] = 1;
	t_buf[2] = sizeof(CameraProp);
	t_buf[3] = (u64)prop;
	
	printk(DEBUG_HEAD "camera %d stop stream", vcam->camera_id);

	err = exchange_with_serialize_data(
		(Express_Status_Info *)&vcam->status_info,
		(char *)t_buf, 4 * 8, VKERNEL_DATA_TYPE, KERNEL_DATA_TYPE);
	
	atomic_set((atomic_t *)&vcam->ready_buf_cnt, 0);
	if (err < 0) {
		return err;
	}
	return 0;
}

static const struct v4l2_ioctl_ops vcam_ioctl_ops = {
	.vidioc_querycap = vcam_querycap,
	.vidioc_enum_fmt_vid_cap = vcam_enum_fmt,
	.vidioc_enum_framesizes = vcam_enum_framesizes,
	.vidioc_enum_frameintervals = vcam_enum_frameintervals,
	.vidioc_g_fmt_vid_cap = vcam_g_fmt,
	.vidioc_s_fmt_vid_cap = vcam_s_fmt,
	.vidioc_try_fmt_vid_cap = vcam_try_fmt,
	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_streamon = vcam_streamon,
	.vidioc_streamoff = vcam_streamoff,
	.vidioc_enum_input = vcam_enum_input,
	.vidioc_g_input = vcam_g_input,
	.vidioc_s_input = vcam_s_input,
	.vidioc_s_parm = vcam_s_parm,
	.vidioc_g_parm = vcam_g_parm,
};

static int
vcam_queue_setup(struct vb2_queue *vq,
		 unsigned int *nbuffers, unsigned int *num_planes,
		 unsigned int sizes[], struct device *alloc_devs[])

{
	Express_Camera *vcam = (Express_Camera *)vb2_get_drv_priv(vq);
	unsigned int size = vcam->prop.line_stride * vcam->prop.height;
	int ret;

	if (vq->num_buffers + *nbuffers < 2)
		*nbuffers = 2 - vq->num_buffers;

	if (*num_planes) {
		ret = sizes[0] < size ? -EINVAL : 0;
		return ret;
	}

	*num_planes = 1;
	sizes[0] = size;

	return 0;
}

static int vcam_buf_init(struct vb2_buffer *vb)
{
	return 0;
}

static void vcam_buf_cleanup(struct vb2_buffer *vb)
{

}

static int vcam_buf_prepare(struct vb2_buffer *vb)
{
	Express_Camera *vcam = (Express_Camera *)vb2_get_drv_priv(vb->vb2_queue);

	vb2_set_plane_payload(vb, 0, vcam->prop.line_stride * vcam->prop.height);

	return 0;
}

static void vcam_buf_queue(struct vb2_buffer *vb)
{

}

static int vcam_start_streaming(struct vb2_queue *q, unsigned int count)
{
	return 0;
}

static void vcam_stop_streaming(struct vb2_queue *q)
{
	return ;
}

/* 
* All buffer related operations are directly write into HAL layer 
* through a customize ioctl cmd BUFFER_AVALIBLE_IOCTL.
* The following buffer operations are just keep vb2 framework work.
*/
static const struct vb2_ops vcam_vb2_ops = {
	.queue_setup = vcam_queue_setup,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
	.buf_init = vcam_buf_init,
	.buf_queue = vcam_buf_queue,
	.buf_cleanup = vcam_buf_cleanup,
	.buf_prepare = vcam_buf_prepare,
	.start_streaming = vcam_start_streaming,
	.stop_streaming = vcam_stop_streaming,
};

static int unregister_express_camera(int camera_id)
{
	Express_Camera *vcam = NULL;
	vcam = static_dev_info.camera_list[camera_id];
	if (!vcam)
	{
		printk(DEBUG_HEAD "failed to find express camera\n");
		return -1;
	}
	media_device_unregister(&vcam->mdev);
	v4l2_device_unregister(&vcam->v4l2_dev);
	video_unregister_device(&vcam->vdev);
	video_device_release(&vcam->vdev);
	kfree(vcam);
	static_dev_info.camera_list[camera_id] = NULL;
	return 0;
}

static int register_express_camera(struct device *parent, int camera_id) {
	Express_Camera *vcam = NULL;
	int err;
	vcam = kzalloc(sizeof(Express_Camera), GFP_KERNEL);
	if (!vcam)
	{
		printk(DEBUG_HEAD "failed to allocate memory for express camera\n");
		return -1;
	}

	mutex_init(&vcam->v4l2_lock);
	media_device_init(&vcam->mdev);

	video_set_drvdata(&vcam->vdev, vcam);

	err = v4l2_device_register(parent, &vcam->v4l2_dev);
	if (err)
	{
		printk(DEBUG_HEAD "failed to register v4l2 device\n");
		return -1;
	}

	vcam->vdev.queue = &vcam->vq;
	vcam->vdev.lock = &vcam->v4l2_lock;
	vcam->vdev.fops = &vcam_v4l2_fops;
	vcam->vdev.vfl_dir = VFL_DIR_RX;
	vcam->vdev.release = video_device_release_empty;
	vcam->vdev.v4l2_dev = &vcam->v4l2_dev;
	vcam->vdev.ioctl_ops = &vcam_ioctl_ops;
	vcam->vdev.device_caps = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;

	vcam->vq.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	vcam->vq.buf_struct_size = 4;
	vcam->vq.timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	vcam->vq.io_modes = VB2_MMAP | VB2_DMABUF;
	vcam->vq.mem_ops = &vb2_dma_sg_memops;
	vcam->vq.lock = &vcam->v4l2_lock;
	vcam->vq.min_buffers_needed = 0;
	vcam->vq.gfp_flags = GFP_DMA32;
	vcam->vq.ops = &vcam_vb2_ops;
	vcam->vq.dev = parent;
	vcam->vq.drv_priv = vcam;

	err = vb2_queue_init(&vcam->vq);
	if (err)
	{
		printk(DEBUG_HEAD "failed to initialize vb2 queue\n");
		return -1;
	}
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 0, 0)
	err = video_register_device(&vcam->vdev, VFL_TYPE_GRABBER, -1);
#else
	err = video_register_device(&vcam->vdev, VFL_TYPE_VIDEO, -1);
#endif
	if (err) {
		v4l2_device_unregister(&vcam->v4l2_dev);
		printk(DEBUG_HEAD "failed to register video device\n");
		return -1;
	}
	
	express_status_info_init(&(vcam->status_info),
				 &express_camera_driver);
	vcam->status_info.unique_id = (u64)camera_id;
	vcam->camera_id = camera_id;
	vcam->pixel_format = CAMERA_OUTPUT_PIXEL_FORMAT_V4L2;

	u64 t_buf[6];

	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CAMERA_DEVICE_ID,
				SYNC_FUN_ID(CAMERA_FUN_GET_PROP));
	t_buf[1] = 2;
	t_buf[2] = 4;
	t_buf[3] = (u64)&vcam->camera_id;
	t_buf[4] = sizeof(CameraProp);
	t_buf[5] = (u64)&vcam->prop;

	printk(DEBUG_HEAD "camera %d get prop", camera_id);

	err = exchange_with_serialize_data(
		(Express_Status_Info *)&vcam->status_info,
		(char *)t_buf, 8 * 6, VKERNEL_DATA_TYPE, KERNEL_DATA_TYPE);

	if (err < 0) {
		return err;
	}

	if (vcam->prop.camera_id != camera_id) {
		pr_err(DEBUG_HEAD "oops! host and guest have different concepts about camera_id!");
		return -EFAULT;
	}

	static_dev_info.camera_list[camera_id] = vcam;
	atomic_set((atomic_t *)&vcam->ready_buf_cnt, 0);
	
	vcam->status_info.irq_enable = true;
	register_teleport_irq(&(vcam->status_info), NULL);
	return 0;
}

static void express_camera_probe(struct device *parent)
{
	int err, num_cameras, i;
	
	express_status_info_init(&(static_dev_info.status_info),
				 &express_camera_driver);

	// the unique id of the static device is MAX_CAMERA_NUM
	// only used to get the number of cameras in probe before any camera is registered
	static_dev_info.status_info.unique_id = (u64)MAX_CAMERA_NUM;

	u64 t_buf[4];
	
	t_buf[0] = DEVICE_FUN_ID(EXPRESS_CAMERA_DEVICE_ID,
				 SYNC_FUN_ID(CAMERA_FUN_GET_CAMERA_COUNT));
	t_buf[1] = 1;
	t_buf[2] = 4;
	t_buf[3] = (u64)&num_cameras;

	err = exchange_with_serialize_data(
		(Express_Status_Info *)&static_dev_info.status_info,
		(char *)t_buf, 4 * 8, VKERNEL_DATA_TYPE, VKERNEL_DATA_TYPE);

	if (err < 0) {
		return ;
	}
	printk(DEBUG_HEAD "%d cameras found!",num_cameras);

	static_dev_info.num_cameras = num_cameras;

	// register device for every camera in host
	for(i = 0; i < num_cameras; ++i) {
		err = register_express_camera(parent, i);
		if(err < 0) {
			printk(DEBUG_HEAD "failed to register express camera%d\n",i);
		}
	}

	return;
}

static void express_camera_remove(void)
{
	int i;
	for (i = 0; i < static_dev_info.num_cameras; ++i) {
		unregister_express_camera(i);
	}
}

static void express_camera_irq_handle(Express_Status_Info *info, int buf_index,
				       int buf_len, void *private_data)
{
	Express_Camera *vcam = container_of(info, Express_Camera, status_info);
	if(!vcam->status_info.irq_enable) {
		printk("camera id %d: irq disabled\n",vcam->camera_id);
		return;
	}
	atomic_add(buf_index, (atomic_t *)&(vcam->ready_buf_cnt));
	// express_printf("Ready buffer count: %d",atomic_read((atomic_t *)&vcam->ready_buf_cnt));
	return;
}

static const struct Express_Dev express_camera_driver = {
	.device_id = EXPRESS_CAMERA_DEVICE_ID,
	.type = 1,
	.name = "express_camera",
	.probe = express_camera_probe,
	.remove = express_camera_remove,
	.irq_handle = express_camera_irq_handle,
};

module_express_driver(express_camera_driver);

MODULE_AUTHOR("Cheng en Huang <diandian86@gmail.com>");
MODULE_DESCRIPTION("express Camera driver");
MODULE_LICENSE("GPL");
