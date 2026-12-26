// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2019 MediaTek Inc.
 */

#include <linux/backlight.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_panel.h>
#include <drm/drm_modes.h>
#include <linux/delay.h>
#include <drm/drm_connector.h>
#include <drm/drm_device.h>

#include <linux/gpio/consumer.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>
#include <video/of_videomode.h>
#include <video/videomode.h>

#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/of_graph.h>
#include <linux/platform_device.h>

#define CONFIG_MTK_PANEL_EXT
#if defined(CONFIG_MTK_PANEL_EXT)
#include "../mediatek/mediatek_v2/mtk_panel_ext.h"
#include "../mediatek/mediatek_v2/mtk_drm_graphics_base.h"
#endif

/* enable this to check panel self -bist pattern */
/* #define PANEL_BIST_PATTERN */
/****************TPS65132***********/
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
//#include "lcm_i2c.h"

static char bl_tb0[] = { 0x51, 0x0f, 0xff };

/*LCM_DEGREE default value*/
#define PROBE_FROM_DTS 0

#define FRAME_WIDTH        (1200)
#define HFP                (50)
#define HSA                (20)
#define HBP                (36)
#define HTOTAL             (FRAME_WIDTH + HFP + HSA + HBP)
#define FRAME_HEIGHT       (1920)
#define VFP_90             (410)
#define VFP_60             (1583)
#define VSA                (6)
#define VBP                (10)
#define VTOTAL_90       (FRAME_HEIGHT + VFP_90 + VSA + VBP)
#define VTOTAL_60       (FRAME_HEIGHT + VFP_60 + VSA + VBP)
#define FRAME_TOTAL_90  (VTOTAL_90 * HTOTAL)
#define FRAME_TOTAL_60  (VTOTAL_60 * HTOTAL)
#define VREFRESH_90     (90)
#define VREFRESH_60     (60)
#define CLK_90_X10      ((FRAME_TOTAL_90 * VREFRESH_90) / 100)
#define CLK_60_X10      ((FRAME_TOTAL_60 * VREFRESH_60) / 100)
#define CLK_90		    (((CLK_90_X10 % 10) != 0) ?             \
						(CLK_90_X10 / 10 + 1) : (CLK_90_X10 / 10))
#define CLK_60		    (((CLK_60_X10 % 10) != 0) ?             \
						(CLK_60_X10 / 10 + 1) : (CLK_60_X10 / 10))

#define PLL_CLK 388
static enum RES_SWITCH_TYPE res_switch_type = RES_SWITCH_NO_USE;
static int current_fps = 90;

struct lcm {
	struct device *dev;
	struct drm_panel panel;
	struct backlight_device *backlight;
	struct regulator *pm_enable_reg;
	struct gpio_desc *reset_gpio;
	struct gpio_desc *bias_pos;
	struct gpio_desc *bias_neg;
	bool prepared;
	bool enabled;

	unsigned int lcm_degree;

	int error;
};

#define lcm_dcs_write_seq(ctx, seq...)                                         \
	({                                                                     \
		const u8 d[] = { seq };                                        \
		BUILD_BUG_ON_MSG(ARRAY_SIZE(d) > 64,                           \
				 "DCS sequence too big for stack");            \
		lcm_dcs_write(ctx, d, ARRAY_SIZE(d));                          \
	})

#define lcm_dcs_write_seq_static(ctx, seq...)                                  \
	({                                                                     \
		static const u8 d[] = { seq };                                 \
		lcm_dcs_write(ctx, d, ARRAY_SIZE(d));                          \
	})

static inline struct lcm *panel_to_lcm(struct drm_panel *panel)
{
	return container_of(panel, struct lcm, panel);
}

#ifdef PANEL_SUPPORT_READBACK
static int lcm_dcs_read(struct lcm *ctx, u8 cmd, void *data, size_t len)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->dev);
	ssize_t ret;

	if (ctx->error < 0)
		return 0;

	ret = mipi_dsi_dcs_read(dsi, cmd, data, len);
	if (ret < 0) {
		dev_info(ctx->dev, "error %d reading dcs seq:(%#x)\n", ret,
			 cmd);
		ctx->error = ret;
	}

	return ret;
}

static void lcm_panel_get_data(struct lcm *ctx)
{
	u8 buffer[3] = { 0 };
	static int ret;

	pr_info("%s+\n", __func__);

	if (ret == 0) {
		ret = lcm_dcs_read(ctx, 0x0A, buffer, 1);
		pr_info("%s  0x%08x\n", __func__, buffer[0] | (buffer[1] << 8));
		dev_info(ctx->dev, "return %d data(0x%08x) to dsi engine\n",
			ret, buffer[0] | (buffer[1] << 8));
	}
}
#endif

static void lcm_dcs_write(struct lcm *ctx, const void *data, size_t len)
{
	struct mipi_dsi_device *dsi = to_mipi_dsi_device(ctx->dev);
	ssize_t ret;
	char *addr;

	if (ctx->error < 0)
		return;

	addr = (char *)data;
	if ((int)*addr < 0xB0)
		ret = mipi_dsi_dcs_write_buffer(dsi, data, len);
	else
		ret = mipi_dsi_generic_write(dsi, data, len);
	if (ret < 0) {
		dev_info(ctx->dev, "error %zd writing seq: %ph\n", ret, data);
		ctx->error = ret;
	}
}

