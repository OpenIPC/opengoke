// SPDX-License-Identifier: GPL-2.0-only
/*
 * Image processing: the settings libimage makes, each a command to the DSP, and
 * the statistics of a frame, which its exposure and white balance need.
 *
 * The DSP reads the tables of a setting from memory whenever it likes, so each
 * has a place of its own here. What the tables and most of the numbers mean is
 * between libimage and the DSP.
 */
#include <linux/completion.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <mach/hardware.h>
#include <mach/io.h>
#include <plat/cache.h>

#include "hal.h"
#include "media.h"

/* statistics, a ring of them for each kind */
#define RGB_SIZE		2048
#define RGB_RING		8192
#define CFA_SIZE		12416
#define CFA_RING		(4 * CFA_SIZE)
#define  CFA_COUNT		52		/* slices of the picture, u8 */
#define  CFA_SLICE		54		/* and which one it is, u8 */
#define  CFA_SLICES		2

#define MOTION_TABLE		8160
#define MOTION_TABLE_NOW	(5 * MOTION_TABLE)
#define MOTION_SIZE		49152		/* and 16 KiB for a second one */

#define FIXED_PATTERN_MAX	0xb6400		/* a bit for a pixel, and more */

/* struct vi_capability.info: a sensor with a histogram of its own */
#define INFO_HISTOGRAM		284
#define INFO_HISTOGRAM_ON	14

enum isp_table {
	NO_TABLE,
	RGB, CFA,
	COLOR_MATRIX, COLOR_3D, COLOR_TONE,
	VIGNETTE_R, VIGNETTE_GR, VIGNETTE_GB, VIGNETTE_B,
	BAD_PIXEL_HOT, BAD_PIXEL_DARK,
	EXPOSURE_GAIN, CHROMA_GAIN, CHROMA_MEDIAN, LUMA_GAIN,
	FIR_COEFF1, FIR_COEFF2, FIR_CORING,
	FIR_COEFF3, FIR_COEFF4, FIR_CORING2,	/* the GK7102C has them */
	MOTION_PATTERN, MOTION,
	FIXED_PATTERN_ZERO,
	VPS0, VPS1, VPS2, VPS3,
	TABLES
};

/* what is allocated, and what the DSP is given of it */
static const struct {
	u32 room;
	u32 size;
} isp_sizes[TABLES] = {
	[RGB]			= { RGB_RING },
	[CFA]			= { CFA_RING },
	[COLOR_MATRIX]		= { 2304, 2304 },
	[COLOR_3D]		= { 16384, 16384 },
	[COLOR_TONE]		= { 1024, 1024 },
	[VIGNETTE_R]		= { 2178, 2178 },
	[VIGNETTE_GR]		= { 2178, 2178 },
	[VIGNETTE_GB]		= { 2178, 2178 },
	[VIGNETTE_B]		= { 2178, 2178 },
	[BAD_PIXEL_HOT]		= { 768, 768 },
	[BAD_PIXEL_DARK]	= { 768, 768 },
	[EXPOSURE_GAIN]		= { 512, 512 },
	[CHROMA_GAIN]		= { 256, 256 },
	[CHROMA_MEDIAN]		= { 48, 48 },
	[LUMA_GAIN]		= { 512, 512 },
	[FIR_COEFF1 ... FIR_CORING2] = { 256, 256 },
	[MOTION_PATTERN]	= { 1088, 1088 },
	[MOTION]		= { 65536 },
	[FIXED_PATTERN_ZERO]	= { 1024 },
	[VPS0]			= { 32 },
	[VPS1]			= { 512 },
	[VPS2]			= { 4096 },
	[VPS3]			= { 1088 },
};

static struct {
	void *table[TABLES];
	void *fixed_pattern;		/* 730 KiB, if anybody wants it */
	bool gk7102c;
	u32 width, height;		/* of the main picture */

	struct completion ready;
	u32 frames;			/* since the last time it was */
	u32 period;			/* one in so many frames, and one more */
	spinlock_t lock;		/* for what follows; interrupts use it */
	void *rgb_next, *cfa_next;	/* what the DSP is at */
	void *rgb, *cfa;		/* and what it has finished */
	void *histogram;
	u32 histogram_count;
} isp = {
	.ready = COMPLETION_INITIALIZER(isp.ready),
	.lock = __SPIN_LOCK_UNLOCKED(isp.lock),
};

