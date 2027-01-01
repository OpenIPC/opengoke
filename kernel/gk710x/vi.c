// SPDX-License-Identifier: GPL-2.0-only
/*
 * Video input: the sensors, which sensor.ko registers here, and the SoC's side
 * of them. What a sensor wants of the input ends up in the capabilities the
 * DSP is set up from.
 */
#include <linux/idr.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/proc_fs.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <mach/hardware.h>
#include <mach/io.h>
#include <plat/syncproc.h>
#include <mach/event.h>

#include "hal.h"
#include "media.h"

/* clocks, from the APB base */
#define APB_RCT			0x170000
#define  SENSOR_PLL_FRACTION	0x004c
#define  SENSOR_PLL		0x0054
#define   SENSOR_PLL_ON		0x124000	/* and the multiplier of 3 MHz */
#define  SENSOR_PLL_LOAD	0x002c
#define  SENSOR_DIVIDER		0x0038
#define  SENSOR_CLOCK_SOURCE	0x00bc
#define  SENSOR_CLOCK_OUT	0x0124
#define   SENSOR_CLOCK_DRIVE	(1 << 20)	/* use unknown */
#define SENSOR_PLL_MAX		300000000
#define SENSOR_PLL_STEP		3000000

/* struct vi_capability.input: registers of the input, as the DSP gets them */
enum vi_reg {
	VI_CONTROL		= 0,
	VI_INPUT_CONFIG		= 1,
	VI_MIN_V		= 9,
	VI_MIN_H		= 10,
	VI_VOUT_START0		= 15,
	VI_VOUT_START1		= 16,
	VI_START_V		= 17,
	VI_START_H		= 18,
	VI_END_V		= 19,
	VI_END_H		= 20,
	VI_TIMEOUT_V		= 22,	/* 32 bits */
	VI_TIMEOUT_H		= 24,	/* 32 bits */
	VI_MIPI_CONFIG1		= 26,
	VI_MIPI_CONFIG2		= 27,
	VI_MIPI_BYTES		= 28,
	VI_MIPI_BYTES2		= 29,
	VI_REGS			= 42,
};
#define VI_CONTROL_ENABLE	6

/* what sensor.ko keeps at struct vi_source.priv, and we report */
#define SENSOR_U32(src, at)	(*(u32 *)((src)->priv + (at)))
#define SENSOR_U8(src, at)	(*(u8 *)((src)->priv + (at)))
#define SENSOR_MODE		448
#define SENSOR_MIRROR_BAYER	469
#define SENSOR_MIRROR		470
#define SENSOR_FPS		472
#define SENSOR_SHUTTER		496
#define SENSOR_AGC		500
#define SENSOR_ANTIFLICKER	518
#define SENSOR_SIZE		532

struct vi_format {
	u8 reset;
	u8 emb_sync_mode;
	u8 emb_sync;
	u8 emb_sync_loc;
	u8 vsync_polarity;
	u8 hsync_polarity;
	u8 field0_polarity;
	u8 sync_mode;
	u8 data_edge;
	u8 src_data_width;
	u8 input_mode_high;
	u8 input_mode_width;
	u16 input_mode;
	u8 mipi_lanes;
	u8 mipi_enable;
	u8 serial_enable;
	u8 serial_mode;
	u16 timeout_v;
	u16 timeout_h;
	u8 mipi_virtual;
	u8 mipi_virtual_mask;
	u8 mipi_ecc;
	u8 mipi_data_type_mask;
	u8 mipi_decompress;
	u8 mipi_decompress_mode;
	u8 mipi_pixel_size;
	u8 mipi_pixel_size2;
	u8 mipi_data_type;
	u8 mipi_split;
	u8 mipi_split_on;
	u8 mipi_split_mode;
	u8 mipi_bytes;
	u8 mipi_bytes2;
};

static struct {
	struct mutex lock;
	bool up;
	int sources;
	int source;			/* the one that is used */
	u16 input[VI_REGS];
	u32 frames;
	u32 syncs;
	struct gk_sync_proc_hinfo sync;	/* /proc/goke/video_sync */
} vi = {
	.lock = __MUTEX_INITIALIZER(vi.lock),
};

static DEFINE_MUTEX(sources_lock);
static LIST_HEAD(sources);
static DEFINE_IDR(source_ids);

/* ---- interrupts ------------------------------------------------------------ */

