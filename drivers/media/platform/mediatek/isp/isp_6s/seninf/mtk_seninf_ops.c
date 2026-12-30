// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2025 MediaTek Inc.
 */

#include <linux/module.h>
#include <linux/delay.h>

#include <linux/list.h>
#include <linux/of.h>
#include <linux/rpmsg.h>
#include <media/media-device.h>
#include <media/media-request.h>
#include <media/v4l2-async.h>
#include <media/v4l2-device.h>

#include "mtk_seninf.h"
#include "mtk_seninf_ops.h"
#include "mtk_seninf_top_ctrl.h"
#include "mtk_seninf_mux.h"
#include "mtk_seninf_csi2.h"
#include "mtk_seninf_cammux.h"
#include "mtk_seninf_route.h"

static inline void mtk_seninf_set_di_ch_ctrl(void __iomem *pseninf,
						 unsigned int stream_id,
						 struct seninf_vc *vc)
{
	if (stream_id > 7)
		return;

	SENINF_BITS(pseninf, SENINF_CSI2_S0_DI_CTRL + (0x4 * stream_id),
		    RG_CSI2_DT_SEL, vc->dt);
	SENINF_BITS(pseninf, SENINF_CSI2_S0_DI_CTRL + (0x4 * stream_id),
		    RG_CSI2_VC_SEL, vc->vc);
	SENINF_BITS(pseninf, SENINF_CSI2_S0_DI_CTRL + (0x4 * stream_id),
		    RG_CSI2_DT_INTERLEAVE_MODE, 1);
	SENINF_BITS(pseninf, SENINF_CSI2_S0_DI_CTRL + (0x4 * stream_id),
		    RG_CSI2_VC_INTERLEAVE_EN, 1);

	switch (stream_id) {
	case 0:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S0_GRP_EN, 1);
		break;
	case 1:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S1_GRP_EN, 1);
		break;
	case 2:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S2_GRP_EN, 1);
		break;
	case 3:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S3_GRP_EN, 1);
		break;
	case 4:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S4_GRP_EN, 1);
		break;
	case 5:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S5_GRP_EN, 1);
		break;
	case 6:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S6_GRP_EN, 1);
		break;
	case 7:
		SENINF_BITS(pseninf, SENINF_CSI2_CH0_CTRL + (0x4 * vc->group),
			    RG_CSI2_S7_GRP_EN, 1);
		break;
	default:
		return;
	}
}

int mtk_seninf_init_iomem(struct seninf_ctx *ctx, void __iomem *if_base)
{
	u32 i;

	ctx->reg_if_top = if_base;

	for (i = SENINF_1; i < g_seninf_ops->seninf_num; i++) {
		ctx->reg_if_ctrl[i] = if_base + 0x0200 + (0x1000 * i);
		ctx->reg_if_tg[i] = if_base + 0x0F00 + (0x1000 * i);
		ctx->reg_if_csi2[i] = if_base + 0x0a00 + (0x1000 * i);
	}

	for (i = SENINF_MUX1; i < g_seninf_ops->mux_num; i++)
		ctx->reg_if_mux[i] = if_base + 0x0d00 + (0x1000 * i);

	ctx->reg_if_cam_mux = if_base + 0x0400;

	return 0;
}

int mtk_seninf_init_port(struct seninf_ctx *ctx, int port)
{
	u32 port_num;

	if (port >= CSI_PORT_0A)
		port_num = (port - CSI_PORT_0) >> 1;
	else
		port_num = port;

	ctx->port = port;
	ctx->port_num = port_num;
	ctx->port_a = CSI_PORT_0A + (port_num << 1);
	ctx->port_b = ctx->port_a + 1;
	ctx->is_4d1c = (port == port_num);

	switch (port) {
	case CSI_PORT_0:
		ctx->seninf_idx = SENINF_1;
		break;
	case CSI_PORT_0A:
		ctx->seninf_idx = SENINF_1;
		break;
	case CSI_PORT_0B:
		ctx->seninf_idx = SENINF_2;
		break;
	case CSI_PORT_1:
		ctx->seninf_idx = SENINF_3;
		break;
	case CSI_PORT_1A:
		ctx->seninf_idx = SENINF_3;
		break;
	case CSI_PORT_1B:
		ctx->seninf_idx = SENINF_4;
		break;
	default:
		dev_dbg(ctx->dev, "invalid port %d\n", port);
		return -EINVAL;
	}

	return 0;
}

int mtk_seninf_cammux(struct seninf_ctx *ctx, int cam_mux)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;
	u32 temp;

	if (cam_mux >= g_seninf_ops->cam_mux_num) {
		dev_dbg(ctx->dev,
			"%s err cam_mux %d >= SENINF_CAM_MUX_NUM %d\n",
			__func__, cam_mux, g_seninf_ops->cam_mux_num);

		return 0;
	}

	temp = SENINF_READ_REG(seninf_cam_mux, SENINF_CAM_MUX_EN);
	SENINF_WRITE_REG(seninf_cam_mux, SENINF_CAM_MUX_EN,
			 temp | (1 << cam_mux));

	SENINF_WRITE_REG(seninf_cam_mux, SENINF_CAM_MUX_IRQ_STATUS,
			 3 << (cam_mux * 2)); /* clr irq */

	dev_dbg(ctx->dev, "cam_mux %d EN 0x%x IRQ_EN 0x%x IRQ_STATUS 0x%x\n",
		cam_mux, SENINF_READ_REG(seninf_cam_mux, SENINF_CAM_MUX_EN),
		SENINF_READ_REG(seninf_cam_mux, SENINF_CAM_MUX_IRQ_EN),
		SENINF_READ_REG(seninf_cam_mux, SENINF_CAM_MUX_IRQ_STATUS));

	return 0;
}