static u32 isp_dsp_addr(const void *p)
{
	return DSP_ADDR(virt_to_phys((void *)p));
}

/* Take a table from the user; its address is for the command, at "at". */
static int isp_take(void *cmd, int at, enum isp_table t, const void __user *from)
{
	if (copy_from_user(isp.table[t], from, isp_sizes[t].size))
		return -EFAULT;
	gk_cache_clean_range(isp.table[t], isp_sizes[t].size);
	*(u32 *)(cmd + at) = isp_dsp_addr(isp.table[t]);
	return 0;
}

/* ---- settings ---------------------------------------------------------------- */

/*
 * Most are a structure of the user's with the number of the command in front of
 * it. At "tables" in the command there are the user's addresses of tables, and
 * the DSP has to have ours.
 */
static const struct isp_setting {
	u8 nr;				/* of the ioctl */
	u8 size;
	u8 len;				/* of the command */
	u8 clear_at, clear;		/* not the user's business */
	int (*issue)(u32 *cmd, unsigned int len);
	struct {
		u8 at;
		u8 table;
	} tables[6];
} isp_settings[] = {
	{ 0x03, 24, 28, 0, 0, HAL_ISP_BlackLevelGlobalOffset },
	{ 0x04, 20, 28, 0, 0, HAL_ISP_BadPixelCorrectSetup,
		{ { 12, BAD_PIXEL_HOT }, { 16, BAD_PIXEL_DARK } } },
	{ 0x05, 16, 20, 14, 3, HAL_ISP_CfaDomainLeakageFilterSetup },
	{ 0x06, 84, 88, 0, 0, HAL_ISP_CfaNoiseFilter },
	{ 0x07, 20, 24, 20, 4, HAL_ISP_RgbGainAdjustment },
	{ 0x08, 20, 24, 6, 2, HAL_ISP_VignetteCompensation,
		{ { 8, VIGNETTE_R }, { 12, VIGNETTE_GR }, { 16, VIGNETTE_GB },
		  { 20, VIGNETTE_B } } },
	{ 0x0b, 28, 32, 0, 0, HAL_ISP_RgbToYuvSetup },
	{ 0x0d, 28, 32, 0, 0, HAL_ISP_ChromaMedianFilter,
		{ { 12, CHROMA_MEDIAN } } },
	{ 0x0f, 76, 80, 32, 4, HAL_ISP_LumaSharpFir,
		{ { 36, FIR_COEFF1 }, { 40, FIR_COEFF2 }, { 44, FIR_CORING },
		  { 64, FIR_COEFF3 }, { 68, FIR_COEFF4 }, { 72, FIR_CORING2 } } },
	{ 0x10, 12, 16, 0, 0, HAL_ISP_LumaSharpenEdgeCtrl },
	{ 0x11, 20, 24, 0, 0, HAL_ISP_LumaSharpenBlendCtrl },
	{ 0x12, 28, 32, 0, 0, HAL_ISP_LumaSharpenLevelCtrl },
	{ 0x13, 16, 20, 0, 0, HAL_ISP_LumaSharpenMiscCtrl },
	{ 0x14, 8, 12, 0, 0, HAL_ISP_Dnr3dGmvSetup },
	{ 0x15, 8, 12, 0, 0, HAL_ISP_Dnr3dMvStabilizerSetup,
		{ { 8, MOTION_PATTERN } } },
	{ 0x19, 12, 16, 0, 0, HAL_ISP_AntiAliasingFilter },
	{ 0x1a, 20, 24, 0, 0, HAL_ISP_DigitalGainSetLevel },
	{ 0x1b, 16, 20, 0, 0, HAL_ISP_ZoomFactor },
	{ 0x1c, 20, 24, 6, 2, HAL_ISP_DemoasicFilter },
	{ 0x1d, 16, 20, 0, 0, HAL_ISP_SensorInputSetup },
};