/* Each frame the sensor has an exposure and a gain waiting; now is the time. */
static void vi_latch(unsigned long data)
{
	struct vi_source *src;

	/*
	 * A tasklet cannot wait for the locks. If somebody holds them the sensor is
	 * being set up, and the next frame will do.
	 */
	if (mutex_is_locked(&sources_lock))
		return;
	src = idr_find(&source_ids, vi.source);
	if (src && !mutex_is_locked(&src->lock) && src->latch)
		src->latch(src);
}
static DECLARE_TASKLET(vi_latch_tasklet, vi_latch, 0);

/*
 * libimage's exposure and white balance run once for each read of
 * /proc/goke/video_sync. Both interrupts of a frame let a reader go on.
 */
static irqreturn_t vi_sync_irq(int irq, void *data)
{
	vi.syncs++;
	atomic_set(&vi.sync.sync_proc_flag, ~0);
	wake_up_all(&vi.sync.sync_proc_head);
	return IRQ_HANDLED;
}

static int vi_sync_read(char *page, void *data)
{
	return sprintf(page, "%08x", vi.syncs);
}

static const struct file_operations vi_sync_fops = {
	.owner		= THIS_MODULE,
	.open		= gk_sync_proc_open,
	.read		= gk_sync_proc_read,
	.release	= gk_sync_proc_release,
	.write		= gk_sync_proc_write,
};

static irqreturn_t vi_vsync_irq(int irq, void *data)
{
	vi.frames++;
	vi_sync_irq(irq, data);
	return IRQ_HANDLED;
}

static irqreturn_t vi_last_pixel_irq(int irq, void *data)
{
	tasklet_schedule(&vi_latch_tasklet);
	return IRQ_HANDLED;
}

static const struct {
	unsigned int irq;
	irq_handler_t handler;
	const char *name;
} vi_irqs[] = {
	{ DSP_VI_IRQ,			vi_sync_irq,	   "sensor sync" },
	{ ICORE_LAST_PIXEL_IRQ,		vi_last_pixel_irq, "sensor last pixel" },
	{ ICORE_SENSOR_VSYNC_IRQ,	vi_vsync_irq,	   "sensor vsync" },
};

void VI_IRQ_Get_IRQ_Counter(u32 *count)
{
	if (vi.up)
		*count = vi.frames;
}

/* ---- the SoC's side ---------------------------------------------------------- */

static void vi_set_format(const struct vi_format *f)
{
	u16 *r = vi.input;

	r[VI_CONTROL] = f->reset << 15 |
			(f->emb_sync_mode & 1) << 14 |
			(f->emb_sync & 1) << 13 |
			(f->emb_sync_loc & 1) << 12 |
			(f->hsync_polarity & 1) << 11 |
			(f->vsync_polarity & 1) << 10 |
			(f->field0_polarity & 3) << 8 |
			(f->sync_mode & 1) << 7 |
			(f->data_edge & 1) << 6 |
			(f->src_data_width & 3) << 4 |
			(f->input_mode_high & 1) << 3;
	r[VI_INPUT_CONFIG] = (f->input_mode & 0x19f) |
			(f->input_mode_width & 3) << 5 |
			(f->mipi_lanes & 3) << 9 |
			(f->mipi_enable & 1) << 11 |
			(f->serial_enable & 1) << 12 |
			(f->serial_mode & 1) << 13;
	r[VI_TIMEOUT_V] = f->timeout_v;
	r[VI_TIMEOUT_V + 1] = 0xffff;
	r[VI_TIMEOUT_H] = f->timeout_h;
	r[VI_TIMEOUT_H + 1] = 0xffff;
	r[VI_MIPI_CONFIG1] = f->mipi_virtual |
			f->mipi_virtual_mask << 2 |
			f->mipi_ecc << 4 |
			f->mipi_data_type_mask << 5 |
			f->mipi_decompress << 10 |
			f->mipi_decompress_mode << 11 |
			f->mipi_pixel_size << 12 |
			f->mipi_pixel_size2 << 14;
	r[VI_MIPI_CONFIG2] = f->mipi_data_type |
			f->mipi_split << 8 |
			f->mipi_split_on << 14 |
			f->mipi_split_mode << 15;
	r[VI_MIPI_BYTES] = f->mipi_bytes;
	r[VI_MIPI_BYTES2] = f->mipi_bytes2;
}

