// SPDX-License-Identifier: GPL-2.0-only
/*
 * The DSP's state, and the video before it gets encoded: the sensor's picture
 * goes to channel 0, the main one, and that one scaled to channels 1..3. The
 * encoder makes its streams from the channels.
 */
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/ratelimit.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <mach/hardware.h>
#include <mach/event.h>
#include <mach/io.h>
#include <plat/cache.h>

#include "hal.h"
#include "media.h"

/* HAL_DSP_Write() */
#define DSP_TIMER_MODE		0x20009
#define DSP_MIXERS		0x2000a
#define DSP_SYSTEM		0x2000c
#define DSP_SENSOR		0x30001
#define DSP_CFA_FILTER		0x30002
#define DSP_VIDEO_INPUT		0x40001
#define DSP_WARP		0x4002a
#define DSP_VIDEO		0x50001
#define DSP_CHANNEL		0x80002
#define DSP_RESOURCES		0x80006

#define RCT_SENSOR		0xf3170208
#define  RCT_SENSOR_RAW12	1
#define  RCT_SENSOR_YUV16	2

/* a wider picture than that the DSP does in slices */
#define SLICE_WIDTH		2560

#define DSP_TIMEOUT		(5 * HZ)

struct channel system_channels[MEDIA_CHANNELS] = {
	{ CHANNEL_ENCODE, { 1, 2560, 1920 }, 2592, 2048, 10, 10 },
	{ CHANNEL_ENCODE, { 2, 1280, 720, 1920, 1080 }, 720, 576, 1, 16 },
	{ CHANNEL_DISPLAY, { 4, 720, 576, 1920, 1080 }, 1920, 1080, 10, 10 },
	{ CHANNEL_OFF, { 8 }, 1280, 720, 8, 16 },
};

struct media_limits system_limits = {
	.channel = { { 2560, 1920 }, { 1280, 720 }, { 720, 576 }, { 352, 288 } },
	.reserved = 576 << 16 | 720,
	.gop_m = { 3, 3, 3, 1 },
	.gop_n = { 255, 255, 255, 255 },
	.references = { 7, 7, 7, 7 },
	.stream = { { 2560, 1920 }, { 1280, 720 }, { 720, 576 }, { 352, 288 } },
	.denoise = 1,
	.streams = 4,
	.channels = 3,
	.reserved5 = 1,
	.cavlc_rate = 1500000,
	.reserved9 = 1,
};

/* ioctl: the digital zoom, and the correction of the lens's distortion */
struct warp {
	u32 zoom_x;			/* 16.16 */
	u32 zoom_y;
	s32 x;				/* off the middle, 16.16 */
	s32 y;
	u32 reserved[4];
	u32 control;
	u8 grid_x;			/* if the sensor fits no other */
	u8 grid_y;
	u8 strength_x;
	u8 reserved1;
	u8 grid2_x;
	u8 grid2_y;
	u8 strength_y;
	u8 reserved2;
};

#define WARP_ROWS	48
#define WARP_COLS	32

struct warp_tables {
	s16 x[WARP_ROWS][WARP_COLS];
	s16 x_right[WARP_ROWS][WARP_COLS];	/* the right half's own */
	u8 reserved[24064 - 4 * WARP_ROWS * WARP_COLS];
	s16 y[WARP_ROWS][WARP_COLS];
	u8 reserved1[12032 - 2 * WARP_ROWS * WARP_COLS];
};

/* the DSP's: what it says with each interrupt */
static struct {
	wait_queue_head_t wait;
	bool up;
	bool booted;			/* the cores run, whether they answer or not */
	u32 mode;			/* 0 once it has booted as an encoder */
	u32 state;			/* enum dsp_state */
	u32 interrupts;
	u32 main_picture;
	bool preview;			/* the first picture is there */
	bool running[MEDIA_STREAMS];
	u32 limit;			/* the last limit it ran into */
	struct warp_tables *warp;

	spinlock_t lock;		/* for what follows; interrupts use it */
	bool motion_there;		/* and nobody has asked for it */
	u32 motion_pitch, motion_blocks, motion_map;
} dsp = {
	.wait = __WAIT_QUEUE_HEAD_INITIALIZER(dsp.wait),
	.mode = 3,
	.state = DSP_OFF,
	.lock = __SPIN_LOCK_UNLOCKED(dsp.lock),
};

static struct warp system_warp = { 1 << 16, 1 << 16 };

static int chip;

int SYS_Get_ChipID(void)
{
	return chip;
}

/* Before the other parts start, which ask for it. */
void system_find_chip(void)
{
	chip = HAL_DSP_GetChipId();
}

/* It is not held in reset any more once it runs: hal.ko's HAL_DSP_Leave(). */
bool system_dsp_stays(void)
{
	return chip == CHIP_GK7101 && HAL_DSP_IsRunning();
}

bool system_active(void)
{
	return media.state == MEDIA_PREVIEW || media.state == MEDIA_ENCODING;
}

/* ---- waiting for the DSP -------------------------------------------------------- */

/* The SDK's module waits for ever, and a user of it with it. */
#define dsp_wait(condition)						\
	(wait_event_timeout(dsp.wait, condition, DSP_TIMEOUT) ? 0 : -ETIMEDOUT)

int system_wait_frames(unsigned int n)
{
	u32 start = ACCESS_ONCE(dsp.interrupts);

	return dsp_wait(ACCESS_ONCE(dsp.interrupts) - start >= n);
}

int system_wait_stream(unsigned int stream, bool running)
{
	return dsp_wait(ACCESS_ONCE(dsp.running[stream]) == running);
}

bool system_stream_running(unsigned int stream)
{
	return ACCESS_ONCE(dsp.running[stream]);
}

u32 system_dsp_limit(void)
{
	return dsp.limit;
}

/* ---- the channels ---------------------------------------------------------------- */

/* The DSP counts channels 1..3 the other way. */
u8 system_capture_id(unsigned int channel)
{
	return channel ? MEDIA_CHANNELS - channel : 0;
}

static u32 channel_state(const struct channel *c)
{
	if (c->streams)
		return 2;
	return media.state != MEDIA_NEW && media.previewed;
}

static bool sensor_interlaced(void)
{
	return media.info.cap.format == VI_INTERLACED;
}

/* The stream made from it is one of fields. */
bool system_fields(const struct channel *c)
{
	return sensor_interlaced() || c->format.progressive_only == 1;
}

/* ... and a picture of it is two fields. */
bool system_field_pairs(const struct channel *c)
{
	return sensor_interlaced() ? !c->format.deinterlace :
				     c->format.progressive_only == 1;
}

static int channel_zoom_check(const struct channel *c, unsigned int width,
			      unsigned int height, unsigned int in_width,
			      unsigned int in_height)
{
	if (width > c->width_max || height > c->height_max)
		return -EINVAL;
	if (c->type == CHANNEL_ENCODE &&
	    (c->zoom_out_max * width < in_width ||
	     c->zoom_out_max * height < in_height ||
	     c->zoom_in_max * in_width < width ||
	     c->zoom_in_max * in_height < height))
		return -EINVAL;
	return 0;
}