int mtk_seninf_disable_cammux(struct seninf_ctx *ctx, int cam_mux)
{
	void __iomem *base = ctx->reg_if_cam_mux;
	u32 temp;

	if (cam_mux >= g_seninf_ops->cam_mux_num) {
		dev_dbg(ctx->dev,
			"%s err cam_mux %d >= SENINF_CAM_MUX_NUM %d\n",
			__func__, cam_mux, g_seninf_ops->cam_mux_num);

		return 0;
	}

	temp = SENINF_READ_REG(base, SENINF_CAM_MUX_EN);

	if ((1 << cam_mux) & temp) {
		SENINF_WRITE_REG(base, SENINF_CAM_MUX_EN,
				 temp & (~(1 << cam_mux)));

		dev_dbg(ctx->dev, "cammux %d EN %x IRQ_EN %x IRQ_STATUS %x",
			cam_mux, SENINF_READ_REG(base, SENINF_CAM_MUX_EN),
			SENINF_READ_REG(base, SENINF_CAM_MUX_IRQ_EN),
			SENINF_READ_REG(base, SENINF_CAM_MUX_IRQ_STATUS));
	}

	return 0;
}

int mtk_seninf_disable_all_cammux(struct seninf_ctx *ctx)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;

	SENINF_WRITE_REG(seninf_cam_mux, SENINF_CAM_MUX_EN, 0);

	dev_dbg(ctx->dev, "%s all cam_mux EN 0x%x\n", __func__,
		SENINF_READ_REG(seninf_cam_mux, SENINF_CAM_MUX_EN));

	return 0;
}

int mtk_seninf_set_top_mux_ctrl(struct seninf_ctx *ctx, int mux_idx,
				    int seninf_src)
{
	void __iomem *seninf = ctx->reg_if_top;

	switch (mux_idx) {
	case SENINF_MUX1:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
			    RG_SENINF_MUX1_SRC_SEL, seninf_src);
		break;
	case SENINF_MUX2:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
			    RG_SENINF_MUX2_SRC_SEL, seninf_src);
		break;
	case SENINF_MUX3:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
			    RG_SENINF_MUX3_SRC_SEL, seninf_src);
		break;
	case SENINF_MUX4:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
			    RG_SENINF_MUX4_SRC_SEL, seninf_src);
		break;
	case SENINF_MUX5:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
			    RG_SENINF_MUX5_SRC_SEL, seninf_src);
		break;
	case SENINF_MUX6:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
			    RG_SENINF_MUX6_SRC_SEL, seninf_src);
		break;
	case SENINF_MUX7:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
			    RG_SENINF_MUX7_SRC_SEL, seninf_src);
		break;
	case SENINF_MUX8:
		SENINF_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
			    RG_SENINF_MUX8_SRC_SEL, seninf_src);
		break;
	default:
		dev_dbg(ctx->dev, "invalid mux_idx %d\n", mux_idx);
		return -EINVAL;
	}

	return 0;
}

int mtk_seninf_get_top_mux_ctrl(struct seninf_ctx *ctx, int mux_idx)
{
	void __iomem *seninf = ctx->reg_if_top;
	u32 seninf_src = 0;

	switch (mux_idx) {
	case SENINF_MUX1:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
					      RG_SENINF_MUX1_SRC_SEL);
		break;
	case SENINF_MUX2:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
					      RG_SENINF_MUX2_SRC_SEL);
		break;
	case SENINF_MUX3:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
					      RG_SENINF_MUX3_SRC_SEL);
		break;
	case SENINF_MUX4:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_0,
					      RG_SENINF_MUX4_SRC_SEL);
		break;
	case SENINF_MUX5:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
					      RG_SENINF_MUX5_SRC_SEL);
		break;
	case SENINF_MUX6:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
					      RG_SENINF_MUX6_SRC_SEL);
		break;
	case SENINF_MUX7:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
					      RG_SENINF_MUX7_SRC_SEL);
		break;
	case SENINF_MUX8:
		seninf_src = SENINF_READ_BITS(seninf, SENINF_TOP_MUX_CTRL_1,
					      RG_SENINF_MUX8_SRC_SEL);
		break;
	default:
		dev_dbg(ctx->dev, "invalid mux_idx %d", mux_idx);
		return -EINVAL;
	}

	return seninf_src;
}

