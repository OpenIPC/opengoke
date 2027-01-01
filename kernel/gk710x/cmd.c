// SPDX-License-Identifier: GPL-2.0-only
/*
 * media.ko's DSP commands, packed for the wire.
 *
 * media.ko passes a number of its own and a struct; the DSP takes another
 * number and much the same struct with some fields moved or squeezed
 * together. The table says which bits go where. It was read off the SDK's
 * hal.ko from outside: each bit of the struct set in turn, and the command
 * that came out noted. tests/test_hal.py repeats that on both modules.
 */
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/string.h>

#include "hal.h"

struct field {
	u16 to;			/* bit in the command, from its first */
	u16 from;		/* bit in the struct, or the value if !bits */
	u16 bits;
};

#define F(to, from, bits)	{ to, from, bits }
#define C(byte, value)		{ (byte) * 8, value, 0 }
#define FIELDS(...)		(const struct field[]){ __VA_ARGS__, { 0 } }

static const struct command {
	u32 number;
	u16 wire;
	u8 len;
	u8 streams_at;		/* an encoder command: where the struct says
				   how many streams there are */
	const struct field *fields;	/* to an entry with .to = 0 */
} commands[] = {
	{ 0x10003, 0xff07, 16, 0, FIELDS(
		F(32, 0, 96)) },
	/* H.264 stream setup */
	{ 0x20002, 0x1002, 80, 80, FIELDS(
		F(30, 0, 2), F(32, 32, 569), F(608, 608, 32)) },
	/* MJPEG stream setup */
	{ 0x20003, 0x1003, 56, 56, FIELDS(
		F(30, 0, 2), F(32, 32, 384)) },
	{ 0x20004, 0x1003, 56, 0, FIELDS(
		F(32, 32, 384)) },
	{ 0x20005, 0x1004, 56, 0, FIELDS(
		F(32, 0, 64)) },
	{ 0x20006, 0x1005, 32, 0, FIELDS(
		F(32, 0, 64), C(24, 0x10), C(25, 0x80), C(26, 0x80)) },
	{ 0x20009, 0x1008, 8 },
	{ 0x2000a, 0x1009, 8, 0, FIELDS(
		F(32, 0, 8)) },
	{ 0x2000c, 0x100b, 28, 0, FIELDS(
		F(32, 32, 17), F(49, 56, 1), F(50, 64, 1), F(51, 72, 1),
		F(52, 80, 1), F(64, 88, 7), F(128, 0, 32), C(6, 0x20)) },
	{ 0x30001, 0x2001, 20, 0, FIELDS(
		F(32, 0, 128)) },
	{ 0x30002, 0x2002, 24, 0, FIELDS(
		C(5, 0x5e), C(6, 0x01), C(10, 0x01), C(14, 0x01), C(17, 0xa9),
		C(18, 0x01)) },
	{ 0x30007, 0x2007, 32, 0, FIELDS(
		F(32, 0, 224)) },
	{ 0x40001, 0x2100, 64, 0, FIELDS(
		F(32, 0, 32), F(80, 32, 304), F(384, 352, 128)) },
	{ 0x4001a, 0x2119, 24, 0, FIELDS(
		F(32, 0, 64)) },
	{ 0x4002a, 0x2129, 80, 0, FIELDS(
		F(32, 0, 96), F(192, 96, 264), F(480, 384, 160)) },
	{ 0x50001, 0x3001, 96, 0, FIELDS(
		F(32, 0, 128), F(192, 128, 32), F(352, 160, 100),
		F(452, 264, 3), F(455, 272, 1), F(456, 280, 52),
		F(508, 336, 4), F(512, 352, 64), F(584, 416, 1),
		F(585, 424, 1), F(586, 432, 1), F(587, 440, 1),
		F(588, 448, 1), F(589, 456, 1), F(590, 464, 1),
		F(592, 472, 16), F(608, 512, 160), C(72, 0x08)) },
	{ 0x50002, 0x3001, 96, 0, FIELDS(
		F(32, 0, 16), F(56, 24, 104), F(192, 128, 32),
		F(384, 192, 32), F(432, 240, 20), F(452, 264, 3),
		F(456, 280, 48), F(504, 280, 4), F(508, 336, 4),
		F(589, 456, 1), F(590, 464, 1), F(592, 472, 16), C(72, 0x08)) },
	/* H.264 start */
	{ 0x50004, 0x3004, 76, 76, FIELDS(
		F(30, 0, 2), F(32, 32, 201), F(240, 240, 89),
		F(336, 336, 128), F(472, 472, 32), F(512, 512, 56),
		F(576, 568, 32)) },
	/* encoder stop */
	{ 0x50007, 0x3007, 8, 8, FIELDS(
		F(30, 0, 2), C(4, 0x01)) },
	{ 0x60001, 0x4001, 96, 0, FIELDS(
		F(32, 32, 128), F(192, 192, 547), F(744, 744, 24)) },
	{ 0x60005, 0x4005, 4 },
	/* MJPEG start */
	{ 0x60006, 0x4006, 24, 22, FIELDS(
		F(30, 0, 2), F(32, 32, 144)) },
	{ 0x6000b, 0x4011, 128, 0, FIELDS(
		F(30, 0, 2), F(32, 32, 8), F(40, 64, 24), F(64, 96, 960)) },
	{ 0x70001, 0x5002, 32, 0, FIELDS(
		F(32, 0, 96), F(160, 96, 32)) },
	{ 0x70002, 0x5003, 28, 0, FIELDS(
		F(32, 0, 64), C(20, 0x01)) },
	{ 0x70004, 0x5005, 72, 0, FIELDS(
		F(32, 0, 96), C(16, 0x01), C(20, 0x01), C(24, 0x01)) },
	{ 0x70006, 0x5008, 8, 0, FIELDS(
		F(32, 0, 32)) },
	{ 0x70007, 0x5008, 8, 0, FIELDS(
		F(32, 0, 8)) },
	{ 0x70008, 0x5009, 8, 0, FIELDS(
		F(32, 0, 8)) },
	{ 0x70009, 0x5010, 120, 0, FIELDS(
		F(32, 0, 28), F(60, 32, 4), F(64, 64, 208), F(288, 288, 208),
		F(512, 512, 208), F(736, 736, 208)) },
	{ 0x80002, 0x6002, 20, 0, FIELDS(
		F(32, 0, 2), F(34, 8, 1), F(35, 16, 2), F(37, 24, 1),
		F(64, 32, 96)) },
	/* encoder size */
	{ 0x80003, 0x6003, 16, 13, FIELDS(
		F(30, 0, 2), F(32, 96, 2), F(64, 32, 64)) },
	{ 0x80004, 0x6004, 128, 82, FIELDS(
		F(30, 0, 2), F(32, 32, 426), F(480, 480, 176), F(664, 664, 8),
		F(704, 672, 88), F(792, 768, 32), F(832, 800, 65),
		F(897, 872, 1), F(898, 928, 1), F(899, 1008, 1),
		F(900, 952, 4), F(904, 880, 48), F(952, 936, 16),
		F(968, 960, 24), F(992, 992, 16)) },
	{ 0x80005, 0x6005, 8, 5, FIELDS(
		F(30, 0, 2), F(32, 32, 8)) },
	{ 0x80006, 0x6006, 64, 0, FIELDS(
		F(32, 0, 48), F(80, 80, 16), F(96, 48, 16), F(112, 96, 16),
		F(128, 64, 16), F(144, 112, 16), F(160, 256, 64),
		F(224, 352, 32), F(256, 128, 16), F(272, 192, 16),
		F(288, 144, 16), F(304, 208, 16), F(320, 160, 16),
		F(336, 224, 16), F(352, 176, 16), F(368, 240, 16),
		F(384, 416, 1), F(385, 456, 3), F(388, 464, 2),
		F(395, 424, 2), F(397, 432, 1), F(398, 440, 1),
		F(399, 448, 1), F(416, 384, 32), F(448, 320, 32),
		F(480, 480, 16), C(48, 0x40), C(49, 0x06)) },
	/* overlay areas */
	{ 0x80007, 0x6007, 64, 62, FIELDS(
		F(30, 0, 2), F(32, 32, 1), F(33, 48, 1), F(34, 56, 2),
		F(64, 64, 432)) },
	{ 0x80008, 0x6008, 12, 0, FIELDS(
		F(32, 0, 56)) },
	{ 0x90001, 0x7001, 20, 0, FIELDS(
		F(32, 0, 88), F(128, 96, 32)) },
	{ 0x90002, 0x7002, 32, 0, FIELDS(
		F(32, 0, 56), F(96, 64, 152)) },
	{ 0x90004, 0x7004, 40, 0, FIELDS(
		F(32, 0, 32), F(72, 40, 208), F(288, 256, 32)) },
	{ 0x90006, 0x7006, 12, 0, FIELDS(
		F(32, 0, 16), F(64, 32, 32)) },
	{ 0x90007, 0x7007, 12, 0, FIELDS(
		F(32, 0, 16), F(64, 32, 32)) },
	{ 0x90008, 0x7008, 12, 0, FIELDS(
		F(32, 0, 16), F(64, 32, 32)) },
	{ 0x90009, 0x7009, 8, 0, FIELDS(
		F(32, 0, 32)) },
	{ 0x9000a, 0x700a, 44, 0, FIELDS(
		F(32, 0, 320)) },
	{ 0x9000c, 0x700c, 8, 0, FIELDS(
		F(32, 0, 32)) },
	{ 0x9000d, 0x7100, 12, 0, FIELDS(
		F(32, 0, 64)) },
};

