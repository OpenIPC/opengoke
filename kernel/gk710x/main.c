// SPDX-License-Identifier: GPL-2.0-only
/*
 * media.ko for the Goke GK710x: /dev/gk_video, with the same ioctls as the
 * SDK's module, and /dev/gk_fw. hal.ko talks to the DSP for it, and the
 * sensor's module to the sensor.
 */
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/mman.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <mach/hardware.h>

#include "hal.h"
#include "media.h"

/* load_goke makes the nodes with these numbers */
#define VIDEO_DEV		MKDEV(248, 0)
#define DEVICES			2		/* gk_video, gk_fw */

struct media media = {
	.lock = __MUTEX_INITIALIZER(media.lock),
	.state = MEDIA_NEW,
};

static struct cdev video_cdev, fw_cdev;

/* ---- the DSP's memory for the user ------------------------------------------------------- */

static int media_memory(enum media_map_id id, u32 *phys, u32 *size)
{
	struct isp_motion_memory motion;

	switch (id) {
	case MAP_BITS:
		*phys = media.memory.bits;
		*size = media.memory.bits_size;
		return 0;
	case MAP_DSP:
		*phys = media.memory.dsp;
		*size = media.memory.dsp_size;
		return 0;
	case MAP_OVERLAY:
		*phys = media.memory.overlay;
		*size = OVERLAY_MEMORY;
		return 0;
	case MAP_ROI:
		*phys = virt_to_phys(media.memory.roi[0]);
		*size = MEDIA_STREAMS * ROI_SIZE;
		return 0;
	case MAP_MOTION:
		gk_get_idx_tabs_mem(&motion);
		*phys = motion.phys[0];
		*size = motion.size;
		return 0;
	default:
		return -EINVAL;
	}
}

/*
 * The mapping is made for the user. "twice": the same memory once more behind
 * it, so that a picture which wraps around is in one piece.
 */
static int media_map(struct media_file *file, enum media_map_id id, bool twice,
		     void __user *user)
{
	struct media_map *map = &file->map[id];
	struct {
		unsigned long start;
		u32 size;
	} reply;
	unsigned long start;
	u32 phys, size;
	int ret;

	if (!map->users) {
		ret = media_memory(id, &phys, &size);
		if (ret)
			return ret;
		size = PAGE_ALIGN(size) << twice;
		file->mapping = id;
		down_write(&current->mm->mmap_sem);
		start = do_mmap(file->file, 0, size, PROT_READ | PROT_WRITE,
				MAP_SHARED, 0);
		up_write(&current->mm->mmap_sem);
		file->mapping = MAP_NONE;
		if (IS_ERR_VALUE(start))
			return start;
		map->start = start;
		map->end = start + size;
	}
	map->users++;
	reply.start = map->start;
	reply.size = map->end - map->start;
	return copy_to_user(user, &reply, sizeof(reply)) ? -EFAULT : 0;
}

static int media_unmap(struct media_file *file, enum media_map_id id)
{
	struct media_map *map = &file->map[id];
	int ret;

	if (!map->users)
		return -EINVAL;
	if (map->users > 1) {
		map->users--;
		return 0;
	}
	down_write(&current->mm->mmap_sem);
	ret = do_munmap(current->mm, map->start, map->end - map->start);
	up_write(&current->mm->mmap_sem);
	if (!ret)
		memset(map, 0, sizeof(*map));
	return ret;
}

/* The user sees one piece. They are four, which are easier to get. */
static int media_mmap_roi(struct vm_area_struct *vma)
{
	int i, ret = 0;

	for (i = 0; !ret && i < MEDIA_STREAMS; i++)
		ret = remap_pfn_range(vma, vma->vm_start + i * ROI_SIZE,
				      virt_to_phys(media.memory.roi[i]) >> PAGE_SHIFT,
				      ROI_SIZE, vma->vm_page_prot);
	return ret ? -ENOMEM : 0;
}

static int media_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct media_file *file = f->private_data;
	unsigned long len = vma->vm_end - vma->vm_start;
	u32 phys, size;
	int ret;

	/* by media_map(), which holds media.lock */
	if (file->mapping == MAP_NONE)
		return -EPERM;
	ret = media_memory(file->mapping, &phys, &size);
	if (ret)
		return ret;
	size = PAGE_ALIGN(size);
	if (len != size && len != 2 * size)
		return -EINVAL;
	if (file->mapping == MAP_ROI)
		return media_mmap_roi(vma);
	ret = remap_pfn_range(vma, vma->vm_start, phys >> PAGE_SHIFT, size,
			      vma->vm_page_prot);
	if (!ret && len != size)
		ret = remap_pfn_range(vma, vma->vm_start + size,
				      phys >> PAGE_SHIFT, size,
				      vma->vm_page_prot);
	return ret ? -ENOMEM : 0;
}