/* The sensor's clock: a multiple of 3 MHz up to 300 MHz, divided. */
static int vi_set_clock(u32 hz)
{
	u32 divider, pll, multiplier;

	if (!hz || hz > SENSOR_PLL_MAX)
		return -EINVAL;
	divider = SENSOR_PLL_MAX / hz;
	pll = hz * divider;
	multiplier = pll / SENSOR_PLL_STEP;

	gk_rct_writel(GK_VA_APB_BASE + APB_RCT + SENSOR_CLOCK_SOURCE, 0);
	gk_rct_writel(GK_VA_APB_BASE + APB_RCT + SENSOR_PLL,
		      SENSOR_PLL_ON | multiplier);
	gk_rct_writel(GK_VA_APB_BASE + APB_RCT + SENSOR_PLL_FRACTION,
		      2 * (pll - multiplier * SENSOR_PLL_STEP));
	gk_rct_writel(GK_VA_APB_BASE + APB_RCT + SENSOR_DIVIDER, divider);
	gk_rct_writel(GK_VA_APB_BASE + APB_RCT + SENSOR_PLL_LOAD, 1);

	switch (SYS_Get_ChipID()) {
	case 3: case 4: case 5: case 7: case 8: case 9:
		gk_rct_writel(GK_VA_APB_BASE + APB_RCT + SENSOR_CLOCK_OUT,
			      gk_rct_readl(GK_VA_APB_BASE + APB_RCT +
					   SENSOR_CLOCK_OUT) |
			      SENSOR_CLOCK_DRIVE);
	}
	return 0;
}

static int vi_adapter_cmd(unsigned int cmd, void *arg)
{
	u16 *v = arg, *r = vi.input;
	u32 *w = arg;

	switch (cmd) {
	case VI_ADAPTER_RESET:
		r[VI_CONTROL] = 1;
		HAL_DSP_AdapterReset();
		return 0;
	case VI_ADAPTER_ADD_SOURCE:
		vi.sources++;
		return 0;
	case VI_ADAPTER_DEL_SOURCE:
		if (!vi.sources)
			return -EINVAL;
		vi.sources--;
		return 0;
	case VI_ADAPTER_COUNT:
		*w = vi.sources;
		return 0;
	case VI_ADAPTER_BIND_VSYNC:
		/* sensor.ko asks for the one there is: the sensor's, undelayed */
		return 0;
	case VI_ADAPTER_GET_INPUT:
		memcpy(arg, vi.input, sizeof(vi.input));
		return 0;
	case VI_ADAPTER_GET_SOURCE:
		*w = vi.source;
		return 0;
	case VI_ADAPTER_SET_SOURCE:
		if (*w >= vi.sources)
			return -EINVAL;
		vi.source = *w;
		return 0;
	case VI_ADAPTER_SET_FORMAT:
		vi_set_format(arg);
		return 0;
	case VI_ADAPTER_SET_WINDOW:
		r[VI_START_V] = v[1];
		r[VI_START_H] = v[0];
		r[VI_END_V] = v[3];
		r[VI_END_H] = v[2];
		return 0;
	case VI_ADAPTER_SET_MIN_SIZE:
		r[VI_MIN_H] = v[0] - 1;
		r[VI_MIN_V] = v[1] - 1;
		return 0;
	case VI_ADAPTER_ENABLE:
		if (*w == 1)
			r[VI_CONTROL] |= VI_CONTROL_ENABLE;
		else
			r[VI_CONTROL] &= ~VI_CONTROL_ENABLE;
		return 0;
	case VI_ADAPTER_SET_CLOCK:
		return w[0] ? 0 : vi_set_clock(w[1]);
	case VI_ADAPTER_SET_VOUT:
		r[VI_VOUT_START0] = v[0];
		r[VI_VOUT_START1] = v[0];
		return 0;
	}
	return -ENOCMD;
}

int VI_CORE_Adapter_Cmd(int id, unsigned int cmd, void *arg)
{
	int ret;

	if (id || !vi.up)
		return -EINVAL;
	mutex_lock(&vi.lock);
	ret = vi_adapter_cmd(cmd, arg);
	mutex_unlock(&vi.lock);
	return ret;
}
EXPORT_SYMBOL(VI_CORE_Adapter_Cmd);

/* ---- sensors ------------------------------------------------------------------- */