static void copy_bits(u8 *to, const u8 *from, const struct field *f)
{
	unsigned int t = f->to, s = f->from, n = f->bits;

	if (!((t | s) % 8)) {
		memcpy(to + t / 8, from + s / 8, n / 8);
		t += n / 8 * 8;
		s += n / 8 * 8;
		n %= 8;
	}
	for (; n; n--, t++, s++)
		to[t / 8] |= (from[s / 8] >> s % 8 & 1) << t % 8;
}

static void frame_rate(const u32 *arg)
{
	const u32 cmd[4] = { 0x100e, (arg[0] * 12288 + 24) / 48 };

	gk_dsp_issue_cmd(cmd, sizeof(cmd));
}

/* RGB to YUV as in BT.709, in 1/1024; then what is added */
static void default_yuv_matrix(void)
{
	static const struct {
		u32 wire;
		s16 m[9];
		s16 offset[5];
	} cmd = {
		0x2007,
		{ 187, 629, 63, -103, -346, 450, 450, -409, -41 },
		{ 0, 128, 128 },
	};

	BUILD_BUG_ON(sizeof(cmd) != 32);
	gk_dsp_issue_cmd(&cmd, sizeof(cmd));
}

void HAL_DSP_Write(u32 number, const void *arg)
{
	u8 cmd[CMD_SIZE] __aligned(4) = { 0 };
	const struct command *c;
	const struct field *f;

	if (number == 0x2000f)
		return frame_rate(arg);
	if (number == 0x30008)
		return default_yuv_matrix();

	for (c = commands; c->number != number; c++)
		if (c == commands + ARRAY_SIZE(commands) - 1) {
			/* media.ko has numbers that no firmware implements */
			pr_debug("hal: no command 0x%x\n", number);
			return;
		}

	*(u32 *)cmd = c->wire;
	for (f = c->fields; f && f->to; f++)
		if (f->bits)
			copy_bits(cmd, arg, f);
		else
			cmd[f->to / 8] |= f->from;

	if (c->streams_at)
		gk_dsp_issue_enc_cmd(cmd, c->len, ((u8 *)arg)[c->streams_at]);
	else
		gk_dsp_issue_cmd(cmd, c->len);
}
EXPORT_SYMBOL(HAL_DSP_Write);
