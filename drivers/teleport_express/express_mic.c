#include <linux/init.h>
#include <linux/slab.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/device.h>
#include <linux/spinlock.h>

#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/control.h>
#include <sound/initval.h>

#define DEBUG_HEAD "express_mic "
#include <linux/teleport_express.h>

static const struct Express_Dev express_mic_driver;

typedef struct Express_Mic_Data {
    char buf[32768];
    int size;
}__attribute__((packed, aligned(4))) Express_Mic_Data;

typedef struct Express_Mic_Dev_Info {
	Express_Status_Info status_info;

	struct snd_pcm *sp;
	struct snd_card *sc;
    struct snd_pcm_substream *substream;
    struct mutex lock;
	/* temporary data for buffer fill processing */
    atomic_t stream_started; 
	unsigned buf_pos;
	unsigned period_pos;

	Express_Mic_Data *dma_data;

} Express_Mic_Dev_Info;

static Express_Mic_Dev_Info static_dev_info;

static const struct snd_pcm_hardware snd_express_hdmi_capture = {
	.info = (SNDRV_PCM_INFO_MMAP |
				SNDRV_PCM_INFO_INTERLEAVED |
				SNDRV_PCM_INFO_BLOCK_TRANSFER |
				SNDRV_PCM_INFO_MMAP_VALID),
	.formats =          SNDRV_PCM_FMTBIT_S16_LE,
	.rates =            SNDRV_PCM_RATE_8000_48000,
	.rate_min =         8000,
	.rate_max =         48000,
	.channels_min =     2,
	.channels_max =     2,
	.buffer_bytes_max = 32768,
	.period_bytes_min = 4096,
	.period_bytes_max = 32768,
	.periods_min =      1,
	.periods_max =      1024,
};

static int express_fillbuf(char *buf, int size);
static void express_mic_read_worker(struct work_struct *private);

static DECLARE_WORK(express_mic_wq, express_mic_read_worker);

static void express_mic_read_worker(struct work_struct *private)
{
	mutex_lock(&(static_dev_info.lock));
    express_fillbuf(static_dev_info.dma_data->buf, static_dev_info.dma_data->size);
	mutex_unlock(&(static_dev_info.lock));
}
static void dsp_buffer_free(struct snd_pcm_substream *substream)
{
	vfree(substream->runtime->dma_area);
	substream->runtime->dma_area = NULL;
	substream->runtime->dma_bytes = 0;
}

static int dsp_buffer_alloc(struct snd_pcm_substream *substream, int size)
{
	if (substream->runtime->dma_area) {
		if (substream->runtime->dma_bytes > size)
			return 0;

		dsp_buffer_free(substream);
	}

	substream->runtime->dma_area = vmalloc(size);
	if (!substream->runtime->dma_area)
		return -ENOMEM;

	substream->runtime->dma_bytes = size;

	return 0;
}

static int express_fillbuf(char *buf, int size)
{
	struct snd_pcm_substream *substream = static_dev_info.substream;
	struct snd_pcm_runtime *runtime;
	int period_elapsed = 0;
	unsigned int stride, buf_pos;
	int length;

	if (atomic_read(&static_dev_info.stream_started) == 0)
		return 0;

	if (size==0 || !substream) {
		printk("substream was NULL\n");
		return -EINVAL;
	}

	runtime = substream->runtime;
	if (!runtime || !runtime->dma_area) {
		printk("runtime was NULL\n");
		return -EINVAL;
	}

	buf_pos = static_dev_info.buf_pos;
	stride = runtime->frame_bits >> 3;

	if (stride == 0) {
		printk("stride is zero\n");
		return -EINVAL;
	}

	length = size / stride;
	if (length == 0) {
		printk("%s: length was zero\n", __func__);
		return -EINVAL;
	}

	printk( "Copying %d bytes at %p[%d] - buf size=%d x %d\n", size,
		runtime->dma_area, buf_pos,
		(unsigned int)runtime->buffer_size, stride);

	if (buf_pos + length >= runtime->buffer_size) {
		unsigned int cnt = runtime->buffer_size - buf_pos;
		memcpy(runtime->dma_area + buf_pos * stride, buf, cnt * stride);
		memcpy(runtime->dma_area, buf + cnt * stride,
			length * stride - cnt * stride);
	} else
		memcpy(runtime->dma_area + buf_pos * stride, buf,
			length * stride);

	snd_pcm_stream_lock(substream);

	static_dev_info.buf_pos += length;
	if (static_dev_info.buf_pos >= runtime->buffer_size)
		static_dev_info.buf_pos -= runtime->buffer_size;

	static_dev_info.period_pos += length;
	if (static_dev_info.period_pos >= runtime->period_size) {
		static_dev_info.period_pos -= runtime->period_size;
		period_elapsed = 1;
	}

	snd_pcm_stream_unlock(substream);

	if (period_elapsed)
		snd_pcm_period_elapsed(substream);

	return 0;
}