static void lcm_panel_init(struct lcm *ctx)
{
	lcm_dcs_write_seq_static(ctx, 0xdf, 0x93, 0x86, 0x19);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xcb, 0x10);
	lcm_dcs_write_seq_static(ctx, 0xb2, 0x01, 0x23, 0x60, 0x55, 0x88, 0xdb);
	lcm_dcs_write_seq_static(ctx, 0xb6, 0x08, 0x00, 0x00, 0x00, 0xff, 0xff);
	lcm_dcs_write_seq_static(ctx, 0xbb, 0x00, 0x42, 0x00, 0x7f, 0x56, 0x33,
					0x33, 0x33, 0x00, 0x5a);
	lcm_dcs_write_seq_static(ctx, 0xbd, 0x00, 0x39);
	lcm_dcs_write_seq_static(ctx, 0xbf, 0x63, 0xe3, 0x30, 0x00, 0xc3, 0x03,
					0x90, 0x10);
	lcm_dcs_write_seq_static(ctx, 0xc0, 0x11, 0x40, 0x00, 0x40, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xc3, 0x03, 0x01, 0x42, 0x07, 0x00, 0x00,
				0x00, 0x10, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x02, 0x02,
				0x01, 0x01, 0x01, 0x08,	0x72, 0x71, 0x71, 0x71, 0x71, 0x01,
				0x6e, 0x71, 0x71, 0x71,	0x01, 0x6e, 0x71, 0x00, 0x01, 0x06,
				0x01, 0x06, 0x01, 0x06,	0x02, 0x1c, 0x0a, 0x10, 0x0a, 0x10,
				0x00, 0x57);
	lcm_dcs_write_seq_static(ctx, 0xc4, 0x01, 0x02, 0x00, 0x00, 0x10, 0x01,
				0x01, 0x01, 0x02, 0x02,	0x01, 0x01, 0x01, 0x08, 0x72, 0x71,
				0x01, 0x6e, 0x01, 0x6e,	0x01, 0x06, 0x01, 0x06, 0x01, 0x06,
				0x02, 0x1c, 0x01, 0x06,	0x01, 0x06, 0x00, 0x57);
	lcm_dcs_write_seq_static(ctx, 0xc6, 0x00, 0xf0, 0x01, 0x9a, 0x00, 0x0f,
				0x16, 0x82, 0x01, 0x00,	0x00, 0x01, 0x00, 0x01, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x10,	0x00, 0x00, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xc8, 0x3b, 0x80, 0x87, 0x00, 0x00, 0x00,
				0x00, 0x3a, 0x00, 0x22,	0x08);
	lcm_dcs_write_seq_static(ctx, 0xc9, 0x0b, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xcb, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xce, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x00,	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x00,	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x11, 0x11,	0x11, 0x11, 0x11, 0x11, 0x11, 0x11,
				0x00, 0x11, 0x11, 0x11,	0x11, 0x11, 0x11, 0x11, 0x11, 0x05,
				0x05, 0x05, 0x05, 0x05,	0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
				0x05, 0x05, 0x05, 0x05,	0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
				0x05);
	lcm_dcs_write_seq_static(ctx, 0xcf, 0x00, 0x00, 0x00, 0x30, 0x30, 0x00,
				0x30, 0x30, 0x30, 0x30,	0x30, 0x30, 0x30, 0x30, 0x00, 0x30,
				0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0x30, 0xaa, 0xaa, 0xaa,
				0xaa, 0xaa, 0xaa, 0xaa,	0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa,
				0xaa, 0xaa, 0xaa, 0xaa,	0xaa, 0xaa, 0xaa, 0xaa, 0xaa);
	lcm_dcs_write_seq_static(ctx, 0xd0, 0x00, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b,
				0x8b, 0x8b, 0x89, 0x89, 0x87, 0x87, 0x85, 0x85, 0x2b, 0x81,
				0x81, 0x9f, 0x9f, 0x9e,	0x9e, 0x94, 0x94);
	lcm_dcs_write_seq_static(ctx, 0xd1, 0x00, 0x2b, 0x2b, 0x2b, 0x2b, 0x2b,
				0x8a, 0x8a, 0x88, 0x88,	0x86, 0x86, 0x84, 0x84, 0x2b, 0x80,
				0x80, 0x9f, 0x9f, 0x9e,	0x9e, 0x94, 0x94);
	lcm_dcs_write_seq_static(ctx, 0xd4, 0x10, 0x00, 0x00, 0x00, 0x0b, 0x05,
				0x00, 0x00, 0x00, 0x00, 0x24, 0x00, 0x80, 0x00, 0x00, 0x07,
				0x00, 0x00, 0x01, 0x04);
	lcm_dcs_write_seq_static(ctx, 0xd5, 0x02, 0x18, 0x30, 0x00, 0x00, 0x00,
				0x01, 0x00, 0x00, 0x00,	0xe0, 0x00, 0x00, 0x00, 0x07, 0x32,
				0x5a, 0x10, 0x0e, 0x63, 0x00, 0x02, 0x00, 0x01, 0x73, 0x00,
				0x0e, 0x04, 0x00, 0x00,	0x00, 0x00, 0x71, 0x00, 0x04, 0x10,
				0x00, 0x00, 0x00, 0x00,	0x00, 0x00, 0x00, 0x05, 0x08, 0x02,
				0x02, 0x00, 0x1b, 0x00,	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xd7, 0x00, 0x3b, 0x3b, 0x3b, 0x3b, 0x3b,
				0x3b, 0x3b, 0x3b, 0x3b,	0x3b, 0x3b, 0x3b, 0x3b, 0x53, 0x3b,
				0x3b, 0x3b);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xb5, 0x64);
	lcm_dcs_write_seq_static(ctx, 0xc8, 0x04, 0x01, 0x04);
	lcm_dcs_write_seq_static(ctx, 0xb9, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xc2, 0x00, 0x00, 0x05, 0x55, 0x55, 0x56,
				0xaa, 0xab, 0xff, 0xf0,	0x30, 0x33, 0x44, 0x61, 0x8b, 0xac,
				0xc8, 0xdf, 0xf4, 0x06, 0x17, 0x35, 0x4e, 0x65, 0x78, 0x89,
				0x98, 0xa7, 0xb4, 0xcc,	0xe4, 0xfc, 0x16, 0x33, 0x56, 0x6a,
				0x82, 0x9d, 0xbd, 0xe7, 0x1e, 0x42, 0x70, 0x8d, 0xb1, 0xde,
				0xfc);
	lcm_dcs_write_seq_static(ctx, 0xc3, 0x00, 0x00, 0x05, 0x55, 0x55, 0x56,
				0xaa, 0xab, 0xff, 0xf0,	0x30, 0x33, 0x44, 0x61, 0x8b, 0xac,
				0xc8, 0xdf, 0xf4, 0x06, 0x17, 0x35, 0x4e, 0x65, 0x78, 0x89,
				0x98, 0xa7, 0xb4, 0xcc,	0xe4, 0xfc, 0x16, 0x33, 0x56, 0x6a,
				0x82, 0x9d, 0xbd, 0xe7,	0x1e, 0x42, 0x70, 0x8d, 0xb1, 0xde,
				0xfc);
	lcm_dcs_write_seq_static(ctx, 0xc4, 0x00, 0x00, 0x05, 0x55, 0x55, 0x56,
				0xaa, 0xab, 0xff, 0xf0,	0x30, 0x33, 0x44, 0x61, 0x8b, 0xac,
				0xc8, 0xdf, 0xf4, 0x06, 0x17, 0x35, 0x4e, 0x65, 0x78, 0x89,
				0x98, 0xa7, 0xb4, 0xcc,	0xe4, 0xfc, 0x16, 0x33, 0x56, 0x6a,
				0x82, 0x9d, 0xbd, 0xe7,	0x1e, 0x42, 0x70, 0x8d, 0xb1, 0xde,
				0xfc);
	lcm_dcs_write_seq_static(ctx, 0xc5, 0x00, 0x00, 0x05, 0x55, 0x55, 0x56,
				0xaa, 0xab, 0xff, 0xf0,	0x30, 0x33, 0x44, 0x61, 0x8b, 0xac,
				0xc8, 0xdf, 0xf4, 0x06,	0x17, 0x35, 0x4e, 0x65, 0x78, 0x89,
				0x98, 0xa7, 0xb4, 0xcc,	0xe4, 0xfc, 0x16, 0x33, 0x56, 0x6a,
				0x82, 0x9d, 0xbd, 0xe7,	0x1e, 0x42, 0x70, 0x8d, 0xb1, 0xde,
				0xfc);
	lcm_dcs_write_seq_static(ctx, 0xc6, 0x00, 0x00, 0x05, 0x55, 0x55, 0x56,
				0xaa, 0xab, 0xff, 0xf0,	0x30, 0x33, 0x44, 0x61, 0x8b, 0xac,
				0xc8, 0xdf, 0xf4, 0x06,	0x17, 0x35, 0x4e, 0x65, 0x78, 0x89,
				0x98, 0xa7, 0xb4, 0xcc,	0xe4, 0xfc, 0x16, 0x33, 0x56, 0x6a,
				0x82, 0x9d, 0xbd, 0xe7,	0x1e, 0x42, 0x70, 0x8d, 0xb1, 0xde,
				0xfc);
	lcm_dcs_write_seq_static(ctx, 0xc7, 0x00, 0x00, 0x05, 0x55, 0x55, 0x56,
				0xaa, 0xab, 0xff, 0xf0,	0x30, 0x33, 0x44, 0x61, 0x8b, 0xac,
				0xc8, 0xdf, 0xf4, 0x06,	0x17, 0x35, 0x4e, 0x65, 0x78, 0x89,
				0x98, 0xa7, 0xb4, 0xcc,	0xe4, 0xfc, 0x16, 0x33, 0x56, 0x6a,
				0x82, 0x9d, 0xbd, 0xe7,	0x1e, 0x42, 0x70, 0x8d, 0xb1, 0xde,
				0xfc);
	lcm_dcs_write_seq_static(ctx, 0xc9, 0x05, 0x7f, 0x00, 0x55, 0x55, 0x55,
				0x99, 0x99, 0x99, 0x00,	0x00, 0x40, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xd1, 0x11, 0x4f, 0x0c, 0x1c, 0x1c, 0x00,
				0x00, 0x00, 0x03, 0x10, 0x02, 0xa4, 0x03, 0x10, 0x01, 0xa4,
				0xbd, 0x03, 0x10, 0x02,	0xa4, 0x03, 0x10, 0x01, 0xa4, 0xbd,
				0x00, 0x00, 0x00, 0x00,	0x00, 0x00, 0x00, 0x00, 0x6f, 0x12,
				0xf7, 0x55, 0xa1, 0xca,	0x65, 0x30, 0x21, 0x2e, 0x69, 0x2e,
				0x69, 0x10, 0x95);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x02);
	lcm_dcs_write_seq_static(ctx, 0xb4, 0x02, 0x06, 0x4e, 0xa0);
	lcm_dcs_write_seq_static(ctx, 0xbf, 0x00, 0x1c, 0x1);
	lcm_dcs_write_seq_static(ctx, 0xc1, 0x00, 0x10, 0x48, 0x00, 0x40, 0x40,
				0x00, 0x03, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xc2, 0x02, 0x42, 0xd0, 0x02, 0x00, 0xc4,
				0x61, 0x73, 0xfb);
	lcm_dcs_write_seq_static(ctx, 0xc4, 0x02, 0x11, 0x07, 0x00, 0x1a);
	lcm_dcs_write_seq_static(ctx, 0xc5, 0x07, 0xff, 0xff, 0x07, 0xff, 0xff);
	lcm_dcs_write_seq_static(ctx, 0xc6, 0x43, 0x05, 0x04);
	lcm_dcs_write_seq_static(ctx, 0xd6, 0x03, 0x40, 0x01, 0x01, 0x0d, 0x40,
				0x10, 0x64, 0x70);
	lcm_dcs_write_seq_static(ctx, 0xe6, 0x14, 0x0c, 0x40);
	lcm_dcs_write_seq_static(ctx, 0xee, 0x10, 0x01, 0x10);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x03);
	lcm_dcs_write_seq_static(ctx, 0xd1, 0x05, 0x10);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x04);
	lcm_dcs_write_seq_static(ctx, 0xc0, 0x01);
	lcm_dcs_write_seq_static(ctx, 0xc1, 0x00, 0x11, 0x00, 0x00, 0x8b, 0x30,
				0x80, 0x07, 0x80, 0x04,	0xb0, 0x00, 0x28, 0x02, 0x58, 0x02,
				0x58, 0x02, 0x00, 0x02,	0x5e, 0x00, 0x20, 0x03, 0xbf, 0x00,
				0x08, 0x00, 0x0e, 0x02,	0xe0, 0x02, 0x4a, 0x18, 0x00, 0x10,
				0xf0, 0x03, 0x0c, 0x20,	0x00, 0x06, 0x0b, 0x0b, 0x33, 0x0e,
				0x1c, 0x2a, 0x38, 0x46,	0x54, 0x62, 0x69, 0x70, 0x77, 0x79,
				0x7b, 0x7d, 0x7e, 0x01,	0x02, 0x01, 0x00, 0x09, 0x40, 0x09,
				0xbe, 0x19, 0xfc, 0x19,	0xfa, 0x19, 0xf8, 0x1a, 0x38, 0x1a,
				0x78, 0x1a, 0xb6, 0x2a,	0xb6, 0x2a, 0xf4, 0x2a, 0xf4, 0x4b,
				0x34, 0x63, 0x74, 0x00,	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x00,	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x00,	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x00, 0x00,	0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
				0x00, 0x00, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xc4, 0x32, 0x20, 0xc8, 0x00, 0x14);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x07);
	lcm_dcs_write_seq_static(ctx, 0xde, 0x00);
	lcm_dcs_write_seq_static(ctx, 0xb3, 0x01, 0x00, 0x00, 0x88);
	lcm_dcs_write_seq_static(ctx, 0x35, 0x00);

	lcm_dcs_write_seq_static(ctx, MIPI_DCS_EXIT_SLEEP_MODE);
	msleep(120);
	lcm_dcs_write_seq_static(ctx, MIPI_DCS_SET_DISPLAY_ON);

	lcm_dcs_write_seq_static(ctx, 0x53, 0x24);
	lcm_dcs_write_seq(ctx, bl_tb0[0], bl_tb0[1], bl_tb0[2]);

	pr_info("%s-\n", __func__);
}