static bool channel_format_differs(const struct channel_format *a,
				   const struct channel_format *b)
{
	return a->width != b->width || a->height != b->height ||
	       a->deinterlace != b->deinterlace;
}

/* Can channel "i", 1..3, be that of this main picture? */
static int channel_check(int i, const struct channel_format *f,
			 const struct channel_format *main)
{
	const struct channel *c = &system_channels[i];
	const struct media_size *limit = &system_limits.channel[i];

	if (!f->width && !f->height)
		return 0;		/* off */
	if (!f->width || !f->height)
		return -EINVAL;
	if ((f->width | f->x | f->in_width) & 1 ||
	    (f->height | f->y | f->in_height) & 3)
		return -EINVAL;
	if (f->width > limit->width || f->height > limit->height)
		return -EINVAL;
	if (channel_zoom_check(c, f->width, f->height, f->in_width,
			       f->in_height))
		return -EINVAL;
	if (f->x + f->in_width > main->width ||
	    f->y + f->in_height > main->height)
		return -EINVAL;
	if (!sensor_interlaced()) {
		if (f->deinterlace)
			return -EINVAL;
	} else if (f->deinterlace > 2 ||
		   (main->deinterlace == 1 && c->type == CHANNEL_ENCODE &&
		    f->deinterlace != 1)) {
		return -EINVAL;
	}
	if (system_channels[0].format.width > SLICE_WIDTH && i > 1 &&
	    c->type == CHANNEL_ENCODE &&
	    (f->in_width != main->width || f->in_height != main->height))
		return -EINVAL;
	if (c->streams && channel_format_differs(f, &c->format))
		return -EBUSY;
	return 0;
}

static int channel_send(unsigned int i, struct channel_format f)
{
	const struct channel *c = &system_channels[i];
	struct {
		u8 id;
		u8 fields;
		u8 deinterlace;
		u8 full;
		u16 width;
		u16 height;
		u16 x;
		u16 y;
		u16 in_width;
		u16 in_height;
	} cmd;

	memset(&cmd, 0, sizeof(cmd));
	cmd.id = system_capture_id(i);
	if (media.info.cap.format == VI_FRAME)
		cmd.fields = c->format.progressive_only == 1;
	else if (sensor_interlaced())
		cmd.fields = !c->format.deinterlace;
	cmd.deinterlace = c->format.deinterlace;
	if (!f.width || !f.height) {
		if (!i)
			return -EINVAL;
		f.width = system_limits.channel[i].width;
		f.height = system_limits.channel[i].height;
		cmd.full = 1;
	}
	cmd.width = f.width;
	cmd.height = f.height;
	cmd.x = f.x;
	cmd.y = f.y;
	cmd.in_width = f.in_width;
	cmd.in_height = f.in_height;
	HAL_DSP_Write(DSP_CHANNEL, &cmd);
	return 0;
}

static bool channel_wanted(unsigned int i)
{
	return system_channels[i].type == CHANNEL_ENCODE &&
	       (!i || system_limits.channel[i].width);
}

/* As the DSP has to have them first: as large as they can get. */
static int channel_send_first(unsigned int i)
{
	struct channel_format f = system_channels[0].format;

	if (!channel_wanted(i))
		return 0;
	f.in_width = f.width;
	f.in_height = f.height;
	f.x = 0;
	f.y = 0;
	if (i) {
		f.width = system_limits.channel[i].width;
		f.height = system_limits.channel[i].height;
	}
	return channel_send(i, f);
}

static int channel_send_format(unsigned int i)
{
	if (!channel_wanted(i))
		return 0;
	return channel_send(i, system_channels[i].format);
}

static void channels_count(void)
{
	const struct media_limits *l = &system_limits;

	system_limits.channels =
		(system_channels[2].type == CHANNEL_ENCODE && l->channel[2].width) ||
		(system_channels[3].type == CHANNEL_ENCODE && l->channel[3].width) ?
		3 : 2;
}

/* ---- zoom and distortion ------------------------------------------------------------ */

static unsigned int blocks(unsigned int size, unsigned int grid)
{
	return (size + (16 << grid) - 1) >> (grid + 4);
}

/* The smallest grid, 16 << n, that covers "size" with "max" blocks. */
static u8 warp_grid(unsigned int size, unsigned int max, u8 otherwise)
{
	unsigned int n;

	for (n = 0; n < 8; n++)
		if (DIV_ROUND_UP(size, max) <= 16 << n)
			return n;
	return otherwise;
}

/*
 * A GK7102C-A does a wide picture in two halves and has a table for the right one,
 * which starts within a block of the first table.
 */
static void warp_right_half(struct warp_tables *t, unsigned int width, int cols,
			    int rows, u8 grid)
{
	const int start = (width >> 1) - 32;
	const int block = 16 << grid;
	const int first = start >> (grid + 4);
	const int rest = start & (block - 1);
	int row, col;

	for (row = 0; row <= rows && row < WARP_ROWS; row++) {
		const s16 *x = t->x[row];
		s16 *right = t->x_right[row];

		for (col = 0; col < cols - first; col++)
			right[col] = (rest * x[first + col + 1] +
				      (block - rest) * x[first + col]) / block;
		if (col)
			right[col] = right[col - 1];
	}
}

