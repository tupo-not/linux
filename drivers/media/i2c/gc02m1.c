// SPDX-License-Identifier: GPL-2.0-only
/*
 * GalaxyCore GC02M1 depth / macro camera driver
 *
 * Infinix X6710 (MT6893): two GC02M1 modules are wired to SENINF ports
 * 4 (cam2, depth) and 5 (cam3, macro).  They share i2c address 0x10 on
 * separate buses (i2c4 / i2c8) and differ only in three init registers,
 * selected here via the compatible string.
 *
 * Facts from the stock vendor driver (imgsensor_isp6s.ko):
 *   1600x1200 RAW10 RGGB @ 30fps, 1 MIPI data lane @ 840 Mbps,
 *   pclk 84 MHz, line length 2192, frame length 1276, mclk 24 MHz.
 */

#include <linux/array_size.h>
#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/container_of.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/types.h>
#include <linux/units.h>

#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>

#include "gc02m1.h"

/* Registers are 8-bit on one of 16 pages selected through 0xfe. */
#define GC02M1_REG_PAGE_SELECT		CCI_REG8(0xfe)
#define GC02M1_REG_STREAMING		CCI_REG8(0x3e)	/* page 0 */
#define GC02M1_REG_CHIP_ID_H		CCI_REG8(0xf0)	/* page 0 */
#define GC02M1_REG_CHIP_ID_L		CCI_REG8(0xf1)	/* page 0 */

#define GC02M1_REG_EXP_H		CCI_REG8(0x03)	/* page 0, [5:0] */
#define GC02M1_REG_EXP_L		CCI_REG8(0x04)
#define GC02M1_REG_FRAME_LEN_H		CCI_REG8(0x41)	/* page 0, [5:0] */
#define GC02M1_REG_FRAME_LEN_L		CCI_REG8(0x42)
#define GC02M1_REG_AGAIN		CCI_REG8(0xb6)	/* page 0, index */
#define GC02M1_REG_DGAIN_H		CCI_REG8(0xb1)	/* page 0, [4:0] */
#define GC02M1_REG_DGAIN_L		CCI_REG8(0xb2)

#define GC02M1_CHIP_ID			0x02e0
#define GC02M1_STREAM_ON		0x90
#define GC02M1_STREAM_OFF		0x00

#define GC02M1_MBUS_CODE		MEDIA_BUS_FMT_SRGGB10_1X10
#define GC02M1_DATA_LANES		1
#define GC02M1_XCLK_FREQ		(24 * HZ_PER_MHZ)
#define GC02M1_NATIVE_WIDTH		1600
#define GC02M1_NATIVE_HEIGHT		1200

/* Timing (identical in all vendor modes). */
#define GC02M1_PCLK			(84 * HZ_PER_MHZ)
#define GC02M1_LINE_LENGTH		2192
#define GC02M1_FRAME_LENGTH_DEF		1276
#define GC02M1_FRAME_LENGTH_MIN		1276
#define GC02M1_FRAME_LENGTH_MAX		0x3fff
#define GC02M1_FRAME_MARGIN		16
#define GC02M1_EXPOSURE_MIN		4

/* Analogue gain control: ctrl value in vendor BASEGAIN (0x40) units,
 * 0x40 = 1x .. 12x; mapped to an analogue step register plus a
 * fine-grained digital gain, exactly like the vendor driver.
 */
#define GC02M1_GAIN_BASE		0x40
#define GC02M1_GAIN_MAX			(12 * GC02M1_GAIN_BASE)
#define GC02M1_GAIN_REG_BASE		(GC02M1_GAIN_BASE << 4)
#define GC02M1_GAIN_REG_MAX		(GC02M1_GAIN_MAX << 4)
#define GC02M1_DGAIN_REG_BASE		0x400