int mtk_seninf_get_cammux_ctrl(struct seninf_ctx *ctx, int cam_mux)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;
	u32 seninf_mux_src = 0;

	if (cam_mux >= g_seninf_ops->cam_mux_num) {
		dev_dbg(ctx->dev,
			"%s err cam_mux %d >= SENINF_CAM_MUX_NUM %d\n",
			__func__, cam_mux, g_seninf_ops->cam_mux_num);

		return 0;
	}

	switch (cam_mux) {
	case SENINF_CAM_MUX0:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_0,
						  RG_SENINF_CAM_MUX0_SRC_SEL);
		break;
	case SENINF_CAM_MUX1:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_0,
						  RG_SENINF_CAM_MUX1_SRC_SEL);
		break;
	case SENINF_CAM_MUX2:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_0,
						  RG_SENINF_CAM_MUX2_SRC_SEL);
		break;
	case SENINF_CAM_MUX3:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_0,
						  RG_SENINF_CAM_MUX3_SRC_SEL);
		break;
	case SENINF_CAM_MUX4:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_1,
						  RG_SENINF_CAM_MUX4_SRC_SEL);
		break;
	case SENINF_CAM_MUX5:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_1,
						  RG_SENINF_CAM_MUX5_SRC_SEL);
		break;
	case SENINF_CAM_MUX6:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_1,
						  RG_SENINF_CAM_MUX6_SRC_SEL);
		break;
	case SENINF_CAM_MUX7:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_1,
						  RG_SENINF_CAM_MUX7_SRC_SEL);
		break;
	/* MT6893 camsv2/camsv3 use cam_mux 8/9 (CTRL_2). */
	case SENINF_CAM_MUX8:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_2,
						  RG_SENINF_CAM_MUX8_SRC_SEL);
		break;
	case SENINF_CAM_MUX9:
		seninf_mux_src = SENINF_READ_BITS(seninf_cam_mux,
						  SENINF_CAM_MUX_CTRL_2,
						  RG_SENINF_CAM_MUX9_SRC_SEL);
		break;
	default:
		dev_dbg(ctx->dev, "invalid cam_mux %d", cam_mux);
		return -EINVAL;
	}

	return seninf_mux_src;
}

int mtk_seninf_set_cammux_vc(struct seninf_ctx *ctx, int cam_mux,
				 int vc_sel, int dt_sel, int vc_en,
				 int dt_en)
{
	void __iomem *seninf_cam_mux_vc_addr = ctx->reg_if_cam_mux + (4 * cam_mux);

	if (cam_mux >= g_seninf_ops->cam_mux_num) {
		dev_dbg(ctx->dev,
			"%s err cam_mux %d >= SENINF_CAM_MUX_NUM %d\n",
			__func__, cam_mux, g_seninf_ops->cam_mux_num);

		return 0;
	}

	SENINF_BITS(seninf_cam_mux_vc_addr, SENINF_CAM_MUX0_OPT,
		    RG_SENINF_CAM_MUX0_VC_SEL, vc_sel);
	SENINF_BITS(seninf_cam_mux_vc_addr, SENINF_CAM_MUX0_OPT,
		    RG_SENINF_CAM_MUX0_DT_SEL, dt_sel);
	SENINF_BITS(seninf_cam_mux_vc_addr, SENINF_CAM_MUX0_OPT,
		    RG_SENINF_CAM_MUX0_VC_EN, vc_en);
	SENINF_BITS(seninf_cam_mux_vc_addr, SENINF_CAM_MUX0_OPT,
		    RG_SENINF_CAM_MUX0_DT_EN, dt_en);

	return 0;
}

int mtk_seninf_switch_to_cammux_inner_page(struct seninf_ctx *ctx,
					       bool inner)
{
	void __iomem *seninf_cam_mux_addr = ctx->reg_if_cam_mux;

	SENINF_BITS(seninf_cam_mux_addr, SENINF_CAM_MUX_DYN_CTRL,
		    CAM_MUX_DYN_PAGE_SEL, inner ? 0 : 1);

	return 0;
}

int mtk_seninf_set_cammux_next_ctrl(struct seninf_ctx *ctx, int src,
					int target)
{
	void __iomem *seninf_cam_mux_base = ctx->reg_if_cam_mux;

	if (target >= g_seninf_ops->cam_mux_num) {
		dev_dbg(ctx->dev,
			"%s err cam_mux %d >= SENINF_CAM_MUX_NUM %d\n",
			__func__, target, g_seninf_ops->cam_mux_num);

		return 0;
	}

	switch (target) {
	case SENINF_CAM_MUX0:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_0,
			    CAM_MUX0_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX1:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_0,
			    CAM_MUX1_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX2:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_0,
			    CAM_MUX2_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX3:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_0,
			    CAM_MUX3_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX4:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_1,
			    CAM_MUX4_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX5:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_1,
			    CAM_MUX5_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX6:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_1,
			    CAM_MUX6_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX7:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_1,
			    CAM_MUX7_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX8:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_2,
			    CAM_MUX8_NEXT_SRC_SEL, src);
		break;
	case SENINF_CAM_MUX9:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_NEXT_CTRL_2,
			    CAM_MUX9_NEXT_SRC_SEL, src);
		break;
	default:
		dev_dbg(ctx->dev, "invalid src %d target %d", src, target);
		return -EINVAL;
	}

	return 0;
}

