// SPDX-License-Identifier: GPL-2.0-only
/*
 * The DSP firmware: put gk_fw.bin where the DSP runs it from.
 *
 * The SDK has userspace copy the file into DSP memory and media.ko decrypt
 * and inflate it there, for which media.ko wants physically contiguous
 * buffers of 1 MiB and 512 KiB -- on a camera with 36 MiB for Linux, after
 * boot, there often are none (OpenIPC/firmware#3468). Here the file is read a page at a
 * time and inflated straight into DSP memory, with 42 KiB of vmalloc on the
 * side. That happens when the module is inserted; the streamer then finds
 * the firmware loaded and does not ask media.ko for it.
 *
 * The firmware is the vendor's and encrypted. Neither it nor its key is part
 * of this source: tools/fw-key.py reads the key from the SDK's media.ko, and
 * it is given as fw_key=. Without it, or if loading fails, media.ko loads the
 * firmware as before.
 */
#include <linux/crypto.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/vmalloc.h>
#include <linux/zlib.h>
#include <mach/hardware.h>
#include <plat/cache.h>

#include "hal.h"

static char *fw_path = "/lib/firmware/gk_fw.bin";
module_param(fw_path, charp, 0);
MODULE_PARM_DESC(fw_path, "DSP firmware file");
static char *fw_key;
module_param(fw_key, charp, 0);
MODULE_PARM_DESC(fw_key, "its DES key, 16 hex digits; media.ko loads the firmware if not given");

/*
 * gk_fw.bin: FILE_MAGIC in 16 bytes, then the sections, in hal_fw's order.
 * The magic borrows bzip2's, but the sections are zlib streams.
 */
#define FILE_MAGIC	"GOKEIPC_BZh91AY"
#define FILE_HEADER	16

struct fw_section {
	char chip[8];			/* "GK7101" whatever the chip */
	char name[8];
	__le32 version;
	__le32 size;			/* in the file, with this header */
	__le32 inflated;
	__le32 deflated;
};

struct fw_info hal_fw = {
	.size = FW_SIZE,
	.sections = 3,
	.section = {
		{ .offset = 0 },			/* FW_MAIN */
		{ .offset = PPM_FW_HW - PPM_FW },	/* FW_HW */
		{ .offset = PPM_INIT_DATA - PPM_FW },	/* FW_DE */
	},
};

/* The thousands of a version say which chips it is for; as in libadi. */
static bool version_fits(u32 version, int chip)
{
	switch (chip) {
	case CHIP_GK7101:
		return version / 1000 == 6;
	case CHIP_GK7101S:
	case CHIP_GK7102S:
		return version / 1000 == 3;
	case CHIP_GK7102C:
	case CHIP_GK7102C_T:
		return version / 1000 == 5;
	case CHIP_GK7102C_A:
		return version / 1000 == 7;
	}
	return false;
}

static int read_at(struct file *f, loff_t pos, void *buf, size_t len)
{
	int n = kernel_read(f, pos, buf, len);

	return n == len ? 0 : n < 0 ? n : -EIO;
}

static int inflate_section(struct file *f, loff_t pos, u32 stored,
			   struct crypto_cipher *des, z_stream *z, u8 *page)
{
	int ret = zlib_inflateInit2(z, MAX_WBITS);

	while (ret == Z_OK && stored) {
		u32 n = min_t(u32, stored, PAGE_SIZE), i;

		ret = read_at(f, pos, page, n);
		if (ret)
			return ret;
		for (i = 0; i < n; i += 8)
			crypto_cipher_decrypt_one(des, page + i, page + i);
		pos += n;
		stored -= n;
		z->next_in = page;
		z->avail_in = n;
		ret = zlib_inflate(z, Z_SYNC_FLUSH);
		cond_resched();
	}
	return ret == Z_STREAM_END && !z->avail_out ? 0 : -EBADMSG;
}

