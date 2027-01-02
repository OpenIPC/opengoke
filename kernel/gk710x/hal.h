/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the parts of hal.ko share, and the layout of the private memory (PPM,
 * the first 2 MiB of DRAM) the ARM and the two DSP cores talk through.
 */
#ifndef OPENGOKE_HAL_H
#define OPENGOKE_HAL_H

#include <linux/slab.h>
#include <linux/types.h>

/* offsets in PPM */
#define PPM_HEADER	0x001000	/* struct dsp_header */
#define PPM_LOG		0x002000	/* ring of struct dsp_log_record */
#define PPM_LOG_SIZE	0x010000
#define PPM_FW		0x020000	/* firmware; the main core starts here */
#define PPM_FW_HW	0x140000	/* the other core starts here */
#define PPM_INIT_DATA	0x180000	/* the firmware's defaults */
#define FW_SIZE		0x1a0000

/* How the cores see DRAM: physical 0xC0000000 is their 0. */
#define DSP_ADDR(phys)	((u32)(phys) & 0x3fffffff)
#define DSP_PHYS(addr)	((u32)(addr) | 0xc0000000)

/*
 * Memory the DSP reads or writes must not share a cache line with anything
 * else: invalidating it would throw the other's data away. The kernel takes
 * the line for 16 bytes (ARM_L1_CACHE_SHIFT is 4), the ARM1176 has 32, and so
 * small pieces from kmalloc() can begin in the middle of one. From 512 bytes
 * they are aligned to 512.
 */
static inline void *dsp_zalloc(size_t size)
{
	return kzalloc(max_t(size_t, size, 512), GFP_KERNEL);
}

#define CMD_SIZE	128
#define CMD_MAX		31		/* commands in one block */
#define CMD_ENC_MAX	16		/* of them encoder commands */

/*
 * A block of commands, as the DSP reads it. It takes a block whose sequence
 * number is the one after the last it acknowledged. The block of defaults it
 * reads once, at boot, has number 0.
 */
struct dsp_cmds {
	u32 seq;
	u32 count;
	u8 cmd[CMD_MAX][CMD_SIZE];
};

/* /dev/gk_fw's view of the firmware; media.ko copies it to userspace whole. */
struct fw_info {
	u32 size;
	u32 sections;
	struct {
		u32 offset;		/* from PPM_FW */
		u32 stored;		/* bytes in the file, encrypted */
		u32 inflated;
		u32 deflated;
	} section[4];
	u8 loaded;
	u8 compressed;
	u16 reserved;
};

/* libadi's chip numbers */
enum {
	CHIP_GK7101	= 2,
	CHIP_GK7102S	= 3,
	CHIP_GK7101S	= 4,
	CHIP_GK7102C	= 5,
	CHIP_GK7102C_A	= 7,
	CHIP_GK7102C_T	= 8,
};
#define CHIP_GK7	0x00474b37

extern struct fw_info hal_fw;

int HAL_DSP_GetChipId(void);
bool HAL_DSP_IsRunning(void);
void gk_dsp_issue_cmd(const void *cmd, unsigned int len);
void gk_dsp_issue_enc_cmd(const void *cmd, unsigned int len, int streams);

void hal_dsp_free(void);
void hal_log_start(void);
void hal_log_return(void);
void hal_log_wake(void);

#endif
