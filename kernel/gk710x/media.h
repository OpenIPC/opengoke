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
	u32 reserved;
	u32 frame_time;			/* in 1/512000000 s */
	u8 format;			/* enum vi_scan */
	u8 type;
	u8 reserved1[270];
	u16 width;
	u16 height;
	u8 sensor;			/* the DSP's number for it */
	u8 pattern;
	u8 reserved2[2];
	u32 reserved3;
	u8 half_lines;			/* the input's lines are two */
	u8 reserved4[3];
	u32 types;			/* VI_TYPE_* */
	u8 mode[24];
	u16 input[42];			/* enum vi_reg */
};

enum vi_scan {
	VI_PROGRESSIVE	= 0,
	VI_INTERLACED	= 1,
	VI_FRAME	= 2,		/* progressive, as sensor.ko has it */
};
#define VI_SENSOR_HISTOGRAM	14	/* one that gives a histogram */

#define VI_TYPE_VIDEO	1
#define VI_TYPE_STILL	2

struct vi_info {
	u32 types;
	int source;
	int channel;
	struct vi_capability cap;
};

/* what the DSP is doing */
enum media_state {
	MEDIA_IDLE	= 0,
	MEDIA_PREVIEW	= 1,
	MEDIA_ENCODING	= 2,
	MEDIA_ENC_STARTING = 7,
	MEDIA_STARTING	= 9,
	MEDIA_NEW	= 255,		/* idle, since the module was loaded */
};

#define MEDIA_STREAMS	4

struct media_memory {
	u32 bits;			/* the encoder's output, physical */
	u32 bits_size;
	u32 dsp;			/* the DSP's own */
	u32 dsp_size;
	u32 overlay;
	void *roi[MEDIA_STREAMS];	/* each stream's areas of interest */
};

#define OVERLAY_MEMORY	0x100000
#define ROI_SIZE	0x20000

enum stream_type {
	STREAM_H264	= 1,
	STREAM_MJPEG	= 2,
};

struct media_stream {
	u32 bit;
	u8 type;
	u8 channel;			/* that it is made from */
	u16 reserved;
	u16 width;
	u16 height;
	u16 x;
	u16 y;
};

#define MEDIA_CHANNELS	4
#define MIXER		1		/* the DSP's for overlays */

/* All that the parts share, under "lock" */
extern struct media {
	struct mutex lock;		/* held during an ioctl */
	enum media_state state;
	bool previewed;			/* since the module was loaded */
	bool slices;			/* the picture is done in slices */
	struct vi_info info;
	struct media_memory memory;
} media;

/* memory that the DSP knows: main.c */
enum {
	MEMORY_OVERLAY,
	MEMORY_WARP,
	MEMORY_RING,
	MEMORY_VENC,
	MEMORY_ROI,
	MEMORY_FIXED_PATTERN = MEMORY_ROI + MEDIA_STREAMS,
	MEMORY_ISP,			/* and what follows */
	MEMORY_PIECES = 64
};

struct memory_record {
	bool waiting;			/* the DSP does, for a picture */
	bool stopped;			/* by itself; only a reset would help */
	struct {
		void *at;
		u32 size;
	} piece[MEMORY_PIECES];
};

extern struct memory_record *dsp_memory;
void *dsp_memory_get(unsigned int piece, u32 size);
void dsp_memory_put(unsigned int piece);

/* memory the user can have in his address space */
enum media_map_id {
	MAP_NONE,
	MAP_BITS,
	MAP_DSP,
	MAP_OVERLAY,
	MAP_ROI,
	MAP_MOTION,
	MAPS,
};

