// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2025 MediaTek Inc.
 *
 * MT6893 (MT6889 family) SENINF ops.
 *
 * The MT6893 seninf / cammux register layout matches the generic ISP6S
 * (CSI-PHY 2.1) implementation except for two things:
 *
 *  1. The per-mux register bases are scattered instead of following the
 *     0x0d00 + 0x1000 * i formula (table below, from the X6710 stock HAL).
 *  2. MIPI ports "4" and "5" are the A/B split halves of the macro-0
 *     4D1C analog PHY (ANA top 0x11c80000: rx-A +0, rx-B +0x1000, shared
 *     dphy_top +0x2000 / cphy_top +0x3000) and are wired to consecutive
 *     seninf CSI2 modules: port 4 (A half) -> module 0 (0x0a00), port 5
 *     (B half) -> module 1 (0x1a00), both formula addresses - decoded
 *     from the stock HAL SeninfDrvImp::getCSIInfo() table.
 *
 * Everything else (CAM_MUX CTRL/OPT/CHK_CTL at 0x400/0x420/0x500, TOP_MUX
 * at 0x10/0x14 with 8-bit stride, seninf ctrl/tg/csi2 block layout) is
 * identical to the generic code and was cross-checked against the chopin
 * (MT6891, same die) 4.14 kernel.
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

/*
 * MT6893 seninf mux base offsets and the hardware selector numbering.
 *
 * The stock HAL mux table is
 *   { 0x1000, 0x0c00, 0x2d00, 0x3d00, 0x4d00, 0x5d00, 0x0a00, 0x1a00 }
 * and the table index is the value the HAL writes into the CAM_MUX /
 * CAM_TG source-select nibbles (top+0x400+4*(cam/4)) and into the
 * TOP_MUX source fields (top+0x10/0x14, 8-bit stride).  Verified on
 * hardware (write MUX_CTRL_0/1, read back while streaming): only
 * 0x2d00/0x3d00/0x4d00/0x5d00 are real muxes.  0x1000 does not
 * respond at all, 0x0c00 latches only the IMG_SIZE register (CTRL
 * writes vanish), and the last two entries are the "direct CSI2
 * module 0/1" source selectors (0x0a00/0x1a00 - the CSI2 decode
 * blocks) that let a TG bypass the pixel muxes.  The real standalone
 * muxes are HAL selectors 2..5.
 *
 * The kernel mux index below is 0-based across those four real muxes,
 * so the hardware selector is (kernel index + 2).  The offset is
 * applied by the _set_top_mux_ctrl/_set_cammux_src wrappers below.
 */
static const u32 mt6893_mux_base_offset[] = {
	0x2d00,	/* HAL mux 2 */
	0x3d00,	/* HAL mux 3 */
	0x4d00,	/* HAL mux 4 */
	0x5d00,	/* HAL mux 5 */
};

static int mtk_seninf_init_iomem_mt6893(struct seninf_ctx *ctx,
					void __iomem *if_base)
{
	u32 i;

	ctx->reg_if_top = if_base;

	for (i = SENINF_1; i < g_seninf_ops->seninf_num; i++) {
		ctx->reg_if_ctrl[i] = if_base + 0x0200 + (0x1000 * i);
		ctx->reg_if_tg[i] = if_base + 0x0F00 + (0x1000 * i);
		ctx->reg_if_csi2[i] = if_base + 0x0a00 + (0x1000 * i);
	}

	for (i = SENINF_MUX1;
	     i < g_seninf_ops->mux_num && i < ARRAY_SIZE(mt6893_mux_base_offset);
	     i++)
		ctx->reg_if_mux[i] = if_base + mt6893_mux_base_offset[i];

	ctx->reg_if_cam_mux = if_base + 0x0400;

	return 0;
}

static int mtk_seninf_init_port_mt6893(struct seninf_ctx *ctx, int port)
{
	switch (port) {
	case CSI_PORT_4:
		ctx->port = port;
		ctx->port_num = 2;
		ctx->port_a = CSI_PORT_4;
		ctx->port_b = CSI_PORT_5;
		ctx->seninf_idx = SENINF_1;
		ctx->is_4d1c = 0;
		/*
		 * Stock HAL getCSIInfo() table: CSI port 4 (macro-0 A
		 * half) feeds seninf CSI2 module 0 at 0x0a00.
		 */
		break;
	case CSI_PORT_5:
		ctx->port = port;
		ctx->port_num = 2;
		ctx->port_a = CSI_PORT_4;
		ctx->port_b = CSI_PORT_5;
		ctx->seninf_idx = SENINF_2;
		ctx->is_4d1c = 0;
		/* CSI port 5 (macro-0 B half) -> CSI2 module 1 = 0x1a00 */
		break;
	default:
		/* Ports 0/0A/0B/1/1A/1B share the generic mapping */
		return mtk_seninf_init_port(ctx, port);
	}

	return 0;
}

/*
 * MT6893 mux/cammux selector translations (vs the generic mt8189 ops).
 *
 *  - The CAM_MUX / CAM_TG source-select nibbles and the TOP_MUX
 *    source fields are indexed by the hardware (HAL) mux selector,
 *    which is the kernel mux index + 2 (see the mux base table
 *    above).  Verified on HW: with the raw kernel index programmed,
 *    CAM_MUX8 watches a dead slot, the TG never sees data and
 *    CHKRES stays 0.
 *
 *  - MUX_CTRL_1[3:0] is a SENINF_SOURCE_ENUM input type.  The stock
 *    HAL selects CSI2 (0x0) - the decode path fed from the 0x11c82000
 *    DPHY.  The generic code writes MIPI_SENSOR (0x8, the NCSI2 1.5G
 *    path), which MT6893 does not have.
 */
