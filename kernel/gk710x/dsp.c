// SPDX-License-Identifier: GPL-2.0-only
/*
 * Goke GK710x DSP: boot, command queue and interrupt.
 *
 * The DSP firmware runs the video pipeline. The ARM gives it blocks of
 * 128-byte commands, at most one block per DSP interrupt, and learns what it
 * did from a ring of 256-byte messages.
 *
 * The functions keep the names and arguments of the SDK's hal.ko, so that
 * its media.ko links against this module.
 */
#include <linux/delay.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <mach/hardware.h>
#include <plat/cache.h>
#include <plat/gk_gpio.h>
#include <plat/highres_timer.h>

#include "hal.h"

/* registers, from the APB base */
#define APB_DSP_RESET		0x11ff00
#define APB_MIPI		0x110000
#define  MIPI_CTRL		0x0000
#define  MIPI_PHY		0x0004
#define  MIPI_MODE		0x0068
#define  MIPI_ADAPTER_RESET	0x801c
#define  MIPI_CLOCK		0x8000
#define APB_DSP_WORDS		0x101c00	/* two banks of 16; use unknown */
#define APB_CORE_HW		0x150000	/* runs section FW_HW */
#define APB_CORE_MAIN		0x160000	/* runs section FW_MAIN */
#define  CORE_RUN		0x0000
#define   CORE_RESET		0xf0
#define   CORE_GO		0x0f
#define  CORE_ACK		0x0004
#define  CORE_ENTRY		0x0008
#define APB_TEMPORAL_FILTER	0x150068
#define APB_SPLASH_STATE	0x164000
#define APB_SPLASH_RESET	0x170228
#define APB_CHIP_ID		0x160188
/* and from the AHB base */
#define AHB_DDR_SIZE		0x2004
#define AHB_EFUSE_CTRL		0x1104
#define AHB_SPLASH_DMA		0x4a00

/* where commands go now */
enum {
	QUEUE_OFF	= 0,
	QUEUE_CHANGING	= 1,	/* between StartChangeMode and EndChangeMode */
	QUEUE_DEFAULT	= 2,	/* filling the block read at boot */
	QUEUE_BLOCK	= 3,	/* collecting commands that must go together */
	QUEUE_ON	= 4,
};

enum {
	MODE_ENCODE	= 0,
	MODE_DECODE	= 1,
	MODE_CHANGE	= 3,	/* asked for by the ARM; also: not booted */
};

/* At PPM_HEADER; the DSP reads it at boot. Addresses are DSP_ADDR()s. */
struct dsp_header {
	u32 init_data;
	u32 cmds;
	u32 cmds_size;
	u32 msgs;
	u32 msgs_size;
	u32 reserved0[3];
	u32 mode;
	u32 default_cmds;
	u32 default_cmds_size;
	u32 mem;
	u32 mem_size;
	u32 status;
	u32 reserved1[2];
	u32 status2;
	u32 reserved2[15];
};

/* What the DSP says with each interrupt. */
struct dsp_status {
	u32 state[3];
	u32 last_seq;		/* the last command block it took */
	u32 reserved[4];
};

#define MSG_SIZE	256
#define MSG_RING	4096

static struct dsp_header *hdr;
static struct dsp_header *hdr_saved;	/* over suspend */
static struct dsp_cmds *cmds;
static struct dsp_cmds *default_cmds;
static struct dsp_status *status, *status2;
static u8 *msgs, *msg_next;

static DEFINE_SPINLOCK(lock);		/* everything below */
static DECLARE_WAIT_QUEUE_HEAD(queue_moved);
static struct dsp_cmds pending;		/* the next block */
static struct dsp_cmds block;		/* StartCmdblk to EndCmdblk */
static unsigned int pending_enc, block_enc;
static u32 seq;
static u8 *decode_bits;			/* the pending 0x5006, to update it */
static int queue = QUEUE_OFF, queue_before;
static bool stalled;			/* the DSP takes no commands any more */
static int mode = MODE_CHANGE;
static bool change_wanted, enc_to_dec, dec_to_enc;
static bool debug_wanted;
static u32 debug_level;
static bool left;			/* the DSP goes on with our memory */

static struct hrtimer submit_timer;