int mtk_seninf_set_cammux_src(struct seninf_ctx *ctx, int src,
				  int target, int exp_hsize, int exp_vsize)
{
	void __iomem *seninf_cam_mux_base = ctx->reg_if_cam_mux;

	if (target >= g_seninf_ops->cam_mux_num) {
		dev_dbg(ctx->dev,
			"%s err cam_mux %d >= SENINF_CAM_MUX_NUM %d\n",
			__func__, target, g_seninf_ops->cam_mux_num);

		return 0;
	}

	switch (target) {
	case SENINF_CAM_MUX0:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_0,
			    RG_SENINF_CAM_MUX0_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX0_CHK_CTL_1,
			    RG_SENINF_CAM_MUX0_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX0_CHK_CTL_1,
			    RG_SENINF_CAM_MUX0_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX1:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_0,
			    RG_SENINF_CAM_MUX1_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX1_CHK_CTL_1,
			    RG_SENINF_CAM_MUX1_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX1_CHK_CTL_1,
			    RG_SENINF_CAM_MUX1_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX2:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_0,
			    RG_SENINF_CAM_MUX2_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX2_CHK_CTL_1,
			    RG_SENINF_CAM_MUX2_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX2_CHK_CTL_1,
			    RG_SENINF_CAM_MUX2_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX3:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_0,
			    RG_SENINF_CAM_MUX3_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX3_CHK_CTL_1,
			    RG_SENINF_CAM_MUX3_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX3_CHK_CTL_1,
			    RG_SENINF_CAM_MUX3_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX4:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_1,
			    RG_SENINF_CAM_MUX4_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX4_CHK_CTL_1,
			    RG_SENINF_CAM_MUX4_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX4_CHK_CTL_1,
			    RG_SENINF_CAM_MUX4_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX5:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_1,
			    RG_SENINF_CAM_MUX5_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX5_CHK_CTL_1,
			    RG_SENINF_CAM_MUX5_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX5_CHK_CTL_1,
			    RG_SENINF_CAM_MUX5_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX6:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_1,
			    RG_SENINF_CAM_MUX6_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX6_CHK_CTL_1,
			    RG_SENINF_CAM_MUX6_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX6_CHK_CTL_1,
			    RG_SENINF_CAM_MUX6_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX7:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_1,
			    RG_SENINF_CAM_MUX7_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX7_CHK_CTL_1,
			    RG_SENINF_CAM_MUX7_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX7_CHK_CTL_1,
			    RG_SENINF_CAM_MUX7_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX8:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_2,
			    RG_SENINF_CAM_MUX8_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX8_CHK_CTL_1,
			    RG_SENINF_CAM_MUX8_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX8_CHK_CTL_1,
			    RG_SENINF_CAM_MUX8_EXP_VSIZE, exp_vsize);
		break;
	case SENINF_CAM_MUX9:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX_CTRL_2,
			    RG_SENINF_CAM_MUX9_SRC_SEL, src);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX9_CHK_CTL_1,
			    RG_SENINF_CAM_MUX9_EXP_HSIZE, exp_hsize);
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX9_CHK_CTL_1,
			    RG_SENINF_CAM_MUX9_EXP_VSIZE, exp_vsize);
		break;
	default:
		dev_dbg(ctx->dev, "invalid src %d target %d", src, target);
		return -EINVAL;
	}

	return 0;
}

int mtk_seninf_set_vc(struct seninf_ctx *ctx, u32 seninf_idx,
			  struct seninf_vcinfo *vcinfo)
{
	void __iomem *seninf_csi2 = ctx->reg_if_csi2[seninf_idx];
	int i;
	struct seninf_vc *vc;

	if (!vcinfo || !vcinfo->cnt)
		return 0;

	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S0_DI_CTRL, 0x11);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S1_DI_CTRL, 0x11);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S2_DI_CTRL, 0x11);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S3_DI_CTRL, 0x11);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S4_DI_CTRL, 0x11);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S5_DI_CTRL, 0x11);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S6_DI_CTRL, 0x11);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_S7_DI_CTRL, 0x11);

	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_CH0_CTRL, 0);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_CH1_CTRL, 0);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_CH2_CTRL, 0);
	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_CH3_CTRL, 0);

	for (i = 0; i < vcinfo->cnt; i++) {
		vc = &vcinfo->vc[i];

		/* General Long Packet Data Types: 0x10-0x17 */
		if (vc->dt >= 0x10 && vc->dt <= 0x17) {
			SENINF_BITS(seninf_csi2, SENINF_CSI2_OPT,
				    RG_CSI2_GENERIC_LONG_PACKET_EN, 1);
		}

		mtk_seninf_set_di_ch_ctrl(seninf_csi2, i, vc);
	}

	dev_dbg(ctx->dev, "DI_CTRL 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x 0x%x\n",
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S0_DI_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S1_DI_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S2_DI_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S3_DI_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S4_DI_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S5_DI_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S6_DI_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_S7_DI_CTRL));

	dev_dbg(ctx->dev, "CH_CTRL 0x%x 0x%x 0x%x 0x%x\n",
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_CH0_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_CH1_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_CH2_CTRL),
		SENINF_READ_REG(seninf_csi2, SENINF_CSI2_CH3_CTRL));

	return 0;
}