static int lcm_disable(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);

	if (!ctx->enabled)
		return 0;

	if (ctx->backlight) {
		ctx->backlight->props.power = FB_BLANK_POWERDOWN;
		backlight_update_status(ctx->backlight);
	}

	ctx->enabled = false;

	return 0;
}

static int lcm_unprepare(struct drm_panel *panel)
{

	struct lcm *ctx = panel_to_lcm(panel);

	if (!ctx->prepared)
		return 0;

	usleep_range(1000, 1100);
	lcm_dcs_write_seq_static(ctx, MIPI_DCS_SET_DISPLAY_OFF);
	msleep(50);
	lcm_dcs_write_seq_static(ctx, MIPI_DCS_ENTER_SLEEP_MODE);
	msleep(100);

	ctx->reset_gpio = devm_gpiod_get(ctx->dev, "reset", GPIOD_ASIS);
	if(!IS_ERR(ctx->reset_gpio)) {
		gpiod_set_value(ctx->reset_gpio, 0);
		devm_gpiod_put(ctx->dev, ctx->reset_gpio);
	}

	ctx->bias_neg =
		devm_gpiod_get_index(ctx->dev, "bias", 1, GPIOD_ASIS);
	if(!IS_ERR(ctx->bias_neg)) {
		gpiod_set_value(ctx->bias_neg, 0);
		devm_gpiod_put(ctx->dev, ctx->bias_neg);
	}
	usleep_range(1000, 1100);

	ctx->bias_pos =
		devm_gpiod_get_index(ctx->dev, "bias", 0, GPIOD_ASIS);
	if(!IS_ERR(ctx->bias_pos)) {
		gpiod_set_value(ctx->bias_pos, 0);
		devm_gpiod_put(ctx->dev, ctx->bias_pos);
	}
	usleep_range(1000, 1100);

	if(!ctx->pm_enable_reg)
		if(regulator_disable(ctx->pm_enable_reg))
			dev_info(ctx->dev, "%s pm disable failed\n", __func__);

	ctx->error = 0;
	ctx->prepared = false;

	return 0;
}