static const u16 gc02m1_agc_param[16][2] = {
	{  1024,  0 }, {  1536,  1 }, {  2035,  2 }, {  2519,  3 },
	{  3165,  4 }, {  3626,  5 }, {  4147,  6 }, {  4593,  7 },
	{  5095,  8 }, {  5697,  9 }, {  6270, 10 }, {  6714, 11 },
	{  7210, 12 }, {  7686, 13 }, {  8214, 14 }, { 10337, 15 },
};

struct gc02m1_mode {
	u32 width;
	u32 height;
	u32 hts;
	u32 vts_def;
	u32 vts_min;
};

static const struct gc02m1_mode gc02m1_modes[] = {
	{
		.width = 1600,
		.height = 1200,
		.hts = GC02M1_LINE_LENGTH,
		.vts_def = GC02M1_FRAME_LENGTH_DEF,
		.vts_min = GC02M1_FRAME_LENGTH_MIN,
	},
};

struct gc02m1 {
	struct device *dev;
	struct regmap *regmap;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler ctrls;

	struct clk *xclk;
	struct regulator *dovdd;
	struct regulator *avdd;
	struct gpio_desc *reset;
	struct gpio_desc *powerdown;

	const struct cci_reg_sequence *init_regs;
	unsigned int num_init_regs;

	const struct gc02m1_mode *cur_mode;
	bool identified;

	struct v4l2_ctrl *vblank;
	struct v4l2_ctrl *hblank;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *pixel_rate;
};

static inline struct gc02m1 *to_gc02m1(struct v4l2_subdev *sd)
{
	return container_of(sd, struct gc02m1, sd);
}

static int gc02m1_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gc02m1 *gc02m1 = to_gc02m1(sd);
	int ret;

	/* Vendor power-up sequence:
	 * pdn HIGH, rst LOW, DOVDD 1.8V (+1ms), AVDD 2.8V (+1ms),
	 * mclk ON, pdn LOW, rst HIGH (+5ms).
	 */
	gpiod_set_value_cansleep(gc02m1->powerdown, 1);
	gpiod_set_value_cansleep(gc02m1->reset, 0);

	ret = regulator_enable(gc02m1->dovdd);
	if (ret < 0) {
		dev_err(dev, "failed to enable dovdd: %d\n", ret);
		return ret;
	}
	fsleep(1000);

	ret = regulator_enable(gc02m1->avdd);
	if (ret < 0) {
		dev_err(dev, "failed to enable avdd: %d\n", ret);
		goto err_dovdd;
	}
	fsleep(1000);

	ret = clk_prepare_enable(gc02m1->xclk);
	if (ret < 0) {
		dev_err(dev, "failed to enable xclk: %d\n", ret);
		goto err_avdd;
	}

	gpiod_set_value_cansleep(gc02m1->powerdown, 0);
	fsleep(1000);
	gpiod_set_value_cansleep(gc02m1->reset, 1);
	fsleep(5000);

	return 0;

err_avdd:
	regulator_disable(gc02m1->avdd);
err_dovdd:
	regulator_disable(gc02m1->dovdd);
	return ret;
}

static int gc02m1_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct gc02m1 *gc02m1 = to_gc02m1(sd);

	gpiod_set_value_cansleep(gc02m1->reset, 0);
	gpiod_set_value_cansleep(gc02m1->powerdown, 1);
	clk_disable_unprepare(gc02m1->xclk);
	regulator_disable(gc02m1->avdd);
	regulator_disable(gc02m1->dovdd);

	return 0;
}

static int gc02m1_write_page0(struct gc02m1 *gc02m1,
			      const struct cci_reg_sequence *regs,
			      unsigned int num_regs)
{
	int ret;

	ret = cci_write(gc02m1->regmap, GC02M1_REG_PAGE_SELECT, 0, NULL);
	if (ret)
		return ret;

	return cci_multi_reg_write(gc02m1->regmap, regs, num_regs, NULL);
}