int mtk_seninf_set_mux_ctrl(struct seninf_ctx *ctx, u32 mux, int hs_pol,
				int vs_pol, int src_sel, int pixel_mode)
{
	u32 temp = 0;
	void __iomem *seninf_mux;

	seninf_mux = ctx->reg_if_mux[mux];

	/*
	 * MT6893 (verified on HW): the SW_RST pulse below resets the
	 * whole mux register file, clearing CTRL_1/OPT programming
	 * and the EN bit set by _mux().  The stock HAL pulses first
	 * (mux+0x00 = 0x6) and only then programs CTRL_1 and sets EN.
	 * Keep that order here: pulse, CTRL_1/OPT, EN last.
	 */
	temp = SENINF_READ_REG(seninf_mux, SENINF_MUX_CTRL_0);
	SENINF_WRITE_REG(seninf_mux, SENINF_MUX_CTRL_0, temp |
			 SENINF_MUX_IRQ_SW_RST_MASK | SENINF_MUX_SW_RST_MASK);
	SENINF_WRITE_REG(seninf_mux, SENINF_MUX_CTRL_0, temp & 0xFFFFFFF9);

	SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_1,
		    RG_SENINF_MUX_SRC_SEL, src_sel);

	SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_1,
		    RG_SENINF_MUX_PIX_MODE_SEL, pixel_mode);

	SENINF_BITS(seninf_mux, SENINF_MUX_OPT,
		    RG_SENINF_MUX_HSYNC_POL, hs_pol);

	SENINF_BITS(seninf_mux, SENINF_MUX_OPT,
		    RG_SENINF_MUX_VSYNC_POL, vs_pol);

	SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_0, SENINF_MUX_EN, 1);

	return 0;
}

int mtk_cam_seninf_set_mux_exp(struct seninf_ctx *ctx, u32 mux,
				int exp_hsize, int exp_vsize)
{
	void __iomem *seninf_mux;

	seninf_mux = ctx->reg_if_mux[mux];

	SENINF_BITS(seninf_mux, SENINF_MUX_IMG_SIZE,
			    RG_SENINF_MUX_EXPECT_HSIZE, exp_hsize);
	SENINF_BITS(seninf_mux, SENINF_MUX_IMG_SIZE,
			    RG_SENINF_MUX_EXPECT_VSIZE, exp_vsize);

	return 0;
}

int mtk_seninf_update_mux_pixel_mode(struct seninf_ctx *ctx, u32 mux,
					 int pixel_mode)
{
	u32 temp = 0;
	void __iomem *seninf_mux;

	seninf_mux = ctx->reg_if_mux[mux];

	SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_1,
		    RG_SENINF_MUX_PIX_MODE_SEL, pixel_mode);

	temp = SENINF_READ_REG(seninf_mux, SENINF_MUX_CTRL_0);
	SENINF_WRITE_REG(seninf_mux, SENINF_MUX_CTRL_0, temp |
			 SENINF_MUX_IRQ_SW_RST_MASK | SENINF_MUX_SW_RST_MASK);
	SENINF_WRITE_REG(seninf_mux, SENINF_MUX_CTRL_0, temp & 0xFFFFFFF9);

	dev_dbg(ctx->dev,
		"%s mux %d SENINF_MUX_CTRL_1(0x%x), SENINF_MUX_OPT(0x%x)",
		__func__, mux, SENINF_READ_REG(seninf_mux, SENINF_MUX_CTRL_1),
		SENINF_READ_REG(seninf_mux, SENINF_MUX_OPT));

	return 0;
}

int mtk_seninf_set_mux_crop(struct seninf_ctx *ctx, u32 mux, int start_x,
				int end_x, int enable)
{
	void __iomem *seninf_mux = ctx->reg_if_mux[mux];

	SENINF_BITS(seninf_mux, SENINF_MUX_CROP_PIX_CTRL,
		    RG_SENINF_MUX_CROP_START_8PIX_CNT, start_x / 8);
	SENINF_BITS(seninf_mux, SENINF_MUX_CROP_PIX_CTRL,
		    RG_SENINF_MUX_CROP_END_8PIX_CNT,
		    start_x / 8 + (end_x - start_x + 1) / 8 - 1 +
			    (((end_x - start_x + 1) % 8) > 0 ? 1 : 0));
	SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_1,
		    RG_SENINF_MUX_CROP_EN, enable);

	dev_dbg(ctx->dev, "MUX_CROP_PIX_CTRL 0x%x MUX_CTRL_1 0x%x\n",
		SENINF_READ_REG(seninf_mux, SENINF_MUX_CROP_PIX_CTRL),
		SENINF_READ_REG(seninf_mux, SENINF_MUX_CTRL_1));

	dev_dbg(ctx->dev, "mux %d, start %d, end %d, enable %d\n",
		mux, start_x, end_x, enable);

	return 0;
}

int mtk_seninf_is_mux_used(struct seninf_ctx *ctx, u32 mux)
{
	void __iomem *seninf_mux = ctx->reg_if_mux[mux];

	return SENINF_READ_BITS(seninf_mux, SENINF_MUX_CTRL_0, SENINF_MUX_EN);
}

int mtk_seninf_mux(struct seninf_ctx *ctx, u32 mux)
{
	void __iomem *seninf_mux = ctx->reg_if_mux[mux];

	SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_0, SENINF_MUX_EN, 1);
	return 0;
}