static int lcm_prepare(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);
	int ret;

	pr_info("%s+\n", __func__);
	if (ctx->prepared)
		return 0;

	if(!ctx->pm_enable_reg)
		if(regulator_enable(ctx->pm_enable_reg))
			dev_info(ctx->dev, "%s pm enable failed\n", __func__);

	ctx->bias_pos =
		devm_gpiod_get_index(ctx->dev, "bias", 0, GPIOD_ASIS);
	if(!IS_ERR(ctx->bias_pos)) {
		gpiod_set_value(ctx->bias_pos, 1);
		devm_gpiod_put(ctx->dev, ctx->bias_pos);
	}
	usleep_range(2000, 2100);

	ctx->bias_neg =
		devm_gpiod_get_index(ctx->dev, "bias", 1, GPIOD_ASIS);
	if(!IS_ERR(ctx->bias_neg)) {
		gpiod_set_value(ctx->bias_neg, 1);
		devm_gpiod_put(ctx->dev, ctx->bias_neg);
	}
	usleep_range(1000, 1100);

	ctx->reset_gpio = devm_gpiod_get(ctx->dev, "reset", GPIOD_ASIS);
	if(!IS_ERR(ctx->reset_gpio)) {
		gpiod_set_value(ctx->reset_gpio, 0);
		usleep_range(10000, 11000);
		gpiod_set_value(ctx->reset_gpio, 1);
		usleep_range(1000, 1100);
		gpiod_set_value(ctx->reset_gpio, 0);
		usleep_range(1000, 1100);
		gpiod_set_value(ctx->reset_gpio, 1);
		msleep(85);
		devm_gpiod_put(ctx->dev, ctx->reset_gpio);
	}

	lcm_panel_init(ctx);

	ret = ctx->error;
	if (ret < 0)
		lcm_unprepare(panel);

	ctx->prepared = true;