static int isp_set(const struct isp_setting *s, const void __user *user)
{
	u8 cmd[88] __aligned(4) = { 0 };
	int i, ret;

	if (copy_from_user(cmd + 4, user, s->size))
		return -EFAULT;
	memset(cmd + s->clear_at, 0, s->clear);
	for (i = 0; i < ARRAY_SIZE(s->tables) && s->tables[i].at; i++) {
		if (s->tables[i].table >= FIR_COEFF3 &&
		    s->tables[i].table <= FIR_CORING2 && !isp.gk7102c)
			break;
		ret = isp_take(cmd, s->tables[i].at, s->tables[i].table,
			       *(void __user **)(cmd + s->tables[i].at));
		if (ret)
			return ret;
	}
	return s->issue((u32 *)cmd, s->len);
}

/* A table that is not there stays what it was. */
static int isp_set_color(const void __user *user)
{
	struct {
		u32 number;
		u32 reserved[4];
		u32 matrix, table3d;
		u32 no_tone;
		u32 tone;
		u32 reserved1;
	} cmd;
	int ret = 0;

	BUILD_BUG_ON(sizeof(cmd) != 40);
	if (copy_from_user(cmd.reserved, user, sizeof(cmd) - 4))
		return -EFAULT;
	if (cmd.no_tone == 1)
		cmd.tone = 0;
	else if (cmd.tone)
		ret = isp_take(&cmd, 32, COLOR_TONE, (void __user *)cmd.tone);
	else
		cmd.tone = isp_dsp_addr(isp.table[COLOR_TONE]);
	if (!ret && cmd.matrix)
		ret = isp_take(&cmd, 20, COLOR_MATRIX, (void __user *)cmd.matrix);
	if (!ret && cmd.table3d)
		ret = isp_take(&cmd, 24, COLOR_3D, (void __user *)cmd.table3d);
	if (ret)
		return ret;
	cmd.matrix = isp_dsp_addr(isp.table[COLOR_MATRIX]);
	cmd.table3d = isp_dsp_addr(isp.table[COLOR_3D]);
	return HAL_ISP_ColorCorrection((u32 *)&cmd, sizeof(cmd));
}

/* These three have their table inside the structure. */
static int isp_set_local_exposure(const void __user *user)
{
	u8 cmd[32] __aligned(4) = { 0 };

	if (copy_from_user(cmd + 4, user, 12) ||
	    isp_take(cmd, 16, EXPOSURE_GAIN, user + 12) ||
	    copy_from_user(cmd + 20, user + 524, 10))
		return -EFAULT;
	memset(cmd + 6, 0, 2);
	return HAL_ISP_LocalExposure((u32 *)cmd, sizeof(cmd));
}

static int isp_set_chroma_scale(const void __user *user)
{
	u8 cmd[32] __aligned(4) = { 0 };

	if (copy_from_user(cmd + 4, user, 20) ||
	    isp_take(cmd, 24, CHROMA_GAIN, user + 28) ||
	    copy_from_user(cmd + 28, user + 24, 4))
		return -EFAULT;
	return HAL_ISP_ChromaScale((u32 *)cmd, sizeof(cmd));
}

static int isp_set_sharpening(const void __user *user)
{
	u8 cmd[64] __aligned(4) = { 0 };

	if (copy_from_user(cmd + 4, user, 24) ||
	    isp_take(cmd, 28, LUMA_GAIN, user + 60) ||
	    copy_from_user(cmd + 32, user + 28, 4) ||
	    copy_from_user(cmd + 60, user + 56, 4))
		return -EFAULT;
	return HAL_ISP_LumaSharpening((u32 *)cmd, sizeof(cmd));
}

static int isp_set_statistics(const void __user *user)
{
	struct {
		u32 number;
		u16 on;
		u16 reserved;
		u32 rgb, rgb_end;
		u32 cfa, cfa_end;
		u8 windows[52];
	} cmd = { 0 };

	BUILD_BUG_ON(sizeof(cmd) != 76);
	if (copy_from_user(&cmd.on, user, 2) ||
	    copy_from_user(cmd.windows, user + 2, sizeof(cmd.windows)))
		return -EFAULT;
	cmd.rgb = isp_dsp_addr(isp.table[RGB]);
	cmd.rgb_end = cmd.rgb + RGB_RING - 1;
	cmd.cfa = isp_dsp_addr(isp.table[CFA]);
	cmd.cfa_end = cmd.cfa + CFA_RING - 1;
	return HAL_ISP_3aStatisticsSetup((u32 *)&cmd, sizeof(cmd));
}