static int gc02m1_identify_module(struct gc02m1 *gc02m1)
{
	u64 id_h, id_l;
	int ret;

	if (gc02m1->identified)
		return 0;

	ret = cci_write(gc02m1->regmap, GC02M1_REG_PAGE_SELECT, 0, NULL);
	if (ret)
		return ret;

	ret = cci_read(gc02m1->regmap, GC02M1_REG_CHIP_ID_H, &id_h, NULL);
	if (ret)
		return ret;

	ret = cci_read(gc02m1->regmap, GC02M1_REG_CHIP_ID_L, &id_l, NULL);
	if (ret)
		return ret;

	if (((id_h << 8) | id_l) != GC02M1_CHIP_ID) {
		dev_err(gc02m1->dev, "chip id mismatch: 0x%llx != 0x%x\n",
			(id_h << 8) | id_l, GC02M1_CHIP_ID);
		return -ENXIO;
	}

	gc02m1->identified = true;

	return 0;
}

static void gc02m1_update_pad_format(struct gc02m1 *gc02m1,
				     const struct gc02m1_mode *mode,
				     struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = GC02M1_MBUS_CODE;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_MAP_YCBCR_ENC_DEFAULT(fmt->colorspace);
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int gc02m1_enum_mbus_code(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *sd_state,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->pad || code->index > 0)
		return -EINVAL;

	code->code = GC02M1_MBUS_CODE;

	return 0;
}

static int gc02m1_enum_frame_size(struct v4l2_subdev *subdev,
				  struct v4l2_subdev_state *sd_state,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->pad || fse->index >= ARRAY_SIZE(gc02m1_modes) ||
	    fse->code != GC02M1_MBUS_CODE)
		return -EINVAL;

	fse->min_width = gc02m1_modes[fse->index].width;
	fse->max_width = gc02m1_modes[fse->index].width;
	fse->min_height = gc02m1_modes[fse->index].height;
	fse->max_height = gc02m1_modes[fse->index].height;

	return 0;
}

static int gc02m1_enum_frame_interval(struct v4l2_subdev *sd,
				      struct v4l2_subdev_state *sd_state,
				      struct v4l2_subdev_frame_interval_enum *fie)
{
	if (fie->pad || fie->index ||
	    fie->code != GC02M1_MBUS_CODE ||
	    fie->width != GC02M1_NATIVE_WIDTH ||
	    fie->height != GC02M1_NATIVE_HEIGHT)
		return -EINVAL;

	fie->interval.numerator = 1;
	fie->interval.denominator = 30;

	return 0;
}

static int gc02m1_update_cur_mode_controls(struct gc02m1 *gc02m1,
					   const struct gc02m1_mode *mode)
{
	s64 exposure_max, h_blank;
	int ret;

	ret = __v4l2_ctrl_modify_range(gc02m1->vblank,
				       mode->vts_min - mode->height,
				       GC02M1_FRAME_LENGTH_MAX - mode->height,
				       1, mode->vts_def - mode->height);
	if (ret) {
		dev_err(gc02m1->dev, "VB ctrl range update failed\n");
		return ret;
	}

	h_blank = mode->hts - mode->width;
	ret = __v4l2_ctrl_modify_range(gc02m1->hblank, h_blank, h_blank, 1,
				       h_blank);
	if (ret) {
		dev_err(gc02m1->dev, "HB ctrl range update failed\n");
		return ret;
	}

	exposure_max = mode->vts_def - GC02M1_FRAME_MARGIN;
	ret = __v4l2_ctrl_modify_range(gc02m1->exposure, GC02M1_EXPOSURE_MIN,
				       exposure_max, 1, exposure_max);
	if (ret) {
		dev_err(gc02m1->dev, "exposure ctrl range update failed\n");
		return ret;
	}

	return 0;
}