int VI_CORE_Add_Source(struct vi_source *src)
{
	int ret;

	BUILD_BUG_ON(offsetof(struct vi_source, reset) != 84);
	BUILD_BUG_ON(offsetof(struct vi_source, get_name) != 212);

	if (!src)
		return -EINVAL;
	src->adapter = 0;
	mutex_init(&src->lock);
	if (!idr_pre_get(&source_ids, GFP_KERNEL))
		return -ENOMEM;
	if (VI_CORE_Adapter_Cmd(0, VI_ADAPTER_ADD_SOURCE, src))
		return -EIO;
	mutex_lock(&sources_lock);
	ret = idr_get_new_above(&source_ids, src, 0, &src->id);
	if (!ret)
		list_add_tail(&src->list, &sources);
	mutex_unlock(&sources_lock);
	if (ret)
		VI_CORE_Adapter_Cmd(0, VI_ADAPTER_DEL_SOURCE, src);
	return ret;
}
EXPORT_SYMBOL(VI_CORE_Add_Source);

int VI_CORE_Del_Source(struct vi_source *src)
{
	if (!src)
		return -EINVAL;
	mutex_lock(&sources_lock);
	if (idr_find(&source_ids, src->id) != src) {
		mutex_unlock(&sources_lock);
		return -ENXIO;
	}
	idr_remove(&source_ids, src->id);
	list_del(&src->list);
	mutex_unlock(&sources_lock);
	tasklet_kill(&vi_latch_tasklet);
	VI_CORE_Adapter_Cmd(0, VI_ADAPTER_DEL_SOURCE, src);
	return 0;
}
EXPORT_SYMBOL(VI_CORE_Del_Source);

#define CALL(op, ...)	(src->op ? src->op(src, ##__VA_ARGS__) : -ENOCMD)

static int vi_source_cmd(struct vi_source *src, unsigned int cmd, void *arg)
{
	u32 *w = arg;

	switch (cmd) {
	case VI_SOURCE_RESET:
		if (!src->reset)
			return -ENOCMD;
		src->reset(src);
		return 0;
	case VI_SOURCE_SUSPEND:
		sensor_power(2);
		return 0;
	case VI_SOURCE_RESUME:
		return CALL(init_hw);
	case VI_SOURCE_SET_HW:
		return CALL(set_hw, arg);
	case VI_SOURCE_DETECT:
		return CALL(detect, arg);
	case VI_SOURCE_GET_INFO:
		return CALL(get_info, arg);
	case VI_SOURCE_GET_VIDEO:
		return CALL(get_video_info, arg);
	case VI_SOURCE_GET_CAP:
		return CALL(get_capability, arg);
	case VI_SOURCE_CHECK_MODE:
		return CALL(check_mode, arg);
	case VI_SOURCE_GET_SIZE:
		memcpy(arg, src->priv + SENSOR_SIZE, 12);
		return 0;
	case VI_SOURCE_GET_SHUTTER_INFO:
		return CALL(get_shutter_info, arg);
	case VI_SOURCE_GET_VBLANK:
		return CALL(get_vblank, arg);
	case VI_SOURCE_GET_TEMPERATURE:
		return CALL(get_temperature, arg);
	case VI_SOURCE_GET_SENSOR:
		return CALL(get_sensor, arg);
	case VI_SOURCE_SET_FPS:
		return CALL(set_fps, *w);
	case VI_SOURCE_GET_FPS:
	case VI_SOURCE_GET_SLOW_SHUTTER:
		*w = SENSOR_U32(src, SENSOR_FPS);
		return 0;
	case VI_SOURCE_SET_AGC:
		return CALL(set_agc, *w);
	case VI_SOURCE_GET_AGC:
		*w = SENSOR_U32(src, SENSOR_AGC);
		return 0;
	case VI_SOURCE_SET_SHUTTER:
		return CALL(set_shutter, *w);
	case VI_SOURCE_GET_SHUTTER:
		*w = SENSOR_U32(src, SENSOR_SHUTTER);
		return 0;
	case VI_SOURCE_SET_MODE:
		return CALL(set_mode, *w);
	case VI_SOURCE_GET_MODE:
		*w = SENSOR_U32(src, SENSOR_MODE);
		return 0;
	case VI_SOURCE_SET_STILL:
		return CALL(set_still, arg);
	case VI_SOURCE_SET_LOW_LIGHT:
		return CALL(set_low_light, *w);
	case VI_SOURCE_SET_SLOW_SHUTTER:
		return CALL(set_slow_shutter, *w);
	case VI_SOURCE_SET_MIRROR:
		return CALL(set_mirror, arg);
	case VI_SOURCE_GET_MIRROR:
		w[0] = SENSOR_U8(src, SENSOR_MIRROR);
		w[1] = SENSOR_U8(src, SENSOR_MIRROR_BAYER);
		return 0;
	case VI_SOURCE_GET_ANTIFLICKER:
		*w = SENSOR_U8(src, SENSOR_ANTIFLICKER);
		return 0;
	case VI_SOURCE_GET_DGAIN_TYPE:
		if (!src->get_dgain_type)
			return -ENOCMD;
		src->get_dgain_type(src, arg);
		return 0;
	case VI_SOURCE_GET_NAME:
		if (!src->get_name)
			return -ENOCMD;
		src->get_name(src, arg);
		return 0;
	}
	return -ENOCMD;
}