static int isp_set_statistics_windows(const void __user *user)
{
	u32 cmd1[11], cmd2[11];

	if (copy_from_user(cmd1 + 1, user, 40) ||
	    copy_from_user(cmd2 + 1, user + 40, 40))
		return -EFAULT;
	HAL_ISP_3aStatisticsSetup1(cmd1, sizeof(cmd1));
	return HAL_ISP_3aStatisticsSetup2(cmd2, sizeof(cmd2));
}

static int isp_set_motion(const void __user *user)
{
	u8 cmd[32] __aligned(4) = { 0 };
	void __user *pattern;
	u32 size;

	if (copy_from_user(cmd + 4, user, 3) ||
	    get_user(pattern, (void __user * __user *)(user + 4)) ||
	    isp_take(cmd, 8, MOTION_PATTERN, pattern) ||
	    copy_from_user(cmd + 12, user + 8, 4) ||
	    copy_from_user(cmd + 20, user + 16, 10))
		return -EFAULT;
	size = *(u32 *)(cmd + 20);
	if (size > isp_sizes[MOTION].room - MOTION_TABLE_NOW)
		return -EINVAL;
	*(u32 *)(cmd + 16) = isp_dsp_addr(isp.table[MOTION] + MOTION_TABLE_NOW);
	/* the user has written it, in his mapping */
	gk_cache_clean_range(isp.table[MOTION] + MOTION_TABLE_NOW, size);
	return HAL_ISP_Dnr3dMvStabilizerNewSetup((u32 *)cmd, sizeof(cmd));
}

static int isp_set_block_denoise(const void __user *user)
{
	struct {
		u16 reserved;
		u16 b;
		u32 c;
		u16 a;
		u16 reserved1[3];
	} arg;
	struct {
		u32 number;
		u16 a;
		u16 b;
		u32 c;
		u32 unknown;
		u32 size;
		u32 motion;
	} cmd = { .unknown = 0x50300, .size = MOTION_TABLE };

	BUILD_BUG_ON(sizeof(arg) != 16 || sizeof(cmd) != 24);
	if (copy_from_user(&arg, user, sizeof(arg)))
		return -EFAULT;
	cmd.a = arg.a;
	cmd.b = arg.b;
	cmd.c = arg.c;
	cmd.motion = isp_dsp_addr(isp.table[MOTION]);
	return HAL_ISP_MblkDenoiseSetup((u32 *)&cmd, sizeof(cmd));
}

static int isp_set_fixed_pattern(const void __user *user)
{
	u32 cmd[12] = { 0 };

	if (copy_from_user(cmd + 1, user, 44))
		return -EFAULT;
	if (cmd[7] > FIXED_PATTERN_MAX)
		return -EPERM;
	if (!isp.fixed_pattern) {
		isp.fixed_pattern = kzalloc(FIXED_PATTERN_MAX,
					    GFP_KERNEL | __GFP_NOWARN);
		if (!isp.fixed_pattern)
			return -ENOMEM;
	}
	if (copy_from_user(isp.fixed_pattern, (void __user *)cmd[6], cmd[7]))
		return -EFAULT;
	gk_cache_clean_range(isp.fixed_pattern, cmd[7]);
	cmd[2] = cmd[3] = 0;
	cmd[6] = isp_dsp_addr(isp.fixed_pattern);
	cmd[8] = 3;
	cmd[9] = isp_dsp_addr(isp.table[FIXED_PATTERN_ZERO]);
	cmd[10] = cmd[11] = 0;
	return HAL_ISP_FixedPatternNoiseCorrect(cmd, sizeof(cmd));
}

/* ---- "VPS": four blocks the DSP keeps reading, and the user can read back ------- */