static int gc02m1_set_format(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *fmt)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);
	struct v4l2_mbus_framefmt *mbus_fmt;
	struct v4l2_rect *crop;
	const struct gc02m1_mode *mode;

	if (fmt->pad)
		return -EINVAL;

	mode = v4l2_find_nearest_size(gc02m1_modes, ARRAY_SIZE(gc02m1_modes),
				      width, height, fmt->format.width,
				      fmt->format.height);

	if (state) {
		crop = v4l2_subdev_state_get_crop(state, 0);
		crop->width = mode->width;
		crop->height = mode->height;
		crop->top = 0;
		crop->left = 0;
	}

	gc02m1_update_pad_format(gc02m1, mode, &fmt->format);
	mbus_fmt = v4l2_subdev_state_get_format(state, 0);
	*mbus_fmt = fmt->format;

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY)
		return 0;

	gc02m1->cur_mode = mode;
	gc02m1_update_cur_mode_controls(gc02m1, mode);

	return 0;
}

/* The MediaTek seninf port queries formats with a NULL subdev state
 * (v4l2_subdev_call(sd, pad, get_fmt, NULL, &fmt)), so this cannot be
 * the generic v4l2_subdev_get_fmt helper.
 */
static int gc02m1_get_format(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *fmt)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);
	const struct v4l2_mbus_framefmt *src;

	if (fmt->pad)
		return -EINVAL;

	if (state) {
		src = v4l2_subdev_state_get_format(state, fmt->pad);
		fmt->format = *src;
	} else {
		gc02m1_update_pad_format(gc02m1, gc02m1->cur_mode,
					 &fmt->format);
	}

	return 0;
}

static int gc02m1_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	struct gc02m1 *gc02m1 = to_gc02m1(sd);

	if (sel->pad)
		return -EINVAL;

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP:
		if (state)
			sel->r = *v4l2_subdev_state_get_crop(state, 0);
		else
			sel->r = (struct v4l2_rect){
				.width = gc02m1->cur_mode ?
					 gc02m1->cur_mode->width :
					 GC02M1_NATIVE_WIDTH,
				.height = gc02m1->cur_mode ?
					  gc02m1->cur_mode->height :
					  GC02M1_NATIVE_HEIGHT,
			};
		break;
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r.top = 0;
		sel->r.left = 0;
		sel->r.width = GC02M1_NATIVE_WIDTH;
		sel->r.height = GC02M1_NATIVE_HEIGHT;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int gc02m1_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
		.format = {
			.code = GC02M1_MBUS_CODE,
			.width = gc02m1_modes[0].width,
			.height = gc02m1_modes[0].height,
		},
	};

	gc02m1_set_format(sd, state, &fmt);

	return 0;
}

/* Also called with a NULL state by the seninf port. */
static int gc02m1_get_frame_interval(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *state,
				     struct v4l2_subdev_frame_interval *fi)
{
	if (fi->pad)
		return -EINVAL;

	fi->interval.numerator = 1;
	fi->interval.denominator = 30;

	return 0;
}

static int gc02m1_set_frame_interval(struct v4l2_subdev *sd,
				     struct v4l2_subdev_state *state,
				     struct v4l2_subdev_frame_interval *fi)
{
	struct v4l2_subdev_frame_interval cur = {
		.pad = fi->pad,
	};

	if (fi->pad)
		return -EINVAL;

	gc02m1_get_frame_interval(sd, state, &cur);
	if (fi->interval.numerator != cur.interval.numerator ||
	    fi->interval.denominator != cur.interval.denominator)
		return -EINVAL;

	return 0;
}

static int gc02m1_get_mbus_config(struct v4l2_subdev *sd, unsigned int pad,
				  struct v4l2_mbus_config *cfg)
{
	if (pad)
		return -EINVAL;

	cfg->type = V4L2_MBUS_CSI2_DPHY;
	cfg->bus.mipi_csi2.num_data_lanes = GC02M1_DATA_LANES;

	return 0;
}

static int gc02m1_set_exposure(struct gc02m1 *gc02m1, u32 val)
{
	const struct cci_reg_sequence regs[] = {
		{ GC02M1_REG_EXP_H, (val >> 8) & 0x3f },
		{ GC02M1_REG_EXP_L, val & 0xff },
	};

	return gc02m1_write_page0(gc02m1, regs, ARRAY_SIZE(regs));
}