int mtk_seninf_disable_mux(struct seninf_ctx *ctx, u32 mux)
{
	int i;
	void __iomem *seninf_mux = ctx->reg_if_mux[mux];

	SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_0, SENINF_MUX_EN, 0);

	/* also disable CAM_MUX with input from mux */
	for (i = SENINF_CAM_MUX0; i < g_seninf_ops->cam_mux_num; i++) {
		if (mux == mtk_seninf_get_cammux_ctrl(ctx, i))
			mtk_seninf_disable_cammux(ctx, i);
	}

	return 0;
}

int mtk_seninf_disable_all_mux(struct seninf_ctx *ctx)
{
	int i;
	void __iomem *seninf_mux;

	for (i = 0; i < g_seninf_ops->mux_num; i++) {
		seninf_mux = ctx->reg_if_mux[i];
		SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_0, SENINF_MUX_EN, 0);
	}

	return 0;
}

int mtk_seninf_set_cammux_chk_pixel_mode(struct seninf_ctx *ctx,
					     int cam_mux, int pixel_mode)
{
	void __iomem *seninf_cam_mux_base = ctx->reg_if_cam_mux;

	if (cam_mux >= g_seninf_ops->cam_mux_num) {
		dev_dbg(ctx->dev,
			"%s err cam_mux %d >= SENINF_CAM_MUX_NUM %d\n",
			__func__, cam_mux, g_seninf_ops->cam_mux_num);

		return 0;
	}

	switch (cam_mux) {
	case SENINF_CAM_MUX0:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX0_CHK_CTL_0,
			    RG_SENINF_CAM_MUX0_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX1:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX1_CHK_CTL_0,
			    RG_SENINF_CAM_MUX1_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX2:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX2_CHK_CTL_0,
			    RG_SENINF_CAM_MUX2_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX3:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX3_CHK_CTL_0,
			    RG_SENINF_CAM_MUX3_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX4:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX4_CHK_CTL_0,
			    RG_SENINF_CAM_MUX4_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX5:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX5_CHK_CTL_0,
			    RG_SENINF_CAM_MUX5_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX6:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX6_CHK_CTL_0,
			    RG_SENINF_CAM_MUX6_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX7:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX7_CHK_CTL_0,
			    RG_SENINF_CAM_MUX7_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX8:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX8_CHK_CTL_0,
			    RG_SENINF_CAM_MUX8_PIX_MODE_SEL, pixel_mode);
		break;
	case SENINF_CAM_MUX9:
		SENINF_BITS(seninf_cam_mux_base, SENINF_CAM_MUX9_CHK_CTL_0,
			    RG_SENINF_CAM_MUX9_PIX_MODE_SEL, pixel_mode);
		break;
	default:
		dev_dbg(ctx->dev, "invalid cam_mux %d pixel_mode %d\n",
			cam_mux, pixel_mode);
		return -EINVAL;
	}

	return 0;
}

static int csirx_seninf_csi2_setting(struct seninf_ctx *ctx)
{
	void __iomem *seninf_csi2 = ctx->reg_if_csi2[ctx->seninf_idx];
	int csi_en;

	SENINF_BITS(seninf_csi2, SENINF_CSI2_DBG_CTRL,
		    RG_CSI2_DBG_PACKET_CNT_EN, 1);

	/* lane/trio count */
	SENINF_BITS(seninf_csi2, SENINF_CSI2_RESYNC_MERGE_CTRL,
		    RG_CSI2_RESYNC_CYCLE_CNT_OPT, 1);

	csi_en = (1 << ctx->num_data_lanes) - 1;

	if (!ctx->is_cphy) { /* dphy */
		SENINF_BITS(seninf_csi2, SENINF_CSI2_OPT,
			    RG_CSI2_CPHY_SEL, 0);
		SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_EN, csi_en);
		SENINF_BITS(seninf_csi2, SENINF_CSI2_HDR_MODE_0,
			    RG_CSI2_HEADER_MODE, 0);
		SENINF_BITS(seninf_csi2, SENINF_CSI2_HDR_MODE_0,
			    RG_CSI2_HEADER_LEN, 0);
	} else { /* cphy */
		u8 map_hdr_len[] = {0, 1, 2, 4, 5};

		SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_EN, csi_en);
		SENINF_BITS(seninf_csi2, SENINF_CSI2_OPT,
			    RG_CSI2_CPHY_SEL, 1);
		SENINF_BITS(seninf_csi2, SENINF_CSI2_HDR_MODE_0,
			    RG_CSI2_HEADER_MODE, 2);
		SENINF_BITS(seninf_csi2, SENINF_CSI2_HDR_MODE_0,
			    RG_CSI2_HEADER_LEN,
			    map_hdr_len[ctx->num_data_lanes]);
	}

	return 0;
}

static int csirx_seninf_setting(struct seninf_ctx *ctx)
{
	void __iomem *seninf = ctx->reg_if_ctrl[ctx->seninf_idx];

	/* enable/disable seninf csi2 */
	SENINF_BITS(seninf, SENINF_CSI2_CTRL, RG_SENINF_CSI2_EN, 1);

	/* enable/disable seninf, enable after csi2, testmdl is done */
	SENINF_BITS(seninf, SENINF_CTRL, SENINF_EN, 1);

	return 0;
}

