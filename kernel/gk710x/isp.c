// SPDX-License-Identifier: GPL-2.0-only
/*
 * ISP commands. The caller fills in the whole command but its number.
 */
#include <linux/module.h>

#include "hal.h"

#define ISP_CMD(name, number)						\
int HAL_ISP_##name(u32 *cmd, unsigned int len)				\
{									\
	cmd[0] = number;						\
	gk_dsp_issue_cmd(cmd, len);					\
	return 0;							\
}									\
EXPORT_SYMBOL(HAL_ISP_##name)

ISP_CMD(SensorInputSetup, 0x2001);
ISP_CMD(RgbGainAdjustment, 0x2002);
ISP_CMD(VignetteCompensation, 0x2003);
ISP_CMD(3aStatisticsSetup, 0x2004);
ISP_CMD(RgbToYuvSetup, 0x2007);
ISP_CMD(NoiseFilterSetup, 0x2009);
ISP_CMD(BadPixelCorrectSetup, 0x200a);
ISP_CMD(CfaDomainLeakageFilterSetup, 0x200c);
ISP_CMD(Dnr3dMvStabilizerSetup, 0x200d);
ISP_CMD(Dnr3dGmvSetup, 0x2010);
ISP_CMD(FixedPatternNoiseCorrect, 0x2106);
ISP_CMD(CfaNoiseFilter, 0x2107);
ISP_CMD(DigitalGainSetLevel, 0x2108);
ISP_CMD(LocalExposure, 0x2109);
ISP_CMD(DemoasicFilter, 0x210a);
ISP_CMD(ColorCorrection, 0x210c);
ISP_CMD(ChromaMedianFilter, 0x210d);
ISP_CMD(ChromaScale, 0x210e);
ISP_CMD(LumaSharpening, 0x210f);
ISP_CMD(3aStatisticsSetup1, 0x2110);
ISP_CMD(3aStatisticsSetup2, 0x2111);
ISP_CMD(ZoomFactor, 0x2117);
ISP_CMD(AntiAliasingFilter, 0x211b);
ISP_CMD(BlackLevelGlobalOffset, 0x211d);
ISP_CMD(LumaSharpFir, 0x2121);
ISP_CMD(LumaSharpenEdgeCtrl, 0x2130);
ISP_CMD(LumaSharpenBlendCtrl, 0x2131);
ISP_CMD(LumaSharpenLevelCtrl, 0x2132);
ISP_CMD(LumaSharpenMiscCtrl, 0x2133);
ISP_CMD(Dnr3dMvStabilizerNewSetup, 0x2136);
ISP_CMD(MblkDenoiseSetup, 0x2137);
ISP_CMD(VpsParameterSetup, 0x2138);
