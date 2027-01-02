// SPDX-License-Identifier: GPL-2.0-only
/*
 * The encoder: four streams, each H.264 or MJPEG, made from one of the four
 * channels. The DSP writes them into one piece of memory and describes each
 * picture in a ring of descriptors.
 */
#include <linux/gcd.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/random.h>
#include <linux/sched.h>
#include <linux/semaphore.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/time.h>
#include <linux/uaccess.h>
#include <asm/div64.h>
#include <mach/hardware.h>
#include <plat/cache.h>

#include "hal.h"
#include "media.h"

/* HAL_DSP_Write() */
#define DSP_H264_SETUP		0x20002
#define DSP_JPEG_SETUP		0x20003
#define DSP_H264_START		0x50004
#define DSP_STOP		0x50007
#define DSP_JPEG_START		0x60006
#define DSP_SIZE		0x80003
#define DSP_PARAMS		0x80004
#define DSP_IDR			0x80005

#define RING_ENTRIES		480
#define SESSIONS		16
#define QT_SIZE			128		/* luma, then chroma */
#define QT_VERSIONS		4

/* the ring: of each picture */
struct venc_desc {
	u32 number;
	u32 pts;			/* DESC_EMPTY: there is none yet */
	u32 addr;			/* ~0: the end of the stream */
	u32 size;			/* << 8, with the picture's type */
	u8 stream;			/* << 6 */
	u8 session;
	u16 reserved;
	u32 reserved1[3];
};

#define DESC_EMPTY		0xc0c0c0c0
#define DESC_TYPE		7
#define  TYPE_IDR		1
#define  TYPE_B			4
#define  TYPE_JPEG		5

/* ioctl: H.264's settings; what the SDK never sets has no name */
struct venc_h264 {
	u32 stream;			/* its bit */
	u32 bitrate;
	u32 reserved;
	u8 reserved1[4];
	u32 ticks;			/* of a picture */
	u32 ticks_rate;			/* in a second */
	u16 width;
	u16 height;
	u8 reserved2[16];
	u16 gop_m;			/* from one P picture to the next */
	u16 gop_n;			/* from one I picture to the next */
	u8 idr_interval;		/* in GOPs */
	u8 gop_model;
	u8 rate_control;		/* enum venc_rate_control */
	u8 deblock[2];
	u8 reserved3[6];
	u8 flags;
	u8 qp[9];			/* limits for I, P, B; and steps */
	u8 skip;
	u8 reserved4;
	u8 reserved5;
	u32 reserved6;
	u8 roi_qp[3][4];		/* each area's, for I, P, B */
	u8 roi;
	u8 reserved7[7];
	u16 intra_bias[2];
	u8 intra_bias_on;
	u8 bias[8];
	u8 reserved8;
	u8 reserved9;			/* allows the next four */
	u8 reserved10[4];
	u8 reserved11[2];
	u8 macroblock_qp;		/* by the next two */
	u8 reserved12[8];
	u16 threshold[15];
	s8 delta[16];
	u8 reserved13[24];
};

#define H264_FLIP		7
#define  FLIP_HORIZONTAL	1
#define  FLIP_VERTICAL		2
#define  FLIP_ROTATE		4
#define H264_HIGH_PROFILE	0x10

enum venc_rate_control {
	RATE_CBR_FAST		= 1,
	RATE_CBR		= 4,
};

/* ioctl: MJPEG's */
struct venc_jpeg {
	u32 stream;
	u8 chroma;			/* 1: 4:2:0, 2: 4:2:2 */
	u8 quality;
	u8 flip;
	u8 reserved;
	u32 reserved1;
};

/* ioctl: another way to set the bit rate, and then get it back */
struct venc_bitrate {
	u32 stream;
	u32 mode;
	u32 bitrate;
	u32 bitrate_min;
	u32 bitrate_max;
};

/* of an H.264 stream, by the number of pictures since the first */
struct venc_clock {
	bool running;
	bool rate_changed;
	u64 base;
	u32 rate;			/* RATE_*, and pictures in 1000 s */
	u32 played_rate;		/* since "base" */
	u32 pictures;			/* I and P, since "base" */
	u32 b;				/* since one of them */
};

#define RATE_FIELDS		0x80000000
#define RATE_NTSC		0x40000000	/* in 1001 s */
#define RATE_VALUE		0x3fffffff

enum venc_state {
	VENC_OFF		= 0,
	VENC_IDLE		= 1,
	VENC_RUNNING		= 2,
	VENC_STARTING		= 3,
	VENC_STOPPING		= 4,
};

#define DEFAULTS(s, rate, a, b) {					\
	.stream = 1 << (s), .bitrate = (rate),				\
	.gop_m = 1, .gop_n = 30, .idr_interval = 1,			\
	.rate_control = RATE_CBR,					\
	.qp = { 1, 51, 1, 51, 1, 51, 6, 3, 2 }, .reserved5 = 1,	\
	.roi_qp = { { 0, 10, 20, 50 }, { 0, 10, 20, 50 }, { 0, 10, 20, 50 } }, \
	.bias = { 64, 64, 64, 64, 64, 64, 0, 12 },			\
	.reserved10 = { 4, 2, a, b },					\
	.threshold = { 18, 35, 56, 80, 108, 140, 175, 212, 251, 293,	\
		       339, 390, 448, 520, 617 },			\
	.delta = { -3, -2, -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 }, \
	.reserved13 = { 0, 0, 25, 5, 5, 15, 0, 0, 1, 30, 0, 8, 5, 1, 6,	\
			25, 30, 0, 0, 10, 1, 0, 15 },			\
}

static struct venc_encoder {
	enum venc_state state;
	struct venc_h264 h264;
	struct venc_jpeg jpeg;
	struct venc_bitrate bitrate;
	u8 rate_div;			/* one of so many pictures ... */
	u8 rate_mul;			/* ... times that */
	u8 qt_version;
	u8 session;
	u32 session_id[SESSIONS];
	u32 pictures;
	unsigned int since_idr;		/* interrupts, up to 2 */
	struct venc_clock clock;
} encoders[MEDIA_STREAMS] = {
#define ENCODER(s, rate, min, max, a, b) {					\
	.h264 = DEFAULTS(s, rate, a, b),				\
	.jpeg = { 1 << (s), 1, 50 },					\
	.bitrate = { 0, 0, rate, min, max }, .rate_div = 1, .rate_mul = 1,	\
}
	ENCODER(0, 4000000, 1000000, 6000000, 0, 0),
	ENCODER(1, 2000000, 1000000, 6000000, 4, 2),
	ENCODER(2, 1000000, 500000, 2000000, 4, 2),
	ENCODER(3, 500000, 200000, 1000000, 4, 2),
};

struct media_stream venc_streams[MEDIA_STREAMS] = {
	{ 1, 0, 0, 0, 1280, 720 },
	{ 2, 0, 1, 0, 720, 480 },
	{ 4, 0, 0, 0, 352, 240 },
	{ 8, 0, 1, 0, 352, 240 },
};

/* what of it the DSP reads itself */
struct venc_tables {
	u8 qt[QT_VERSIONS][MEDIA_STREAMS][QT_SIZE];
	struct {
		u16 threshold[16];
		s8 delta[32];
	} macroblock[MEDIA_STREAMS];
};

static struct {
	spinlock_t lock;		/* against the interrupt */
	struct venc_tables *tables;
	struct venc_desc *ring;
	u64 *pts;			/* of each in the ring */
	unsigned int put;		/* the next to come */
	unsigned int get;		/* the next to be read */
	struct semaphore ready;		/* those between them */
	unsigned int made;		/* pictures, as the DSP counts them */
	unsigned int seen;
	u32 h264_frames;
	u32 mjpeg_frames;
	bool running;			/* when it said so the last time */
} venc = {
	.lock = __SPIN_LOCK_UNLOCKED(venc.lock),
};