static int mtk_seninf_set_mux_ctrl_mt6893(struct seninf_ctx *ctx, u32 mux,
					  int hs_pol, int vs_pol,
					  int src_sel, int pixel_mode)
{
	int ret;

	ret = mtk_seninf_set_mux_ctrl(ctx, mux, hs_pol, vs_pol,
				      src_sel, pixel_mode);
	if (!ret)
		SENINF_BITS(ctx->reg_if_mux[mux], SENINF_MUX_CTRL_1,
			    RG_SENINF_MUX_SRC_SEL, CSI2);

	return ret;
}

static int mtk_seninf_set_top_mux_ctrl_mt6893(struct seninf_ctx *ctx,
					      int mux_idx, int seninf_src)
{
	return mtk_seninf_set_top_mux_ctrl(ctx, mux_idx + 2, seninf_src);
}

static int mtk_seninf_set_cammux_src_mt6893(struct seninf_ctx *ctx, int src,
					    int target, int exp_hsize,
					    int exp_vsize)
{
	return mtk_seninf_set_cammux_src(ctx, src + 2, target,
					 exp_hsize, exp_vsize);
}

/*
 * MT6893 CSI2 RX setup, from the stock HAL
 * (hal_csirx_seninf_csi2_setting DPHY path +
 *  hal_csirx_seninf_top_setting DPHY path).
 *
 * The generic mt8189 helper already programs the DPHY values the stock
 * HAL uses: CSI2_EN = (1 << num_data_lanes) - 1 (1-lane GC02M1 -> 1),
 * OPT.CPHY_SEL = 0, HDR_MODE_0 header mode and header length = 0.
 * Do NOT override EN (both lane bits enabled causes ERR_LANE_RESYNC)
 * or HDR_MODE_0 (header len 1 shifts every long packet header and
 * produces ECC/CRC/ID errors).
 *
 * The stock HAL additionally sets:
 *   CSI2 DBG_CTRL      |= 0x20000 (packet counter enable)
 *   CSI2 RESYNC_MERGE  |= 0x100 (cycle count opt)
 *   SENINF_TOP_PHY_CTRL_CSIn: DPHY_EN=1, CPHY_EN=0 for the PHY macro
 *     carrying this port.  Stock port->macro map (hal_csirx_seninf_top_setting
 *     tables at 0x2de93): ports 0/4/5 -> CSI0 (0x60), 1 -> CSI1 (0x64),
 *     2 -> CSI2 (0x68), 3 -> CSI3 (0x6c).  For split ports 4/5 this
 *     DPHY_EN bit is required for CSI2 to see any packets at all.
 */
static int mtk_seninf_set_csi_mipi_mt6893(struct seninf_ctx *ctx)
{
	void __iomem *csi2 = ctx->reg_if_csi2[ctx->seninf_idx];
	void __iomem *seninf_top = ctx->reg_if_top;
	u32 phy_ctrl, v;
	int ret;

	ret = mtk_seninf_set_csi_mipi(ctx);
	if (ret)
		return ret;

	writel(readl(csi2 + 0xe0) | 0x20000U, csi2 + 0xe0);
	writel(readl(csi2 + 0x10) | 0x100U, csi2 + 0x10);

	switch (ctx->port) {
	case CSI_PORT_0:
	case CSI_PORT_0A:
	case CSI_PORT_0B:
	case CSI_PORT_4:
	case CSI_PORT_5:
		phy_ctrl = SENINF_TOP_PHY_CTRL_CSI0;
		break;
	case CSI_PORT_1:
	case CSI_PORT_1A:
	case CSI_PORT_1B:
		phy_ctrl = SENINF_TOP_PHY_CTRL_CSI1;
		break;
	default:
		phy_ctrl = SENINF_TOP_PHY_CTRL_CSI0;
		break;
	}

	v = readl(seninf_top + phy_ctrl);
	v &= ~PHY_SENINF_MUX0_CPHY_EN_MASK;
	v |= PHY_SENINF_MUX0_DPHY_EN_MASK;
	writel(v, seninf_top + phy_ctrl);

	return 0;
}

struct mtk_seninf_ops mtk_csi_phy_2_1_mt6893 = {
	._init_iomem = mtk_seninf_init_iomem_mt6893,
	._init_port = mtk_seninf_init_port_mt6893,
	._cammux = mtk_seninf_cammux,
	._disable_cammux = mtk_seninf_disable_cammux,
	._disable_all_cammux = mtk_seninf_disable_all_cammux,
	._set_top_mux_ctrl = mtk_seninf_set_top_mux_ctrl_mt6893,
	._get_top_mux_ctrl = mtk_seninf_get_top_mux_ctrl,
	._get_cammux_ctrl = mtk_seninf_get_cammux_ctrl,
	._set_cammux_vc = mtk_seninf_set_cammux_vc,
	._set_cammux_src = mtk_seninf_set_cammux_src_mt6893,
	._set_vc = mtk_seninf_set_vc,
	._set_mux_ctrl = mtk_seninf_set_mux_ctrl_mt6893,
	._set_mux_crop = mtk_seninf_set_mux_crop,
	._set_mux_exp = mtk_cam_seninf_set_mux_exp,
	._is_mux_used = mtk_seninf_is_mux_used,
	._mux = mtk_seninf_mux,
	._disable_mux = mtk_seninf_disable_mux,
	._disable_all_mux = mtk_seninf_disable_all_mux,
	._set_cammux_chk_pixel_mode = mtk_seninf_set_cammux_chk_pixel_mode,
	._set_csi_mipi = mtk_seninf_set_csi_mipi_mt6893,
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
	.mux_num = 4,
	.seninf_num = 8,
	.cam_mux_num = 16,
	.pref_mux_num = 4,
};