/* "channel" is the sensor's input; below 0 it is the one it is on. */
int VI_CORE_Source_Cmd(int id, int channel, unsigned int cmd, void *arg)
{
	struct vi_source *src;
	int ret = 0;

	mutex_lock(&sources_lock);
	src = idr_find(&source_ids, id);
	mutex_unlock(&sources_lock);
	if (!src)
		return -EINVAL;

	mutex_lock(&src->lock);
	if (channel >= 0 && channel != src->channel) {
		ret = CALL(set_channel, channel);
		if (!ret)
			src->channel = channel;
	}
	if (!ret)
		ret = vi_source_cmd(src, cmd, arg);
	mutex_unlock(&src->lock);
	return ret;
}
EXPORT_SYMBOL(VI_CORE_Source_Cmd);

/* ---- /dev/gk_video -------------------------------------------------------------- */

/* After a change of the sensor's mode; "ret" is how that went. */
static int vi_refresh(struct media_file *file, int ret)
{
	struct vi_info *info = file->sub->vi->info;
	struct vi_capability cap;

	BUILD_BUG_ON(sizeof(cap) != 408);
	BUILD_BUG_ON(offsetof(struct vi_capability, input) != 324);

	if (ret)
		return ret;
	memset(&cap, 0, sizeof(cap));
	ret = VI_CORE_Source_Cmd(info->source, info->channel, VI_SOURCE_GET_CAP,
				 &cap);
	if (ret)
		return ret;
	info->types |= cap.types & (VI_TYPE_VIDEO | VI_TYPE_STILL);
	info->cap = cap;
	return 0;
}

#define VIDEO	VI_TYPE_VIDEO
#define STILL	VI_TYPE_STILL
#define ANY	(VI_TYPE_VIDEO | VI_TYPE_STILL)

/* ioctls that are one command: with a value, or a structure in or out */
static const struct vi_ioctl {
	unsigned int cmd;
	u16 source_cmd;
	u8 size;			/* 0: the argument is the value */
	u8 types;			/* the sensor has to have one of them */
	u8 error;			/* if it has not */
	bool refresh;			/* it changes the capabilities */
} vi_ioctls[] = {
	{ 0x80047301, VI_SOURCE_GET_INFO, 68 },
	{ 0x40047303, VI_SOURCE_SET_MODE, 0, 0, 0, true },
	{ 0x80047303, VI_SOURCE_GET_MODE, 4 },
	{ 0x40047304, VI_SOURCE_SET_FPS, 0, ANY, EPERM, true },
	{ 0x80047304, VI_SOURCE_GET_FPS, 4 },
	{ 0x80047305, VI_SOURCE_GET_VIDEO, 24 },
	{ 0x40047307, VI_SOURCE_SET_SHUTTER, 0, ANY, EFAULT },
	{ 0x80047307, VI_SOURCE_GET_SHUTTER, 4 },
	{ 0x40047308, VI_SOURCE_SET_AGC, 0, ANY, EFAULT },
	{ 0x80047308, VI_SOURCE_GET_AGC, 4 },
	{ 0x4004730b, VI_SOURCE_SET_MIRROR, 8, ANY, EFAULT, true },
	{ 0x8004730b, VI_SOURCE_GET_MIRROR, 8 },
	{ 0x4004730d, VI_SOURCE_GET_SIZE, 12 },		/* out, despite its number */
	{ 0x4004730e, VI_SOURCE_GET_SHUTTER_INFO, 6 },	/* likewise */
	{ 0x8004730f, VI_SOURCE_GET_ANTIFLICKER, 4 },
	{ 0x40047310, VI_SOURCE_SET_SLOW_SHUTTER, 0 },
	{ 0x80047310, VI_SOURCE_GET_SLOW_SHUTTER, 4 },
	{ 0x80047314, VI_SOURCE_GET_TEMPERATURE, 8 },
	{ 0x80047315, VI_SOURCE_GET_SENSOR, 12 },
	{ 0x80047319, VI_SOURCE_GET_DGAIN_TYPE, 4 },
	{ 0x8004731a, VI_SOURCE_GET_NAME, 32 },
};