/*
 * JPEG's example tables, ITU-T T.81 annex K.1, in zigzag order: those of
 * quality 50.
 */
static const u8 jpeg_qt[QT_SIZE] = {
	16, 11, 12, 14, 12, 10, 16, 14, 13, 14, 18, 17, 16, 19, 24, 40,
	26, 24, 22, 22, 24, 49, 35, 37, 29, 40, 58, 51, 61, 60, 57, 51,
	56, 55, 64, 72, 92, 78, 64, 68, 87, 69, 55, 56, 80, 109, 81, 87,
	95, 98, 103, 104, 103, 62, 77, 113, 121, 112, 100, 120, 92, 101, 103, 99,
	17, 18, 18, 24, 21, 24, 47, 26, 26, 47, 99, 66, 56, 66, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
	99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99, 99,
};

static u32 dsp_addr(const void *p)
{
	return DSP_ADDR(virt_to_phys(p));
}

static const struct channel *venc_channel(int i)
{
	return &system_channels[venc_streams[i].channel];
}

static bool venc_fields(int i)
{
	return system_fields(venc_channel(i));
}

static int venc_number(u32 bit)
{
	int i;

	for (i = 0; i < MEDIA_STREAMS; i++)
		if (bit == 1 << i)
			return i;
	return -EINVAL;
}

static bool venc_runs_h264(int i)
{
	return venc_streams[i].type == STREAM_H264 &&
	       encoders[i].state == VENC_RUNNING;
}

static u8 venc_flip(int i)
{
	const struct venc_encoder *e = &encoders[i];

	return venc_streams[i].type == STREAM_H264 ? e->h264.flags & H264_FLIP :
						     e->jpeg.flip;
}

/* ---- the frame rate, and the time of each picture --------------------------------- */

/* The sensor's rate, "mul" of "div" pictures of it, as the DSP wants it. */
static u32 venc_rate(int i, u8 mul, u8 div)
{
	static const struct {
		u32 frame_time;
		u32 rate;
	} exact[] = {
		{ 17083750, 30000 | RATE_NTSC },
		{ 8541875, 60000 | RATE_NTSC },
		{ 21354688, 24000 | RATE_NTSC },
		{ 40960000, 12500 },
		{ 81920000, 6250 },
		{ 163840000, 3125 },
		{ 68266667, 7500 },
		{ 136533333, 3750 },
	};
	const struct channel *c = venc_channel(i);
	u32 t = media.info.cap.frame_time;
	u32 rate = t ? 1000 * ((t / 2 + 512000000) / t) : 0;
	bool fields = system_fields(c);
	int j;

	for (j = 0; j < ARRAY_SIZE(exact); j++)
		if (exact[j].frame_time == t)
			rate = exact[j].rate;
	if (fields && (t == 8541875 || t == 10240000))
		rate = (rate & RATE_NTSC) | (rate & RATE_VALUE) / 2;
	return (fields && !c->format.deinterlace ? RATE_FIELDS : 0) |
	       (rate & RATE_NTSC) |
	       mul * (rate & RATE_VALUE) / max_t(u8, div, 1);
}

static void clock_set_rate(struct venc_clock *c, u32 rate)
{
	unsigned long flags;

	spin_lock_irqsave(&venc.lock, flags);
	c->rate_changed = true;
	c->rate = rate;
	spin_unlock_irqrestore(&venc.lock, flags);
}

static u64 now(void)
{
	struct timeval t;

	do_gettimeofday(&t);
	return 1000000ULL * t.tv_sec + t.tv_usec;
}

/* The time of "n" pictures, in microseconds. */
static u64 clock_time(u32 rate, u32 n)
{
	u64 t = (u64)n * (rate & RATE_NTSC ? 1001 : 1000) * 1000000;

	do_div(t, max_t(u32, rate & RATE_VALUE, 1));
	return t;
}

/*
 * Pictures come in the order in which they are decoded, and a B picture after
 * the one that it precedes. Without them the times are regular, whatever the
 * interrupt's latency is.
 */
static u64 clock_next(struct venc_encoder *e, unsigned int type)
{
	struct venc_clock *c = &e->clock;
	const u32 m = e->h264.gop_m;

	if (!c->running) {
		if (type != TYPE_IDR)
			return now();
		c->running = true;
		c->rate_changed = false;
		c->base = now();
		c->pictures = 0;
		c->b = 0;
		c->played_rate = c->rate;
		return c->base;
	}
	if (type == TYPE_B) {
		c->b = (c->b + 1) % m;
		if (c->b)
			return c->base + clock_time(c->played_rate,
						    c->b + (c->pictures - 1) * m);
	} else if (c->rate_changed) {
		c->base += clock_time(c->played_rate, c->pictures * m);
		c->played_rate = c->rate;
		c->rate_changed = false;
		c->pictures = 1;
		c->b = 0;
	} else {
		c->pictures++;
		c->b = 0;
	}
	return c->base + clock_time(c->played_rate, c->pictures * m);
}

/* ---- the DSP's commands -------------------------------------------------------------- */

/* A JPEG table of a quality, in memory that no picture is being made with. */
static u32 venc_set_quality(int i)
{
	struct venc_encoder *e = &encoders[i];
	const int q = e->jpeg.quality;
	const int scale = q < 50 ? 5000 / q : 200 - 2 * q;
	u8 *qt = venc.tables->qt[e->qt_version][i];
	int j;

	for (j = 0; j < QT_SIZE; j++)
		qt[j] = clamp((scale * jpeg_qt[j] + 50) / 100, 1, 255);
	gk_cache_clean_range(qt, QT_SIZE);
	e->qt_version = (e->qt_version + 1) % QT_VERSIONS;
	return dsp_addr(qt);
}

#define PARAM_BITRATE		BIT(0)
#define PARAM_RATE		BIT(1)
#define PARAM_QP		BIT(2)
#define PARAM_GOP		BIT(3)
#define PARAM_SENSOR_RATE	BIT(4)
#define PARAM_RESERVED4		BIT(5)
#define PARAM_ROI		BIT(7)
#define PARAM_QUALITY		BIT(9)
#define PARAM_INTRA_BIAS	BIT(11)
#define PARAM_INTRA_BIAS_ON	BIT(12)
#define PARAM_BIAS		BIT(13)
#define PARAM_RESERVED8		BIT(14)
#define PARAM_RESERVED10	BIT(15)
#define PARAM_RESERVED11	BIT(16)

/* what an H.264 stream gets told once it runs */
#define PARAMS_START							\
	(PARAM_BITRATE | PARAM_QP | PARAM_RESERVED4 | PARAM_ROI |	\
	 PARAM_INTRA_BIAS | PARAM_INTRA_BIAS_ON | PARAM_RESERVED8 |	\
	 PARAM_RESERVED10 | PARAM_RESERVED11)