static int load(struct file *f, struct crypto_cipher *des, z_stream *z,
		u8 *page)
{
	int chip = HAL_DSP_GetChipId();
	loff_t pos = FILE_HEADER;
	u32 version = 0, i;
	int ret;

	ret = read_at(f, 0, page, FILE_HEADER);
	if (ret)
		return ret;
	if (memcmp(page, FILE_MAGIC, strlen(FILE_MAGIC)))
		return -ENOEXEC;

	for (i = 0; i < hal_fw.sections; i++) {
		u32 at = hal_fw.section[i].offset;
		u32 end = i + 1 < hal_fw.sections ? hal_fw.section[i + 1].offset :
						    FW_SIZE;
		u8 *to = (u8 *)get_ppm_virt() + PPM_FW + at;
		struct fw_section s;
		u32 stored, inflated;

		ret = read_at(f, pos, &s, sizeof(s));
		if (ret)
			return ret;
		version = le32_to_cpu(s.version);
		stored = le32_to_cpu(s.size) - sizeof(s);
		inflated = le32_to_cpu(s.inflated);
		if (!version_fits(version, chip)) {
			pr_err("hal: firmware %u is not for this chip (%d)\n",
			       version, chip);
			return -ENODEV;
		}
		if (stored > FW_SIZE || stored % 8 || inflated > end - at)
			return -ENOEXEC;

		z->next_out = to;
		z->avail_out = inflated;
		ret = inflate_section(f, pos + sizeof(s), stored, des, z, page);
		if (ret)
			return ret;
		gk_cache_clean_range(to, inflated);
		pos += sizeof(s) + stored;
	}
	pr_info("hal: DSP firmware %u loaded\n", version);
	return 0;
}

static int load_file(void)
{
	struct crypto_cipher *des;
	z_stream z = { };
	struct file *f;
	u8 key[8], *page;
	int ret;

	if (strlen(fw_key) != 16 || hex2bin(key, fw_key, sizeof(key)))
		return -EINVAL;
	/*
	 * Not request_firmware(): before Linux 3.7 it asks userspace, and the
	 * cameras have nobody listening there.
	 */
	f = filp_open(fw_path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	des = crypto_alloc_cipher("des", 0, 0);
	if (IS_ERR(des)) {
		ret = PTR_ERR(des);
		goto close;
	}
	ret = crypto_cipher_setkey(des, key, sizeof(key));
	if (ret)
		goto free_des;
	page = (u8 *)__get_free_page(GFP_KERNEL);
	z.workspace = vmalloc(zlib_inflate_workspacesize());
	ret = page && z.workspace ? load(f, des, &z, page) : -ENOMEM;
	vfree(z.workspace);
	free_page((unsigned long)page);
free_des:
	crypto_free_cipher(des);
close:
	filp_close(f, NULL);
	return ret;
}

/* --- for media.ko ------------------------------------------------------- */

struct fw_info *HAL_Get_FwInfo(void)
{
	return &hal_fw;
}
EXPORT_SYMBOL(HAL_Get_FwInfo);

void HAL_DSP_SetFwLoaded(void)
{
	hal_fw.loaded = 1;
}
EXPORT_SYMBOL(HAL_DSP_SetFwLoaded);

u32 HAL_DSP_GetFwSize(void)
{
	return FW_SIZE;
}
EXPORT_SYMBOL(HAL_DSP_GetFwSize);

u32 HAL_DSP_GetFwStart(void)
{
	return get_ppm_phys() + PPM_FW;
}
EXPORT_SYMBOL(HAL_DSP_GetFwStart);

u32 HAL_DSP_GetInitDataVirt(void)
{
	return get_ppm_virt() + PPM_INIT_DATA;
}
EXPORT_SYMBOL(HAL_DSP_GetInitDataVirt);

/* libadi prints it as year, month, day, and a version of two numbers. */
struct fw_version {
	u16 year;
	u8 month;
	u8 day;
	u32 major;
	u32 minor;
};

struct fw_version *HAL_DSP_GetFwVersion(void)
{
	static struct fw_version v;
	const u32 *w = (const u32 *)(get_ppm_virt() + PPM_FW + 0x20);

	v.year = w[1] >> 16;
	v.month = w[1] >> 8;
	v.day = w[1];
	v.major = w[0] >> 16;
	v.minor = w[0] & 0xffff;
	return &v;
}
EXPORT_SYMBOL(HAL_DSP_GetFwVersion);

static int __init hal_init(void)
{
	int ret;

	BUILD_BUG_ON(sizeof(struct fw_info) != 76);
	BUILD_BUG_ON(sizeof(struct fw_section) != 32);
	if (HAL_DSP_IsRunning()) {	/* it was left so */
		hal_fw.loaded = 1;
		return 0;
	}
	if (!fw_key)
		return 0;
	ret = load_file();
	if (ret)
		pr_err("hal: %s: not loaded (%d), left to media.ko\n", fw_path,
		       ret);
	else
		hal_fw.loaded = 1;
	return 0;
}
module_init(hal_init);

static void __exit hal_exit(void)
{
}
module_exit(hal_exit);

MODULE_DESCRIPTION("Goke GK710x DSP interface");
MODULE_LICENSE("GPL");