static int vi_simple_ioctl(struct media_file *file, const struct vi_ioctl *c,
			   unsigned long arg)
{
	struct vi_info *info = file->sub->vi->info;
	void __user *user = (void __user *)arg;
	u32 value = arg;
	u8 buf[68] __aligned(4);
	bool in = c->source_cmd >= VI_SOURCE_SET_FPS && c->cmd < 0x80000000;
	int ret;

	BUILD_BUG_ON(sizeof(buf) < 68);
	if (c->types && !(info->types & c->types))
		return -c->error;
	/* whatever the sensor leaves alone is not to be our stack */
	memset(buf, 0, sizeof(buf));
	if (c->size && in && copy_from_user(buf, user, c->size))
		return -EFAULT;
	ret = VI_CORE_Source_Cmd(info->source, info->channel, c->source_cmd,
				 c->size ? (void *)buf : &value);
	if (c->refresh)
		ret = vi_refresh(file, ret);
	if (!ret && c->size && !in && copy_to_user(user, buf, c->size))
		return -EFAULT;
	return ret;
}

/* What a sensor can do in a mode, and the frame rates it has there. */
static int vi_check_mode(struct vi_info *info, void __user *user)
{
	struct {
		u32 mode[8];
		u32 rates;		/* room for that many */
		u32 *rate;
	} m;
	u32 __user *rate;
	u32 *buf, room;
	int ret;

	if (copy_from_user(&m, user, sizeof(m)))
		return -EFAULT;
	rate = (u32 __user *)m.rate;
	room = m.rates;
	buf = kcalloc(room, sizeof(*buf), GFP_KERNEL | __GFP_NOWARN);
	if (!buf)
		return -ENOMEM;
	m.rate = buf;
	ret = VI_CORE_Source_Cmd(info->source, info->channel,
				 VI_SOURCE_CHECK_MODE, &m);
	m.rate = (u32 *)rate;
	if (!ret && (copy_to_user(user, &m, sizeof(m)) ||
		     copy_to_user(rate, buf, room * sizeof(*buf))))
		ret = -EFAULT;
	kfree(buf);
	return ret;
}

/*
 * A table for the sensor, with its own size in it; 125 KiB for the sensor's
 * registers. Without the magic number in front there is none.
 */
#define VI_TABLE_HW	0x47495043	/* "CPIG", the _hw.bin in /etc/sensors */
#define VI_TABLE_DETECT	0x47495044
#define VI_TABLE_MAX	(1 << 20)

static int vi_give_table(struct vi_info *info, unsigned int cmd, u32 magic,
			 void __user *user)
{
	u32 head[3];
	void *table;
	int ret;

	if (!user)
		return VI_CORE_Source_Cmd(info->source, info->channel, cmd, NULL);
	if (copy_from_user(head, user, sizeof(head)))
		return -EFAULT;
	if (head[0] != magic)
		return VI_CORE_Source_Cmd(info->source, info->channel, cmd, NULL);
	if (head[2] < sizeof(head) || head[2] > VI_TABLE_MAX)
		return -EINVAL;
	table = vmalloc(head[2]);
	if (!table)
		return -ENOMEM;
	if (copy_from_user(table, user, head[2]))
		ret = -EFAULT;
	else
		ret = VI_CORE_Source_Cmd(info->source, info->channel, cmd, table);
	vfree(table);
	return ret;
}