/* A change of a stream that runs; the DSP takes the fields of "params". */
static void venc_send_params(int i, u32 params)
{
	struct venc_encoder *e = &encoders[i];
	const struct venc_h264 *h = &e->h264;
	struct {
		u32 stream;
		u32 params;
		u32 bitrate;
		u32 rate;
		u8 rate_div;
		u8 qp_limit[6];
		u8 skip;
		u8 rate_mul;
		u8 qp_step;
		u8 skip_flag;
		u8 reserved;
		u8 gop_n;
		u8 qp_step2;
		u8 reserved4;
		u8 reserved1;
		u32 idr_interval;
		u32 sensor_rate;
		u32 roi;
		u8 roi_qp[12];
		u8 reserved2;
		u8 intra_bias_on;	/* bit 1 */
		u8 reserved3[6];
		u32 qt;
		u16 intra_bias[2];
		u8 bias[8];
		u8 deblock[2];
		u8 fields;
		u8 reserved8;
		u8 reserved10[4];
		u8 reserved11[2];
		u8 macroblock_qp;
		u8 reserved12[9];
		u32 threshold;
		u32 delta;
		u8 reserved13[20];
	} cmd;

	BUILD_BUG_ON(sizeof(cmd) != 128);
	memset(&cmd, 0, sizeof(cmd));
	cmd.stream = i;
	cmd.params = params;
	cmd.fields = venc_fields(i);
	if (params & PARAM_BITRATE)
		cmd.bitrate = h->bitrate;
	if (params & PARAM_RATE) {
		cmd.rate = venc_rate(i, e->rate_mul, e->rate_div);
		cmd.rate_div = e->rate_div;
		cmd.rate_mul = e->rate_mul;
		clock_set_rate(&e->clock, cmd.rate);
	}
	if (params & PARAM_QP) {
		memcpy(cmd.qp_limit, h->qp, sizeof(cmd.qp_limit));
		cmd.qp_step = h->qp[6];
		cmd.qp_step2 = h->qp[7];
		cmd.skip_flag = h->skip;
		if (h->macroblock_qp) {
			u16 *threshold = venc.tables->macroblock[i].threshold;
			s8 *delta = venc.tables->macroblock[i].delta;

			memcpy(threshold, h->threshold, sizeof(h->threshold));
			memcpy(delta, h->delta, sizeof(h->delta));
			gk_cache_clean_range(&venc.tables->macroblock[i],
				sizeof(venc.tables->macroblock[i]));
			cmd.macroblock_qp = 1;
			cmd.threshold = dsp_addr(threshold);
			cmd.delta = dsp_addr(delta);
		} else {
			cmd.skip = h->qp[8];
		}
	}
	if (params & PARAM_GOP) {
		cmd.gop_n = min_t(u16, h->gop_n, 255);
		cmd.idr_interval = h->idr_interval;
	}
	if (params & PARAM_SENSOR_RATE)
		cmd.sensor_rate = venc_rate(i, 1, 1);
	if (params & PARAM_RESERVED4)
		cmd.reserved4 = h->reserved4;
	if (params & PARAM_ROI) {
		if (h->roi) {
			void *map = media.memory.roi[i];

			gk_cache_clean_range(map, ROI_SIZE);
			cmd.roi = dsp_addr(map);
		}
		memcpy(cmd.roi_qp, h->roi_qp, sizeof(cmd.roi_qp));
	}
	if (params & PARAM_QUALITY)
		cmd.qt = venc_set_quality(i);
	if (params & PARAM_INTRA_BIAS)
		memcpy(cmd.intra_bias, h->intra_bias, sizeof(cmd.intra_bias));
	if (params & PARAM_INTRA_BIAS_ON)
		cmd.intra_bias_on = (h->intra_bias_on & 1) << 1;
	if (params & PARAM_BIAS) {
		memcpy(cmd.bias, h->bias, sizeof(cmd.bias));
		memcpy(cmd.deblock, h->deblock, sizeof(cmd.deblock));
		memcpy(&cmd.reserved12[0], h->reserved12, 4);
		memcpy(&cmd.reserved12[5], h->reserved12 + 4, 4);
	}
	if (params & PARAM_RESERVED8)
		cmd.reserved8 = h->reserved8;
	if (params & PARAM_RESERVED10)
		memcpy(cmd.reserved10, h->reserved10, sizeof(cmd.reserved10));
	if (params & PARAM_RESERVED11)
		memcpy(cmd.reserved11, h->reserved11, sizeof(cmd.reserved11));
	HAL_DSP_Write(DSP_PARAMS, &cmd);
}

static void venc_send_size(int i)
{
	const struct media_stream *s = &venc_streams[i];
	const u8 flip = venc_flip(i);
	struct {
		u32 stream;
		u16 x;
		u16 y;
		u16 width;
		u16 height;
		u8 channel;
		u8 fields;
		u8 reserved[2];
	} cmd = {
		.stream = i,
		.x = s->x,
		.y = s->y,
		.width = flip & FLIP_ROTATE ? s->height : s->width,
		.height = flip & FLIP_ROTATE ? s->width : s->height,
		.channel = system_capture_id(s->channel),
		.fields = venc_fields(i),
	};

	if (s->type == STREAM_H264) {
		cmd.width = ALIGN(cmd.width, 16);
		cmd.height = ALIGN(cmd.height,
				   system_field_pairs(venc_channel(i)) ? 32 : 16);
		/* what is cropped is to be at the end of the encoded picture */
		if ((flip & (FLIP_ROTATE | FLIP_HORIZONTAL)) == FLIP_ROTATE)
			cmd.y += s->height - cmd.width;
		else if ((flip & (FLIP_ROTATE | FLIP_VERTICAL)) == FLIP_VERTICAL)
			cmd.y += s->height - cmd.height;
	}
	HAL_DSP_Write(DSP_SIZE, &cmd);
}

/* The DSP's number for a GOP's structure, -1 if there is none. */
static int venc_gop(const struct venc_h264 *h)
{
	if (!h->gop_m || h->gop_m > 8 || !h->gop_n || h->gop_n % h->gop_m)
		return -1;
	if (!h->gop_model || h->gop_model == 6 || h->gop_model == 7)
		return h->gop_model;
	if (!is_power_of_2(h->gop_m))
		return -1;
	return (ilog2(h->gop_m) + 1) << 5 | 4;
}

static u32 venc_session(const struct venc_encoder *e)
{
	return e->session & (SESSIONS - 1);
}

static void venc_send_h264_setup(int i)
{
	struct venc_encoder *e = &encoders[i];
	const struct venc_h264 *h = &e->h264;
	const struct channel *c = venc_channel(i);
	struct {
		u32 stream;
		u8 fields_in_picture;
		u8 gop_m;
		u8 gop_n;
		u8 gop;
		u32 bitrate;
		u32 reserved;
		u8 rate_control;
		u8 reserved1;
		u8 reserved2[2];
		u8 reserved3[20];
		u8 reserved4;
		u8 sensor_rate;
		u8 reserved5[6];
		u32 idr_interval;
		u32 reserved6;
		u32 reserved7[4];
		u32 flags;
		u32 rate;
		u8 fields;
		u8 reserved8[3];
	} cmd;

	BUILD_BUG_ON(sizeof(cmd) != 84);
	memset(&cmd, 0, sizeof(cmd));
	cmd.stream = i;
	cmd.fields_in_picture =
		system_fields(c) && !c->format.deinterlace ? 2 : 1;
	cmd.gop_m = h->gop_m;
	cmd.gop_n = min_t(u16, h->gop_n, 255);
	cmd.gop = venc_gop(h);
	cmd.bitrate = h->bitrate;
	cmd.rate_control = h->rate_control;
	cmd.reserved2[0] = h->reserved3[4];
	cmd.reserved2[1] = h->reserved3[5];
	cmd.reserved4 = 2;
	if (media.info.cap.frame_time)
		cmd.sensor_rate = 512000000 / media.info.cap.frame_time;
	cmd.idr_interval = h->idr_interval;
	cmd.reserved6 = h->reserved6;
	cmd.flags = e->rate_div | venc_session(e) << 9 | e->rate_mul << 13 |
		    (h->flags & H264_FLIP) << 21 | (h->flags >> 3 & 1) << 24;
	cmd.rate = venc_rate(i, e->rate_mul, e->rate_div);
	e->clock.rate = cmd.rate;
	cmd.fields = system_fields(c);
	HAL_DSP_Write(DSP_H264_SETUP, &cmd);
}