static void warp_send(const struct warp *w)
{
	const unsigned int width = media.info.cap.width;
	const unsigned int height = media.info.cap.height;
	struct warp_tables *t = dsp.warp;
	struct {
		u32 control;
		u32 x;
		u32 y;
		u32 width;
		u32 height;
		u32 zoom_x;
		u32 zoom_y;
		u32 off_x;
		u32 off_y;
		u8 cols;
		u8 rows;
		u8 grid_x;
		u8 grid_y;
		u8 reserved;
		u8 cols2;
		u8 rows2;
		u8 grid2_x;
		u8 grid2_y;
		u8 reserved1[19];
		u32 x_right;
	} cmd;
	int row, col, d, shift;
	s16 v;

	BUILD_BUG_ON(sizeof(cmd) != 68);
	BUILD_BUG_ON(offsetof(struct warp_tables, y) != 24064);
	memset(&cmd, 0, sizeof(cmd));
	cmd.control = w->control;
	cmd.width = width << 16;
	cmd.height = height << 16;
	cmd.zoom_x = w->zoom_x;
	cmd.zoom_y = w->zoom_y;
	cmd.off_x = w->x;
	cmd.off_y = w->y;
	cmd.grid_x = warp_grid(width, WARP_COLS - 1, w->grid_x);
	cmd.grid_y = warp_grid(height, WARP_ROWS - 1, w->grid_y);
	cmd.cols = blocks(width, cmd.grid_x);
	cmd.rows = blocks(height, cmd.grid_y);
	cmd.reserved = w->reserved1;
	cmd.grid2_x = w->grid2_x;
	cmd.grid2_y = w->grid2_y;
	cmd.cols2 = blocks(width, w->grid2_x);
	cmd.rows2 = blocks(height, w->grid2_y);

	memset(t, 0, sizeof(*t));
	shift = cmd.grid_x + 2 * cmd.grid_y - 6;
	for (row = 0; row < WARP_ROWS && row <= cmd.rows; row++) {
		d = row - (cmd.rows >> 1);
		for (col = 0; col < WARP_COLS && col <= cmd.cols; col++) {
			v = w->strength_x * d * d *
			    ((cmd.cols >> 1) - col) / 48;
			v = shift > 0 ? v << shift : v >> -shift;
			t->x[row][col] = (int)width * v / 1920;
		}
	}
	if (width > 1280 && SYS_Get_ChipID() == CHIP_GK7102C_A)
		warp_right_half(t, width, cmd.cols, cmd.rows, cmd.grid_x);
	for (row = 0; row < WARP_ROWS && row <= cmd.rows2; row++)
		for (col = 0; col < WARP_COLS && col <= cmd.cols2; col++) {
			d = col - (cmd.cols2 >> 1);
			t->y[row][col] = w->strength_y * d * d *
					 ((cmd.rows2 >> 1) - row) / 48;
		}
	gk_cache_clean_range(t, sizeof(*t));

	cmd.x = DSP_ADDR(virt_to_phys(t->x));
	cmd.y = DSP_ADDR(virt_to_phys(t->y));
	cmd.x_right = DSP_ADDR(virt_to_phys(t->x_right));
	HAL_DSP_Write(DSP_WARP, &cmd);
}

static int system_set_warp(const void __user *user)
{
	struct channel *c = &system_channels[0];
	const int width = media.info.cap.width, height = media.info.cap.height;
	int in_width, in_height, x, y, x_max, y_max;
	struct warp w;

	BUILD_BUG_ON(sizeof(w) != 44);
	if (copy_from_user(&w, user, sizeof(w)))
		return -EFAULT;
	if (!system_active())
		return -EAGAIN;
	if (system_limits.denoise != 1)
		return -EPERM;
	/* more than the chip's memory takes, and the shifts below */
	if (!w.zoom_x || !w.zoom_y || w.grid2_x > 7 || w.grid2_y > 7)
		return -EINVAL;

	in_width = ALIGN((c->format.width << 16) / w.zoom_x, 4);
	in_height = ALIGN((c->format.height << 16) / w.zoom_y, 4);
	if (!in_width || !in_height || in_width > width || in_height > height ||
	    channel_zoom_check(c, c->format.width, c->format.height, in_width,
			       in_height))
		return -EINVAL;
	x_max = (width >> 1) - (in_width >> 1);
	y_max = (height >> 1) - (in_height >> 1);
	if ((c->format.height << 16) / in_height >= 4 << 16)
		y_max -= 4;
	x = w.x / 65536;
	y = w.y / 65536;
	if (abs(x) > x_max || abs(y) > y_max)
		return -EINVAL;

	c->format.in_width = in_width;
	c->format.in_height = in_height;
	c->format.x = x_max + x;
	c->format.y = y_max + y;
	w.zoom_x = (c->format.width << 16) / in_width;
	w.zoom_y = (c->format.height << 16) / in_height;
	warp_send(&w);
	system_warp = w;
	return 0;
}

/* ---- preview: the DSP takes the sensor's picture ----------------------------------- */

static void system_send_input(void)
{
	const u16 *input = media.info.cap.input;
	u16 cmd[30] = { 0 };

	BUILD_BUG_ON(sizeof(media.info.cap.input) < sizeof(cmd));
	cmd[0] = input[0];
	cmd[1] = input[1];
	memcpy(&cmd[2], &input[3], 19 * sizeof(u16));
	memcpy(&cmd[22], &input[22], 8 * sizeof(u16));
	if (media.info.cap.half_lines == 1) {
		cmd[2] /= 2;
		cmd[8] /= 2;
		cmd[18] /= 2;
	}
	HAL_DSP_Write(DSP_VIDEO_INPUT, cmd);
}

static void system_send_config(void)
{
	static const u8 type[] = { 0, 3, 2 };
	struct {
		u32 audio_clock;
		u8 channel3;
		u8 channel2;
		u8 mixer[2];
		u8 readout;		/* an interrupt for each picture */
		u8 reserved;
		u8 small_buffers;
		u8 reserved1;
	} cmd = {
		.audio_clock = get_audio_clk_freq(),
		.channel3 = type[system_channels[3].type],
		.channel2 = type[system_channels[2].type],
		.mixer[MIXER] = 1,
		.readout = 1,
		.reserved = SYS_Get_ChipID() != CHIP_GK7101,
		.reserved1 = 2,
	};

	HAL_DSP_Write(DSP_SYSTEM, &cmd);
}

/* The DSP's number for a frame rate: its own, or that many in a second. */
static u8 system_rate(void)
{
	static const struct {
		u32 frame_time;
		u8 number;
	} special[] = {
		{ 17083750, 1 },	/* 29.97 */
		{ 8541875, 3 },		/* 59.94 */
		{ 21354688, 4 },	/* 23.976 */
		{ 40960000, 5 },	/* 12.5 */
		{ 81920000, 6 },	/* 6.25 */
		{ 163840000, 7 },	/* 3.125 */
		{ 68266667, 8 },	/* 7.5 */
		{ 136533333, 9 },	/* 3.75 */
	};
	u32 t = media.info.cap.frame_time;
	int i;

	if (sensor_interlaced())
		t *= 2;
	for (i = 0; i < ARRAY_SIZE(special); i++)
		if (special[i].frame_time == t)
			return special[i].number;
	return t ? (t / 2 + 512000000) / t : 0;
}

static void system_send_video(void)
{
	const struct vi_capability *cap = &media.info.cap;
	const struct channel_format *main = &system_channels[0].format;
	struct {
		u8 half_lines;
		u8 sensor;
		u8 reserved;
		u8 rate;
		u16 width;
		u16 height;
		struct media_size main[2];
		u32 reserved1[2];
		u32 reserved2;		/* the sensor's */
		u16 reserved3;
		u8 type;
		u8 pattern;
		u8 vout_format[2];
		u8 reserved4[23];
		u8 no_oversampling;
		u8 reserved5[26];
	} cmd;

	BUILD_BUG_ON(sizeof(cmd) != 84);
	memset(&cmd, 0, sizeof(cmd));
	cmd.half_lines = cap->half_lines;
	cmd.sensor = cap->sensor;
	cmd.rate = system_rate();
	cmd.width = cap->width;
	cmd.height = cap->height;
	cmd.main[0].width = main->width;
	cmd.main[0].height = main->height;
	cmd.main[1] = cmd.main[0];
	cmd.reserved2 = cap->reserved3;
	cmd.type = cap->type;
	cmd.pattern = cap->pattern;
	cmd.vout_format[0] = 6;		/* none */
	cmd.vout_format[1] = 6;
	cmd.no_oversampling = main->width > SLICE_WIDTH ? 1 :
			      system_limits.no_oversampling;
	HAL_DSP_Write(DSP_VIDEO, &cmd);
}

