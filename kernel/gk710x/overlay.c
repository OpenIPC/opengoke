// SPDX-License-Identifier: GPL-2.0-only
/*
 * Overlays: up to three pictures of 256 colours on each stream. The user draws
 * them, and their colour tables, into memory that he has mapped; the DSP gets
 * told where.
 */
#include <linux/module.h>
#include <linux/uaccess.h>
#include <mach/hardware.h>
#include <plat/cache.h>

#include "hal.h"
#include "media.h"

#define DSP_OVERLAY		0x80007		/* HAL_DSP_Write() */

#define CLUTS			16		/* at the start of the memory */
#define CLUT_SIZE		1024
#define WIDTH_MAX		2560

/* struct vi_capability.info: 1 if the sensor is interlaced */
#define INFO_FORMAT		8

struct overlay_cmd {
	u32 stream;
	u16 mixer;
	u8 on;
	u8 areas;
	u32 clut[OVERLAY_AREAS];
	u32 picture[OVERLAY_AREAS];
	u16 pitch[OVERLAY_AREAS];
	u16 x[OVERLAY_AREAS];
	u16 y[OVERLAY_AREAS];
	u16 width[OVERLAY_AREAS];
	u16 height[OVERLAY_AREAS];
	u8 interlaced;
	u8 reserved;
};

/* The stream's number, from its bit. */
static int overlay_stream(u32 streams)
{
	int i;

	for (i = 0; i < MEDIA_STREAMS; i++)
		if (streams == 1 << i)
			return i;
	return -EINVAL;
}

static bool overlay_area_valid(const struct media_file *file,
			       const struct media_stream *stream,
			       const struct overlay_area *a)
{
	u32 size = a->pitch * a->height;

	return a->clut < CLUTS &&
	       a->width && a->height && a->pitch >= a->width &&
	       a->width <= WIDTH_MAX &&
	       !(a->x & 1) && !(a->y & 3) &&
	       !(a->width & 1) && !(a->height & 3) &&
	       a->x + a->width <= stream->width &&
	       a->y + a->height <= stream->height &&
	       a->picture >= file->overlay_start &&
	       a->picture <= file->overlay_end &&
	       size <= file->overlay_end - a->picture;
}

static int overlay_set(struct media_file *file, const void __user *user)
{
	struct media_subsystems *sub = file->sub;
	struct media_encoder *encoder = sub->encoder;
	struct overlay_cmd cmd = { 0 };
	struct overlay overlay;
	int i, n = 0, stream;
	u32 clut;

	BUILD_BUG_ON(sizeof(overlay) != 80);
	BUILD_BUG_ON(sizeof(cmd) != 64);

	if (!encoder)
		return -EAGAIN;
	if (copy_from_user(&overlay, user, sizeof(overlay)))
		return -EFAULT;
	if (!file->overlay_start || !sub->memory)
		return -EAGAIN;
	stream = overlay_stream(overlay.streams);
	if (stream < 0 || !sub->overlay[stream])
		return -EINVAL;

	if (encoder->config->mixer[0] == 1)
		cmd.mixer = 0;
	else if (encoder->config->mixer[1] == 1)
		cmd.mixer = 1;
	else
		return -EINVAL;
	cmd.stream = stream;
	cmd.interlaced = sub->vi->info->cap.info[INFO_FORMAT] == 1;

	for (i = 0; overlay.on && i < OVERLAY_AREAS; i++) {
		const struct overlay_area *a = &overlay.area[i];

		if (!a->on)
			continue;
		if (!overlay_area_valid(file, &encoder->stream[stream], a))
			return -EINVAL;
		clut = a->clut * CLUT_SIZE;
		cmd.clut[n] = DSP_ADDR(sub->memory->overlay + clut);
		cmd.picture[n] = DSP_ADDR(sub->memory->overlay + a->picture -
					  file->overlay_start);
		cmd.pitch[n] = a->pitch;
		cmd.x[n] = a->x;
		cmd.y[n] = a->y;
		cmd.width[n] = a->width;
		cmd.height[n] = a->height;
		n++;
		gk_cache_clean_range((void *)(a->picture & ~31),
				     (a->picture & 31) + a->pitch * a->height);
		gk_cache_clean_range((void *)file->overlay_start + clut,
				     CLUT_SIZE);
	}
	cmd.on = !!overlay.on;
	cmd.areas = n;
	HAL_DSP_Write(DSP_OVERLAY, &cmd);
	*sub->overlay[stream] = overlay;
	return 0;
}

/* The user says which stream's in the first word of it. */
static int overlay_get(struct media_subsystems *sub, void __user *user)
{
	u32 streams;
	int stream;

	if (get_user(streams, (u32 __user *)user))
		return -EFAULT;
	stream = overlay_stream(streams);
	if (stream < 0 || !sub->overlay[stream])
		return -EINVAL;
	if (copy_to_user(user, sub->overlay[stream], sizeof(struct overlay)))
		return -EFAULT;
	return 0;
}

int REGION_OVERLAY_Ioctl(struct media_file *file, unsigned int cmd,
			 unsigned long arg)
{
	switch (cmd) {
	case 0x40046f00:
		return overlay_set(file, (void __user *)arg);
	case 0xc0046f01:
		return overlay_get(file->sub, (void __user *)arg);
	}
	return -ENOIOCTLCMD;
}