static void apb_write(u32 reg, u32 v)
{
	gk_dsp_writel(get_apb_virt() + reg, v);
}

static u32 apb_read(u32 reg)
{
	return gk_dsp_readl(get_apb_virt() + reg);
}

/* --- queue ------------------------------------------------------------- */

static u8 *cmds_add(struct dsp_cmds *to, const void *cmd, unsigned int len)
{
	u8 *p;

	BUG_ON(to->count >= CMD_MAX || len > CMD_SIZE);
	p = to->cmd[to->count++];
	memcpy(p, cmd, len);
	memset(p + len, 0, CMD_SIZE - len);
	return p;
}

/*
 * Returns with the lock held and at most "max" commands pending, "enc_max" of
 * them the encoder's. The SDK's waits for ever, and with it everybody who
 * waits for its caller's locks. A DSP that has taken nothing for that long
 * will not: what was for it is dropped, and nobody waits again until it does.
 */
#define STALL_TIME	(5 * HZ)

static unsigned long queue_lock(unsigned int max, unsigned int enc_max)
{
	unsigned long flags;
	long left = 1;

	spin_lock_irqsave(&lock, flags);
	while (pending.count > max || pending_enc > enc_max) {
		if (stalled || !left) {
			if (!stalled)
				pr_err("hal: the DSP takes no commands\n");
			stalled = true;
			pending.count = 0;
			pending_enc = 0;
			decode_bits = NULL;
			break;
		}
		spin_unlock_irqrestore(&lock, flags);
		left = wait_event_timeout(queue_moved, pending.count <= max &&
					  pending_enc <= enc_max, STALL_TIME);
		spin_lock_irqsave(&lock, flags);
	}
	return flags;
}

static void queue_cmd(const void *cmd, unsigned int len, unsigned int enc_max)
{
	unsigned long flags = queue_lock(CMD_MAX - 1,
					 enc_max ? enc_max - 1 : CMD_MAX);

	cmds_add(&pending, cmd, len);
	if (enc_max)
		pending_enc++;
	spin_unlock_irqrestore(&lock, flags);
}

static void issue(const void *cmd, unsigned int len, unsigned int enc_max)
{
	switch (queue) {
	case QUEUE_DEFAULT:
		cmds_add(default_cmds, cmd, len);
		break;
	case QUEUE_BLOCK:
		BUG_ON(enc_max && block_enc > enc_max);
		cmds_add(&block, cmd, len);
		if (enc_max)
			block_enc++;
		break;
	case QUEUE_ON:
		queue_cmd(cmd, len, enc_max);
		break;
	default:
		BUG();
	}
}

void gk_dsp_issue_cmd(const void *cmd, unsigned int len)
{
	issue(cmd, len, 0);
}

/* A command of which the DSP takes so many per block: half with one stream. */
void gk_dsp_issue_enc_cmd(const void *cmd, unsigned int len, int streams)
{
	issue(cmd, len, streams == 1 ? CMD_ENC_MAX / 2 : CMD_ENC_MAX);
}

/* Hand the pending block to the DSP. Under the lock. */
static void submit(void)
{
	/* a change of mode is acknowledged by a block even if it is empty */
	if (pending.count || queue == QUEUE_CHANGING) {
		unsigned int len = pending.count * CMD_SIZE;

		memcpy(cmds->cmd, pending.cmd, len);
		cmds->count = pending.count;
		cmds->seq = ++seq;
		gk_cache_clean_range(cmds, offsetof(struct dsp_cmds, cmd) + len);
		pending.count = 0;
		pending_enc = 0;
	}
	decode_bits = NULL;
	stalled = false;
	wake_up(&queue_moved);
}

static enum hrtimer_restart submit_late(struct hrtimer *t)
{
	unsigned long flags;

	spin_lock_irqsave(&lock, flags);
	submit();
	spin_unlock_irqrestore(&lock, flags);
	hal_log_wake();
	return HRTIMER_NORESTART;
}

int HAL_DSP_IsCmdqFull(int more)
{
	return pending.count + more > CMD_MAX ||
	       pending_enc + more > CMD_ENC_MAX;
}
EXPORT_SYMBOL(HAL_DSP_IsCmdqFull);