static void system_send_sensor(void)
{
	const struct vi_capability *cap = &media.info.cap;
	u8 cmd[16] = { cap->sensor, 1, cap->type, cap->pattern };

	HAL_DSP_Write(DSP_SENSOR, cmd);
}

static void system_send_resources(void)
{
	const struct media_limits *l = &system_limits;
	struct {
		u16 main_width;
		u16 main_height;
		u16 width[3];		/* of the channels 3, 2, 1 */
		u16 height[3];
		u16 stream_width[MEDIA_STREAMS];
		u16 stream_height[MEDIA_STREAMS];
		u8 gop_m[MEDIA_STREAMS];
		u8 gop_n[MEDIA_STREAMS];
		u8 reencode[MEDIA_STREAMS];
		u8 references[MEDIA_STREAMS];
		u16 sensor_width;
		u16 sensor_height;
		u8 denoise;
		u8 denoise_mode;
		u8 one_buffer;
		u8 reserved[2];
		u8 streams;
		u8 channels;
		u8 reserved1;
		u16 reserved2;
	} cmd;
	int i;

	BUILD_BUG_ON(sizeof(cmd) != 62);
	memset(&cmd, 0, sizeof(cmd));
	cmd.main_width = ALIGN(l->channel[0].width, 16);
	cmd.main_height = ALIGN(l->channel[0].height, 16);
	for (i = 1; i < MEDIA_CHANNELS; i++)
		if (system_channels[i].type == CHANNEL_ENCODE) {
			cmd.width[3 - i] = ALIGN(l->channel[i].width, 16);
			cmd.height[3 - i] = ALIGN(l->channel[i].height, 16);
		}
	for (i = 0; i < MEDIA_STREAMS; i++) {
		cmd.stream_width[i] = ALIGN(l->stream[i].width, 16);
		cmd.stream_height[i] = ALIGN(l->stream[i].height, 16);
	}
	memcpy(cmd.gop_m, l->gop_m, sizeof(cmd.gop_m));
	memcpy(cmd.gop_n, l->gop_n, sizeof(cmd.gop_n));
	memcpy(cmd.reencode, l->reencode, sizeof(cmd.reencode));
	memcpy(cmd.references, l->references, sizeof(cmd.references));
	cmd.sensor_width = media.info.cap.width;
	cmd.sensor_height = media.info.cap.height;
	cmd.denoise = l->denoise;
	cmd.denoise_mode = l->denoise_mode;
	cmd.one_buffer = l->one_buffer;
	cmd.reserved[0] = l->reserved7[0];
	cmd.reserved[1] = l->reserved7[1];
	cmd.streams = l->streams;
	cmd.channels = l->channels;
	cmd.reserved2 = l->reserved9;
	HAL_DSP_Write(DSP_RESOURCES, &cmd);
}

static int preview_check(void)
{
	const struct media_limits *l = &system_limits;
	const struct channel_format *main = &system_channels[0].format;
	const struct channel *c;
	int i;

	if (!(media.info.types & VI_TYPE_VIDEO))
		return -EAGAIN;
	/* there is no video output to show them on */
	for (i = 2; i < MEDIA_CHANNELS; i++)
		if (system_channels[i].type == CHANNEL_DISPLAY)
			return -EAGAIN;
	if (l->hd_sdi)
		return -EINVAL;
	if (l->no_oversampling && media.info.cap.width <= SLICE_WIDTH)
		return -EINVAL;
	if (!l->streams || l->streams > MEDIA_STREAMS ||
	    !l->channels || l->channels > MEDIA_CHANNELS)
		return -EINVAL;
	for (i = 0; i < MEDIA_CHANNELS; i++) {
		c = &system_channels[i];
		if (c->format.width > l->channel[i].width ||
		    c->format.height > l->channel[i].height)
			return -EINVAL;
		if (i && c->type == CHANNEL_ENCODE &&
		    (!l->channel[i].width || !l->channel[i].height))
			return -EINVAL;
		if (i && c->format.width && c->format.width < 320)
			return -EINVAL;
		if (i > 1 && main->width > SLICE_WIDTH &&
		    c->type == CHANNEL_ENCODE &&
		    (c->format.in_width != main->width ||
		     c->format.in_height != main->height))
			return -EINVAL;
	}
	if (main->width > SLICE_WIDTH && l->gop_m[0] > 1)
		return -EINVAL;
	return 0;
}

/* Where the encoder's output goes: the firmware's defaults have a place for it. */
static void preview_set_buffers(void)
{
	u32 *init = (u32 *)HAL_DSP_GetInitDataVirt();
	u32 ring, size;

	venc_get_ring(&ring, &size);
	init[8] = init[9] = DSP_ADDR(media.memory.bits);
	init[11] = init[12] = media.memory.bits_size;
	init[10] = ring;
	init[13] = size;
	gk_cache_clean_range(init, 60);
}

static int preview_set_sensor(void)
{
	struct {
		u32 width;
		u32 height;
		u32 frame_time;
		u8 format;
		u8 type;
		u8 bits;
		u8 reserved[13];
	} video;
	u32 value;
	int ret;

	BUILD_BUG_ON(sizeof(video) != 28);
	if (SYS_Get_ChipID() == CHIP_GK7101)
		return 0;		/* it has no such register */
	ret = VI_CORE_Source_Cmd(media.info.source, media.info.channel,
				 VI_SOURCE_GET_VIDEO, &video);
	if (ret < 0)
		return ret;
	value = gk_rct_readl(RCT_SENSOR) & ~RCT_SENSOR_RAW12;
	if (video.bits == 12)
		value |= RCT_SENSOR_RAW12;
	gk_rct_writel(RCT_SENSOR, value);
	gk_set_sensor_gpio(value);
	value = gk_rct_readl(RCT_SENSOR) & ~RCT_SENSOR_YUV16;
	if (video.type == 2 || video.type == 6)
		value |= RCT_SENSOR_YUV16;
	gk_rct_writel(RCT_SENSOR, value);
	return 0;
}

static void preview_send(bool boot)
{
	const u32 mixers = 3;		/* both */
	int i;

	if (boot)
		HAL_DSP_StartDefaultCmd();
	HAL_DSP_Write(DSP_MIXERS, &mixers);
	system_send_input();
	system_send_config();
	if (!boot)
		HAL_DSP_StartCmdblk();
	system_send_video();
	system_send_sensor();
	system_send_resources();
	for (i = 0; i < MEDIA_CHANNELS; i++)
		channel_send_first(i);
	if (boot) {
		if (!media.info.cap.half_lines)
			HAL_DSP_Write(DSP_CFA_FILTER, NULL);
		HAL_DSP_EndDefaultCmd();
	} else {
		HAL_DSP_EndCmdblk();
	}
}

