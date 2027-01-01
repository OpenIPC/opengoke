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

/* what each stream has */
static struct overlay overlays[MEDIA_STREAMS] = { { 1 }, { 2 }, { 4 }, { 8 } };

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

static bool overlay_area_valid(const struct media_map *map,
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
	       a->picture >= map->start &&
	       a->picture <= map->end &&
	       size <= map->end - a->picture;
}

static int overlay_set(struct media_file *file, const void __user *user)
{
	const struct media_map *map = &file->map[MAP_OVERLAY];
	struct overlay_cmd cmd = { 0 };
	const u32 memory = DSP_ADDR(virt_to_phys(media.memory.overlay));
	struct overlay overlay;
	int i, n = 0, stream;
	u32 clut;

	BUILD_BUG_ON(sizeof(overlay) != 80);
	BUILD_BUG_ON(sizeof(cmd) != 64);

	if (copy_from_user(&overlay, user, sizeof(overlay)))
		return -EFAULT;
	if (!map->start)
		return -EAGAIN;
	stream = overlay_stream(overlay.streams);
	if (stream < 0)
		return stream;

	cmd.stream = stream;
	cmd.mixer = MIXER;
	cmd.interlaced = media.info.cap.format == VI_INTERLACED;

	for (i = 0; overlay.on && i < OVERLAY_AREAS; i++) {
		const struct overlay_area *a = &overlay.area[i];

		if (!a->on)
			continue;
		if (!overlay_area_valid(map, &venc_streams[stream], a))
			return -EINVAL;
		clut = a->clut * CLUT_SIZE;
		cmd.clut[n] = memory + clut;
		cmd.picture[n] = memory + a->picture - map->start;
		cmd.pitch[n] = a->pitch;
		cmd.x[n] = a->x;
		cmd.y[n] = a->y;
		cmd.width[n] = a->width;
		cmd.height[n] = a->height;
		n++;
		gk_cache_clean_range((void *)(a->picture & ~31),
				     (a->picture & 31) + a->pitch * a->height);
		gk_cache_clean_range((void *)map->start + clut,
				     CLUT_SIZE);
	}
	if (!system_active())
		return -EAGAIN;		/* hal.ko has no place for the command */
	cmd.on = !!overlay.on;
	cmd.areas = n;
	HAL_DSP_Write(DSP_OVERLAY, &cmd);
	overlays[stream] = overlay;
	return 0;
}

/* The user says which stream's in the first word of it. */
static int overlay_get(void __user *user)
{
	u32 streams;
	int stream;

	if (get_user(streams, (u32 __user *)user))
		return -EFAULT;
	stream = overlay_stream(streams);
	if (stream < 0)
		return stream;
	if (copy_to_user(user, &overlays[stream], sizeof(overlays[stream])))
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
		return overlay_get((void __user *)arg);
	}
	return -ENOIOCTLCMD;
}