static int snd_express_pcm_capture_open(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;

	runtime->hw = snd_express_hdmi_capture;
	//snd_pcm_hw_constraint_integer(runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	static_dev_info.substream = substream;
	if(!substream) printk("open substream NULL");
	return 0;
}

static int snd_express_pcm_capture_close(struct snd_pcm_substream *substream)
{
	if (atomic_read(&static_dev_info.stream_started) > 0) {
		atomic_set(&static_dev_info.stream_started, 0);
		// schedule_work(&core->wq_trigger);
	}

	dsp_buffer_free(substream);
	return 0;
}

static int snd_express_pcm_ioctl(struct snd_pcm_substream *substream,
		     unsigned int cmd, void *arg)
{
	return snd_pcm_lib_ioctl(substream, cmd, arg);
}

static int snd_express_pcm_hw_params(struct snd_pcm_substream *substream,
			 struct snd_pcm_hw_params *params)
{
	int size, rc;

	size = params_period_bytes(params) * params_periods(params);

	rc = dsp_buffer_alloc(substream, size);
	if (rc < 0)
		return rc;

	return 0;
}

static int snd_express_pcm_hw_free(struct snd_pcm_substream *substream)
{
	if (atomic_read(&static_dev_info.stream_started) > 0) {
		atomic_set(&static_dev_info.stream_started, 0);
		// schedule_work(&core->wq_trigger);
	}
    dsp_buffer_free(substream);

	return 0;
}

static int snd_express_pcm_prepare(struct snd_pcm_substream *substream)
{

	static_dev_info.buf_pos = 0;
	static_dev_info.period_pos = 0;

	return 0;
}

static int snd_express_pcm_trigger(struct snd_pcm_substream *substream, int cmd)
{
	int err = 0;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE: /* fall through */
	case SNDRV_PCM_TRIGGER_RESUME: /* fall through */
	case SNDRV_PCM_TRIGGER_START:
		atomic_set(&static_dev_info.stream_started, 1);
		break;
	case SNDRV_PCM_TRIGGER_PAUSE_PUSH: /* fall through */
	case SNDRV_PCM_TRIGGER_SUSPEND: /* fall through */
	case SNDRV_PCM_TRIGGER_STOP:
		atomic_set(&static_dev_info.stream_started, 0);
		break;
	default:
		err = -EINVAL;
		break;
	}
    return err;
}

static
snd_pcm_uframes_t snd_express_pcm_pointer(struct snd_pcm_substream *substream)
{
	return static_dev_info.buf_pos;
}

static struct page *snd_pcm_get_vmalloc_page(struct snd_pcm_substream *subs,
					     unsigned long offset)
{
	void *pageptr = subs->runtime->dma_area + offset;

	return vmalloc_to_page(pageptr);
}

static const struct snd_pcm_ops snd_express_pcm_capture_ops = {
	.open		= snd_express_pcm_capture_open,
	.close		= snd_express_pcm_capture_close,
	.ioctl		= snd_express_pcm_ioctl,
	.hw_params	= snd_express_pcm_hw_params,
	.hw_free	= snd_express_pcm_hw_free,
	.prepare	= snd_express_pcm_prepare,
	.trigger	= snd_express_pcm_trigger,
	.pointer	= snd_express_pcm_pointer,
	.page		= snd_pcm_get_vmalloc_page,
};