/* When it does not answer. The next start boots it again. */
static void system_reset_dsp(void)
{
	int i;

	disable_irq(DSP_VCORE_IRQ);
	if (system_dsp_stays()) {
		pr_err("media: the DSP does not answer, it waits for a picture\n");
		dsp_memory->waiting = true;
		HAL_DSP_Leave(dsp_memory);
	} else {
		pr_err("media: the DSP does not answer, it gets reset\n");
		dsp.booted = false;
		dsp_memory->stopped = false;
		HAL_DSP_Stop();
		dsp.mode = 3;
		dsp.state = DSP_OFF;
		dsp.main_picture = 0;
		memset(dsp.running, 0, sizeof(dsp.running));
	}
	dsp.limit = 0;
	venc_reset();
	for (i = 0; i < MEDIA_CHANNELS; i++)
		system_channels[i].streams = 0;
	media.state = MEDIA_IDLE;
	enable_irq(DSP_VCORE_IRQ);
}

/*
 * A DSP that could not be reset goes on when the sensor gives pictures again. It
 * then does what it was told last, and first has to stop that.
 */
static int system_wake_dsp(void)
{
	int i, ret = system_wait_frames(1);

	for (i = 0; i < MEDIA_STREAMS && !ret; i++)
		if (ACCESS_ONCE(dsp.running[i]))
			ret = venc_stop_left(i);
	if (!ret && ACCESS_ONCE(dsp.state) != DSP_TIMER) {
		HAL_DSP_Write(DSP_TIMER_MODE, NULL);
		ret = dsp_wait(ACCESS_ONCE(dsp.state) == DSP_TIMER);
	}
	if (ret) {
		pr_err("media: no picture from the sensor\n");
		system_reset_dsp();
		return ret;
	}
	dsp_memory->waiting = false;
	return 0;
}

static int system_start_preview(void)
{
	struct channel_format *main = &system_channels[0].format;
	const struct vi_capability *cap = &media.info.cap;
	bool boot = dsp.state == DSP_OFF || dsp.state == DSP_PREVIEW;
	int i, ret;

	if (media.state == MEDIA_PREVIEW)
		return 0;
	if (media.state != MEDIA_IDLE)
		return -EPERM;
	ret = preview_check();
	if (ret)
		return ret;
	/* it has given up by itself, or other modules had it and left no record */
	if (SYS_Get_ChipID() == CHIP_GK7101 && HAL_DSP_HasRun() &&
	    (dsp_memory->stopped || !HAL_DSP_IsRunning() ||
	     (boot && !dsp_memory->waiting))) {
		pr_err("media: the DSP has stopped, and this chip's starts once per boot: reboot the camera\n");
		return -EIO;
	}
	if (dsp_memory->waiting) {
		ret = system_wake_dsp();
		if (ret)
			return ret;
		boot = false;
	}
	if (!boot && dsp.state != DSP_TIMER)
		return -EIO;
	system_limits.high_resolution = main->width > SLICE_WIDTH;
	preview_set_buffers();
	ret = preview_set_sensor();
	if (ret)
		return ret;

	dsp.preview = false;
	media.state = MEDIA_STARTING;
	preview_send(boot);
	if (boot) {
		dsp.booted = true;
		ret = HAL_DSP_Boot(0);
		if (ret) {
			dsp.booted = false;
			media.state = MEDIA_IDLE;
			return ret;
		}
		ret = dsp_wait(!ACCESS_ONCE(dsp.mode));
	}
	if (!ret)
		ret = dsp_wait(ACCESS_ONCE(dsp.preview));
	if (ret) {
		pr_err("media: no picture from the sensor\n");
		system_reset_dsp();
		return ret;
	}
	media.previewed = true;

	for (i = 1; i < MEDIA_CHANNELS; i++)
		channel_send_format(i);
	system_warp.zoom_x = (main->width << 16) / cap->width;
	system_warp.zoom_y = (main->height << 16) / cap->height;
	system_warp.x = 0;
	system_warp.y = 0;
	main->in_width = cap->width;
	main->in_height = cap->height;
	main->x = 0;
	main->y = 0;
	media.slices = main->width > SLICE_WIDTH ||
		       (cap->width > SLICE_WIDTH && system_limits.no_oversampling);
	venc_preview_started();
	ISP_MainBufferSet(main->width, main->height);
	media.state = MEDIA_PREVIEW;
	return 0;
}

static int system_stop_preview(void)
{
	if (media.state == MEDIA_IDLE)
		return 0;
	if (media.state != MEDIA_PREVIEW)
		return -EPERM;
	HAL_DSP_Write(DSP_TIMER_MODE, NULL);
	if (dsp_wait(ACCESS_ONCE(dsp.state) == DSP_TIMER))
		system_reset_dsp();
	media.state = MEDIA_IDLE;
	return 0;
}

static int system_stop(void)
{
	if (media.state == MEDIA_NEW) {
		media.state = MEDIA_IDLE;
		return 0;
	}
	if (media.state == MEDIA_ENCODING && venc_stop(VENC_ALL))
		system_reset_dsp();
	return system_stop_preview();
}

/* ---- interrupts, and the chip's other events ---------------------------------------- */

/* The DSP cannot do what it was told to, and does nothing any more. */
static void system_give_up(struct work_struct *work)
{
	mutex_lock(&media.lock);
	pr_err("media: too much for the DSP, video is stopped\n");
	if (media.state == MEDIA_ENCODING || media.state == MEDIA_ENC_STARTING)
		venc_stop(VENC_ALL);
	else if (media.state == MEDIA_PREVIEW)
		system_stop_preview();
	mutex_unlock(&media.lock);
}

static DECLARE_WORK(give_up, system_give_up);

/* Set in the message of a limit that the DSP ran into. */
#define DSP_LIMIT_FATAL		1
#define DSP_LIMIT_SLOW		5