static int media_memory_ioctl(struct media_file *file, unsigned int cmd,
			      void __user *user)
{
	const struct media_map *bits = &file->map[MAP_BITS];
	const struct media_map *dsp = &file->map[MAP_DSP];
	struct {
		struct {
			unsigned long start;
			u32 size;
		} bits, decoder, dsp;
	} maps;

	switch (cmd) {
	case 0x80046d00:
		maps.bits.start = bits->start;
		maps.bits.size = bits->end - bits->start;
		maps.decoder = maps.bits;
		maps.dsp.start = dsp->start;
		maps.dsp.size = dsp->end - dsp->start;
		return copy_to_user(user, &maps, sizeof(maps)) ? -EFAULT : 0;
	case 0x80046d02:
	case 0x40046d03:
		return media_map(file, MAP_BITS, false, user);
	case 0x80046d05:
	case 0x80046d06:
		return media_map(file, MAP_BITS, true, user);
	case 0x80046d04:
		return media_map(file, MAP_DSP, false, user);
	case 0x80046d10:
		return media_map(file, MAP_OVERLAY, false, user);
	case 0x80046d29:
		return media_map(file, MAP_ROI, false, user);
	case 0x80046d37:
		return media_map(file, MAP_MOTION, false, user);
	case 0x6d08:
		return media_unmap(file, MAP_DSP);
	case 0x6d09:
	case 0x6d0a:
		return media_unmap(file, MAP_BITS);
	case 0x6d18:
		return media_unmap(file, MAP_OVERLAY);
	case 0x6d2a:
		return media_unmap(file, MAP_ROI);
	case 0x6d38:
		return media_unmap(file, MAP_MOTION);
	}
	return -ENOIOCTLCMD;
}

/* ---- /dev/gk_video ------------------------------------------------------------------------- */

static long media_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct media_file *file = f->private_data;
	long ret;

	mutex_lock(&media.lock);
	switch (cmd >> 8 & 0xff) {
	case 'a':
		ret = system_motion_ioctl(file, cmd, (void __user *)arg);
		break;
	case 'e':
		ret = venc_ioctl(file, cmd, arg);
		break;
	case 'i':
		ret = VI_ADAPTER_Ioctl(cmd, arg);
		break;
	case 'm':
		ret = media_memory_ioctl(file, cmd, (void __user *)arg);
		break;
	case 'o':
		ret = REGION_OVERLAY_Ioctl(file, cmd, arg);
		break;
	case 'p':
		ret = ISP_Ioctl(cmd, arg);
		break;
	case 's':
		ret = VI_SOURCE_Ioctl(cmd, arg);
		break;
	case 'v':
		ret = system_ioctl(cmd, arg);
		break;
	default:
		ret = -ENOIOCTLCMD;
	}
	mutex_unlock(&media.lock);
	return ret;
}

static int media_open(struct inode *inode, struct file *f)
{
	struct media_file *file = kzalloc(sizeof(*file), GFP_KERNEL);

	if (!file)
		return -ENOMEM;
	file->file = f;
	f->private_data = file;
	return 0;
}

static int media_release(struct inode *inode, struct file *f)
{
	kfree(f->private_data);
	return 0;
}

static const struct file_operations media_fops = {
	.owner = THIS_MODULE,
	.open = media_open,
	.release = media_release,
	.unlocked_ioctl = media_ioctl,
	.mmap = media_mmap,
};

/* ---- /dev/gk_fw: the DSP's firmware --------------------------------------------------------- */

/*
 * The SDK's tool copies the firmware into the DSP's memory through mmap(), and
 * its module decrypts it there. hal.ko has loaded it already, from a file.
 */
static long fw_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;

	switch (cmd) {
	case 0x80047600:
		return copy_to_user(user, HAL_Get_FwInfo(),
				    sizeof(struct fw_info)) ? -EFAULT : 0;
	case 0x80047601:
		return copy_to_user(user, HAL_DSP_GetFwVersion(),
				    FW_VERSION_SIZE) ? -EFAULT : 0;
	case 0x40047602:
		return HAL_Get_FwInfo()->loaded ? 0 : -ENODATA;
	}
	return -ENOIOCTLCMD;
}

static const struct file_operations fw_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = fw_ioctl,
};

/* ---- the module ------------------------------------------------------------------------------- */

static int __init media_add_devices(void)
{
	int ret = register_chrdev_region(VIDEO_DEV, DEVICES, "gk_video");

	if (ret)
		return ret;
	cdev_init(&video_cdev, &media_fops);
	video_cdev.owner = THIS_MODULE;
	ret = cdev_add(&video_cdev, VIDEO_DEV, 1);
	if (ret)
		goto fail_region;
	cdev_init(&fw_cdev, &fw_fops);
	fw_cdev.owner = THIS_MODULE;
	ret = cdev_add(&fw_cdev, VIDEO_DEV + 1, 1);
	if (ret)
		goto fail_cdev;
	return 0;
fail_cdev:
	cdev_del(&video_cdev);
fail_region:
	unregister_chrdev_region(VIDEO_DEV, DEVICES);
	return ret;
}