void HAL_DSP_WaitCmdqEmpty(void)
{
	unsigned long flags = queue_lock(0, 0);

	spin_unlock_irqrestore(&lock, flags);
}
EXPORT_SYMBOL(HAL_DSP_WaitCmdqEmpty);

void HAL_DSP_StartCmdblk(void)
{
	BUG_ON(queue != QUEUE_ON);
	queue_before = queue;
	block.count = 0;
	block_enc = 0;
	queue = QUEUE_BLOCK;
}
EXPORT_SYMBOL(HAL_DSP_StartCmdblk);

void HAL_DSP_EndCmdblk(void)
{
	BUG_ON(queue != QUEUE_BLOCK);
	if (block.count) {
		unsigned long flags = queue_lock(0, 0);

		BUG_ON(block_enc > CMD_ENC_MAX);
		memcpy(pending.cmd, block.cmd, block.count * CMD_SIZE);
		pending.count = block.count;
		pending_enc = block_enc;
		block.count = 0;
		block_enc = 0;
		spin_unlock_irqrestore(&lock, flags);
	}
	queue = queue_before;
}
EXPORT_SYMBOL(HAL_DSP_EndCmdblk);

void HAL_DSP_StartDefaultCmd(void)
{
	BUG_ON(queue != QUEUE_ON && queue != QUEUE_OFF);
	default_cmds->seq = 0;
	default_cmds->count = 0;
	queue_before = queue;
	queue = QUEUE_DEFAULT;
}
EXPORT_SYMBOL(HAL_DSP_StartDefaultCmd);

static void default_cmds_clean(void)
{
	gk_cache_clean_range(default_cmds, offsetof(struct dsp_cmds, cmd) +
			     default_cmds->count * CMD_SIZE);
}

void HAL_DSP_EndDefaultCmd(void)
{
	BUG_ON(queue != QUEUE_DEFAULT);
	default_cmds_clean();
	queue = queue_before;
}
EXPORT_SYMBOL(HAL_DSP_EndDefaultCmd);

void HAL_DSP_StartChangeMode(int to)
{
	const u32 cmd = 0x1006;
	unsigned long flags = queue_lock(0, 0);

	hdr->mode = to;
	gk_cache_clean_range(hdr, sizeof(*hdr));
	change_wanted = true;
	cmds_add(&pending, &cmd, sizeof(cmd));
	queue_before = queue;
	queue = QUEUE_CHANGING;
	spin_unlock_irqrestore(&lock, flags);
}
EXPORT_SYMBOL(HAL_DSP_StartChangeMode);

void HAL_DSP_EndChangeMode(void)
{
	queue = queue_before;
}
EXPORT_SYMBOL(HAL_DSP_EndChangeMode);

int HAL_DSP_IsEncToDec(void)
{
	return enc_to_dec;
}
EXPORT_SYMBOL(HAL_DSP_IsEncToDec);

/* How much of the bitstream is there to decode: only the latest matters. */
void HAL_DSP_DecodeBitsUpdate(u32 stream, u32 start, u32 end)
{
	const u32 cmd[4] = { 0x5006, stream, start, end };
	unsigned long flags;

	BUG_ON(queue != QUEUE_ON);
	spin_lock_irqsave(&lock, flags);
	if (decode_bits)
		memcpy(decode_bits + 8, cmd + 2, 8);
	else
		decode_bits = cmds_add(&pending, cmd, sizeof(cmd));
	spin_unlock_irqrestore(&lock, flags);
}
EXPORT_SYMBOL(HAL_DSP_DecodeBitsUpdate);

static void issue_debug_level(void)
{
	const u32 cmd[2] = { 0x100d, debug_level & 0xffffff };

	debug_wanted = false;
	if (mode == MODE_CHANGE)
		cmds_add(default_cmds, cmd, sizeof(cmd));
	else
		queue_cmd(cmd, sizeof(cmd), 0);
}

void HAL_DSP_SetDebugLevel(u32 level)
{
	debug_level = level;
	debug_wanted = true;
	if (mode != MODE_CHANGE)
		issue_debug_level();
}
EXPORT_SYMBOL(HAL_DSP_SetDebugLevel);

/* --- interrupt --------------------------------------------------------- */

static void ask_for_change(bool *how)
{
	*(u32 *)msgs = MODE_CHANGE;
	gk_cache_clean_range(msgs, MSG_SIZE);
	*how = true;
	msg_next = msgs;
}