static int csirx_seninf_top_setting(struct seninf_ctx *ctx)
{
	void __iomem *seninf_top = ctx->reg_if_top;

	switch (ctx->port) {
	case CSI_PORT_0:
		SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI0,
			    RG_PHY_SENINF_MUX0_CPHY_MODE, 0); //4T
		break;
	case CSI_PORT_0A:
	case CSI_PORT_0B:
		SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI0,
			    RG_PHY_SENINF_MUX0_CPHY_MODE, 2); //2+2T
		break;
	case CSI_PORT_1:
		SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI1,
			    RG_PHY_SENINF_MUX1_CPHY_MODE, 0); //4T
		break;
	case CSI_PORT_1A:
	case CSI_PORT_1B:
		SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI1,
			    RG_PHY_SENINF_MUX1_CPHY_MODE, 2); //2+2T
		break;
	default:
		break;
	}

	/* port operation mode */
	switch (ctx->port) {
	case CSI_PORT_0:
	case CSI_PORT_0A:
	case CSI_PORT_0B:
		if (!ctx->is_cphy) {
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI0,
				    PHY_SENINF_MUX0_CPHY_EN, 0);
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI0,
				    PHY_SENINF_MUX0_DPHY_EN, 1);
		} else {
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI0,
				    PHY_SENINF_MUX0_DPHY_EN, 0);
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI0,
				    PHY_SENINF_MUX0_CPHY_EN, 1);
		}
		break;
	case CSI_PORT_1:
	case CSI_PORT_1A:
	case CSI_PORT_1B:
		if (!ctx->is_cphy) {
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI1,
				    PHY_SENINF_MUX1_CPHY_EN, 0);
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI1,
				    PHY_SENINF_MUX1_DPHY_EN, 1);
		} else {
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI1,
				    PHY_SENINF_MUX1_DPHY_EN, 0);
			SENINF_BITS(seninf_top, SENINF_TOP_PHY_CTRL_CSI1,
				    PHY_SENINF_MUX1_CPHY_EN, 1);
		}
		break;
	default:
		break;
	}

	return 0;
}


int mtk_seninf_set_csi_mipi(struct seninf_ctx *ctx)
{
	/* seninf csi2 */
	csirx_seninf_csi2_setting(ctx);

	/* seninf */
	csirx_seninf_setting(ctx);

	/* seninf top */
	csirx_seninf_top_setting(ctx);

	return 0;
}

int mtk_seninf_poweroff(struct seninf_ctx *ctx)
{
	void __iomem *seninf_csi2;

	seninf_csi2 = ctx->reg_if_csi2[ctx->seninf_idx];

	SENINF_WRITE_REG(seninf_csi2, SENINF_CSI2_EN, 0x0);

	return 0;
}

int mtk_seninf_reset(struct seninf_ctx *ctx, u32 seninf_idx)
{
	int i;
	void __iomem *seninf_mux;
	void __iomem *seninf = ctx->reg_if_ctrl[seninf_idx];

	SENINF_BITS(seninf, SENINF_CSI2_CTRL, SENINF_CSI2_SW_RST, 1);
	udelay(1);
	SENINF_BITS(seninf, SENINF_CSI2_CTRL, SENINF_CSI2_SW_RST, 0);

	dev_dbg(ctx->dev, "reset seninf %d\n", seninf_idx);

	for (i = SENINF_MUX1; i < g_seninf_ops->mux_num; i++)
		if (mtk_seninf_get_top_mux_ctrl(ctx, i) == seninf_idx &&
		    mtk_seninf_is_mux_used(ctx, i)) {
			seninf_mux = ctx->reg_if_mux[i];
			SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_0,
				    SENINF_MUX_SW_RST, 1);
			udelay(1);
			SENINF_BITS(seninf_mux, SENINF_MUX_CTRL_0,
				    SENINF_MUX_SW_RST, 0);
			dev_dbg(ctx->dev, "reset mux %d\n", i);
		}

	return 0;
}

int mtk_seninf_set_idle(struct seninf_ctx *ctx)
{
	int i;
	struct seninf_vcinfo *vcinfo = &ctx->vcinfo;
	struct seninf_vc *vc;

	for (i = 0; i < vcinfo->cnt; i++) {
		vc = &vcinfo->vc[i];
		if (vc->enable) {
			mtk_seninf_disable_mux(ctx, vc->mux);
			mtk_seninf_disable_cammux(ctx, vc->cam);
			ctx->pad2cam[vc->out_pad] = 0xff;
		}
	}

	return 0;
}

int mtk_seninf_set_sw_cfg_busy(struct seninf_ctx *ctx, bool enable,
				   int index)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;

	if (index == 0)
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_CTRL,
			    RG_SENINF_CAM_MUX_DYN_SWITCH_BSY0, enable);
	else
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_CTRL,
			    RG_SENINF_CAM_MUX_DYN_SWITCH_BSY1, enable);
	return 0;
}

