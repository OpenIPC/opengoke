// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/gk_log: what the DSP firmware logs, as the 32-byte records it writes.
 */
#include <linux/cdev.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <mach/hardware.h>
#include <plat/cache.h>

#include "hal.h"

#define LOG_DEV		MKDEV(248, 249)

struct dsp_log_record {
	u32 seq;			/* from 1; 0 is unwritten */
	u32 data[7];
};

static struct dsp_log_record *ring, *next;
static u32 last_seq;
static DEFINE_MUTEX(log_lock);
static DECLARE_WAIT_QUEUE_HEAD(log_wait);
static struct cdev log_cdev;

static bool log_ready(void)
{
	gk_cache_inv_range(next, sizeof(*next));
	return next->seq && next->seq >= last_seq;
}

static ssize_t log_read(struct file *f, char __user *buf, size_t len,
			loff_t *pos)
{
	size_t done = 0;
	long ret;

	if (len < sizeof(*next))
		return -EINVAL;
	if (!ring)
		return 0;
	/* ends the file after a second of silence, as the SDK's tools expect */
	ret = wait_event_interruptible_timeout(log_wait, log_ready(), HZ);
	if (ret <= 0)
		return ret;

	mutex_lock(&log_lock);
	while (len - done >= sizeof(*next) && log_ready()) {
		if (copy_to_user(buf + done, next, sizeof(*next))) {
			mutex_unlock(&log_lock);
			return done ? done : -EFAULT;
		}
		last_seq = next->seq;
		done += sizeof(*next);
		if (++next == ring + PPM_LOG_SIZE / sizeof(*next))
			next = ring;
	}
	mutex_unlock(&log_lock);
	return done;
}

static const struct file_operations log_fops = {
	.owner = THIS_MODULE,
	.read = log_read,
};

void hal_log_start(void)
{
	next = (void *)(get_ppm_virt() + PPM_LOG);
	memset(next, 0, PPM_LOG_SIZE);
	gk_cache_clean_range(next, PPM_LOG_SIZE);
	ring = next;
}

/* The DSP goes on behind the newest record. */
void hal_log_return(void)
{
	struct dsp_log_record *r, *end;

	r = (void *)(get_ppm_virt() + PPM_LOG);
	end = r + PPM_LOG_SIZE / sizeof(*r);
	gk_cache_inv_range(r, PPM_LOG_SIZE);
	ring = next = r;
	last_seq = 0;
	for (; r < end; r++)
		if (r->seq > last_seq) {
			last_seq = r->seq;
			next = r + 1 < end ? r + 1 : ring;
		}
}

void hal_log_wake(void)
{
	wake_up_interruptible(&log_wait);
}

int GK_DSP_LogInit(void)
{
	int ret = register_chrdev_region(LOG_DEV, 1, "gk_log");

	if (ret)
		return ret;
	cdev_init(&log_cdev, &log_fops);
	ret = cdev_add(&log_cdev, LOG_DEV, 1);
	if (ret)
		unregister_chrdev_region(LOG_DEV, 1);
	return ret;
}
EXPORT_SYMBOL(GK_DSP_LogInit);

/* media.ko's last call: what HAL_DSP_Init() allocated goes here too. */
void GK_DSP_LogExit(void)
{
	cdev_del(&log_cdev);
	unregister_chrdev_region(LOG_DEV, 1);
	hal_dsp_free();
}
EXPORT_SYMBOL(GK_DSP_LogExit);