/* A pixel of a channel is as wide as the source's it is scaled from. */
static void aspect_multiply(u32 *width, u32 *height, const struct channel *c)
{
	u32 w = c->format.height * c->format.in_width;
	u32 h = c->format.width * c->format.in_height;
	u32 n;

	if (!w || !h)
		return;
	n = gcd(w, h);
	w /= n;
	h /= n;
	n = gcd(*width, h);
	*width /= n;
	h /= n;
	n = gcd(w, *height);
	w /= n;
	*height /= n;
	*width *= w;
	*height *= h;
	while (*width > 0xffff || *height > 0xffff) {
		*width >>= 1;
		*height >>= 1;
	}
}

static void venc_send_h264_start(int i)
{
	const struct media_stream *s = &venc_streams[i];
	const struct venc_h264 *h = &encoders[i].h264;
	const bool pairs = system_field_pairs(venc_channel(i));
	u32 aspect_width = 1, aspect_height = 1;
	u16 crop_x, crop_y;
	u8 color = 1;			/* BT.709 */
	struct {
		u32 stream;
		u32 reserved[2];
		u32 first;		/* from now on ... */
		u32 last;		/* ... for ever */
		u8 reserved1[2];
		u8 level;
		u8 reserved2[2];
		u8 reserved3[3];
		u8 crop;
		u8 high_profile;
		u16 crop_left;
		u16 crop_right;
		u16 crop_top;
		u16 crop_bottom;
		u8 reserved4[8];
		u8 vui[2];
		u16 aspect_width;
		u16 aspect_height;
		u8 video_format;
		u8 color[3];
		u8 reserved5;
		u8 aspect;
		u8 reserved6[16];
		u8 reserved7;
		u8 reserved8;
		u8 fields;
		u8 reserved9[3];
	} cmd;

	BUILD_BUG_ON(sizeof(cmd) != 80);
	memset(&cmd, 0, sizeof(cmd));
	cmd.stream = i;
	cmd.first = cmd.last = ~0;
	cmd.reserved1[0] = 1;
	cmd.level = 40;
	cmd.reserved3[0] = 2;
	cmd.reserved3[1] = 1;
	cmd.high_profile = !!(h->flags & H264_HIGH_PROFILE);

	/* H.264 counts in pairs of pixels, and of lines of a field */
	crop_x = (ALIGN(s->width, 16) - s->width) / 2;
	crop_y = (ALIGN(s->height, pairs ? 32 : 16) - s->height) /
		 (pairs ? 4 : 2);
	cmd.crop = crop_x || crop_y;
	cmd.crop_right = h->flags & FLIP_ROTATE ? crop_y : crop_x;
	cmd.crop_bottom = h->flags & FLIP_ROTATE ? crop_x : crop_y;

	cmd.vui[0] = 0x73;
	cmd.vui[1] = 0x2f;
	if (((s->width == 720 || s->width == 704) && s->height == 480) ||
	    (s->width == 352 && s->height == 240))
		color = 6;		/* SMPTE 170M */
	else if (((s->width == 720 || s->width == 704) && s->height == 576) ||
		 (s->width == 352 && s->height == 288))
		color = 5;		/* BT.470 B/G */
	cmd.video_format = 5;		/* unspecified */
	memset(cmd.color, color, sizeof(cmd.color));

	aspect_multiply(&aspect_width, &aspect_height, &system_channels[0]);
	if (s->channel)
		aspect_multiply(&aspect_width, &aspect_height, venc_channel(i));
	cmd.aspect = 1;
	if (aspect_width != aspect_height) {
		cmd.aspect = 255;	/* the next two */
		cmd.aspect_width = aspect_width;
		cmd.aspect_height = aspect_height;
	}
	cmd.reserved7 = h->reserved5;
	cmd.fields = venc_fields(i);
	HAL_DSP_Write(DSP_H264_START, &cmd);
}

static void venc_send_jpeg_setup(int i)
{
	struct venc_encoder *e = &encoders[i];
	struct {
		u32 stream;
		u32 chroma;
		u32 reserved[4];
		u32 qt;
		u32 rate;
		u32 flags;
		u32 reserved1[5];
		u8 fields;
		u8 reserved2[3];
	} cmd;

	BUILD_BUG_ON(sizeof(cmd) != 60);
	memset(&cmd, 0, sizeof(cmd));
	cmd.stream = i;
	cmd.chroma = e->jpeg.chroma;
	cmd.qt = venc_set_quality(i);
	cmd.rate = venc_rate(i, e->rate_mul, e->rate_div);
	cmd.flags = 1 << 8 | e->rate_div << 9 | venc_session(e) << 17 |
		    e->rate_mul << 21 | (u32)(e->jpeg.flip & 7) << 29;
	cmd.fields = venc_fields(i);
	HAL_DSP_Write(DSP_JPEG_SETUP, &cmd);
}

static void venc_send_jpeg_start(int i)
{
	struct {
		u32 stream;
		u32 reserved[2];
		u32 first;
		u32 last;
		u8 reserved1[2];
		u8 fields;
		u8 reserved2;
	} cmd = {
		.stream = i,
		.first = ~0,
		.last = ~0,
		.fields = venc_fields(i),
	};

	HAL_DSP_Write(DSP_JPEG_START, &cmd);
}

static void venc_send_stop(int i)
{
	u32 cmd[3] = { i, 0, venc_fields(i) };

	HAL_DSP_Write(DSP_STOP, cmd);
}

static void venc_send_idr(int i)
{
	u32 cmd[2] = { i, 1 | venc_fields(i) << 8 };

	HAL_DSP_Write(DSP_IDR, cmd);
}

/* ---- the ring ---------------------------------------------------------------------------- */

void venc_get_ring(u32 *addr, u32 *size)
{
	*addr = dsp_addr(venc.ring);
	*size = RING_ENTRIES * sizeof(*venc.ring);
}

static void desc_clear(struct venc_desc *d)
{
	d->pts = DESC_EMPTY;
	d->size &= 0xff;
	d->stream = 0;
	gk_cache_clean_range(d, sizeof(*d));
}

/* Is a picture there? The DSP writes them behind the cache's back. */
static bool desc_ready(struct venc_desc *d)
{
	gk_cache_inv_range(d, sizeof(*d));
	return d->pts != DESC_EMPTY && d->size >> 8;
}

/* The last one of a stream is not a picture. */
static bool desc_end(const struct venc_desc *d)
{
	return d->addr == ~0 || d->size >> 8 == 0xffffff || d->pts == ~0;
}

static unsigned int ring_next(unsigned int i)
{
	return (i + 1) % RING_ENTRIES;
}

static void ring_reset(void)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&venc.lock, flags);
	for (i = 0; i < RING_ENTRIES; i++)
		desc_clear(&venc.ring[i]);
	venc.put = venc.get = 0;
	venc.made = venc.seen = 0;
	venc.h264_frames = venc.mjpeg_frames = 0;
	/* not sema_init(): a reader can be waiting, and goes on with the new ones */
	while (!down_trylock(&venc.ready))
		;
	for (i = 0; i < MEDIA_STREAMS; i++) {
		encoders[i].pictures = 0;
		encoders[i].session = SESSIONS - 1;
	}
	spin_unlock_irqrestore(&venc.lock, flags);
}

/* A picture from the DSP for the reader; false if it is not there yet. */
static bool ring_put(void)
{
	struct venc_desc *d = &venc.ring[venc.put];
	struct venc_encoder *e;
	int i;

	if (!desc_ready(d))
		return false;
	i = d->stream >> 6;
	e = &encoders[i];
	e->pictures++;
	if (venc_streams[i].type == STREAM_H264 && !desc_end(d))
		venc.pts[venc.put] = clock_next(e, d->size & DESC_TYPE);
	else
		venc.pts[venc.put] = now();
	venc.put = ring_next(venc.put);
	up(&venc.ready);
	return true;
}