/* of an open /dev/gk_video */
struct media_file {
	struct file *file;
	struct media_map {
		unsigned long start;
		unsigned long end;
		unsigned int users;
	} map[MAPS];
	enum media_map_id mapping;	/* what mmap() is for */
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
int VI_SOURCE_Ioctl(unsigned int cmd, unsigned long arg);
int VI_ADAPTER_Ioctl(unsigned int cmd, unsigned long arg);

/* ---- image processing ------------------------------------------------------- */

/* memory that user space maps, two buffers of it */
struct isp_motion_memory {
	u32 phys[2];
	void *virt[2];
	u32 size;			/* of the first */
};

int ISP_Init(void);
void ISP_Exit(void);
int ISP_Ioctl(unsigned int cmd, unsigned long arg);
int gk_get_idx_tabs_mem(struct isp_motion_memory *mem);
/* from the DSP's message of a frame; the addresses are the DSP's */
int ISP_RGB_PtrSet(u32 addr);
int ISP_CFA_PtrSet(u32 addr);
int ISP_HISTOGRAM_PtrSet(u32 addr, u32 count);
int ISP_STATISTIC_Ready(void);
void ISP_MainBufferSet(u32 width, u32 height);

/* ---- overlays --------------------------------------------------------------- */

#define OVERLAY_AREAS	3

struct overlay_area {
	u16 on;
	u16 width;
	u16 pitch;
	u16 height;
	u32 reserved;
	u16 x;
	u16 y;
	u32 clut;			/* number of the colour table */
	u32 picture;			/* in the user's mapping */
};

struct overlay {
	u32 streams;			/* a bit for each; it has to be one */
	u32 on;
	struct overlay_area area[OVERLAY_AREAS];
};

int REGION_OVERLAY_Ioctl(struct media_file *file, unsigned int cmd,
			 unsigned long arg);

/* ---- the kernel's, which has no header for them ------------------------------ */

int gk_set_ircut(u32 mode);
int gk_set_sensor_gpio(u32 mode);

/* ---- hal.ko ------------------------------------------------------------------ */

struct fw_info;
struct fw_version;

#define FW_VERSION_SIZE	12

int HAL_DSP_Init(void);
int HAL_DSP_Boot(int mode);
int HAL_DSP_Suspend(void);
int HAL_DSP_GetChipId(void);
bool HAL_DSP_HasRun(void);
bool HAL_DSP_IsRunning(void);
void HAL_DSP_Leave(void *record);
void *HAL_DSP_GetLeft(void);
int HAL_DSP_Return(void);
void HAL_DSP_Stop(void);
int HAL_DSP_SystemEvent(u32 event);
int HAL_DSP_IsEncToDec(void);
void HAL_DSP_WaitCmdqEmpty(void);
void HAL_DSP_SetTemporalFilter(u32 mode);
void HAL_DSP_StartDefaultCmd(void);
void HAL_DSP_EndDefaultCmd(void);
void HAL_DSP_StartCmdblk(void);
void HAL_DSP_EndCmdblk(void);
void *HAL_DSP2_Irq(void);
u32 HAL_DSP_GetInitDataVirt(void);
struct fw_info *HAL_Get_FwInfo(void);
struct fw_version *HAL_DSP_GetFwVersion(void);
int GK_DSP_LogInit(void);
void GK_DSP_LogExit(void);

void HAL_DSP_AdapterReset(void);
void HAL_DSP_Write(u32 number, const void *arg);

/* each sets the number of the command, and the DSP gets "len" bytes of it */
#define ISP_CMD(name)	int HAL_ISP_##name(u32 *cmd, unsigned int len)
ISP_CMD(SensorInputSetup);
ISP_CMD(RgbGainAdjustment);
ISP_CMD(VignetteCompensation);
ISP_CMD(3aStatisticsSetup);
ISP_CMD(RgbToYuvSetup);
ISP_CMD(NoiseFilterSetup);
ISP_CMD(BadPixelCorrectSetup);
ISP_CMD(CfaDomainLeakageFilterSetup);
ISP_CMD(Dnr3dMvStabilizerSetup);
ISP_CMD(Dnr3dGmvSetup);
ISP_CMD(FixedPatternNoiseCorrect);
ISP_CMD(CfaNoiseFilter);
ISP_CMD(DigitalGainSetLevel);
ISP_CMD(LocalExposure);
ISP_CMD(DemoasicFilter);
ISP_CMD(ColorCorrection);
ISP_CMD(ChromaMedianFilter);
ISP_CMD(ChromaScale);
ISP_CMD(LumaSharpening);
ISP_CMD(3aStatisticsSetup1);
ISP_CMD(3aStatisticsSetup2);
ISP_CMD(ZoomFactor);
ISP_CMD(AntiAliasingFilter);
ISP_CMD(BlackLevelGlobalOffset);
ISP_CMD(LumaSharpFir);
ISP_CMD(LumaSharpenEdgeCtrl);
ISP_CMD(LumaSharpenBlendCtrl);
ISP_CMD(LumaSharpenLevelCtrl);
ISP_CMD(LumaSharpenMiscCtrl);
ISP_CMD(Dnr3dMvStabilizerNewSetup);
ISP_CMD(MblkDenoiseSetup);
ISP_CMD(VpsParameterSetup);
#undef ISP_CMD

/* ---- system ---------------------------------------------------------------- */

enum channel_type {
	CHANNEL_OFF	= 0,
	CHANNEL_ENCODE	= 1,
	CHANNEL_DISPLAY	= 2,
};

/* One of the four pictures the DSP scales the video to. */
struct channel {
	u32 type;
	struct channel_format {
		u32 bit;
		u16 width;
		u16 height;
		u16 in_width;		/* the part of the video, or of the */
		u16 in_height;		/* first channel's picture, scaled */
		u16 x;
		u16 y;
		u8 deinterlace;
		u8 progressive_only;
		u16 reserved;
	} format;
	u16 width_max;			/* of the hardware */
	u16 height_max;
	u32 zoom_in_max;
	u32 zoom_out_max;
	u32 streams;			/* that are being encoded from it */
};

/* What the DSP has to have memory for. */
struct media_limits {
	struct media_size {
		u16 width;
		u16 height;
	} channel[MEDIA_CHANNELS];
	u32 reserved;
	u8 gop_m[MEDIA_STREAMS];
	u32 reserved1;
	u8 gop_n[MEDIA_STREAMS];
	u32 reserved2;
	u8 references[MEDIA_STREAMS];
	u32 reserved3;
	struct {
		u32 width;
		u32 height;
	} stream[MEDIA_STREAMS];
	u32 reserved4[8];
	u8 denoise;			/* in time */
	u8 streams;
	u8 channels;
	u8 reserved5;
	u32 cavlc_rate;
	u8 high_resolution;
	u8 reserved6[2];
	u8 no_oversampling;
	u8 hd_sdi;
	u8 denoise_mode;
	u8 one_buffer;
	u8 reserved7[2];		/* go to the DSP */
	u8 reencode[MEDIA_STREAMS];
	u8 reserved8[4];
	u8 reserved9;			/* goes to the DSP */
	u8 reserved10[2];
};

/* A message of the DSP; it sends one with each interrupt. The addresses are
 * the DSP's. */
struct dsp_msg {
	u32 mode;			/* 0: encoder */
	u32 number;
	u32 reserved[2];
	u32 cfa_statistics;
	u32 reserved1[9];
	u32 histogram;
	u32 reserved2[3];
	u32 main_picture;		/* 0 until there is one */
	u32 reserved3[5];
	u32 h264_frames;
	u32 reserved4[4];
	u32 state;			/* enum dsp_state */
	u16 running;
	u16 started;
	u32 reserved5;
	u32 limit;			/* enum dsp_limit */
	u32 histogram_count;
	u32 reserved6[2];
	u32 rgb_statistics;
	u32 reserved7;
	struct {
		u8 running;
		u8 reserved;
	} stream[MEDIA_STREAMS];
	u32 reserved8[5];
	u32 mjpeg_frames;
	u32 reserved9;
	u32 motion_pitch;
	u32 reserved10[2];
	u32 motion_blocks;		/* that move */
	u8 motion_map;			/* which of the five is this picture's */
	u8 reserved11[51];
};

enum dsp_state {
	DSP_PREVIEW	= 0,
	DSP_ENCODING	= 1,
	DSP_TIMER	= 6,
	DSP_OFF		= 7,
};

extern struct channel system_channels[MEDIA_CHANNELS];
extern struct media_limits system_limits;

int system_init(void);
void system_exit(void);
int system_ioctl(unsigned int cmd, unsigned long arg);
int system_motion_ioctl(struct media_file *file, unsigned int cmd,
			void __user *user);
int SYS_Get_ChipID(void);
void system_find_chip(void);
bool system_dsp_stays(void);
void system_set_temporal_filter(int filter);
u8 system_capture_id(unsigned int channel);
bool system_fields(const struct channel *c);
bool system_field_pairs(const struct channel *c);
u32 system_dsp_limit(void);
bool system_active(void);
int system_wait_frames(unsigned int n);
int system_wait_stream(unsigned int stream, bool running);
bool system_stream_running(unsigned int stream);

/* ---- encoder ---------------------------------------------------------------- */

extern struct media_stream venc_streams[MEDIA_STREAMS];

#define VENC_ALL	15

int venc_init(void);
void venc_exit(void);
int venc_ioctl(struct media_file *file, unsigned int cmd, unsigned long arg);
/* from the DSP's interrupt */
void venc_stream_idle(unsigned int stream);
void venc_message(const struct dsp_msg *msg);
void venc_preview_started(void);
void venc_reset(void);
int venc_stop_left(unsigned int stream);
int venc_stop(u32 streams);
void venc_get_ring(u32 *addr, u32 *size);

#endif