/*
 * Returns the message that came with the interrupt, NULL if there is none.
 * The first word of the ring is the mode the DSP is in. The caller handles
 * messages in interrupt context.
 */
void *HAL_DSP2_Irq(void)
{
	bool now = false;
	void *msg;

	if (!status)
		return NULL;
	gk_cache_inv_range(status, sizeof(*status));
	if (status->state[0] == 1 && !status->state[1])
		return NULL;

	spin_lock(&lock);
	if (enc_to_dec || dec_to_enc) {
		gk_cache_inv_range(msgs, MSG_SIZE);
		seq = 0;
		mode = *(u32 *)msgs;
		now = true;
		if (enc_to_dec && mode == MODE_DECODE) {
			enc_to_dec = false;
			change_wanted = false;
			msg_next = msgs;
		} else if (!enc_to_dec && mode == MODE_ENCODE) {
			dec_to_enc = false;
			change_wanted = false;
			msg_next = msgs;
			seq = 1;
		}
	}
	if (change_wanted && mode == MODE_DECODE) {
		ask_for_change(&dec_to_enc);
		now = true;
	} else if (change_wanted && mode == MODE_ENCODE) {
		ask_for_change(&enc_to_dec);
		now = true;
	}

	gk_cache_inv_range(status, sizeof(*status));
	if (now || mode != MODE_ENCODE) {
		if (status->last_seq == seq || mode == MODE_DECODE) {
			submit();
			hal_log_wake();
		}
	} else if (status->last_seq == seq && !hrtimer_active(&submit_timer)) {
		/* The encoder takes commands in the second part of a frame. An
		 * idle DSP interrupts every 4 ms: a timer set anew each time, as
		 * the SDK's is, would only run out when an interrupt is late,
		 * and a second start of the video took up to 10 s. */
		highres_timer_start(&submit_timer, ktime_set(0, 8 * NSEC_PER_MSEC),
				    HRTIMER_MODE_REL);
	}

	msg = msg_next;
	gk_cache_inv_range(msg, MSG_SIZE);
	msg_next += MSG_SIZE;
	if (msg_next >= msgs + MSG_RING)
		msg_next = msgs;
	spin_unlock(&lock);
	return msg;
}
EXPORT_SYMBOL(HAL_DSP2_Irq);

/* --- boot -------------------------------------------------------------- */

static u32 dsp_addr(const void *p)
{
	return DSP_ADDR(virt_to_phys(p));
}

void hal_dsp_free(void)
{
	if (submit_timer.function)
		highres_timer_cancel(&submit_timer);
	kfree(hdr_saved);
	if (!left) {
		kfree(cmds);
		kfree(msgs);
		kfree(default_cmds);
		kfree(status);
		kfree(status2);
	}
	hdr_saved = NULL;
	cmds = default_cmds = NULL;
	msgs = NULL;
	status = status2 = NULL;
}

/* The state before the first boot. */
static void start_over(void)
{
	msg_next = msgs;
	seq = 0;
	pending.count = 0;
	pending_enc = 0;
	block.count = 0;
	block_enc = 0;
	decode_bits = NULL;
	stalled = false;
	queue = QUEUE_OFF;
	mode = MODE_CHANGE;
	change_wanted = false;
	enc_to_dec = false;
	dec_to_enc = false;
}

