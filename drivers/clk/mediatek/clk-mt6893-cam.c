// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2025 Infinix X6710 mainline port
 *
 * MT6893 (MT6885 family) CAMSYS_MAIN gate clocks.  The gate bits and
 * index numbering follow the vendor MT6885-family camsys driver so
 * stock device-tree consumers (<&camsys N>) keep working:
 * idx 1 = LARB13 (bit 0), 2 = LARBX, 3 = DFP_VAD (bit 1),
 * 4 = CAM (bit 6), 5 = CAMTG (bit 7), 6 = LARB14 (bit 2),
 * 7 = LARB15 (bit 3), 8 = SENINF (bit 8), 9..12 = CAMSV0..3
 * (bits 9..12), 13/14 = CCU0/1 (bits 13/14), 15/16 = MRAW0/1,
 * 17 = FAKE_ENG.
 */

#include <linux/module.h>
#include <linux/clk-provider.h>
#include <linux/platform_device.h>
#include <dt-bindings/clock/mediatek,mt6893-clk.h>

#include "clk-mtk.h"
#include "clk-gate.h"

static const struct mtk_gate_regs cam_cg_regs = {
	.set_ofs = 0x0004,
	.clr_ofs = 0x0008,
	.sta_ofs = 0x0000,
};

#define GATE_CAM(_id, _name, _parent, _shift)			\
	GATE_MTK(_id, _name, _parent, &cam_cg_regs, _shift,	\
		&mtk_clk_gate_ops_setclr)

static const struct mtk_gate cam_clks[] = {
	GATE_CAM(CLK_CAM_LARB13, "camsys_larb13", "cam_sel", 0),
	GATE_CAM(CLK_CAM_LARBX, "camsys_larbx", "cam_sel", 0),
	GATE_CAM(CLK_CAM_DFP_VAD, "camsys_dfp_vad", "cam_sel", 1),
	GATE_CAM(CLK_CAM_CAM, "camsys_cam", "cam_sel", 6),
	GATE_CAM(CLK_CAM_CAMTG, "camsys_camtg", "cam_sel", 7),
	GATE_CAM(CLK_CAM_LARB14, "camsys_larb14", "cam_sel", 2),
	GATE_CAM(CLK_CAM_LARB15, "camsys_larb15", "cam_sel", 3),
	GATE_CAM(CLK_CAM_SENINF, "camsys_seninf", "cam_sel", 8),
	GATE_CAM(CLK_CAM_CAMSV0, "camsys_camsv0", "cam_sel", 9),
	GATE_CAM(CLK_CAM_CAMSV1, "camsys_camsv1", "cam_sel", 10),
	/*
	 * MT6893: CAMSV2 and CAMSV3 share gate bit 10 (verified on
	 * device: enabling bit 10 alone wakes both blocks; bits 11/12
	 * gate nothing here - the MT6885 mapping does not carry over).
	 * The camsv3 DT node references CLK_CAM_CAMSV2 so both engine
	 * clocks share one correctly-refcounted gate.
	 */
	GATE_CAM(CLK_CAM_CAMSV2, "camsys_camsv2", "cam_sel", 10),
	GATE_CAM(CLK_CAM_CAMSV3, "camsys_camsv3", "cam_sel", 12),
	GATE_CAM(CLK_CAM_CCU0, "camsys_ccu0", "cam_sel", 13),
	GATE_CAM(CLK_CAM_CCU1, "camsys_ccu1", "cam_sel", 14),
	GATE_CAM(CLK_CAM_MRAW0, "camsys_mraw0", "cam_sel", 15),
	GATE_CAM(CLK_CAM_MRAW1, "camsys_mraw1", "cam_sel", 16),
	GATE_CAM(CLK_CAM_FAKE_ENG, "camsys_fake_eng", "cam_sel", 17),
};

static const struct mtk_clk_desc cam_desc = {
	.clks = cam_clks,
	.num_clks = ARRAY_SIZE(cam_clks),
};

static const struct of_device_id of_match_clk_mt6893_cam[] = {
	{
		.compatible = "mediatek,mt6893-camsys",
		.data = &cam_desc,
	}, {
		.compatible = "mediatek,camsys",
		.data = &cam_desc,
	}, {
		/* sentinel */
	}
};
MODULE_DEVICE_TABLE(of, of_match_clk_mt6893_cam);

static struct platform_driver clk_mt6893_cam_drv = {
	.probe = mtk_clk_simple_probe,
	.remove = mtk_clk_simple_remove,
	.driver = {
		.name = "clk-mt6893-cam",
		.of_match_table = of_match_clk_mt6893_cam,
	},
};
module_platform_driver(clk_mt6893_cam_drv);

MODULE_DESCRIPTION("MediaTek MT6893 CAMSYS clocks driver");
MODULE_LICENSE("GPL");