int mtk_seninf_set_cam_mux_dyn_en(struct seninf_ctx *ctx, bool enable,
				      int cam_mux, int index)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;
	u32 tmp = 0;

	if (index == 0) {
		tmp = SENINF_READ_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_EN,
				       RG_SENINF_CAM_MUX_DYN_SWITCH_EN0);
		if (enable)
			tmp = tmp | (1 << cam_mux);
		else
			tmp = tmp & ~(1 << cam_mux);
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_EN,
			    RG_SENINF_CAM_MUX_DYN_SWITCH_EN0, tmp);
	} else {
		tmp = SENINF_READ_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_EN,
				       RG_SENINF_CAM_MUX_DYN_SWITCH_EN1);
		if (enable)
			tmp = tmp | (1 << cam_mux);
		else
			tmp = tmp & ~(1 << cam_mux);
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_EN,
			    RG_SENINF_CAM_MUX_DYN_SWITCH_EN1, tmp);
	}

	return 0;
}

int mtk_seninf_reset_cam_mux_dyn_en(struct seninf_ctx *ctx, int index)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;

	if (index == 0)
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_EN,
			    RG_SENINF_CAM_MUX_DYN_SWITCH_EN0, 0);
	else
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_DYN_EN,
			    RG_SENINF_CAM_MUX_DYN_SWITCH_EN1, 0);
	return 0;
}

int mtk_seninf_enable_global_drop_irq(struct seninf_ctx *ctx, bool enable,
					  int index)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;

	if (index == 0)
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_IRQ_EN,
			    RG_SENINF_CAM_MUX15_HSIZE_ERR_IRQ_EN, enable);
	else
		SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_IRQ_EN,
			    RG_SENINF_CAM_MUX15_VSIZE_ERR_IRQ_EN, enable);
	return 0;
}

int mtk_seninf_enable_cam_mux_vsync_irq(struct seninf_ctx *ctx, bool enable,
					    int cam_mux)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;
	int tmp = 0;

	tmp = SENINF_READ_BITS(seninf_cam_mux, SENINF_CAM_MUX_VSYNC_IRQ_EN,
			       RG_SENINF_CAM_MUX_VSYNC_IRQ_EN);
	if (enable)
		tmp |= (enable << cam_mux);
	else
		tmp &= ~(enable << cam_mux);
	SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_VSYNC_IRQ_EN,
		    RG_SENINF_CAM_MUX_VSYNC_IRQ_EN, tmp);
	return 0;
}

int mtk_seninf_disable_all_cam_mux_vsync_irq(struct seninf_ctx *ctx)
{
	void __iomem *seninf_cam_mux = ctx->reg_if_cam_mux;

	SENINF_BITS(seninf_cam_mux, SENINF_CAM_MUX_VSYNC_IRQ_EN,
		    RG_SENINF_CAM_MUX_VSYNC_IRQ_EN, 0);
	return 0;
}

struct mtk_seninf_ops mtk_csi_phy_2_1 = {
	._init_iomem = mtk_seninf_init_iomem,
	._init_port = mtk_seninf_init_port,
	._cammux = mtk_seninf_cammux,
	._disable_cammux = mtk_seninf_disable_cammux,
	._disable_all_cammux = mtk_seninf_disable_all_cammux,
	._set_top_mux_ctrl = mtk_seninf_set_top_mux_ctrl,
	._get_top_mux_ctrl = mtk_seninf_get_top_mux_ctrl,
	._get_cammux_ctrl = mtk_seninf_get_cammux_ctrl,
	._set_cammux_vc = mtk_seninf_set_cammux_vc,
	._set_cammux_src = mtk_seninf_set_cammux_src,
	._set_vc = mtk_seninf_set_vc,
	._set_mux_ctrl = mtk_seninf_set_mux_ctrl,
	._set_mux_crop = mtk_seninf_set_mux_crop,
	._set_mux_exp = mtk_cam_seninf_set_mux_exp,
	._is_mux_used = mtk_seninf_is_mux_used,
	._mux = mtk_seninf_mux,
	._disable_mux = mtk_seninf_disable_mux,
	._disable_all_mux = mtk_seninf_disable_all_mux,
	._set_cammux_chk_pixel_mode = mtk_seninf_set_cammux_chk_pixel_mode,
	._set_csi_mipi = mtk_seninf_set_csi_mipi,
	._poweroff = mtk_seninf_poweroff,
	._reset = mtk_seninf_reset,
	._set_idle = mtk_seninf_set_idle,
	._switch_to_cammux_inner_page = mtk_seninf_switch_to_cammux_inner_page,
	._set_cammux_next_ctrl = mtk_seninf_set_cammux_next_ctrl,
	._update_mux_pixel_mode = mtk_seninf_update_mux_pixel_mode,
	._set_sw_cfg_busy = mtk_seninf_set_sw_cfg_busy,
	._set_cam_mux_dyn_en = mtk_seninf_set_cam_mux_dyn_en,
	._reset_cam_mux_dyn_en = mtk_seninf_reset_cam_mux_dyn_en,
	._enable_global_drop_irq = mtk_seninf_enable_global_drop_irq,
	._enable_cam_mux_vsync_irq = mtk_seninf_enable_cam_mux_vsync_irq,
	._disable_all_cam_mux_vsync_irq = mtk_seninf_disable_all_cam_mux_vsync_irq,
	.mux_num = 8,
	.seninf_num = 4,
	.cam_mux_num = 8,
	.pref_mux_num = 8,
};