int VI_SOURCE_Ioctl(struct media_file *file, unsigned int cmd, unsigned long arg)
{
	struct vi_state *state = file->sub->vi;
	struct vi_info *info = state->info;
	int i;

	switch (cmd) {
	case 0x7317:
		return VI_CORE_Source_Cmd(info->source, info->channel,
					  VI_SOURCE_RESET, NULL);
	case 0x80047302:
		return vi_check_mode(info, (void __user *)arg);
	case 0x40047316:
		return vi_give_table(info, VI_SOURCE_SET_HW, VI_TABLE_HW,
				     (void __user *)arg);
	case 0x40047318:
		return vi_give_table(info, VI_SOURCE_DETECT, VI_TABLE_DETECT,
				     (void __user *)arg);
	case 0x40047303:
		if (state->running)
			return -EPERM;
	}
	for (i = 0; i < ARRAY_SIZE(vi_ioctls); i++)
		if (vi_ioctls[i].cmd == cmd)
			return vi_simple_ioctl(file, &vi_ioctls[i], arg);
	return -ENOCMD;
}

int VI_ADAPTER_Ioctl(struct media_file *file, unsigned int cmd, unsigned long arg)
{
	struct vi_state *state = file->sub->vi;
	u32 __user *user = (u32 __user *)arg;
	u32 value;
	int ret;

	switch (cmd) {
	case 0x80046920:
		ret = VI_CORE_Adapter_Cmd(0, VI_ADAPTER_COUNT, &value);
		return ret ? ret : put_user(value, user);
	case 0x40046921:
		if (state->running)
			return -EPERM;
		if (get_user(value, user))
			return -EFAULT;
		ret = VI_CORE_Adapter_Cmd(0, VI_ADAPTER_SET_SOURCE, &value);
		if (ret)
			return ret;
		return VI_CORE_Adapter_Cmd(0, VI_ADAPTER_GET_SOURCE,
					   &state->info->source);
	case 0x80046921:
		return put_user(state->info->source, user);
	case 0x80046922:
		return put_user(vi.frames, user);
	case 0x40046923:
		return vi_refresh(file, arg);
	}
	return -ENOCMD;
}

/* ---- start and stop --------------------------------------------------------------- */

int VI_CORE_Pm(u32 event)
{
	struct vi_source *src;
	bool suspend;
	int i;

	switch (event) {
	case GK_EVENT_PRE_CPUFREQ: case GK_EVENT_PRE_PM: case GK_EVENT_PRE_TOSS:
		suspend = true;
		break;
	case GK_EVENT_POST_CPUFREQ: case GK_EVENT_POST_PM: case GK_EVENT_POST_TOSS:
		suspend = false;
		break;
	case GK_EVENT_PRE_GIVEUP_DSP: case GK_EVENT_PRE_TAKEOVER_DSP:
	case GK_EVENT_POST_GIVEUP_DSP: case GK_EVENT_POST_TAKEOVER_DSP:
	case GK_EVENT_POST_VI_LOSS:
	case GK_EVENT_CHECK | 1 ... GK_EVENT_CHECK | 5:
		return 0;
	default:
		return -EINVAL;
	}

	if (suspend)
		for (i = 0; i < ARRAY_SIZE(vi_irqs); i++)
			disable_irq(vi_irqs[i].irq);
	mutex_lock(&sources_lock);
	list_for_each_entry(src, &sources, list) {
		mutex_lock(&src->lock);
		vi_source_cmd(src, suspend ? VI_SOURCE_SUSPEND : VI_SOURCE_RESUME,
			      NULL);
		mutex_unlock(&src->lock);
	}
	mutex_unlock(&sources_lock);
	if (!suspend)
		for (i = 0; i < ARRAY_SIZE(vi_irqs); i++)
			enable_irq(vi_irqs[i].irq);
	return 0;
}

static void vi_stop(int irqs)
{
	while (irqs--)
		free_irq(vi_irqs[irqs].irq, &vi);
	tasklet_kill(&vi_latch_tasklet);
	remove_proc_entry("video_sync", get_gk_proc_dir());
	vi.up = false;
}

int VI_Init(void)
{
	int i, ret;

	gk_sync_proc_hinit(&vi.sync);
	vi.sync.sync_read_proc = vi_sync_read;
	if (!proc_create_data("video_sync", S_IRUGO, get_gk_proc_dir(),
			      &vi_sync_fops, &vi.sync))
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(vi_irqs); i++) {
		ret = request_irq(vi_irqs[i].irq, vi_irqs[i].handler,
				  IRQF_TRIGGER_RISING, vi_irqs[i].name, &vi);
		if (ret) {
			vi_stop(i);
			return ret;
		}
	}
	vi.up = true;
	return 0;
}

void VI_Exit(void)
{
	if (vi.up)
		vi_stop(ARRAY_SIZE(vi_irqs));
}