static void system_message(const struct dsp_msg *msg)
{
	int i;

	BUILD_BUG_ON(offsetof(struct dsp_msg, mjpeg_frames) != 180);
	BUILD_BUG_ON(offsetof(struct dsp_msg, running) != 120);
	BUILD_BUG_ON(offsetof(struct dsp_msg, motion_map) != 204);
	BUILD_BUG_ON(sizeof(struct dsp_msg) != 256);
	BUILD_BUG_ON(offsetof(struct dsp_msg, stream) != 152);
	dsp.state = msg->state;
	for (i = 0; i < MEDIA_STREAMS; i++) {
		dsp.running[i] = msg->stream[i].running;
		if (!msg->stream[i].running)
			venc_stream_idle(i);
	}
	if (msg->limit == DSP_LIMIT_FATAL) {
		dsp.limit = msg->limit;
		dsp_memory->stopped = true;
		schedule_work(&give_up);
		return;
	}
	if (msg->limit == DSP_LIMIT_SLOW) {
		pr_notice_ratelimited("media: not enough memory for more than 18 fps at this size\n");
	} else if (msg->limit) {
		pr_err_ratelimited("media: the DSP's limit %u\n", msg->limit);
		dsp.limit = msg->limit;
	}

	if (media.state == MEDIA_STARTING &&
	    (msg->main_picture ? !dsp.main_picture : msg->started))
		dsp.preview = true;
	dsp.main_picture = msg->main_picture;

	if (msg->cfa_statistics || msg->rgb_statistics) {
		ISP_CFA_PtrSet(msg->cfa_statistics);
		ISP_RGB_PtrSet(msg->rgb_statistics);
		ISP_HISTOGRAM_PtrSet(msg->histogram, msg->histogram_count);
		ISP_STATISTIC_Ready();
	}
	venc_message(msg);

	spin_lock(&dsp.lock);
	dsp.motion_pitch = msg->motion_pitch;
	dsp.motion_blocks = msg->motion_blocks;
	dsp.motion_map = msg->motion_map;
	dsp.motion_there = true;
	spin_unlock(&dsp.lock);
}

static irqreturn_t system_irq(int irq, void *dev)
{
	const struct dsp_msg *msg = HAL_DSP2_Irq();

	if (msg && dsp.booted) {
		dsp.mode = msg->mode;
		if (!msg->mode && !HAL_DSP_IsEncToDec())
			system_message(msg);
	}
	dsp.interrupts++;
	wake_up_all(&dsp.wait);
	return IRQ_HANDLED;
}

/* Before sleep the DSP is to have nothing to do; what hal.ko keeps is then put back. */
static int system_event(struct notifier_block *nb, unsigned long event,
			void *data)
{
	int ret = 0;

	if (event == GK_EVENT_PRE_PM) {
		HAL_DSP_WaitCmdqEmpty();
		disable_irq(DSP_VCORE_IRQ);
		ret = HAL_DSP_SystemEvent(event);
	} else if (event == GK_EVENT_POST_PM) {
		ret = HAL_DSP_SystemEvent(event);
		enable_irq(DSP_VCORE_IRQ);
	}
	if (!ret)
		ret = VI_CORE_Pm(event);
	return ret ? ret : NOTIFY_OK;
}

static struct notifier_block system_notifier = {
	.notifier_call = system_event,
};

/* ---- /dev/gk_video ---------------------------------------------------------------------- */

/* The channel whose bit it is. */
static int channel_by_bit(u32 bit)
{
	int i;

	for (i = 0; i < MEDIA_CHANNELS; i++)
		if (bit == 1 << i)
			return i;
	return -EINVAL;
}

static int system_set_limits(const void __user *user)
{
	struct media_limits l;
	int i;

	BUILD_BUG_ON(sizeof(l) != 136);
	if (media.state != MEDIA_IDLE)
		return -EPERM;
	if (copy_from_user(&l, user, sizeof(l)))
		return -EFAULT;
	for (i = 0; i < MEDIA_CHANNELS; i++)
		if (l.channel[i].width > system_channels[i].width_max ||
		    l.channel[i].height > system_channels[i].height_max)
			return -EINVAL;
	for (i = 0; i < MEDIA_STREAMS; i++)
		if (l.reencode[i] > 1)
			return -EINVAL;
	if (l.gop_m[0] > 3 || l.no_oversampling > 1 || l.hd_sdi > 1 ||
	    l.one_buffer > 1)
		return -EINVAL;
	l.cavlc_rate = min_t(u32, l.cavlc_rate, 0x200000);
	system_limits = l;
	for (i = 1; i < MEDIA_CHANNELS; i++) {
		struct channel_format *f = &system_channels[i].format;

		f->width = min(f->width, l.channel[i].width);
		f->height = min(f->height, l.channel[i].height);
	}
	channels_count();
	return 0;
}

static int system_set_types(const void __user *user)
{
	u32 type[MEDIA_CHANNELS];
	int i;

	if (media.state != MEDIA_IDLE)
		return -EPERM;
	if (copy_from_user(type, user, sizeof(type)))
		return -EFAULT;
	if (type[0] != CHANNEL_ENCODE || type[1] > CHANNEL_ENCODE ||
	    type[2] > CHANNEL_DISPLAY || type[3] > CHANNEL_DISPLAY)
		return -EINVAL;
	for (i = 0; i < MEDIA_CHANNELS; i++)
		system_channels[i].type = type[i];
	channels_count();
	return 0;
}

static int system_get_types(void __user *user)
{
	u32 type[MEDIA_CHANNELS];
	int i;

	for (i = 0; i < MEDIA_CHANNELS; i++)
		type[i] = system_channels[i].type;
	return copy_to_user(user, type, sizeof(type)) ? -EFAULT : 0;
}

static int main_check(const struct channel_format *f)
{
	const struct media_size *limit = &system_limits.channel[0];

	if (f->width & 15 || f->height & 1)
		return -EINVAL;
	if (f->width > limit->width || f->height > limit->height)
		return -EINVAL;
	return channel_zoom_check(&system_channels[0], f->width, f->height,
				  media.info.cap.width, media.info.cap.height);
}

/* A new main picture: channels 1..3 are of all of it then. */
static int system_set_main(const struct channel_format *f)
{
	struct channel_format *main = &system_channels[0].format;
	struct channel_format next;
	bool changed = f->width != main->width || f->height != main->height;
	int i, ret;

	ret = main_check(f);
	if (ret)
		return ret;
	if (changed && system_channels[0].streams)
		return -EINVAL;
	for (i = 1; changed && i < MEDIA_CHANNELS; i++) {
		next = system_channels[i].format;
		next.in_width = f->width;
		next.in_height = f->height;
		next.x = next.y = 0;
		if (channel_check(i, &next, f))
			return -EINVAL;
	}
	if (changed) {
		main->width = f->width;
		main->height = f->height;
		main->x = main->y = 0;
		for (i = 1; i < MEDIA_CHANNELS; i++) {
			struct channel_format *c = &system_channels[i].format;

			c->in_width = f->width;
			c->in_height = f->height;
			c->x = c->y = 0;
		}
	}
	if (!system_active())
		return 0;
	ret = channel_send_first(0);
	for (i = 1; !ret && changed && i < MEDIA_CHANNELS; i++)
		ret = channel_send_format(i);
	return ret;
}

