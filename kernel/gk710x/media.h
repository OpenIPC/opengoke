/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * What the parts of media.ko share.
 */
#ifndef OPENGOKE_MEDIA_H
#define OPENGOKE_MEDIA_H

#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>

/* what the SDK's modules answer to a command they do not know */
#define ENOCMD		248

/* ---- the camera, as libadi gets it from SYS_GET_INFO -------------------- */

/* the sensor and its mode; "video" and what follows is for the DSP */
struct vi_capability {
	u8 info[296];
	u32 types;			/* VI_TYPE_* */
	u8 mode[24];
	u16 input[42];			/* enum vi_reg */
};

#define VI_TYPE_VIDEO	1
#define VI_TYPE_STILL	2

struct vi_info {
	u32 types;
	int source;
	int channel;
	struct vi_capability cap;
};

struct vi_state {
	u32 running;			/* no mode changes now */
	u32 reserved[2];
	struct vi_info *info;
};

struct media_subsystems {
	u32 reserved[2];
	struct vi_state *vi;
};

/* of an open /dev/gk_video */
struct media_file {
	u8 reserved[152];
	struct media_subsystems *sub;
};

/* ---- video input --------------------------------------------------------- */

/* sensor.ko's commands to the adapter, the SoC's side of the sensor */
enum vi_adapter_cmd {
	VI_ADAPTER_RESET	= 0x1100,
	VI_ADAPTER_ADD_SOURCE	= 0x1200,
	VI_ADAPTER_DEL_SOURCE	= 0x1201,
	VI_ADAPTER_COUNT	= 0x1202,
	VI_ADAPTER_BIND_VSYNC	= 0x1203,
	VI_ADAPTER_GET_INPUT	= 0x130d,
	VI_ADAPTER_GET_SOURCE	= 0x130e,
	VI_ADAPTER_SET_FORMAT	= 0x1400,
	VI_ADAPTER_SET_WINDOW	= 0x1401,
	VI_ADAPTER_SET_MIN_SIZE	= 0x1402,
	VI_ADAPTER_ENABLE	= 0x1403,
	VI_ADAPTER_SET_CLOCK	= 0x1405,
	VI_ADAPTER_SET_VOUT	= 0x1406,
	VI_ADAPTER_SET_SOURCE	= 0x140e,
};

/* commands to a sensor */
enum vi_source_cmd {
	VI_SOURCE_RESET		= 0x2001,
	VI_SOURCE_SUSPEND	= 0x2003,
	VI_SOURCE_RESUME	= 0x2004,
	VI_SOURCE_SET_HW	= 0x2005,
	VI_SOURCE_DETECT	= 0x2006,
	VI_SOURCE_GET_INFO	= 0x2100,
	VI_SOURCE_GET_VIDEO	= 0x2101,
	VI_SOURCE_GET_CAP	= 0x2102,
	VI_SOURCE_CHECK_MODE	= 0x2103,
	VI_SOURCE_GET_SIZE	= 0x2105,
	VI_SOURCE_GET_SHUTTER_INFO = 0x2106,
	VI_SOURCE_GET_VBLANK	= 0x2107,
	VI_SOURCE_GET_TEMPERATURE = 0x2108,
	VI_SOURCE_GET_SENSOR	= 0x2109,
	VI_SOURCE_SET_FPS	= 0x2200,
	VI_SOURCE_GET_FPS	= 0x2201,
	VI_SOURCE_SET_AGC	= 0x2202,
	VI_SOURCE_GET_AGC	= 0x2203,
	VI_SOURCE_SET_SHUTTER	= 0x2204,
	VI_SOURCE_GET_SHUTTER	= 0x2205,
	VI_SOURCE_SET_MODE	= 0x2206,
	VI_SOURCE_GET_MODE	= 0x2207,
	VI_SOURCE_SET_STILL	= 0x2208,
	VI_SOURCE_SET_LOW_LIGHT	= 0x2218,
	VI_SOURCE_SET_SLOW_SHUTTER = 0x221a,
	VI_SOURCE_GET_SLOW_SHUTTER = 0x221b,
	VI_SOURCE_SET_MIRROR	= 0x221c,
	VI_SOURCE_GET_MIRROR	= 0x221d,
	VI_SOURCE_GET_ANTIFLICKER = 0x2223,
	VI_SOURCE_LATCH		= 0x2224,
	VI_SOURCE_GET_DGAIN_TYPE = 0x2225,
	VI_SOURCE_GET_NAME	= 0x2226,
	VI_SOURCE_DUMP		= 0x2300,
	VI_SOURCE_GET_ID	= 0x2301,
	VI_SOURCE_SET_REG	= 0x2302,
	VI_SOURCE_GET_REG	= 0x2303,
};

/* A sensor. sensor.ko fills it in and keeps it in its own structure. */
struct vi_source {
	int id;
	int adapter;
	char name[32];
	void *reserved0;
	struct module *owner;
	void *priv;			/* sensor.ko's structure */
	u32 reserved1;
	struct list_head list;
	struct mutex lock;
	u32 reserved2;
	int channel;

	int (*reset)(struct vi_source *src);
	int (*init_hw)(struct vi_source *src);
	int (*set_hw)(struct vi_source *src, void *hw);
	int (*get_info)(struct vi_source *src, void *info);
	int (*get_video_info)(struct vi_source *src, void *info);
	int (*get_capability)(struct vi_source *src, void *cap);
	int (*check_mode)(struct vi_source *src, void *mode);
	int (*set_channel)(struct vi_source *src, int channel);
	int (*get_shutter_info)(struct vi_source *src, void *info);
	int (*get_vblank)(struct vi_source *src, void *time);
	int (*get_temperature)(struct vi_source *src, void *t);
	int (*get_sensor)(struct vi_source *src, void *info);
	int (*set_fps)(struct vi_source *src, int fps);
	int (*latch)(struct vi_source *src);
	int (*set_agc)(struct vi_source *src, int db);
	int (*set_shutter)(struct vi_source *src, int time);
	int (*set_mode)(struct vi_source *src, int mode);
	int (*set_still)(struct vi_source *src, void *still);
	void *reserved3;
	int (*set_low_light)(struct vi_source *src, int on);
	int (*set_slow_shutter)(struct vi_source *src, int on);
	int (*set_mirror)(struct vi_source *src, void *mirror);
	void *reserved4[4];
	int (*dump)(struct vi_source *src);
	int (*get_id)(struct vi_source *src, void *id);
	int (*set_reg)(struct vi_source *src, void *reg);
	int (*get_reg)(struct vi_source *src, void *reg);
	int (*detect)(struct vi_source *src, void *arg);
	int (*get_dgain_type)(struct vi_source *src, void *type);
	int (*get_name)(struct vi_source *src, void *name);
};

int VI_Init(void);
void VI_Exit(void);
int VI_CORE_Add_Source(struct vi_source *src);
int VI_CORE_Del_Source(struct vi_source *src);
int VI_CORE_Source_Cmd(int id, int channel, unsigned int cmd, void *arg);
int VI_CORE_Adapter_Cmd(int id, unsigned int cmd, void *arg);
int VI_CORE_Pm(u32 event);
void VI_IRQ_Get_IRQ_Counter(u32 *count);
int VI_SOURCE_Ioctl(struct media_file *file, unsigned int cmd, unsigned long arg);
int VI_ADAPTER_Ioctl(struct media_file *file, unsigned int cmd, unsigned long arg);

/* ---- hal.ko ------------------------------------------------------------------ */

void HAL_DSP_AdapterReset(void);

/* ---- system ---------------------------------------------------------------- */

int SYS_Get_ChipID(void);

#endif