static const struct isp_block {
	u8 set, get;
	u8 number;
	u16 size;
	u16 size_gk7102c;
} isp_blocks[] = {
	{ 0x21, 0x22, 0, 20, 20 },
	{ 0x23, 0x24, 1, 288, 108 },
	{ 0x25, 0x28, 2, 36, 44 },		/* the head of the next */
	{ 0x26, 0x27, 2, 2188, 2700 },
	{ 0x2a, 0x2b, 3, 1088, 1088 },
};

static int isp_block(const struct isp_block *b, bool set, void __user *user)
{
	void *block = isp.table[VPS0 + b->number];
	u32 size = isp.gk7102c ? b->size_gk7102c : b->size;
	struct {
		u32 number;
		u32 on;
		u8 changed[4];
		u32 block[4];
	} cmd = { .on = 1 };

	BUILD_BUG_ON(sizeof(cmd) != 28);
	if (!set)
		return copy_to_user(user, block, size) ? -EFAULT : 0;
	if (copy_from_user(block, user, size))
		return -EFAULT;
	gk_cache_clean_range(block, size);
	cmd.changed[b->number] = 1;
	cmd.block[b->number] = isp_dsp_addr(block);
	return HAL_ISP_VpsParameterSetup((u32 *)&cmd, sizeof(cmd));
}

/* What the blocks are before anybody sets them; 1280x720 and no effect. */
#define SIZE_720P	(720 << 16 | 1280)

static void isp_default_blocks(void)
{
	static const u32 vps0[] = { 0x1110, 0x1001, 0x1001, 0x1001 };
	static const u32 vps1[] = {
		15, SIZE_720P, 0x0a0a0a14, 0, 0x7070, 0x0700, 0x7070, 0,
		0x3004, 0x400c, 0x501c, 0x3000,
	};
	static const u32 vps1_gk7102c[] = {
		15, SIZE_720P, 0x0a0a0a14, 0, 0x3030, 0x0300, 0x3030, 0,
		0x33333333, 0x11111111, 0x6018, 0x5008,
		0x0a0a0a14, 0, 0x3030, 0x0300, 0x3030, 0,
		0x11111111, 0x11111111, 0x3004, 0x400c,
	};
	static const u32 vps2[] = {
		0x0040003f, 0x00073324, SIZE_720P, 6000 << 16 | 6000,
		~0, ~0, ~0, ~0, ~0,
	};
	static const u32 vps3[] = {
		0x00671ecf, SIZE_720P, 0x080814b4, 0x0010101e, 0x4000028f,
	};
	void *p = isp.table[VPS2];

	memcpy(isp.table[VPS0], vps0, sizeof(vps0));
	memcpy(isp.table[VPS3], vps3, sizeof(vps3));
	memcpy(p, vps2, sizeof(vps2));
	memset(p + 64, 0x80, 1024);
	if (isp.gk7102c) {
		memcpy(isp.table[VPS1], vps1_gk7102c, sizeof(vps1_gk7102c));
		*(u32 *)(p + 36) = 0x00ff0196;
		*(u32 *)(p + 40) = 6000;
		memset(p + 1088, 0x10, 256);
		memset(p + 1408, 0x80, 1024);
	} else {
		memcpy(isp.table[VPS1], vps1, sizeof(vps1));
		memset(p + 1152, 0x80, 1024);
	}
}

/* ---- statistics --------------------------------------------------------------------- */

static void *isp_virt(u32 addr)
{
	return (void *)gk_phys_to_virt(DSP_PHYS(addr));
}

/* The DSP has gone on to "addr", so what it was at is complete. */
static int isp_next(void **next, void **done, u32 addr)
{
	unsigned long flags;

	spin_lock_irqsave(&isp.lock, flags);
	*done = addr ? *next : NULL;
	if (addr)
		*next = isp_virt(addr);
	spin_unlock_irqrestore(&isp.lock, flags);
	return addr ? 0 : -EPERM;
}

int ISP_RGB_PtrSet(u32 addr)
{
	return isp_next(&isp.rgb_next, &isp.rgb, addr);
}