static int gc02m1_set_frame_length(struct gc02m1 *gc02m1, u32 val)
{
	const struct cci_reg_sequence regs[] = {
		{ GC02M1_REG_FRAME_LEN_H, (val >> 8) & 0x3f },
		{ GC02M1_REG_FRAME_LEN_L, val & 0xff },
	};

	return gc02m1_write_page0(gc02m1, regs, ARRAY_SIZE(regs));
}

static int gc02m1_set_gain(struct gc02m1 *gc02m1, u32 val)
{
	struct cci_reg_sequence regs[3];
	u32 reg_gain, dgain;
	int idx;

	reg_gain = clamp(val << 4, GC02M1_GAIN_REG_BASE, GC02M1_GAIN_REG_MAX);

	for (idx = ARRAY_SIZE(gc02m1_agc_param) - 1; idx >= 0; idx--)
		if (reg_gain >= gc02m1_agc_param[idx][0])
			break;

	dgain = reg_gain * GC02M1_DGAIN_REG_BASE /
		gc02m1_agc_param[idx][0];

	regs[0].reg = GC02M1_REG_AGAIN;
	regs[0].val = gc02m1_agc_param[idx][1];
	regs[1].reg = GC02M1_REG_DGAIN_H;
	regs[1].val = (dgain >> 8) & 0x1f;
	regs[2].reg = GC02M1_REG_DGAIN_L;
	regs[2].val = dgain & 0xff;

	return gc02m1_write_page0(gc02m1, regs, ARRAY_SIZE(regs));
}

static int gc02m1_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct gc02m1 *gc02m1 =
		container_of(ctrl->handler, struct gc02m1, ctrls);
	int ret = 0;
	s64 exposure_max;

	if (ctrl->id == V4L2_CID_VBLANK) {
		/* Update max exposure while meeting expected vblanking */
		exposure_max = gc02m1->cur_mode->height + ctrl->val -
			       GC02M1_FRAME_MARGIN;
		__v4l2_ctrl_modify_range(gc02m1->exposure,
					 GC02M1_EXPOSURE_MIN, exposure_max,
					 1, exposure_max);
	}

	/* Applying V4L2 control values only happens
	 * when power is on for streaming.
	 */
	if (!pm_runtime_get_if_active(gc02m1->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = gc02m1_set_exposure(gc02m1, ctrl->val);
		break;

	case V4L2_CID_ANALOGUE_GAIN:
		ret = gc02m1_set_gain(gc02m1, ctrl->val);
		break;

	case V4L2_CID_VBLANK:
		ret = gc02m1_set_frame_length(gc02m1,
					      gc02m1->cur_mode->height +
					      ctrl->val);
		break;

	default:
		break;
	}

	pm_runtime_put(gc02m1->dev);

	return ret;
}

static const struct v4l2_ctrl_ops gc02m1_ctrl_ops = {
	.s_ctrl = gc02m1_set_ctrl,
};

static int gc02m1_start_streaming(struct gc02m1 *gc02m1)
{
	int ret;

	ret = pm_runtime_resume_and_get(gc02m1->dev);
	if (ret < 0)
		return ret;

	ret = gc02m1_identify_module(gc02m1);
	if (ret)
		goto err_rpm_put;

	ret = cci_multi_reg_write(gc02m1->regmap, gc02m1->init_regs,
				  gc02m1->num_init_regs, NULL);
	if (ret) {
		dev_err(gc02m1->dev, "failed to apply init settings: %d\n",
			ret);
		goto err_rpm_put;
	}

	ret = __v4l2_ctrl_handler_setup(&gc02m1->ctrls);
	if (ret) {
		dev_err(gc02m1->dev, "could not sync v4l2 controls: %d\n", ret);
		goto err_rpm_put;
	}

	ret = gc02m1_write_page0(gc02m1, gc02m1_streamon_regs,
				 ARRAY_SIZE(gc02m1_streamon_regs));
	if (ret) {
		dev_err(gc02m1->dev, "failed to start streaming: %d\n", ret);
		goto err_rpm_put;
	}

	return 0;

err_rpm_put:
	pm_runtime_put(gc02m1->dev);
	return ret;
}