#ifdef PANEL_SUPPORT_READBACK
	lcm_panel_get_data(ctx);
#endif

	pr_info("%s-\n", __func__);
	return ret;
}

static int lcm_enable(struct drm_panel *panel)
{
	struct lcm *ctx = panel_to_lcm(panel);

	if (ctx->enabled)
		return 0;

	if (ctx->backlight) {
		ctx->backlight->props.power = FB_BLANK_UNBLANK;
		backlight_update_status(ctx->backlight);
	}

	ctx->enabled = true;

	return 0;
}

static const struct drm_display_mode default_mode = {
	.clock = CLK_60,
	.hdisplay = FRAME_WIDTH,
	.hsync_start = FRAME_WIDTH + HFP,
	.hsync_end = FRAME_WIDTH + HFP + HSA,
	.htotal = FRAME_WIDTH + HFP + HSA + HBP,
	.vdisplay = FRAME_HEIGHT,
	.vsync_start = FRAME_HEIGHT + VFP_60,
	.vsync_end = FRAME_HEIGHT + VFP_60 + VSA,
	.vtotal = FRAME_HEIGHT + VFP_60 + VSA + VBP,
};

static const struct drm_display_mode performance_mode_90hz = {
	.clock = CLK_90,
	.hdisplay = FRAME_WIDTH,
	.hsync_start = FRAME_WIDTH + HFP,
	.hsync_end = FRAME_WIDTH + HFP + HSA,
	.htotal = FRAME_WIDTH + HFP + HSA + HBP,
	.vdisplay = FRAME_HEIGHT,
	.vsync_start = FRAME_HEIGHT + VFP_90,
	.vsync_end = FRAME_HEIGHT + VFP_90 + VSA,
	.vtotal = FRAME_HEIGHT + VFP_90 + VSA + VBP,
};