static int system_set_format(const void __user *user)
{
	struct channel_format f, *c;
	int i;

	BUILD_BUG_ON(sizeof(f) != 20);
	if (copy_from_user(&f, user, sizeof(f)))
		return -EFAULT;
	i = channel_by_bit(f.bit);
	if (i < 0)
		return i;
	if (!i)
		return system_set_main(&f);
	if (channel_check(i, &f, &system_channels[0].format))
		return -EINVAL;
	c = &system_channels[i].format;
	if (!f.width || !channel_format_differs(&f, c))
		return 0;
	c->width = f.width;
	c->height = f.height;
	c->x = c->y = 0;
	return system_active() ? channel_send_format(i) : 0;
}

static int system_get_format(void __user *user)
{
	u32 bit;
	int i;

	if (get_user(bit, (u32 __user *)user))
		return -EFAULT;
	i = channel_by_bit(bit);
	if (i < 0)
		return i;
	return copy_to_user(user, &system_channels[i].format,
			    sizeof(struct channel_format)) ? -EFAULT : 0;
}

/* The part of the main picture that a channel is made from. */
static int system_set_source(const void __user *user)
{
	struct channel_format f, *c;
	int i;

	if (copy_from_user(&f, user, sizeof(f)))
		return -EFAULT;
	i = channel_by_bit(f.bit);
	if (i < 1 || channel_check(i, &f, &system_channels[0].format))
		return -EINVAL;
	c = &system_channels[i].format;
	c->width = f.width;
	c->height = f.height;
	c->in_width = f.in_width;
	c->in_height = f.in_height;
	c->x = f.x;
	c->y = f.y;
	return system_active() ? channel_send(i, *c) : 0;
}

/* The same while the DSP runs, for a zoom of that channel. */
struct channel_window {
	u32 channel;
	u32 in_width;
	u32 in_height;
	u32 x;
	u32 y;
};

static int system_set_window(const void __user *user)
{
	const struct channel_format *main = &system_channels[0].format;
	struct channel_format f;
	struct channel_window w;

	if (copy_from_user(&w, user, sizeof(w)))
		return -EFAULT;
	if (!system_active())
		return -EAGAIN;
	if (!w.channel || w.channel >= MEDIA_CHANNELS)
		return -EINVAL;
	if (main->width > SLICE_WIDTH && w.channel > 1)
		return -EINVAL;
	f = system_channels[w.channel].format;
	if (w.channel == 1 && main->deinterlace != 1 && f.deinterlace == 1)
		return -EINVAL;
	f.in_width = w.in_width;
	f.in_height = w.in_height;
	f.x = w.x;
	f.y = w.y;
	if (channel_check(w.channel, &f, main))
		return -EINVAL;
	system_channels[w.channel].format = f;
	return channel_send_format(w.channel);
}

static int system_get_window(void __user *user)
{
	const struct channel_format *f;
	struct channel_window w;

	if (copy_from_user(&w, user, sizeof(w)))
		return -EFAULT;
	if (!w.channel || w.channel >= MEDIA_CHANNELS)
		return -EFAULT;
	f = &system_channels[w.channel].format;
	w.in_width = f->in_width;
	w.in_height = f->in_height;
	w.x = f->x;
	w.y = f->y;
	return copy_to_user(user, &w, sizeof(w)) ? -EFAULT : 0;
}

/* ioctl: all channels at once */
struct channel_formats {
	u16 width;
	u16 height;
	u16 deinterlace;
	struct {
		u16 width;
		u16 height;
		u16 in_width;
		u16 in_height;
		u16 deinterlace;
	} channel[3];
	u8 progressive_only;		/* all of them */
	u8 reserved[3];
};

static int formats_check(const struct channel_formats *fs,
			 const struct channel_format *main)
{
	int i;

	if (main_check(main))
		return -EINVAL;
	for (i = 0; i < 3; i++)
		if (fs->channel[i].in_width > main->width ||
		    fs->channel[i].in_height > main->height)
			return -EINVAL;
	if (!sensor_interlaced())
		return fs->deinterlace ? -EINVAL : 0;
	if (fs->deinterlace > 2)
		return -EINVAL;
	if (fs->deinterlace != 1 && fs->channel[0].deinterlace == 1 &&
	    fs->channel[0].height >= main->height)
		return -EINVAL;
	return 0;
}

static u16 middle(u16 whole, u16 part)
{
	return (whole - part) / 2;
}

static int system_set_formats(const void __user *user)
{
	struct channel_format f[MEDIA_CHANNELS], *c;
	struct channel_formats fs;
	bool changed[MEDIA_CHANNELS];
	int i, ret = 0;

	BUILD_BUG_ON(sizeof(fs) != 40);
	if (copy_from_user(&fs, user, sizeof(fs)))
		return -EFAULT;
	f[0] = system_channels[0].format;
	f[0].width = fs.width;
	f[0].height = fs.height;
	f[0].deinterlace = fs.deinterlace;
	f[0].progressive_only = fs.progressive_only;
	if (formats_check(&fs, &f[0]))
		return -EINVAL;
	if (channel_format_differs(&f[0], &system_channels[0].format) &&
	    media.state != MEDIA_IDLE)
		return -EINVAL;
	for (i = 1; i < MEDIA_CHANNELS; i++) {
		c = &system_channels[i].format;
		f[i] = *c;
		f[i].width = fs.channel[i - 1].width;
		f[i].height = fs.channel[i - 1].height;
		f[i].in_width = fs.channel[i - 1].in_width;
		f[i].in_height = fs.channel[i - 1].in_height;
		f[i].deinterlace = fs.channel[i - 1].deinterlace;
		f[i].progressive_only = fs.progressive_only;
		f[i].x = f[i].y = 0;
		if (channel_check(i, &f[i], &f[0]))
			return -EINVAL;
		changed[i] = f[i].width && channel_format_differs(&f[i], c);
		f[i].x = middle(fs.width, f[i].in_width);
		f[i].y = middle(fs.height, f[i].in_height);
	}
	for (i = 0; i < MEDIA_CHANNELS; i++)
		system_channels[i].format = f[i];
	for (i = 1; system_active() && !ret && i < MEDIA_CHANNELS; i++)
		if (changed[i])
			ret = channel_send_format(i);
	return ret;
}

static int system_get_formats(void __user *user)
{
	const struct channel_format *f = &system_channels[0].format;
	struct channel_formats fs;
	int i;

	memset(&fs, 0, sizeof(fs));
	fs.width = f->width;
	fs.height = f->height;
	fs.deinterlace = f->deinterlace;
	fs.progressive_only = f->progressive_only;
	for (i = 0; i < 3; i++) {
		f = &system_channels[i + 1].format;
		fs.channel[i].width = f->width;
		fs.channel[i].height = f->height;
		fs.channel[i].in_width = f->in_width;
		fs.channel[i].in_height = f->in_height;
		fs.channel[i].deinterlace = f->deinterlace;
	}
	return copy_to_user(user, &fs, sizeof(fs)) ? -EFAULT : 0;
}