static int gc02m1_stop_streaming(struct gc02m1 *gc02m1)
{
	int ret;

	ret = gc02m1_write_page0(gc02m1, gc02m1_streamoff_regs,
				 ARRAY_SIZE(gc02m1_streamoff_regs));
	if (ret)
		dev_err(gc02m1->dev, "could not stop streaming: %d\n", ret);

	pm_runtime_put(gc02m1->dev);

	return ret;
}

static int gc02m1_s_stream(struct v4l2_subdev *subdev, int enable)
{
	struct gc02m1 *gc02m1 = to_gc02m1(subdev);
	struct v4l2_subdev_state *state;
	int ret;

	state = v4l2_subdev_lock_and_get_active_state(subdev);

	if (enable)
		ret = gc02m1_start_streaming(gc02m1);
	else
		ret = gc02m1_stop_streaming(gc02m1);

	v4l2_subdev_unlock_state(state);

	return ret;
}

static const struct v4l2_subdev_video_ops gc02m1_video_ops = {
	.s_stream = gc02m1_s_stream,
};

static const struct v4l2_subdev_pad_ops gc02m1_subdev_pad_ops = {
	.enum_mbus_code = gc02m1_enum_mbus_code,
	.enum_frame_size = gc02m1_enum_frame_size,
	.enum_frame_interval = gc02m1_enum_frame_interval,
	.get_fmt = gc02m1_get_format,
	.set_fmt = gc02m1_set_format,
	.get_selection = gc02m1_get_selection,
	.get_frame_interval = gc02m1_get_frame_interval,
	.set_frame_interval = gc02m1_set_frame_interval,
	.get_mbus_config = gc02m1_get_mbus_config,
};

static const struct v4l2_subdev_ops gc02m1_subdev_ops = {
	.video = &gc02m1_video_ops,
	.pad = &gc02m1_subdev_pad_ops,
};

static const struct v4l2_subdev_internal_ops gc02m1_internal_ops = {
	.init_state = gc02m1_init_state,
};

static int gc02m1_parse_fwnode(struct gc02m1 *gc02m1)
{
	struct fwnode_handle *endpoint;
	struct v4l2_fwnode_endpoint bus_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	int ret;
	struct device *dev = gc02m1->dev;

	endpoint =
		fwnode_graph_get_endpoint_by_id(dev_fwnode(dev), 0, 0,
						FWNODE_GRAPH_ENDPOINT_NEXT);
	if (!endpoint)
		return dev_err_probe(dev, -EINVAL, "missing endpoint node\n");

	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &bus_cfg);
	if (ret) {
		dev_err_probe(dev, ret, "parsing endpoint node failed\n");
		goto done;
	}

	if (bus_cfg.bus.mipi_csi2.num_data_lanes != GC02M1_DATA_LANES) {
		ret = dev_err_probe(dev, -EINVAL,
				    "%u data lanes in DT, sensor uses %u\n",
				    bus_cfg.bus.mipi_csi2.num_data_lanes,
				    GC02M1_DATA_LANES);
		goto done;
	}

done:
	v4l2_fwnode_endpoint_free(&bus_cfg);
	fwnode_handle_put(endpoint);
	return ret;
}