/* With venc.lock held: the DSP is done with a stream that it had to stop. */
static void stream_end(int i)
{
	struct venc_encoder *e = &encoders[i];

	if (e->state != VENC_STOPPING)
		return;
	e->state = VENC_IDLE;
	system_channels[venc_streams[i].channel].streams &= ~(1 << i);
	venc.made++;		/* its last descriptor, which is no picture */
}

void venc_stream_idle(unsigned int i)
{
	spin_lock(&venc.lock);
	stream_end(i);
	spin_unlock(&venc.lock);
}

void venc_message(const struct dsp_msg *msg)
{
	struct venc_encoder *e;

	spin_lock(&venc.lock);
	for (e = encoders; e < encoders + MEDIA_STREAMS; e++)
		if (e->since_idr < 2)
			e->since_idr++;
	/* they start again from 0 */
	if (!msg->h264_frames)
		venc.h264_frames = 0;
	if (!msg->mjpeg_frames)
		venc.mjpeg_frames = 0;
	if (msg->state == DSP_ENCODING) {
		if (msg->running == 1 || (!msg->running && venc.running)) {
			venc.made += msg->h264_frames - venc.h264_frames;
			venc.made += msg->mjpeg_frames - venc.mjpeg_frames;
			venc.h264_frames = msg->h264_frames;
			venc.mjpeg_frames = msg->mjpeg_frames;
		}
		venc.running = msg->running == 1;
		while ((int)(venc.made - venc.seen) > 0 && ring_put())
			venc.seen++;
	}
	spin_unlock(&venc.lock);
}

/* ioctl: a picture; libadi hands it on as it is */
struct venc_picture {
	u32 number;
	u32 pts;
	u32 addr;			/* in the user's mapping */
	u32 size;			/* as in the descriptor */
	u8 reserved;
	u8 stream;
	u8 flags;
	u8 reserved1;
	u32 session;
	u32 reserved2[6];
	u64 time;			/* in microseconds */
};

#define PICTURE_END		2

static int venc_get_picture(struct media_file *file, void __user *user)
{
	const struct media_map *map = &file->map[MAP_BITS];
	struct venc_picture p;
	struct venc_desc *d;
	unsigned long start, end, flags;
	unsigned int n;
	u32 id;
	int i, ret;

	BUILD_BUG_ON(sizeof(p) != 56);
	BUILD_BUG_ON(sizeof(*d) != 32);
	if (!map->start)
		return -EFAULT;
	mutex_unlock(&media.lock);
	ret = down_interruptible(&venc.ready);
	mutex_lock(&media.lock);
	if (ret)
		return -EIO;
	if (!map->start) {
		up(&venc.ready);	/* it stays the next one */
		return -EIO;
	}

	n = venc.get;
	d = &venc.ring[n];
	if (!desc_ready(d))
		return -EIO;
	venc.get = ring_next(n);
	/* the one that the reader has finished with */
	desc_clear(&venc.ring[n ? n - 1 : RING_ENTRIES - 1]);

	i = d->stream >> 6;
	id = encoders[i].session_id[d->session & (SESSIONS - 1)];
	if ((id ^ d->session) & (SESSIONS - 1))
		return -EIO;

	memset(&p, 0, sizeof(p));
	p.number = d->number;
	p.pts = d->pts;
	p.addr = d->addr;
	p.size = d->size;
	if (!(p.size & DESC_TYPE))
		p.size |= TYPE_JPEG;
	p.stream = i;
	p.session = id;
	p.time = venc.pts[n];
	if (desc_end(d)) {
		p.flags = PICTURE_END;
		spin_lock_irqsave(&venc.lock, flags);
		stream_end(i);
		spin_unlock_irqrestore(&venc.lock, flags);
	} else {
		start = map->start + (d->addr | 0xc0000000) - media.memory.bits;
		if (start < map->start || start >= map->end)
			return -EIO;
		p.addr = start;
		end = start + (d->size >> 8 & 0x7fffff);
		start &= ~31;
		if (end > map->end) {
			gk_cache_inv_range((void *)start, map->end - start);
			end = min(map->start + end - map->end, map->end);
			start = map->start;
		}
		gk_cache_inv_range((void *)start, end - start);
	}
	return copy_to_user(user, &p, sizeof(p)) ? -EFAULT : 0;
}

/* ---- start and stop a stream ------------------------------------------------------------------ */

static int venc_check_place(const struct media_stream *s)
{
	const struct channel_format *f = &system_channels[s->channel].format;

	if ((s->width | s->height | s->x | s->y) & 1)
		return -EINVAL;
	if (s->x + s->width > f->width || s->y + s->height > f->height)
		return -EINVAL;
	return 0;
}

static int venc_check_start(int i)
{
	const struct media_limits *l = &system_limits;
	const struct media_stream *s = &venc_streams[i];
	const struct venc_h264 *h = &encoders[i].h264;
	const bool rotated = venc_flip(i) & FLIP_ROTATE;
	const u16 width = rotated ? s->height : s->width;
	const u16 height = rotated ? s->width : s->height;
	const struct channel *c;

	if (s->channel >= MEDIA_CHANNELS)
		return -EINVAL;
	c = &system_channels[s->channel];
	if (c->type != CHANNEL_ENCODE)
		return -EINVAL;
	if (rotated && media.info.cap.format == VI_INTERLACED &&
	    !c->format.deinterlace)
		return -EINVAL;
	if (s->channel &&
	    (!l->channel[s->channel].width || !l->channel[s->channel].height ||
	     c->format.width > l->channel[s->channel].width ||
	     c->format.height > l->channel[s->channel].height))
		return -EINVAL;
	if (venc_check_place(s))
		return -EINVAL;
	if (width < 160 || height < 90 ||
	    width > l->stream[i].width || height > l->stream[i].height)
		return -EINVAL;
	if (s->type == STREAM_H264) {
		if (rotated && l->high_resolution && width < 320)
			return -EINVAL;
		if (venc_gop(h) < 0 || h->gop_m > l->gop_m[i])
			return -EINVAL;
		if (h->reserved3[2] == 1)	/* CAVLC, which the ARM does */
			return -EINVAL;
	}
	if (l->high_resolution && h->gop_m > 1)
		return -EINVAL;
	return 0;
}

static int venc_start(u32 streams)
{
	struct venc_encoder *e;
	unsigned int n = 0, wait = 4;
	u32 random;
	int i, ret;

	if (media.state != MEDIA_PREVIEW && media.state != MEDIA_ENCODING)
		return -EAGAIN;
	streams &= VENC_ALL;
	if (!streams)
		return -EINVAL;
	for (i = 0; i < MEDIA_STREAMS; i++) {
		if (!(streams & 1 << i))
			continue;
		n++;
		if (encoders[i].state != VENC_IDLE)
			return -EAGAIN;
		if (venc_streams[i].type != STREAM_H264 &&
		    venc_streams[i].type != STREAM_MJPEG)
			return -EINVAL;
	}
	if (n > system_limits.streams)
		return -EINVAL;
	for (i = 0; i < MEDIA_STREAMS; i++)
		if (streams & 1 << i) {
			ret = venc_check_start(i);
			if (ret)
				return ret;
			if (system_field_pairs(venc_channel(i)))
				wait = 8;
		}

	if (media.state == MEDIA_PREVIEW)
		ring_reset();
	/* the DSP still makes pictures of what has changed before */
	if (system_dsp_limit() || system_wait_frames(wait) ||
	    system_dsp_limit())
		return -EIO;

	HAL_DSP_StartCmdblk();
	for (i = 0; i < MEDIA_STREAMS; i++) {
		if (!(streams & 1 << i))
			continue;
		e = &encoders[i];
		e->session = (e->session + 1) % SESSIONS;
		get_random_bytes(&random, sizeof(random));
		e->session_id[e->session] = (random & ~(SESSIONS - 1)) |
					    e->session;
		e->clock.running = false;
		venc_send_size(i);
		if (venc_streams[i].type == STREAM_H264)
			venc_send_h264_setup(i);
		else
			venc_send_jpeg_setup(i);
	}
	for (i = 0; i < MEDIA_STREAMS; i++) {
		if (!(streams & 1 << i))
			continue;
		if (venc_streams[i].type == STREAM_H264)
			venc_send_h264_start(i);
		else
			venc_send_jpeg_start(i);
	}
	HAL_DSP_EndCmdblk();

	media.state = MEDIA_ENC_STARTING;
	ret = 0;
	for (i = 0; i < MEDIA_STREAMS; i++) {
		if (!(streams & 1 << i))
			continue;
		encoders[i].state = VENC_STARTING;
		if (system_wait_stream(i, true)) {
			pr_err("media: stream %d does not start\n", i);
			ret = -EIO;
		} else if (venc_streams[i].type == STREAM_H264) {
			venc_send_params(i, PARAMS_START);
		}
		/* then it can be stopped, too */
		system_channels[venc_streams[i].channel].streams |= 1 << i;
		encoders[i].state = VENC_RUNNING;
	}
	media.state = MEDIA_ENCODING;
	return ret;
}