static int system_get_state(void __user *user)
{
	u32 state[2];
	int i;

	if (copy_from_user(state, user, sizeof(state)))
		return -EFAULT;
	i = channel_by_bit(state[0]);
	if (i < 0)
		return i;
	state[1] = channel_state(&system_channels[i]);
	return copy_to_user(user, state, sizeof(state)) ? -EFAULT : 0;
}

/* The next picture, and the time that it takes to be read out. */
static int system_wait_picture(void)
{
	u32 start = ACCESS_ONCE(dsp.interrupts);

	if (wait_event_interruptible_timeout(dsp.wait,
			ACCESS_ONCE(dsp.interrupts) != start, HZ) < 0)
		return -EBUSY;
	usleep_range(media.info.cap.frame_time / 2048,
		     media.info.cap.frame_time / 2048 + 100);
	return 0;
}

/*
 * Where the DSP saw something move, once for each picture. libimage for the
 * GK7101 makes a map of its own from the DSP's, and without it does not turn on
 * the noise reduction that follows motion.
 */
int system_motion_ioctl(struct media_file *file, unsigned int cmd,
			void __user *user)
{
	const struct channel_format *main = &system_channels[0].format;
	struct {
		u32 pitch;
		u32 width, height;
		u32 map;
		u32 reserved;
		u32 blocks;
	} motion = { 0 };
	unsigned long flags;
	bool there;
	int ret;

	if (cmd != 0x8004610b)
		return -ENOIOCTLCMD;
	/* the DSP's map is in the memory that he maps */
	if (media.state == MEDIA_IDLE || media.state == MEDIA_NEW ||
	    !file->map[MAP_DSP].start)
		return -EACCES;
	do {
		mutex_unlock(&media.lock);
		ret = wait_event_interruptible(dsp.wait,
					       ACCESS_ONCE(dsp.motion_there));
		mutex_lock(&media.lock);
		if (ret)
			return -EINTR;
		spin_lock_irqsave(&dsp.lock, flags);
		there = dsp.motion_there;
		dsp.motion_there = false;
		motion.pitch = dsp.motion_pitch;
		motion.map = dsp.motion_map;
		motion.blocks = dsp.motion_blocks;
		spin_unlock_irqrestore(&dsp.lock, flags);
	} while (!there);
	motion.width = main->width / 4;
	motion.height = main->height / 4;
	return copy_to_user(user, &motion, sizeof(motion)) ? -EFAULT : 0;
}

int system_ioctl(unsigned int cmd, unsigned long arg)
{
	static const u32 no_vout[2];
	void __user *user = (void __user *)arg;

	switch (cmd) {
	case 0x7680:
		return system_dsp_stays() ? 0 : HAL_DSP_Suspend();
	case 0x7681:
		return system_start_preview();
	case 0x7682:
		system_stop_preview();
		return 0;
	case 0x76a6:
		return system_wait_picture();
	case 0x40047651:		/* the decoder's stream */
	case 0x40047689:
		return 0;
	case 0x40047654:
		return system_stop();
	case 0x40047657:
		return gk_set_ircut(arg);
	case 0x40047673:
		return system_set_limits(user);
	case 0x4004767b:		/* of the video output */
		return arg > 1 ? -EFAULT : 0;
	case 0x40047683:
		return system_set_types(user);
	case 0x40047685:
		return system_set_format(user);
	case 0x40047687:
		return system_set_formats(user);
	case 0x4004768c:
		return system_set_warp(user);
	case 0x4004768d:		/* out, despite its number */
		return copy_to_user(user, &system_warp, sizeof(system_warp)) ?
		       -EFAULT : 0;
	case 0x4004768f:
		return system_set_window(user);
	case 0x40047691:
		return system_set_source(user);
	case 0x80047652:
		return put_user(media.state, (u32 __user *)user);
	case 0x80047670:
		return put_user(SYS_Get_ChipID(), (u32 __user *)user);
	case 0x80047674:
		return copy_to_user(user, &system_limits,
				    sizeof(system_limits)) ? -EFAULT : 0;
	case 0x80047684:
		return system_get_types(user);
	case 0x80047688:
		return system_get_formats(user);
	case 0x8004768a:
		return copy_to_user(user, no_vout, sizeof(no_vout)) ?
		       -EFAULT : 0;
	case 0xc0047686:
		return system_get_format(user);
	case 0xc004768b:
		return system_get_state(user);
	case 0xc0047690:
		return system_get_window(user);
	}
	return -ENOIOCTLCMD;
}

/* ---- start and stop ---------------------------------------------------------------------- */

/* The DSP's share of the memory bus, as the SDK has it. */
static void system_set_arbiter(void)
{
	gk_ddr_writel(0xf2002088, 0x10000c00);
	gk_ddr_writel(0xf2002048, 0x100);
	gk_ddr_writel(0xf315000c, 7);
}

/* A GK7101 has no such register. */
void system_set_temporal_filter(int filter)
{
	if (SYS_Get_ChipID() != CHIP_GK7101)
		HAL_DSP_SetTemporalFilter(filter);
}

int system_init(void)
{
	int ret;

	system_set_arbiter();
	system_set_temporal_filter(1);
	dsp.warp = dsp_memory_get(MEMORY_WARP, sizeof(*dsp.warp));
	if (!dsp.warp)
		return -ENOMEM;
	if (HAL_DSP_GetLeft() && system_dsp_stays()) {
		ret = HAL_DSP_Return();
		dsp.booted = true;
		dsp.mode = 0;
		dsp.state = DSP_TIMER;
	} else {
		ret = HAL_DSP_Init();
	}
	if (ret)
		goto fail;
	ret = request_irq(DSP_VCORE_IRQ, system_irq,
			  IRQF_TRIGGER_RISING | IRQF_DISABLED, "encode_core",
			  &dsp);
	if (ret)
		goto fail;
	gk_register_event_notifier(&system_notifier);
	dsp.up = true;
	return 0;
fail:
	dsp_memory_put(MEMORY_WARP);
	dsp.warp = NULL;
	return ret;
}

void system_exit(void)
{
	if (!dsp.up)
		return;
	mutex_lock(&media.lock);
	system_stop();			/* a streamer that was killed did not */
	mutex_unlock(&media.lock);
	/*
	 * The DSP says that it is idle while its input still takes the rest of a
	 * picture. After a reset in there no start gets a picture until the next
	 * reset of the chip.
	 */
	if (dsp.booted && !system_dsp_stays())
		msleep(min(media.info.cap.frame_time / 256000, 2000U) + 1);
	gk_unregister_event_notifier(&system_notifier);
	free_irq(DSP_VCORE_IRQ, &dsp);
	cancel_work_sync(&give_up);
	/* it would go on writing to what gets freed now */
	if (system_dsp_stays())
		HAL_DSP_Leave(dsp_memory);
	else if (dsp.booted)
		HAL_DSP_Suspend();
	dsp_memory_put(MEMORY_WARP);
	dsp.up = false;
}