#if defined(CONFIG_MTK_PANEL_EXT)
static struct mtk_panel_params ext_params = {
	.pll_clk = PLL_CLK,
	.cust_esd_check = 0,
	.esd_check_enable = 0,
	.lcm_degree = PROBE_FROM_DTS,
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,
	.dsc_param_load_mode = 0, //0: default flow; 1: key param only; 2: full control
	.dsc_params = {
		.enable = 1,
		.ver = 17,
		.slice_mode = 1,
		.rgb_swap = 0,
		.dsc_cfg = 34,
		.rct_on = 1,
		.bit_per_channel = 8,
		.dsc_line_buf_depth = 11,
		.bp_enable = 1,
		.bit_per_pixel = 128,
		.pic_height = FRAME_HEIGHT,
		.pic_width = FRAME_WIDTH,
		.slice_height = 40,
		.slice_width = 600,
		.chunk_size = 600,
		.xmit_delay = 512,
		.dec_delay = 606,
		.scale_value = 32,
		.increment_interval = 959,
		.decrement_interval = 8,
		.line_bpg_offset = 14,
		.nfl_bpg_offset = 736,
		.slice_bpg_offset = 586,
		.initial_offset = 6144,
		.final_offset = 4336,
		.flatness_minqp = 3,
		.flatness_maxqp = 12,
		.rc_model_size = 8192,
		.rc_edge_factor = 6,
		.rc_quant_incr_limit0 = 11,
		.rc_quant_incr_limit1 = 11,
		.rc_tgt_offset_hi = 3,
		.rc_tgt_offset_lo = 3,
		},
	.data_rate = PLL_CLK * 2,
};

static struct mtk_panel_params ext_params_90hz = {
	.pll_clk = PLL_CLK,
	.cust_esd_check = 0,
	.esd_check_enable = 0,
	.lcm_degree = PROBE_FROM_DTS,
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,
	.dsc_param_load_mode = 0, //0: default flow; 1: key param only; 2: full control
	.dsc_params = {
		.enable = 1,
		.ver = 17,
		.slice_mode = 1,
		.rgb_swap = 0,
		.dsc_cfg = 34,
		.rct_on = 1,
		.bit_per_channel = 8,
		.dsc_line_buf_depth = 11,
		.bp_enable = 1,
		.bit_per_pixel = 128,
		.pic_height = FRAME_HEIGHT,
		.pic_width = FRAME_WIDTH,
		.slice_height = 40,
		.slice_width = 600,
		.chunk_size = 600,
		.xmit_delay = 512,
		.dec_delay = 606,
		.scale_value = 32,
		.increment_interval = 959,
		.decrement_interval = 8,
		.line_bpg_offset = 14,
		.nfl_bpg_offset = 736,
		.slice_bpg_offset = 586,
		.initial_offset = 6144,
		.final_offset = 4336,
		.flatness_minqp = 3,
		.flatness_maxqp = 12,
		.rc_model_size = 8192,
		.rc_edge_factor = 6,
		.rc_quant_incr_limit0 = 11,
		.rc_quant_incr_limit1 = 11,
		.rc_tgt_offset_hi = 3,
		.rc_tgt_offset_lo = 3,
		},
	.data_rate = PLL_CLK * 2,
};

static int panel_ata_check(struct drm_panel *panel)
{
	/* Customer test by own ATA tool */
	return 1;
}

static int lcm_setbacklight_cmdq(void *dsi, dcs_write_gce cb, void *handle,
				 unsigned int level)
{

	if (level > 255)
		level = 255;

	pr_info("%s backlight = -%d\n", __func__, level);

	level = level * 4095 / 255;
	bl_tb0[1] = ((level >> 8) & 0xf);
	bl_tb0[2] = (level & 0xff);

	if (!cb)
		return -1;

	cb(dsi, handle, bl_tb0, ARRAY_SIZE(bl_tb0));
	return 0;
}

struct drm_display_mode *get_mode_by_id(struct drm_connector *connector,
	unsigned int mode)
{
	struct drm_display_mode *m;
	unsigned int i = 0;

	list_for_each_entry(m, &connector->modes, head) {
		if (i == mode)
			return m;
		i++;
	}
	return NULL;
}

static int mtk_panel_ext_param_set(struct drm_panel *panel,
			struct drm_connector *connector, unsigned int mode)
{
	struct mtk_panel_ext *ext = find_panel_ext(panel);
	int ret = 0;
	int dst_fps = 0;
	struct drm_display_mode *m = get_mode_by_id(connector, mode);

	dst_fps = m ? drm_mode_vrefresh(m) : -EINVAL;

	if (dst_fps == 60) {
		ext_params.skip_vblank = 0;
		ext->params = &ext_params;
	} else if (dst_fps == 90)
		ext->params = &ext_params_90hz;
	else if (dst_fps == 30) {
		ext_params.skip_vblank = 2;
		ext->params = &ext_params;
	} else if (dst_fps == 10) {
		ext_params.skip_vblank = 6;
		ext->params = &ext_params;
	} else {
		pr_info("%s, dst_fps %d\n", __func__, dst_fps);
		ret = -EINVAL;
	}

	if (!ret)
		current_fps = drm_mode_vrefresh(m);

	return ret;
}

static int mtk_panel_ext_param_get(struct drm_panel *panel,
	struct drm_connector *connector,
	struct mtk_panel_params **ext_param,
	unsigned int mode)
{
	int ret = 0;
	struct drm_display_mode *m = get_mode_by_id(connector, mode);

	if (drm_mode_vrefresh(m) == 90)
		*ext_param = &ext_params_90hz;
	else if (drm_mode_vrefresh(m) == 60)
		*ext_param = &ext_params;
	else if (drm_mode_vrefresh(m) == 30)
		*ext_param = &ext_params;
	else if (drm_mode_vrefresh(m) == 24)
		*ext_param = &ext_params;
	else if (drm_mode_vrefresh(m) == 10)
		*ext_param = &ext_params;
	else
		ret = 1;

	if (!ret)
		current_fps = drm_mode_vrefresh(m);

	return ret;
}