static int gc02m1_init_controls(struct gc02m1 *gc02m1)
{
	const struct gc02m1_mode *mode = &gc02m1_modes[0];
	struct v4l2_ctrl_handler *ctrl_hdlr;
	s64 exposure_max, h_blank;
	int ret;

	ctrl_hdlr = &gc02m1->ctrls;
	ret = v4l2_ctrl_handler_init(ctrl_hdlr, 8);
	if (ret)
		return ret;

	gc02m1->pixel_rate =
		v4l2_ctrl_new_std(ctrl_hdlr, &gc02m1_ctrl_ops,
				  V4L2_CID_PIXEL_RATE, 1, GC02M1_PCLK, 1,
				  GC02M1_PCLK);
	if (gc02m1->pixel_rate)
		gc02m1->pixel_rate->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	gc02m1->vblank =
		v4l2_ctrl_new_std(ctrl_hdlr, &gc02m1_ctrl_ops,
				  V4L2_CID_VBLANK,
				  mode->vts_min - mode->height,
				  GC02M1_FRAME_LENGTH_MAX - mode->height, 1,
				  mode->vts_def - mode->height);

	h_blank = mode->hts - mode->width;
	gc02m1->hblank =
		v4l2_ctrl_new_std(ctrl_hdlr, &gc02m1_ctrl_ops, V4L2_CID_HBLANK,
				  h_blank, h_blank, 1, h_blank);
	if (gc02m1->hblank)
		gc02m1->hblank->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	exposure_max = mode->vts_def - GC02M1_FRAME_MARGIN;
	gc02m1->exposure =
		v4l2_ctrl_new_std(ctrl_hdlr, &gc02m1_ctrl_ops,
				  V4L2_CID_EXPOSURE, GC02M1_EXPOSURE_MIN,
				  exposure_max, 1, 0x3ed);

	v4l2_ctrl_new_std(ctrl_hdlr, &gc02m1_ctrl_ops,
			  V4L2_CID_ANALOGUE_GAIN, GC02M1_GAIN_BASE,
			  GC02M1_GAIN_MAX, 1, GC02M1_GAIN_BASE);

	if (ctrl_hdlr->error) {
		ret = ctrl_hdlr->error;
		goto error_ctrls;
	}

	gc02m1->sd.ctrl_handler = ctrl_hdlr;

	return 0;

error_ctrls:
	v4l2_ctrl_handler_free(ctrl_hdlr);

	return ret;
}