static void express_mic_probe(struct device *parent)
{
	int ret;

	express_status_info_init(&(static_dev_info.status_info),
				 &express_mic_driver);

	static_dev_info.dma_data =
		kzalloc(sizeof(Express_Mic_Data), GFP_KERNEL);
		
	if (!static_dev_info.dma_data)
	{
		printk("express mic dma_data alloc failed!");
		return;
	}
    mutex_init(&(static_dev_info.lock));
	/* Numbrs steps from "Writing an ALSA Driver" by Takashi Iwai */

	/* (1) Check and increment the device index */
	/* This is a no-op for us.  We'll use the cobalt->instance */

	/* (2) Create a card instance */
	ret = snd_card_new(parent, SNDRV_DEFAULT_IDX1,
			   SNDRV_DEFAULT_STR1, THIS_MODULE, 0, &static_dev_info.sc);
	if (ret) {
		printk("snd_card_new() failed with err %d\n", ret);
		return;
	}
	/* (3) Create a main component */
    ret = snd_pcm_new(static_dev_info.sc, "Express PCM-In HDMI",
        0, /* PCM device 0, the only one for this card */
        0, /* 0 playback substreams */
        1, /* 1 capture substream */
        &static_dev_info.sp);
    if (ret) {
        printk("snd_pcm_new() failed for input with err %d\n",
                ret);
        return;
    }

    snd_pcm_set_ops(static_dev_info.sp, SNDRV_PCM_STREAM_CAPTURE,
            &snd_express_pcm_capture_ops);
    static_dev_info.sp->info_flags = 0;
    //sp->private_data = cobsc;
    /* (4) Set the driver ID and name strings */
    strlcpy(static_dev_info.sp->name, "express_mic", sizeof(static_dev_info.sp->name));

	/* sc->driver is used by alsa-lib's configurator: simple, unique */
	strlcpy(static_dev_info.sc->driver, "express_mic", sizeof(static_dev_info.sc->driver));

	/* sc->shortname is a symlink in /proc/asound: COBALT-M -> cardN */
	snprintf(static_dev_info.sc->shortname,  sizeof(static_dev_info.sc->shortname), "express_mic-%d",0);

	/* sc->longname is read from /proc/asound/cards */
	snprintf(static_dev_info.sc->longname, sizeof(static_dev_info.sc->longname),
		 "express_mic %d",0);

	/* (6) Register the card instance */
	ret = snd_card_register(static_dev_info.sc);
	if (ret) {
		printk("snd_card_register() failed with err %d\n", ret);
        return;
	}

	register_teleport_DMA_buffer(&(static_dev_info.status_info),
				     (char *)static_dev_info.dma_data,
				     sizeof(Express_Mic_Data),
				     KERNEL_DATA_TYPE);

	static_dev_info.status_info.irq_enable = true;
	register_teleport_irq(&(static_dev_info.status_info), NULL);

	printk("express mic install ok");
	return;
}

static void express_mic_irq_handle(Express_Status_Info *info, int buf_index,
				       int buf_len, void *private_data)
{

    if (!static_dev_info.status_info.irq_enable) {
		return;
	}
	schedule_work(&express_mic_wq);
	return;
}

static void express_mic_remove(void)
{
	printk("express_mic_remove");
	static_dev_info.status_info.irq_enable = false;
	release_all_teleport_irq(&(static_dev_info.status_info), NULL);

	kfree(static_dev_info.dma_data);
    return;
}

static const struct Express_Dev express_mic_driver = {
	.device_id = EXPRESS_MICROPHONE_DEVICE_ID,
	.type = 1,
	.name = "express_mic",
	.probe = express_mic_probe,
	.remove = express_mic_remove,
	.irq_handle = express_mic_irq_handle,

};

module_express_driver(express_mic_driver);

MODULE_AUTHOR("Cheng en Huang <diandian86@gmail.com>");
MODULE_DESCRIPTION("express microphone driver");
MODULE_LICENSE("GPL");