enum RES_SWITCH_TYPE mtk_get_res_switch_type(void)
{
	pr_info("res_switch_type: %d\n", res_switch_type);
	return res_switch_type;
}

#define REAL_MODE_NUM           (3)
int mtk_scaling_mode_mapping(int mode_idx)
{
	return (mode_idx % REAL_MODE_NUM);
}

static void mode_switch_to_90(struct drm_panel *panel)
{
}

static void mode_switch_to_60(struct drm_panel *panel)
{
}

static int mode_switch(struct drm_panel *panel,
		struct drm_connector *connector, unsigned int cur_mode,
		unsigned int dst_mode, enum MTK_PANEL_MODE_SWITCH_STAGE stage)
{
	int ret = 0;
	int dst_fps = 0;
	struct drm_display_mode *m = get_mode_by_id(connector, dst_mode);

	pr_info("%s cur_mode = %d dst_mode %d\n", __func__, cur_mode, dst_mode);

	dst_fps = m ? drm_mode_vrefresh(m) : -EINVAL;

	if (dst_fps == 60) {
		mode_switch_to_60(panel);
	} else if (dst_fps == 90) {
		mode_switch_to_90(panel);
	} else {
		pr_info("%s, dst_fps %d not support\n", __func__, dst_fps);
		ret = -EINVAL;
	}

	return ret;
}

static int panel_ext_reset(struct drm_panel *panel, int on)
{
	struct lcm *ctx = panel_to_lcm(panel);

	ctx->reset_gpio =
		devm_gpiod_get(ctx->dev, "reset", GPIOD_ASIS);
	gpiod_set_value(ctx->reset_gpio, on);
	devm_gpiod_put(ctx->dev, ctx->reset_gpio);

	return 0;
}

static struct mtk_panel_funcs ext_funcs = {
	.reset = panel_ext_reset,
	.set_backlight_cmdq = lcm_setbacklight_cmdq,
	.ext_param_set = mtk_panel_ext_param_set,
	.ext_param_get = mtk_panel_ext_param_get,
	.mode_switch = mode_switch,
	.ata_check = panel_ata_check,
	.get_res_switch_type = mtk_get_res_switch_type,
	.scaling_mode_mapping = mtk_scaling_mode_mapping,
};
#endif

struct panel_desc {
	const struct drm_display_mode *modes;
	unsigned int num_modes;

	unsigned int bpc;

	struct {
		unsigned int width;
		unsigned int height;
	} size;

	/**
	 * @prepare: the time (in milliseconds) that it takes for the panel to
	 *	   become ready and start receiving video data
	 * @enable: the time (in milliseconds) that it takes for the panel to
	 *	  display the first valid frame after starting to receive
	 *	  video data
	 * @disable: the time (in milliseconds) that it takes for the panel to
	 *	   turn the display off (no content is visible)
	 * @unprepare: the time (in milliseconds) that it takes for the panel
	 *		 to power itself down completely
	 */
	struct {
		unsigned int prepare;
		unsigned int enable;
		unsigned int disable;
		unsigned int unprepare;
	} delay;
};

static int lcm_get_modes(struct drm_panel *panel,
					struct drm_connector *connector)
{
	struct drm_display_mode *mode;
	struct drm_display_mode *mode2;

	mode = drm_mode_duplicate(connector->dev, &performance_mode_90hz);
	if (!mode) {
		dev_info(connector->dev->dev, "failed to add mode %ux%ux@%u\n",
			 performance_mode_90hz.hdisplay, performance_mode_90hz.vdisplay,
			 drm_mode_vrefresh(&performance_mode_90hz));
		return -ENOMEM;
	}

	drm_mode_set_name(mode);
	mode->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_probed_add(connector, mode);

	mode2 = drm_mode_duplicate(connector->dev, &default_mode);
	if (!mode2) {
		dev_info(connector->dev->dev, "failed to add mode %ux%ux@%u\n",
			 default_mode.hdisplay, default_mode.vdisplay,
			 drm_mode_vrefresh(&default_mode));
		return -ENOMEM;
	}

	drm_mode_set_name(mode2);
	mode2->type = DRM_MODE_TYPE_DRIVER;
	drm_mode_probed_add(connector, mode2);

	return 1;
}

static const struct drm_panel_funcs lcm_drm_funcs = {
	.disable = lcm_disable,
	.unprepare = lcm_unprepare,
	.prepare = lcm_prepare,
	.enable = lcm_enable,
	.get_modes = lcm_get_modes,
};