int ISP_CFA_PtrSet(u32 addr)
{
	return isp_next(&isp.cfa_next, &isp.cfa, addr);
}

int ISP_HISTOGRAM_PtrSet(u32 addr, u32 count)
{
	unsigned long flags;

	spin_lock_irqsave(&isp.lock, flags);
	isp.histogram = addr ? isp_virt(addr) : NULL;
	if (addr)
		isp.histogram_count = count;
	spin_unlock_irqrestore(&isp.lock, flags);
	return addr ? 0 : -EPERM;
}

int ISP_STATISTIC_Ready(void)
{
	if (isp.frames++ >= isp.period) {
		complete(&isp.ready);
		isp.frames = 0;
	}
	return 0;
}

void ISP_MainBufferSet(u32 width, u32 height)
{
	isp.width = width;
	isp.height = height;
}

static int isp_give_cfa_slice(u8 *cfa, void __user *user)
{
	u8 slice = cfa[CFA_SLICE];

	if (slice >= CFA_SLICES ||
	    copy_to_user(user + slice * CFA_SIZE, cfa, CFA_SIZE))
		return -EFAULT;
	return 0;
}

static int isp_give_cfa(struct vi_state *vi, u8 *cfa, void __user *user)
{
	u8 *next = cfa + CFA_SIZE;
	int ret;

	gk_cache_inv_range(cfa, CFA_SIZE);
	if (!vi->slices) {
		cfa[CFA_COUNT] = 1;
		return copy_to_user(user, cfa, CFA_SIZE) ? -EFAULT : 0;
	}
	if (next >= (u8 *)isp.table[CFA] + CFA_RING)
		next = isp.table[CFA];
	gk_cache_inv_range(next, CFA_SIZE);
	ret = isp_give_cfa_slice(cfa, user);
	return ret ? ret : isp_give_cfa_slice(next, user);
}

/* Of a 2048x1536 picture two pieces of it, which is what libimage expects. */
static int isp_give_histogram(void *histogram, u32 count, void __user *user)
{
	if (put_user(count, (u32 __user *)user))
		return -EFAULT;
	user += 4;
	if (isp.width != 2048 || isp.height != 1536) {
		gk_cache_inv_range(histogram, 4 * count);
		return copy_to_user(user, histogram, 4 * count) ? -EFAULT : 0;
	}
	gk_cache_inv_range(histogram, 1540 * count);
	if (copy_to_user(user, histogram, 2 * count) ||
	    copy_to_user(user + 2 * count, histogram + 1538 * count, 2 * count))
		return -EFAULT;
	return 0;
}

/* Wait for a frame's statistics. */
static int isp_get_statistics(struct media_file *file, void __user *user)
{
	struct {
		u8 __user *rgb_there, *cfa_there, *histogram_there;
		void __user *rgb, *cfa, *histogram;
	} to;
	struct vi_state *vi = file->sub->vi;
	void *rgb, *cfa, *histogram;
	unsigned long flags;
	u32 count;
	int ret;

	if (copy_from_user(&to, user, sizeof(to)))
		return -EFAULT;
	if (!to.rgb_there || !to.cfa_there || !to.histogram_there ||
	    !to.rgb || !to.cfa || !to.histogram)
		return -EFAULT;
	if (put_user(0, to.rgb_there) || put_user(0, to.cfa_there) ||
	    put_user(0, to.histogram_there))
		return -EFAULT;

	INIT_COMPLETION(isp.ready);
	mutex_unlock(file->lock);
	ret = wait_for_completion_interruptible(&isp.ready);
	mutex_lock(file->lock);
	if (ret)
		return -EINTR;

	spin_lock_irqsave(&isp.lock, flags);
	rgb = isp.rgb;
	cfa = isp.cfa;
	histogram = isp.histogram;
	count = isp.histogram_count;
	spin_unlock_irqrestore(&isp.lock, flags);

	if (rgb) {
		gk_cache_inv_range(rgb, RGB_SIZE);
		if (copy_to_user(to.rgb, rgb, RGB_SIZE) ||
		    put_user(1, to.rgb_there))
			return -EFAULT;
	}
	if (cfa && (isp_give_cfa(vi, cfa, to.cfa) || put_user(1, to.cfa_there)))
		return -EFAULT;
	if (histogram && vi->info->cap.info[INFO_HISTOGRAM] == INFO_HISTOGRAM_ON &&
	    (isp_give_histogram(histogram, count, to.histogram) ||
	     put_user(1, to.histogram_there)))
		return -EFAULT;
	return 0;
}