int venc_stop(u32 streams)
{
	unsigned long flags;
	bool running = false;
	int i, ret = 0;

	streams &= VENC_ALL;
	if (!streams)
		return -EINVAL;
	if (media.state != MEDIA_ENCODING)
		return -EPERM;
	HAL_DSP_StartCmdblk();
	for (i = 0; i < MEDIA_STREAMS; i++)
		if (streams & 1 << i && encoders[i].state == VENC_RUNNING) {
			venc_send_stop(i);
			encoders[i].state = VENC_STOPPING;
		}
	HAL_DSP_EndCmdblk();
	for (i = 0; i < MEDIA_STREAMS; i++) {
		if (streams & 1 << i && encoders[i].state == VENC_STOPPING &&
		    /* a DSP that left one running does not get the time again */
		    (ret ? system_stream_running(i) :
			   system_wait_stream(i, false))) {
			pr_err("media: stream %d does not stop\n", i);
			ret = -EIO;
			/* or nothing could be started ever again */
			spin_lock_irqsave(&venc.lock, flags);
			stream_end(i);
			spin_unlock_irqrestore(&venc.lock, flags);
		}
		running |= encoders[i].state == VENC_RUNNING;
	}
	if (!running)
		media.state = MEDIA_PREVIEW;
	return ret;
}

/* One that an earlier user, or an earlier media.ko, could not stop. */
int venc_stop_left(unsigned int i)
{
	venc_send_stop(i);
	return system_wait_stream(i, false);
}

/* The DSP encodes nothing. */
void venc_reset(void)
{
	int i;

	for (i = 0; i < MEDIA_STREAMS; i++)
		encoders[i].state = VENC_IDLE;
}

void venc_preview_started(void)
{
	venc_reset();
	venc_send_params(0, PARAM_SENSOR_RATE);
}

/* ---- /dev/gk_video --------------------------------------------------------------------------- */

/* A stream that runs gets "params" now, any other when it starts. */
static int venc_changed(int i, u32 params)
{
	if (venc_runs_h264(i))
		venc_send_params(i, params);
	return 0;
}

static int venc_set_format(const void __user *user)
{
	struct media_stream s, *old;
	int i;

	BUILD_BUG_ON(sizeof(s) != 16);
	if (copy_from_user(&s, user, sizeof(s)))
		return -EFAULT;
	i = venc_number(s.bit);
	if (i < 0)
		return i;
	if (s.type > STREAM_MJPEG || s.channel >= MEDIA_CHANNELS)
		return -EINVAL;
	old = &venc_streams[i];
	if (encoders[i].state != VENC_RUNNING) {
		*old = s;
		return 0;
	}
	/* only the place in the channel can change while it runs */
	if (s.type != old->type || s.channel != old->channel ||
	    s.width != old->width || s.height != old->height ||
	    venc_check_place(&s))
		return -EINVAL;
	if (s.x == old->x && s.y == old->y)
		return 0;
	*old = s;
	venc_send_size(i);
	return 0;
}

static u32 log2_16(u32 v)
{
	int e = ilog2(v);

	return 16 * e + (((u64)v << 4 >> e) & 15);
}

/*
 * The QP at which a picture of that size needs about that bit rate. The SDK
 * has a table for it, by the next bit rate up and the next standard size down.
 * This is within 1 of that, and 3 from 6 Mbit/s for 352x288 and smaller.
 * On a dark, still scene the limit made from it decides the quality: 3 more
 * for a 640x360 stream left a third of its bits.
 */
static u8 venc_qp(u32 bitrate, u32 pixels)
{
	static const u32 sizes[] = {
		1920 * 1080, 1280 * 1024, 1280 * 960, 1280 * 720, 1024 * 768,
		800 * 600, 720 * 576, 720 * 480, 640 * 480, 352 * 288, 352 * 240,
	};
	static const u32 rates[] = {
		256000, 512000, 768000, 1000000, 1500000, 2000000, 3000000,
		4000000, 6000000, 8000000, 10000000,
	};
	int i, qp;

	for (i = 0; i < ARRAY_SIZE(rates) - 1 && bitrate > rates[i]; i++)
		;
	bitrate = rates[i];
	for (i = 0; i < ARRAY_SIZE(sizes) - 1 && pixels < sizes[i]; i++)
		;
	if (sizes[i] < 640 * 480) {
		qp = 20 - DIV_ROUND_CLOSEST(6 * int_sqrt(bitrate), 1000);
		if (sizes[i] < 352 * 288)
			qp--;
	} else {
		qp = 2 * 493 - 4 * (int)(log2_16(bitrate) - log2_16(256000)) -
		     7 * (int)(log2_16(1920 * 1080) - log2_16(sizes[i]));
		qp = DIV_ROUND_CLOSEST(qp, 32);
	}
	return clamp(qp, 1, 51);
}

static int venc_set_bitrate(const void __user *user)
{
	struct venc_bitrate b;
	struct venc_h264 *h;
	u32 pixels;
	u8 min = 1, max = 51;
	int i;

	BUILD_BUG_ON(sizeof(b) != 20);
	if (copy_from_user(&b, user, sizeof(b)))
		return -EFAULT;
	i = venc_number(b.stream);
	if (i < 0)
		return i;
	h = &encoders[i].h264;
	pixels = venc_streams[i].width * venc_streams[i].height;
	switch (b.mode) {
	case 0:				/* constant */
		h->rate_control = RATE_CBR;
		h->bitrate = b.bitrate;
		h->skip = 0;
		break;
	case 1:				/* variable */
		h->rate_control = RATE_CBR;
		h->bitrate = b.bitrate_max;
		h->skip = 0;
		min = venc_qp(b.bitrate_min, pixels);
		break;
	case 2:				/* constant, for quality */
		h->rate_control = RATE_CBR;
		h->bitrate = b.bitrate;
		h->skip = 6;
		max = min(6 * venc_qp(b.bitrate, pixels) / 5, 51);
		break;
	case 3:				/* constant quality */
		h->rate_control = RATE_CBR;
		h->bitrate = b.bitrate_max;
		h->skip = 6;
		min = max = venc_qp(b.bitrate_min, pixels);
		break;
	case 4:				/* fast */
		h->rate_control = RATE_CBR_FAST;
		h->bitrate = b.bitrate;
		break;
	default:
		return -EINVAL;
	}
	if (b.mode != 4) {
		h->qp[0] = h->qp[2] = h->qp[4] = min;
		h->qp[1] = h->qp[3] = h->qp[5] = max;
	}
	encoders[i].bitrate = b;
	return venc_changed(i, PARAM_BITRATE | PARAM_QP);
}