/*
 * Memory that the DSP knows. A GK7101's goes on when the modules are unloaded, and
 * with it the memory: nothing is freed then, and the next media.ko finds it all
 * in the record that hal.ko has for it.
 */
struct memory_record *dsp_memory;
static bool returned;

static int dsp_memory_init(void)
{
	if (system_dsp_stays())
		dsp_memory = HAL_DSP_GetLeft();
	returned = dsp_memory;
	if (!returned)
		dsp_memory = kzalloc(sizeof(*dsp_memory), GFP_KERNEL);
	return dsp_memory ? 0 : -ENOMEM;
}

static void dsp_memory_exit(void)
{
	if (!system_dsp_stays())
		kfree(dsp_memory);
	dsp_memory = NULL;
}

/* Zeroes, as from kzalloc(). Not less than 512 bytes: dsp_zalloc(). */
void *dsp_memory_get(unsigned int piece, u32 size)
{
	void *p = dsp_memory->piece[piece].at;

	size = max_t(u32, size, 512);
	if (p && dsp_memory->piece[piece].size == size) {
		memset(p, 0, size);	/* the DSP is idle */
		return p;
	}
	p = kzalloc(size, GFP_KERNEL | __GFP_NOWARN);
	dsp_memory->piece[piece].at = p;
	dsp_memory->piece[piece].size = size;
	return p;
}

void dsp_memory_put(unsigned int piece)
{
	if (system_dsp_stays())
		return;
	kfree(dsp_memory->piece[piece].at);
	dsp_memory->piece[piece].at = NULL;
}

static void *overlay_pages;	/* or NULL: a part of the encoder's buffer */

/*
 * A camera that has run for a while may not have 1 MiB in one piece, which
 * the DSP needs (OpenIPC/firmware#3468). The encoder's buffer is outside of
 * Linux's memory and there always, and does with half of its 2 MiB.
 */
static int __init overlay_init(void)
{
	/* the DSP was told once how large the encoder's buffer is */
	if (!returned || dsp_memory->piece[MEMORY_OVERLAY].at)
		overlay_pages = dsp_memory_get(MEMORY_OVERLAY, OVERLAY_MEMORY);
	if (overlay_pages) {
		media.memory.overlay = virt_to_phys(overlay_pages);
		return 0;
	}
	if (media.memory.bits_size < 2 * OVERLAY_MEMORY)
		return -ENOMEM;
	media.memory.bits_size -= OVERLAY_MEMORY;
	media.memory.overlay = media.memory.bits + media.memory.bits_size;
	pr_info("media: no free 1 MiB, the overlays take it from the encoder's buffer\n");
	return 0;
}

static int __init media_init(void)
{
	int ret;

	media.memory.bits = get_bsbmem_phys();
	media.memory.bits_size = get_bsbmem_size();
	media.memory.dsp = get_dspmem_phys();
	media.memory.dsp_size = get_dspmem_size();
	memset((void *)get_bsbmem_virt(), 0, media.memory.bits_size);
	system_find_chip();
	ret = dsp_memory_init();
	if (ret)
		return ret;
	ret = overlay_init();
	if (ret)
		goto fail_memory;
	ret = ISP_Init();
	if (ret)
		goto fail_overlay;
	ret = VI_Init();
	if (ret)
		goto fail_isp;
	ret = venc_init();
	if (ret)
		goto fail_vi;
	ret = GK_DSP_LogInit();
	if (ret)
		goto fail_venc;
	ret = system_init();
	if (ret)
		goto fail_log;
	ret = media_add_devices();
	if (ret)
		goto fail_system;
	return 0;
fail_system:
	system_exit();
fail_log:
	GK_DSP_LogExit();
fail_venc:
	venc_exit();
fail_vi:
	VI_Exit();
fail_isp:
	ISP_Exit();
fail_overlay:
	dsp_memory_put(MEMORY_OVERLAY);
fail_memory:
	dsp_memory_exit();
	return ret;
}
module_init(media_init);

static void __exit media_exit(void)
{
	cdev_del(&fw_cdev);
	cdev_del(&video_cdev);
	unregister_chrdev_region(VIDEO_DEV, DEVICES);
	system_exit();
	GK_DSP_LogExit();
	venc_exit();
	VI_Exit();
	ISP_Exit();
	dsp_memory_put(MEMORY_OVERLAY);
	dsp_memory_exit();
}
module_exit(media_exit);

MODULE_DESCRIPTION("Goke GK710x video: input, image processing, encoder");
MODULE_LICENSE("GPL");