static int gc02m1_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gc02m1 *gc02m1;
	int ret;

	gc02m1 = devm_kzalloc(dev, sizeof(*gc02m1), GFP_KERNEL);
	if (!gc02m1)
		return -ENOMEM;

	gc02m1->dev = dev;

	ret = gc02m1_parse_fwnode(gc02m1);
	if (ret)
		return ret;

	gc02m1->regmap = devm_cci_regmap_init_i2c(client, 8);
	if (IS_ERR(gc02m1->regmap))
		return dev_err_probe(dev, PTR_ERR(gc02m1->regmap),
				     "failed to init CCI\n");

	gc02m1->init_regs = device_get_match_data(dev);
	if (!gc02m1->init_regs)
		gc02m1->init_regs = gc02m1_init_regs;
	/* Both variants carry the same number of register writes. */
	static_assert(ARRAY_SIZE(gc02m1_init_regs) ==
		      ARRAY_SIZE(gc02m1_init_macro_regs));
	gc02m1->num_init_regs = ARRAY_SIZE(gc02m1_init_regs);

	gc02m1->xclk = devm_v4l2_sensor_clk_get_legacy(dev, NULL, true,
						       GC02M1_XCLK_FREQ);
	if (IS_ERR(gc02m1->xclk))
		return dev_err_probe(dev, PTR_ERR(gc02m1->xclk),
				     "failed to get xclk\n");

	gc02m1->dovdd = devm_regulator_get(dev, "dovdd");
	if (IS_ERR(gc02m1->dovdd))
		return dev_err_probe(dev, PTR_ERR(gc02m1->dovdd),
				     "failed to get dovdd regulator\n");

	gc02m1->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(gc02m1->avdd))
		return dev_err_probe(dev, PTR_ERR(gc02m1->avdd),
				     "failed to get avdd regulator\n");

	gc02m1->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(gc02m1->reset))
		return dev_err_probe(dev, PTR_ERR(gc02m1->reset),
				     "failed to get reset gpio\n");

	gc02m1->powerdown = devm_gpiod_get(dev, "powerdown", GPIOD_OUT_HIGH);
	if (IS_ERR(gc02m1->powerdown))
		return dev_err_probe(dev, PTR_ERR(gc02m1->powerdown),
				     "failed to get powerdown gpio\n");

	v4l2_i2c_subdev_init(&gc02m1->sd, client, &gc02m1_subdev_ops);
	gc02m1->sd.internal_ops = &gc02m1_internal_ops;
	gc02m1->cur_mode = &gc02m1_modes[0];

	ret = gc02m1_init_controls(gc02m1);
	if (ret)
		return dev_err_probe(dev, ret, "failed to init controls\n");

	gc02m1->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	gc02m1->pad.flags = MEDIA_PAD_FL_SOURCE;
	gc02m1->sd.dev = &client->dev;
	gc02m1->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;

	ret = media_entity_pads_init(&gc02m1->sd.entity, 1, &gc02m1->pad);
	if (ret < 0) {
		dev_err_probe(dev, ret, "could not register media entity\n");
		goto err_v4l2_ctrl_handler_free;
	}

	gc02m1->sd.state_lock = gc02m1->ctrls.lock;
	ret = v4l2_subdev_init_finalize(&gc02m1->sd);
	if (ret < 0) {
		dev_err_probe(dev, ret, "v4l2 subdev init error\n");
		goto err_media_entity_cleanup;
	}

	pm_runtime_enable(gc02m1->dev);
	pm_runtime_set_autosuspend_delay(gc02m1->dev, 1000);
	pm_runtime_use_autosuspend(gc02m1->dev);
	pm_runtime_idle(gc02m1->dev);

	ret = v4l2_async_register_subdev_sensor(&gc02m1->sd);
	if (ret < 0) {
		dev_err_probe(dev, ret, "could not register v4l2 device\n");
		goto err_rpm;
	}

	return 0;

err_rpm:
	pm_runtime_disable(gc02m1->dev);
	v4l2_subdev_cleanup(&gc02m1->sd);

err_media_entity_cleanup:
	media_entity_cleanup(&gc02m1->sd.entity);

err_v4l2_ctrl_handler_free:
	v4l2_ctrl_handler_free(&gc02m1->ctrls);

	return ret;
}

static void gc02m1_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct gc02m1 *gc02m1 = to_gc02m1(sd);

	v4l2_async_unregister_subdev(&gc02m1->sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&gc02m1->sd.entity);
	v4l2_ctrl_handler_free(&gc02m1->ctrls);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		gc02m1_power_off(gc02m1->dev);
	pm_runtime_set_suspended(&client->dev);
}

static const struct of_device_id gc02m1_of_match[] = {
	{ .compatible = "galaxycore,gc02m1", .data = gc02m1_init_regs },
	{ .compatible = "galaxycore,gc02m1macro", .data = gc02m1_init_macro_regs },
	{}
};
MODULE_DEVICE_TABLE(of, gc02m1_of_match);

static DEFINE_RUNTIME_DEV_PM_OPS(gc02m1_pm_ops,
				 gc02m1_power_off,
				 gc02m1_power_on,
				 NULL);

static struct i2c_driver gc02m1_i2c_driver = {
	.driver = {
		.of_match_table = gc02m1_of_match,
		.pm = pm_ptr(&gc02m1_pm_ops),
		.name = "gc02m1",
	},
	.probe = gc02m1_probe,
	.remove = gc02m1_remove,
};
module_i2c_driver(gc02m1_i2c_driver);

MODULE_DESCRIPTION("GalaxyCore GC02M1 depth/macro camera driver");
MODULE_AUTHOR("Infinix X6710 camera bringup");
MODULE_LICENSE("GPL");