static int lcm_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct device_node *dsi_node, *remote_node = NULL, *endpoint = NULL;
	struct lcm *ctx;
	struct device_node *backlight;
	unsigned int res_switch;
	unsigned int value;
	unsigned int lcm_degree;
	int ret;
	int probe_ret;
	struct mtk_panel_params *ext_param = NULL;

	pr_info("%s+ jd9366ts_wuxga_vdo_csot_ktz8868\n", __func__);
	dsi_node = of_get_parent(dev->of_node);
	if (dsi_node) {
		endpoint = of_graph_get_next_endpoint(dsi_node, NULL);
		if (endpoint) {
			remote_node = of_graph_get_remote_port_parent(endpoint);
			if (!remote_node) {
				pr_info("No panel connected,skip probe lcm\n");
				return -ENODEV;
			}
			pr_info("device node name:%s\n", remote_node->name);
		}
	}
	if (remote_node != dev->of_node) {
		pr_info("%s+ skip probe due to not current lcm\n", __func__);
		return -ENODEV;
	}

	ctx = devm_kzalloc(dev, sizeof(struct lcm), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->dev = dev;
	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			MIPI_DSI_MODE_LPM | MIPI_DSI_MODE_NO_EOT_PACKET |
			MIPI_DSI_CLOCK_NON_CONTINUOUS;

	ret = of_property_read_u32(dev->of_node, "res-switch", &res_switch);
	if (ret < 0)
		res_switch = 0;
	else
		res_switch_type = (enum RES_SWITCH_TYPE)res_switch;

	value = 0;
	ret = of_property_read_u32(dev->of_node, "rc-enable", &value);
	if (ret < 0)
		value = 0;
	else {
		ext_params.round_corner_en = value;
		ext_params_90hz.round_corner_en = value;
	}
	pr_info("%s+ round_corner_en %d\n", __func__,ext_params.round_corner_en);

	backlight = of_parse_phandle(dev->of_node, "backlight", 0);
	if (backlight) {
		ctx->backlight = of_find_backlight_by_node(backlight);
		of_node_put(backlight);

		if (!ctx->backlight)
			dev_info(dev, "cannot get backlight\n");
	}

	ctx->pm_enable_reg = devm_regulator_get(dev, "pm-enable");
	if (IS_ERR(ctx->pm_enable_reg)) {
		dev_info(dev, "cannot get pm-enable regulator\n");
		ctx->pm_enable_reg = NULL;
	} else {
		/* VRF 1.8V */
		regulator_set_voltage(ctx->pm_enable_reg, 1800000, 1800000);
		if (regulator_enable(ctx->pm_enable_reg))
			dev_info(dev, "pm enable failed\n");
	}

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset_gpio))
		dev_info(dev, "cannot get reset-gpios %ld\n", PTR_ERR(ctx->reset_gpio));
	devm_gpiod_put(dev, ctx->reset_gpio);

	ctx->bias_pos = devm_gpiod_get_index(dev, "bias", 0, GPIOD_ASIS);
	if (IS_ERR(ctx->bias_pos))
		dev_info(dev, "cannot get bias-gpios 0 %ld\n", PTR_ERR(ctx->bias_pos));
	devm_gpiod_put(dev, ctx->bias_pos);

	ctx->bias_neg = devm_gpiod_get_index(dev, "bias", 1, GPIOD_ASIS);
	if (IS_ERR(ctx->bias_neg))
		dev_info(dev, "cannot get bias-gpios 1 %ld\n", PTR_ERR(ctx->bias_neg));
	devm_gpiod_put(dev, ctx->bias_neg);

	ctx->prepared = true;
	ctx->enabled = true;

	drm_panel_init(&ctx->panel, dev, &lcm_drm_funcs, DRM_MODE_CONNECTOR_DSI);

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0)
		drm_panel_remove(&ctx->panel);

#if defined(CONFIG_MTK_PANEL_EXT)
	mtk_panel_tch_handle_reg(&ctx->panel);

	if (current_fps == 90)
		ext_param = &ext_params_90hz;
	else
		ext_param = &ext_params;

	ret = mtk_panel_ext_create(dev, ext_param, &ext_funcs, &ctx->panel);
	if (ret < 0)
		return ret;
	probe_ret = of_property_read_u32(dev->of_node, "lcm-degree", &lcm_degree);
	if (probe_ret < 0)
		lcm_degree = 0;
	else
		ext_param->lcm_degree = lcm_degree;
	pr_info("lcm_degree: %d\n", ext_param->lcm_degree);
#endif
	pr_info("%s- jd9366ts_wuxga_vdo_csot_ktz8868\n", __func__);

	return ret;
}

static void lcm_remove(struct mipi_dsi_device *dsi)
{
	struct lcm *ctx = mipi_dsi_get_drvdata(dsi);
#if defined(CONFIG_MTK_PANEL_EXT)
	struct mtk_panel_ctx *ext_ctx = find_panel_ctx(&ctx->panel);
#endif

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
#if defined(CONFIG_MTK_PANEL_EXT)
	mtk_panel_detach(ext_ctx);
	mtk_panel_remove(ext_ctx);
#endif

}

static const struct of_device_id lcm_of_match[] = {
	{
	    .compatible = "jadard,jd9366ts-wuxga-vdo-csot-ktz8868",
	},
	{}
};

MODULE_DEVICE_TABLE(of, lcm_of_match);

static struct mipi_dsi_driver jd9366_driver = {
	.probe = lcm_probe,
	.remove = lcm_remove,
	.driver = {
		.name = "panel-jd9366ts-wuxga-vdo-csot-ktz8868",
		.owner = THIS_MODULE,
		.of_match_table = lcm_of_match,
	},
};

module_mipi_dsi_driver(jd9366_driver);

MODULE_DESCRIPTION("JD9366TS_WUXGA_VDO_CSOT_KTZ8868 Panel Driver");
MODULE_LICENSE("GPL");