static int venc_set_config(const void __user *user)
{
	const struct media_limits *l = &system_limits;
	struct venc_h264 h, *old;
	bool changed;
	int i;

	BUILD_BUG_ON(sizeof(h) != 196);
	BUILD_BUG_ON(offsetof(struct venc_h264, threshold) != 126);
	BUILD_BUG_ON(offsetof(struct venc_h264, intra_bias) != 96);
	if (copy_from_user(&h, user, sizeof(h)))
		return -EFAULT;
	i = venc_number(h.stream);
	if (i < 0)
		return i;
	if (venc_gop(&h) < 0 || !h.idr_interval ||
	    h.gop_m > l->gop_m[i] || h.gop_n > l->gop_n[i] ||
	    h.gop_model > l->references[i])
		return -EINVAL;
	if (h.flags & FLIP_ROTATE && h.gop_m > 1)
		return -EINVAL;
	if (h.reserved5 > 3 || h.deblock[0] > 6 || h.deblock[1] > 6 ||
	    h.reserved9 > 1)
		return -EINVAL;
	old = &encoders[i].h264;
	/* the interrupt divides by it */
	if (encoders[i].state == VENC_RUNNING && h.gop_m != old->gop_m)
		return -EBUSY;
	changed = memcmp(h.deblock, old->deblock, sizeof(h.deblock));
	*old = h;
	return changed ? venc_changed(i, PARAM_BIAS) : 0;
}

static int venc_get_config(void __user *user)
{
	u32 t = media.info.cap.frame_time;
	struct venc_h264 h;
	u32 bit;
	int i;

	if (get_user(bit, (u32 __user *)user))
		return -EFAULT;
	i = venc_number(bit);
	if (i < 0)
		return i;
	h = encoders[i].h264;
	h.reserved = 0;
	h.reserved1[0] = 1;
	h.width = venc_streams[i].width;
	h.height = venc_streams[i].height;
	if (media.info.types & VI_TYPE_VIDEO) {
		if (media.info.cap.format == VI_INTERLACED)
			t *= 2;
		h.ticks_rate = 90000;
		/* a frame time has lost its fraction: 15 fps are 6000, not 5999 */
		h.ticks = t / 51200 * 9 + (t % 51200 * 9 + 8) / 51200;
	}
	return copy_to_user(user, &h, sizeof(h)) ? -EFAULT : 0;
}

/* The user has written each block's area, 0..3, to the map. */
static bool venc_roi_valid(int i)
{
	const struct media_stream *s = &venc_streams[i];
	const u32 *map = media.memory.roi[i];
	u32 n = ALIGN((s->height >> 4) * 4 * (s->width >> 4), 32);
	u32 j;

	n = min_t(u32, n, ROI_SIZE / sizeof(*map));
	for (j = 0; j < n; j++)
		if (map[j] > 3)
			return false;
	return true;
}

static int venc_request_idr(u32 streams)
{
	unsigned long flags;
	bool due;
	int i;

	if (media.state != MEDIA_ENCODING)
		return 0;
	HAL_DSP_StartCmdblk();
	for (i = 0; i < MEDIA_STREAMS; i++) {
		if (!(streams & 1 << i))
			continue;
		spin_lock_irqsave(&venc.lock, flags);
		due = encoders[i].since_idr > 1;
		if (due)
			encoders[i].since_idr = 0;
		spin_unlock_irqrestore(&venc.lock, flags);
		if (due)
			venc_send_idr(i);
	}
	HAL_DSP_EndCmdblk();
	return 0;
}

/*
 * ioctls of one stream: a structure with the stream's bit in front, and a part
 * of the settings. All of them are got before they are set, "set" checks.
 */
union venc_arg {
	u32 stream;
	struct media_stream format;
	struct venc_bitrate bitrate;
	struct venc_jpeg jpeg;
	struct {
		u32 stream;
		u32 state;
		u32 pictures;
	} state;
	struct {
		u32 stream;
		u8 mul;
		u8 div;
	} rate;
	struct {
		u32 stream;
		u32 gop_n;
		u32 idr_interval;
	} gop;
	struct {
		u32 stream;
		u8 qp[9];		/* the last one is "skip"'s limit */
		u8 skip;
	} qp;
	struct {
		u32 stream;
		u8 qp[3][4];
		u8 on;
	} roi;
	struct {
		u32 stream;
		u16 bias[2];
		u8 on;
	} intra_bias;
	struct {
		u32 stream;
		u8 bias[8];
		u8 deblock[2];
	} bias;
	struct {
		u32 stream;
		u8 value[4];
	} reserved;
	struct {
		u32 stream;
		u16 threshold[15];
		u16 reserved;
		s8 delta[16];
		u8 on;
	} macroblock;
	u8 size[56];
};

static int venc_get(const struct media_file *file, int i, unsigned int nr,
		    union venc_arg *a)
{
	const struct venc_encoder *e = &encoders[i];
	const struct venc_h264 *h = &e->h264;

	switch (nr) {
	case 0x29:
		a->format = venc_streams[i];
		break;
	case 0x2a:
		a->state.state = e->state;
		a->state.pictures = e->pictures;
		break;
	case 0x35:
		a->rate.mul = e->rate_mul;
		a->rate.div = e->rate_div;
		break;
	case 0x39:
		a->bitrate = e->bitrate;
		a->bitrate.stream = 1 << i;
		break;
	case 0x3b:
		a->gop.gop_n = h->gop_n;
		a->gop.idr_interval = h->idr_interval;
		break;
	case 0x3e:
		a->jpeg = e->jpeg;
		break;
	case 0x45:
		memcpy(a->qp.qp, h->qp, sizeof(a->qp.qp));
		a->qp.skip = h->skip;
		break;
	case 0x49:
		memcpy(a->roi.qp, h->roi_qp, sizeof(a->roi.qp));
		a->roi.on = h->roi;
		break;
	case 0x4f:
		memcpy(a->intra_bias.bias, h->intra_bias, sizeof(h->intra_bias));
		a->intra_bias.on = h->intra_bias_on;
		break;
	case 0x51:
		memcpy(a->bias.bias, h->bias, sizeof(h->bias));
		memcpy(a->bias.deblock, h->deblock, sizeof(h->deblock));
		break;
	case 0x53:
		a->reserved.value[0] = h->reserved8;
		break;
	case 0x55:
		memcpy(a->reserved.value, h->reserved10, 4);
		break;
	case 0x57:
		memcpy(a->reserved.value, h->reserved11, 2);
		break;
	case 0x59:
		memcpy(a->macroblock.threshold, h->threshold,
		       sizeof(h->threshold));
		memcpy(a->macroblock.delta, h->delta, sizeof(h->delta));
		a->macroblock.on = h->macroblock_qp;
		break;
	}
	return 0;
}

static bool any_above(const u8 *v, int n, u8 max)
{
	while (n--)
		if (v[n] > max)
			return true;
	return false;
}

static int venc_set(const struct media_file *file, int i, unsigned int nr,
		    union venc_arg *a)
{
	struct venc_encoder *e = &encoders[i];
	struct venc_h264 *h = &e->h264;
	const u8 *v = a->reserved.value;
	u32 params = 0;