/* ---- /dev/gk_video -------------------------------------------------------------------- */

int ISP_Ioctl(struct media_file *file, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;
	u32 noise_filter[2] = { 0, arg };
	int i;

	switch (cmd) {
	case 0x80047001:
		return isp_get_statistics(file, user);
	case 0x8004701f:		/* do not let a reader wait any longer */
		isp.frames = 0xffff;
		return ISP_STATISTIC_Ready();
	case 0x80047020:
		isp.period = arg;
		return 0;
	case 0x4004701e:
		return isp_set_fixed_pattern(user);
	}
	if (cmd >> 8 != 0x400470)
		return -ENOIOCTLCMD;

	switch (file->sub->vi->running) {
	case MEDIA_PREVIEW: case MEDIA_ENCODING:
	case 7: case 8: case 9:		/* the decoder's */
		break;
	default:
		return -EPERM;
	}
	switch (cmd & 0xff) {
	case 0x00:
		return isp_set_statistics(user);
	case 0x02:
		return HAL_ISP_NoiseFilterSetup(noise_filter,
						sizeof(noise_filter));
	case 0x09:
		return isp_set_local_exposure(user);
	case 0x0a:
		return isp_set_color(user);
	case 0x0c:
		return isp_set_chroma_scale(user);
	case 0x0e:
		return isp_set_sharpening(user);
	case 0x16:
		return isp_set_motion(user);
	case 0x17:
		return isp_set_block_denoise(user);
	case 0x18:
		return isp_set_statistics_windows(user);
	}
	for (i = 0; i < ARRAY_SIZE(isp_settings); i++)
		if (isp_settings[i].nr == (cmd & 0xff))
			return isp_set(&isp_settings[i], user);
	for (i = 0; i < ARRAY_SIZE(isp_blocks); i++)
		if (isp_blocks[i].set == (cmd & 0xff) ||
		    isp_blocks[i].get == (cmd & 0xff))
			return isp_block(&isp_blocks[i],
					 isp_blocks[i].set == (cmd & 0xff), user);
	return -ENOIOCTLCMD;
}

int gk_get_idx_tabs_mem(struct isp_motion_memory *mem)
{
	mem->virt[0] = isp.table[MOTION];
	mem->virt[1] = isp.table[MOTION] + MOTION_SIZE;
	mem->phys[0] = virt_to_phys(mem->virt[0]);
	mem->phys[1] = virt_to_phys(mem->virt[1]);
	mem->size = MOTION_SIZE;
	return 0;
}

/* ---- start and stop ---------------------------------------------------------------------- */

void ISP_Exit(void)
{
	int i;

	for (i = 0; i < TABLES; i++) {
		kfree(isp.table[i]);
		isp.table[i] = NULL;
	}
	kfree(isp.fixed_pattern);
	isp.fixed_pattern = NULL;
}

int ISP_Init(void)
{
	int i;

	switch (SYS_Get_ChipID()) {
	case CHIP_GK7102C: case CHIP_GK7102C_A: case CHIP_GK7102C_T: case 9:
		isp.gk7102c = true;
		break;
	default:
		isp.gk7102c = false;
	}
	for (i = NO_TABLE + 1; i < TABLES; i++) {
		isp.table[i] = kzalloc(isp_sizes[i].room, GFP_KERNEL);
		if (!isp.table[i]) {
			ISP_Exit();
			return -ENOMEM;
		}
	}
	isp.rgb_next = isp.table[RGB];
	isp.cfa_next = isp.table[CFA];
	memset(isp.table[MOTION], 22, 11);	/* as the SDK has it */
	isp_default_blocks();
	for (i = NO_TABLE + 1; i < TABLES; i++)
		gk_cache_clean_range(isp.table[i], isp_sizes[i].room);
	return 0;
}