int HAL_DSP_Init(void)
{
	hdr = (void *)(get_ppm_virt() + PPM_HEADER);
	BUILD_BUG_ON(sizeof(*hdr) != 128);
	memset(hdr, 0, sizeof(*hdr));

	hdr_saved = kzalloc(sizeof(*hdr), GFP_KERNEL);
	cmds = kzalloc(PAGE_SIZE, GFP_KERNEL);
	msgs = kzalloc(MSG_RING, GFP_KERNEL);
	default_cmds = kzalloc(PAGE_SIZE, GFP_KERNEL);
	status = dsp_zalloc(sizeof(*status));
	status2 = dsp_zalloc(sizeof(*status2));
	if (!hdr_saved || !cmds || !msgs || !default_cmds || !status ||
	    !status2) {
		hal_dsp_free();
		return -ENOMEM;
	}
	/* media.ko can be loaded again, and the DSP then starts from nothing */
	start_over();

	hdr->init_data = DSP_ADDR(get_ppm_phys() + PPM_INIT_DATA);
	hdr->cmds = dsp_addr(cmds);
	hdr->cmds_size = sizeof(*cmds);
	hdr->msgs = dsp_addr(msgs);
	hdr->msgs_size = MSG_RING;
	hdr->default_cmds = dsp_addr(default_cmds);
	hdr->default_cmds_size = sizeof(*default_cmds);
	hdr->mem = DSP_ADDR(get_dspmem_phys());
	hdr->mem_size = get_dspmem_size();
	hdr->status = dsp_addr(status);
	hdr->status2 = dsp_addr(status2);

	highres_timer_init(&submit_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	submit_timer.function = submit_late;
	hal_log_start();
	return 0;
}
EXPORT_SYMBOL(HAL_DSP_Init);

static bool splash_reaches(u32 state)
{
	int i;

	for (i = 0; i < 2000; i++) {
		if (apb_read(APB_SPLASH_STATE) == state)
			return true;
		udelay(1000);
	}
	return false;
}

/*
 * U-Boot's splash logo runs a small firmware on the DSP. Have it stop, then
 * hold both cores in reset.
 */
int HAL_DSP_Suspend(void)
{
	const u32 dma = get_ahb_virt() + AHB_SPLASH_DMA;
	int i;

	if (gk_boot_splash_logo) {
		if (!splash_reaches(~0)) {
			pr_err("hal: the splash firmware does not run\n");
			return -EAGAIN;
		}
		apb_write(APB_SPLASH_STATE, 1);
		if (!splash_reaches(2)) {
			pr_err("hal: the splash firmware does not stop\n");
			return -EAGAIN;
		}
		apb_write(APB_SPLASH_RESET, 1);
		gk_dsp_writel(dma, 0x80000000);
	}

	apb_write(APB_CORE_MAIN + CORE_RUN, CORE_RESET);
	apb_write(APB_CORE_HW + CORE_RUN, CORE_RESET);
	for (i = 0; i < 32; i++)
		apb_write(APB_DSP_WORDS + i * 4, 0x108);
	for (i = 0; i < 32; i++)
		apb_write(APB_DSP_WORDS + i * 4, 0);
	apb_write(APB_CORE_MAIN + CORE_ACK, 1);
	apb_write(APB_CORE_HW + CORE_ACK, 1);

	if (gk_boot_splash_logo) {
		gk_dsp_writel(dma, 0);
		apb_write(APB_SPLASH_RESET, 3);
	}
	return 0;
}
EXPORT_SYMBOL(HAL_DSP_Suspend);

/* Since the chip's reset, whoever had the modules loaded. U-Boot's splash does not count. */
bool HAL_DSP_HasRun(void)
{
	return !gk_boot_splash_logo &&
	       apb_read(APB_CORE_MAIN + CORE_ENTRY) != 0;
}
EXPORT_SYMBOL(HAL_DSP_HasRun);

int HAL_DSP_Boot(int to)
{
	if (gk_boot_splash_logo) {
		int ret = HAL_DSP_Suspend();

		if (ret)
			return ret;
		apb_write(APB_SPLASH_RESET, 1);
		gk_boot_splash_logo = 0;
	}
	if (debug_wanted)
		issue_debug_level();

	mode = to;
	hdr->mode = to;
	gk_cache_clean_range(hdr, sizeof(*hdr));
	default_cmds_clean();

	apb_write(APB_CORE_MAIN + CORE_ENTRY, DSP_ADDR(get_ppm_phys() + PPM_FW));
	apb_write(APB_CORE_HW + CORE_ENTRY, DSP_ADDR(get_ppm_phys() + PPM_FW_HW));
	apb_write(APB_CORE_HW + CORE_RUN, CORE_GO);
	apb_write(APB_CORE_MAIN + CORE_RUN, CORE_GO);
	queue = QUEUE_ON;
	return 0;
}
EXPORT_SYMBOL(HAL_DSP_Boot);

static void clear(void *p, unsigned int size)
{
	memset(p, 0, size);
	gk_cache_clean_range(p, size);
}

/*
 * For a DSP that does not answer: both cores are held in reset, and
 * HAL_DSP_Boot() can start them again. The caller has its interrupt off.
 */
void HAL_DSP_Stop(void)
{
	highres_timer_cancel(&submit_timer);
	HAL_DSP_Suspend();
	clear(cmds, PAGE_SIZE);
	clear(msgs, MSG_RING);
	clear(status, sizeof(*status));
	clear(status2, sizeof(*status2));
	start_over();
}
EXPORT_SYMBOL(HAL_DSP_Stop);

void HAL_DSP_Reset(void)
{
	apb_write(APB_DSP_RESET, 0xff);
}
EXPORT_SYMBOL(HAL_DSP_Reset);

/* Pick the state up from memory: the DSP went on while the ARM slept. */
static void resume(void)
{
	u8 *end;

	hdr = (void *)(get_ppm_virt() + PPM_HEADER);
	gk_cache_inv_range(hdr, sizeof(*hdr));

	cmds = (void *)gk_phys_to_virt(DSP_PHYS(hdr->cmds));
	gk_cache_inv_range(cmds, sizeof(*cmds));
	seq = cmds->seq;
	pending.count = 0;
	pending_enc = 0;

	default_cmds = (void *)gk_phys_to_virt(DSP_PHYS(hdr->default_cmds));
	gk_cache_inv_range(default_cmds, sizeof(*default_cmds));

	mode = hdr->mode;
	queue = QUEUE_ON;

	/* the second word of a message counts up: the newest precedes a drop */
	msgs = (void *)gk_phys_to_virt(DSP_PHYS(hdr->msgs));
	end = msgs + hdr->msgs_size;
	gk_cache_inv_range(msgs, hdr->msgs_size);
	for (msg_next = msgs + MSG_SIZE; msg_next < end; msg_next += MSG_SIZE)
		if (((u32 *)(msg_next - MSG_SIZE))[1] > ((u32 *)msg_next)[1])
			return;
	msg_next = msgs;
}

/*
 * For a GK7101, whose DSP starts once per boot: some threads of its cores stay
 * down when they are let out of a reset a second time. So it is left running,
 * also when the modules are unloaded, and the next ones go on with it. It keeps
 * the memory that it knows. Ours is in the header; of media.ko's there is a
 * record, and where that is stands at the end of the page of commands.
 */
struct dsp_left {
	u32 magic;
	void *record;
};

#define LEFT_MAGIC	0x7466656c
#define LEFT_AT		(PAGE_SIZE - 32)	/* in a cache line of its own */

bool HAL_DSP_IsRunning(void)
{
	return HAL_DSP_HasRun() && !apb_read(APB_CORE_MAIN + CORE_RUN) &&
	       !apb_read(APB_CORE_HW + CORE_RUN);
}
EXPORT_SYMBOL(HAL_DSP_IsRunning);

/* No more commands. The caller has the DSP's interrupt off. */
void HAL_DSP_Leave(void *record)
{
	struct dsp_left *l = (void *)cmds + LEFT_AT;

	BUILD_BUG_ON(sizeof(*cmds) > LEFT_AT - 32);
	highres_timer_cancel(&submit_timer);
	pending.count = 0;
	pending_enc = 0;
	decode_bits = NULL;
	stalled = false;
	l->magic = LEFT_MAGIC;
	l->record = record;
	left = true;
}
EXPORT_SYMBOL(HAL_DSP_Leave);

/* The record, if there is a DSP that was left. */
void *HAL_DSP_GetLeft(void)
{
	const struct dsp_header *h = (void *)(get_ppm_virt() + PPM_HEADER);
	const struct dsp_left *l;

	if (!HAL_DSP_IsRunning() || !h->cmds)
		return NULL;
	l = (void *)gk_phys_to_virt(DSP_PHYS(h->cmds)) + LEFT_AT;
	return l->magic == LEFT_MAGIC ? l->record : NULL;
}
EXPORT_SYMBOL(HAL_DSP_GetLeft);

/* In place of HAL_DSP_Init() and HAL_DSP_Boot() then. */
int HAL_DSP_Return(void)
{
	hdr_saved = kzalloc(sizeof(*hdr), GFP_KERNEL);
	if (!hdr_saved)
		return -ENOMEM;
	resume();
	status = (void *)gk_phys_to_virt(DSP_PHYS(hdr->status));
	status2 = (void *)gk_phys_to_virt(DSP_PHYS(hdr->status2));
	left = true;
	highres_timer_init(&submit_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	submit_timer.function = submit_late;
	hal_log_return();
	return 0;
}
EXPORT_SYMBOL(HAL_DSP_Return);

int HAL_DSP_SystemEvent(u32 event)
{
	switch (event) {
	case 0x80000002:		/* suspend */
		memcpy(hdr_saved, hdr, sizeof(*hdr));
		break;
	case 0x40000002:		/* resume */
		memcpy(hdr, hdr_saved, sizeof(*hdr));
		gk_cache_clean_range(hdr, sizeof(*hdr));
		break;
	case 0x40000003:		/* resume, the DSP kept running */
		resume();
		break;
	}
	return 0;
}
EXPORT_SYMBOL(HAL_DSP_SystemEvent);

/* --- what else of the DSP's registers media.ko sets through here -------- */

void HAL_DSP_SetTemporalFilter(u32 v)
{
	apb_write(APB_TEMPORAL_FILTER, v);
}
EXPORT_SYMBOL(HAL_DSP_SetTemporalFilter);

void HAL_DSP_AdapterMipiReset(void)
{
	u32 v;

	apb_write(APB_MIPI + MIPI_CLOCK, 0x100);
	v = apb_read(APB_MIPI + MIPI_CTRL);
	apb_write(APB_MIPI + MIPI_CTRL, v | 1);
	apb_write(APB_MIPI + MIPI_CTRL, v & 0xfffe);
}
EXPORT_SYMBOL(HAL_DSP_AdapterMipiReset);

void HAL_DSP_AdapterMipiPhyEnable(u32 lanes)
{
	apb_write(APB_MIPI + MIPI_CLOCK, 0x100);
	udelay(1000);
	apb_write(APB_MIPI + MIPI_PHY, lanes << 9);
	apb_write(APB_MIPI + MIPI_MODE, 0x10);
	udelay(1000);
}
EXPORT_SYMBOL(HAL_DSP_AdapterMipiPhyEnable);

void HAL_DSP_AdapterReset(void)
{
	apb_write(APB_MIPI + MIPI_CLOCK, 0x100);
	if (!(apb_read(APB_MIPI + MIPI_MODE) & 0x10))
		apb_write(APB_MIPI + MIPI_ADAPTER_RESET, 0xff);
}
EXPORT_SYMBOL(HAL_DSP_AdapterReset);

static void tell_dsp_the_chip(u32 id)
{
	u32 *bsb = (u32 *)get_bsbmem_virt();

	bsb[0] = CHIP_GK7;
	bsb[1] = id;
}

/*
 * The chip numbers are libadi's, which compares them with the firmware's
 * version. The id registers spell e.g. "7KG\0" "S101".
 */
int HAL_DSP_GetChipId(void)
{
	u32 id = apb_read(APB_CHIP_ID);

	if (apb_read(APB_CHIP_ID + 4) != CHIP_GK7)
		return CHIP_GK7102C;
	switch (id) {
	case 0x31303130:				/* "0101" */
		return CHIP_GK7101;
	case 0x31303153:				/* "S101" */
		gk_efuse_writel(get_ahb_virt() + AHB_EFUSE_CTRL, 1);
		return CHIP_GK7101S;
	case 0x31303253:				/* "S201" */
		gk_efuse_writel(get_ahb_virt() + AHB_EFUSE_CTRL, 1);
		return CHIP_GK7102S;
	case 0x31303243:				/* "C201" */
		if (gk_ddr_readl(get_ahb_virt() + AHB_DDR_SIZE) == 0x100340) {
			tell_dsp_the_chip(0x31303254);	/* "T201" */
			return CHIP_GK7102C_T;
		}
		if (gk_gpio_get(39) && gk_gpio_get(40)) {
			gk_gpio_set_out(39, 1);
			gk_gpio_set_out(40, 1);
		}
		tell_dsp_the_chip(0x31303241);		/* "A201" */
		return CHIP_GK7102C_A;
	}
	return CHIP_GK7102C;
}
EXPORT_SYMBOL(HAL_DSP_GetChipId);