	switch (nr) {
	case 0x33:
		if (a->rate.mul > a->rate.div ||
		    (a->rate.mul && !media.info.cap.frame_time))
			return -EINVAL;
		e->rate_div = a->rate.div;
		e->rate_mul = a->rate.mul;
		if (e->state == VENC_RUNNING)
			venc_send_params(i, PARAM_RATE | PARAM_SENSOR_RATE);
		return 0;
	case 0x3a:
		if (!a->gop.gop_n || a->gop.gop_n > 256)
			return -EINVAL;
		h->gop_n = a->gop.gop_n;
		h->idr_interval = a->gop.idr_interval;
		return venc_changed(i, PARAM_GOP);
	case 0x3d:
		if (!a->jpeg.chroma || a->jpeg.chroma > 2 ||
		    !a->jpeg.quality || a->jpeg.quality > 100)
			return -EINVAL;
		e->jpeg.chroma = a->jpeg.chroma;
		e->jpeg.quality = a->jpeg.quality;
		e->jpeg.flip = a->jpeg.flip & 7;
		if (e->state == VENC_RUNNING)
			venc_send_params(i, PARAM_QUALITY);
		return 0;
	case 0x44:
		v = a->qp.qp;
		if (any_above(v, 6, 51) || v[0] > v[1] || v[2] > v[3] ||
		    v[4] > v[5] || !v[6] || v[6] > 10 || !v[7] || v[7] > 10 ||
		    v[8] > 4)
			return -EINVAL;
		memcpy(h->qp, v, sizeof(h->qp));
		h->skip = a->qp.skip;
		return venc_changed(i, PARAM_QP);
	case 0x48:
		if (!file->map[MAP_ROI].start)
			return -EAGAIN;
		if (!venc_roi_valid(i))
			return -EINVAL;
		memcpy(h->roi_qp, a->roi.qp, sizeof(h->roi_qp));
		h->roi = a->roi.on;
		return venc_changed(i, PARAM_ROI);
	case 0x4e:
		if (a->intra_bias.bias[0] > 500 || a->intra_bias.bias[1] > 500 ||
		    a->intra_bias.on > 1)
			return -EINVAL;
		if (memcmp(h->intra_bias, a->intra_bias.bias,
			   sizeof(h->intra_bias)))
			params |= PARAM_INTRA_BIAS;
		if (h->intra_bias_on != a->intra_bias.on)
			params |= PARAM_INTRA_BIAS_ON;
		memcpy(h->intra_bias, a->intra_bias.bias, sizeof(h->intra_bias));
		h->intra_bias_on = a->intra_bias.on;
		return venc_changed(i, params);
	case 0x50:
		v = a->bias.bias;
		if (any_above(v, 6, 128) || v[6] > 51 || v[7] > 24 ||
		    any_above(a->bias.deblock, 2, 12))
			return -EINVAL;
		memcpy(h->bias, v, sizeof(h->bias));
		memcpy(h->deblock, a->bias.deblock, sizeof(h->deblock));
		return venc_changed(i, PARAM_BIAS);
	case 0x52:
		h->reserved8 = v[0];
		return venc_changed(i, PARAM_RESERVED8);
	case 0x54:
		if (v[0] > 7 || v[1] > 4 || v[2] > 7 || v[3] > 4 ||
		    !h->reserved9)
			return -EINVAL;
		memcpy(h->reserved10, v, sizeof(h->reserved10));
		return venc_changed(i, PARAM_RESERVED10);
	case 0x56:
		if (v[0] > 5 || v[1] > 5)
			return -EINVAL;
		memcpy(h->reserved11, v, sizeof(h->reserved11));
		return venc_changed(i, PARAM_RESERVED11);
	case 0x58:
		h->macroblock_qp = a->macroblock.on;
		if (h->macroblock_qp) {
			memcpy(h->threshold, a->macroblock.threshold,
			       sizeof(h->threshold));
			memcpy(h->delta, a->macroblock.delta, sizeof(h->delta));
		}
		return venc_changed(i, PARAM_QP);
	}
	return -ENOIOCTLCMD;
}

static const struct venc_ioctl {
	unsigned int cmd;
	u8 size;
	int (*func)(const struct media_file *file, int i, unsigned int nr,
		    union venc_arg *arg);
} venc_ioctls[] = {
	{ 0xc0046529, 16, venc_get },
	{ 0xc004652a, 12, venc_get },
	{ 0x40046533, 8, venc_set },
	{ 0xc0046535, 8, venc_get },
	{ 0xc0046539, 20, venc_get },
	{ 0x4004653a, 12, venc_set },
	{ 0x4004653b, 12, venc_get },	/* out, despite its number */
	{ 0x4004653d, 12, venc_set },
	{ 0xc004653e, 12, venc_get },
	{ 0x40046544, 16, venc_set },
	{ 0xc0046545, 16, venc_get },
	{ 0x40046548, 20, venc_set },
	{ 0xc0046549, 20, venc_get },
	{ 0x4004654e, 12, venc_set },
	{ 0xc004654f, 12, venc_get },
	{ 0x40046550, 16, venc_set },
	{ 0xc0046551, 16, venc_get },
	{ 0x40046552, 8, venc_set },
	{ 0xc0046553, 8, venc_get },
	{ 0x40046554, 8, venc_set },
	{ 0x80046555, 8, venc_get },
	{ 0x40046556, 8, venc_set },
	{ 0x80046557, 8, venc_get },
	{ 0x40046558, 56, venc_set },
	{ 0xc0046559, 56, venc_get },
};

/* The amount of noise reduction in time, and the DSP's filter for it. */
static int venc_set_denoise(u8 mode)
{
	system_limits.denoise_mode = mode;
	system_set_temporal_filter(mode <= 1 ? 1 : mode == 3 ? 3 : 2);
	return 0;
}

int venc_ioctl(struct media_file *file, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;
	const struct venc_ioctl *c;
	union venc_arg a;
	int i, ret;

	switch (cmd) {
	case 0x40016518:
		return venc_set_denoise(arg);
	case 0x40046528:
		return venc_set_format(user);
	case 0x40046538:
		return venc_set_bitrate(user);
	case 0x4004653c:
		return venc_request_idr(arg);
	case 0x4004653f:
		return venc_set_config(user);
	case 0x40046541:
		return venc_start(arg);
	case 0x40046542:
		return venc_stop(arg);
	case 0x80046537:
		return venc_get_picture(file, user);
	case 0xc004652b:
		return put_user(system_dsp_limit(), (u32 __user *)user);
	case 0xc0046540:
		return venc_get_config(user);
	}
	for (c = venc_ioctls; c < venc_ioctls + ARRAY_SIZE(venc_ioctls); c++) {
		if (c->cmd != cmd)
			continue;
		if (copy_from_user(&a, user, c->size))
			return -EFAULT;
		i = venc_number(a.stream);
		if (i < 0)
			return i;
		ret = c->func(file, i, cmd & 0xff, &a);
		if (!ret && c->func == venc_get && copy_to_user(user, &a, c->size))
			return -EFAULT;
		return ret;
	}
	return -ENOIOCTLCMD;
}

/* ---- start and stop -------------------------------------------------------------------------------- */

void venc_exit(void)
{
	int i;

	for (i = 0; i < MEDIA_STREAMS; i++) {
		dsp_memory_put(MEMORY_ROI + i);
		media.memory.roi[i] = NULL;
	}
	kfree(venc.pts);
	venc.pts = NULL;
	dsp_memory_put(MEMORY_RING);
	venc.ring = NULL;
	dsp_memory_put(MEMORY_VENC);
	venc.tables = NULL;
}

int venc_init(void)
{
	int i;

	venc.tables = dsp_memory_get(MEMORY_VENC, sizeof(*venc.tables));
	venc.ring = dsp_memory_get(MEMORY_RING,
				   RING_ENTRIES * sizeof(*venc.ring));
	venc.pts = kcalloc(RING_ENTRIES, sizeof(*venc.pts), GFP_KERNEL);
	if (!venc.tables || !venc.ring || !venc.pts)
		goto fail;
	for (i = 0; i < MEDIA_STREAMS; i++) {
		media.memory.roi[i] = dsp_memory_get(MEMORY_ROI + i, ROI_SIZE);
		if (!media.memory.roi[i])
			goto fail;
	}
	sema_init(&venc.ready, 0);
	ring_reset();
	return 0;
fail:
	venc_exit();
	return -ENOMEM;
}
