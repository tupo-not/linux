// SPDX-License-Identifier: GPL-2.0
/*
 * MediaTek MT6893 (MT6889 family) MIPI CSI-2 RX analog PHY driver.
 *
 * MT6893 camera ANA layout (ANA top 0x11c80000, span 0x10000, mapped by
 * the stock /dev/seninf chardev): four 4D1C PHY macros of 0x4000 bytes
 * each, numbered by the stock HAL CSI-port groups
 *   { 0, 4, 5 } -> macro 0 @ 0x11c80000
 *   { 1, 6, 7 } -> macro 1 @ 0x11c84000
 *   { 2, 8, 9 } -> macro 2 @ 0x11c88000
 *   { 3,10,11 } -> macro 3 @ 0x11c8c000
 * where ports 0..3 address a whole macro and ports 4..11 address its
 * A (+0x0) / B (+0x1000) split half.  Every macro has its own analog
 * receiver blocks (phyA, one per half) plus one shared DPHY top
 * (+0x2000) and one CPHY top (+0x3000).
 *
 * Each DT node covers one split half (and its macro's shared blocks):
 *
 *	mipi_csi0_a: mipi-csi-0a@11c80000 {   port 4 = macro 0, A half
 *		compatible = "mediatek,mt6893-csi-rx";
 *		reg = <0 0x11c80000 0 0x4000>;
 *		phy-type = <PHY_TYPE_DPHY>;
 *		num-lanes = <1>;
 *		#phy-cells = <1>;
 *	};
 *	mipi_csi0_b: mipi-csi-0b@11c81000 {   port 5 = macro 0, B half
 *		compatible = "mediatek,mt6893-csi-rx";
 *		reg = <0 0x11c81000 0 0x3000>;
 *		...
 *	};
 *
 * The macro base is derived from the receiver register start
 * (rx & ~0x1fff), so nodes for the other macros follow the same
 * pattern.  The two halves of one macro overlap in the shared
 * +0x2000/+0x3000 blocks; both nodes map them with devm_ioremap()
 * without requesting the region, so they can coexist.
 *
 * The power-on sequence below reproduces the X6710 stock HAL
 * (libcam.halsensor.so, SeninfDrvImp, disassembled) exactly, which is
 * also where the register layout comes from:
 *
 *   hal_csirx_phyA_init(port)   - per-half receiver: bandgap voltage
 *                                 references (LPRX/ALP VTL/VTH, BG_VREF),
 *                                 equalizer defaults, per-lane HSRT
 *                                 codes, RST_MODE, CPHY CDR safe values
 *   hal_csirx_dphy_init(mipi)   - settle/trail/prepare calibration on
 *                                 the shared DPHY top (0x27/0x30/0x02
 *                                 data, 0x13 clock; HS trail enable only
 *                                 for lane rates <= 800 Mbps, so it is
 *                                 off for the 840 Mbps GC02M1)
 *   hal_csirx_cphy_init(port)   - CPHY top DATA_VALID_POST_EN (harmless
 *                                 in DPHY mode, stock writes it anyway)
 *   hal_csirx_phyA_setting      - per-half: CPHY_EN=0, clock lane CKSEL
 *                                 selects and L1_CKMODE_EN=1 for a split
 *                                 half, equalizer BW/IS/DG/SR
 *   hal_csirx_phyA_power_on     - the receiver bandgap power-up:
 *                                 BG_CORE_EN -> 30us -> BG_LPF_EN -> 1us
 *                                 -> six EQ_OS_CAL_EN -> 1us
 *   hal_csirx_dphy_setting      - shared DPHY top lane crossbar
 *                                 (LC0=1 LC1=4 LD0=0 LD1=2 LD2=3 LD3=5
 *                                 + CK_DATA_MUX_EN = 0x80532041) and
 *                                 lane enables (0xf03) - identical for
 *                                 both halves of a macro
 *
 * The old version of this driver only implemented the dphy_init and
 * dphy_setting parts: the receiver analog front end was never powered
 * (BG_CORE_EN stayed 0), so no lane ever reached the digital CSI2
 * blocks and every receiver status register read zero.
 *
 * NOTE: struct mtk_mipi_cdphy_port is duplicated from the ISP6S seninf
 * driver header (same as the upstream MT8189 phy driver does); the seninf
 * s_stream path reaches into it through phy_get_drvdata() to check the
 * lane count and to publish the sensor pixel rates, so the layout must
 * stay in sync with mtk_seninf.h.
 */

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>

#include <dt-bindings/phy/phy.h>

/*
 * struct mtk_mipi_cdphy_port is duplicated from the ISP6S seninf driver
 * header (mtk_seninf.h), same as the upstream MT8189 phy driver does.
 * Keep the layout in sync: the seninf s_stream path reaches into it
 * through phy_get_drvdata() to check the lane count and to publish the
 * sensor pixel rates.
 */
#define MT6893_CSI_PORT_MAX_NUM		8

/* mtk_seninf.h enum CSI_PORT - only the split halves we drive */
#define CSI_PORT_4				6
#define CSI_PORT_5				7

struct mtk_mipi_cdphy_port {
	struct device *dev;
	void __iomem *base;
	struct phy *phy;
	u32 type;
	u32 mode;
	u32 num_data_lanes;

	s64 mipi_pixel_rate;
	s64 buffered_pixel_rate;
	s64 customized_pixel_rate;

	u32 port;
	u32 port_a;
	u32 port_b;
	u32 port_num;
	u32 is_4d1c:1;
	u32 is_cphy:1;
	u32 m_csi_efuse;

	void __iomem *reg_ana_csi_rx[MT6893_CSI_PORT_MAX_NUM];
	void __iomem *reg_ana_dphy_top[MT6893_CSI_PORT_MAX_NUM];
	void __iomem *reg_ana_cphy_top[MT6893_CSI_PORT_MAX_NUM];

	u32 cphy_settle_delay_dt;
	u32 dphy_settle_delay_dt;
	u32 settle_delay_ck;
	u32 hs_trail_parameter;
};

/* ---------------- DPHY top block (macro + 0x2000) ---------------- */

#define DPHY_RX_LANE_EN				0x0000
#define DPHY_RX_LC0_EN				BIT(0)
#define DPHY_RX_LC1_EN				BIT(1)
#define DPHY_RX_LD0_EN				BIT(8)
#define DPHY_RX_LD1_EN				BIT(9)
#define DPHY_RX_LD2_EN				BIT(10)
#define DPHY_RX_LD3_EN				BIT(11)
#define DPHY_RX_LANE_ALL_EN			(DPHY_RX_LC0_EN | \
						 DPHY_RX_LC1_EN | \
						 DPHY_RX_LD0_EN | \
						 DPHY_RX_LD1_EN | \
						 DPHY_RX_LD2_EN | \
						 DPHY_RX_LD3_EN)

#define DPHY_RX_LANE_SELECT			0x0004
#define RG_DPHY_RX_LC0_SEL_SHIFT		0
#define RG_DPHY_RX_LC1_SEL_SHIFT		4
#define RG_DPHY_RX_LD0_SEL_SHIFT		8
#define RG_DPHY_RX_LD1_SEL_SHIFT		12
#define RG_DPHY_RX_LD2_SEL_SHIFT		16
#define RG_DPHY_RX_LD3_SEL_SHIFT		20
#define RG_DPHY_RX_SEL_MASK			GENMASK(2, 0)
#define DPHY_RX_CK_DATA_MUX_EN			BIT(31)

#define DPHY_RX_CLOCK_LANE0_HS_PARAMETER	0x0010
#define DPHY_RX_CLOCK_LANE1_HS_PARAMETER	0x0014
#define RG_DPHY_RX_LCx_HS_SETTLE_SHIFT		16

#define DPHY_RX_DATA_LANE0_HS_PARAMETER		0x0020
#define RG_CDPHY_RX_HS_PREPARE_SHIFT		0
#define RG_CDPHY_RX_HS_TRAIL_SHIFT		8
#define RG_CDPHY_RX_HS_SETTLE_SHIFT		16
#define RG_CDPHY_RX_HS_CAL_MASK			GENMASK(23, 0)
#define RG_CDPHY_RX_HS_TRAIL_EN			BIT(29)

#define DPHY_RX_DATA_LANE_STRIDE		0x0004

/* stock lane FSM status (read-only; ANA+0x30/0x34 in the old notes) */
#define DPHY_RX_CLOCK_LANE_FSM			0x0030
#define DPHY_RX_DATA_LANE_FSM			0x0034

/* ---------------- phyA receiver block (half base + 0x0) ------------ */

#define CDPHY_RX_ANA_0				0x0000
#define RG_CSI0_BG_CORE_EN_SHIFT		0
#define RG_CSI0_BG_CORE_EN_MASK		BIT(0)
#define RG_CSI0_BG_LPF_EN_SHIFT		1
#define RG_CSI0_BG_LPF_EN_MASK		BIT(1)
#define RG_CSI0_DPHY_L0_CKSEL_SHIFT		8
#define RG_CSI0_DPHY_L1_CKSEL_SHIFT		9
#define RG_CSI0_DPHY_L2_CKSEL_SHIFT		10
#define RG_CSI0_DPHY_L0_CKMODE_EN_SHIFT		12
#define RG_CSI0_DPHY_L1_CKMODE_EN_SHIFT		13
#define RG_CSI0_DPHY_L2_CKMODE_EN_SHIFT		14
#define RG_CSI0_CPHY_EN_SHIFT			20
#define RG_CSI0_CPHY_EN_MASK			BIT(20)

#define CDPHY_RX_ANA_1				0x0004
#define RG_CSI0_BG_LPRX_VTL_SEL_SHIFT		0
#define RG_CSI0_BG_LPRX_VTL_SEL_MASK		GENMASK(2, 0)
#define RG_CSI0_BG_LPRX_VTH_SEL_SHIFT		4
#define RG_CSI0_BG_LPRX_VTH_SEL_MASK		GENMASK(6, 4)
#define RG_CSI0_BG_VREF_SEL_SHIFT		8
#define RG_CSI0_BG_VREF_SEL_MASK		GENMASK(11, 8)
#define RG_CSI0_CDPHY_EQ_DES_VREF_SEL_SHIFT	16
#define RG_CSI0_CDPHY_EQ_DES_VREF_SEL_MASK	GENMASK(18, 16)

#define CDPHY_RX_ANA_2				0x0008
#define RG_CSI0_L0P_T0A_HSRT_CODE_SHIFT		0
#define RG_CSI0_L0P_T0A_HSRT_CODE_MASK		GENMASK(4, 0)
#define RG_CSI0_L0N_T0B_HSRT_CODE_SHIFT		8
#define RG_CSI0_L0N_T0B_HSRT_CODE_MASK		GENMASK(12, 8)
#define RG_CSI0_CPHY_T0_CDR_SELF_CAL_EN_SHIFT	16
#define RG_CSI0_CPHY_T0_CDR_SELF_CAL_EN_MASK	BIT(16)
#define RG_CSI0_CPHY_T1_CDR_SELF_CAL_EN_SHIFT	17
#define RG_CSI0_CPHY_T1_CDR_SELF_CAL_EN_MASK	BIT(17)
#define RG_CSI0_BG_ALP_RX_VTH_SEL_SHIFT		24
#define RG_CSI0_BG_ALP_RX_VTH_SEL_MASK		GENMASK(26, 24)
#define RG_CSI0_BG_ALP_RX_VTL_SEL_SHIFT		28
#define RG_CSI0_BG_ALP_RX_VTL_SEL_MASK		GENMASK(30, 28)

#define CDPHY_RX_ANA_3				0x000c
#define RG_CSI0_L1P_T0C_HSRT_CODE_SHIFT		0
#define RG_CSI0_L1P_T0C_HSRT_CODE_MASK		GENMASK(4, 0)
#define RG_CSI0_L1N_T1A_HSRT_CODE_SHIFT		8
#define RG_CSI0_L1N_T1A_HSRT_CODE_MASK		GENMASK(12, 8)

#define CDPHY_RX_ANA_4				0x0010
#define RG_CSI0_L2P_T1B_HSRT_CODE_SHIFT		0
#define RG_CSI0_L2P_T1B_HSRT_CODE_MASK		GENMASK(4, 0)
#define RG_CSI0_L2N_T1C_HSRT_CODE_SHIFT		8
#define RG_CSI0_L2N_T1C_HSRT_CODE_MASK		GENMASK(12, 8)

#define CDPHY_RX_ANA_5				0x0014
#define RG_CSI0_CDPHY_EQ_BW_SHIFT		0
#define RG_CSI0_CDPHY_EQ_BW_MASK		GENMASK(1, 0)
#define RG_CSI0_CDPHY_EQ_IS_SHIFT		2
#define RG_CSI0_CDPHY_EQ_IS_MASK		GENMASK(3, 2)
#define RG_CSI0_CDPHY_EQ_DG0_EN_SHIFT		4
#define RG_CSI0_CDPHY_EQ_DG0_EN_MASK		BIT(4)
#define RG_CSI0_CDPHY_EQ_DG1_EN_SHIFT		5
#define RG_CSI0_CDPHY_EQ_DG1_EN_MASK		BIT(5)
#define RG_CSI0_CDPHY_EQ_LATCH_EN_SHIFT		6
#define RG_CSI0_CDPHY_EQ_LATCH_EN_MASK		BIT(6)
#define RG_CSI0_CDPHY_EQ_SR0_SHIFT		8
#define RG_CSI0_CDPHY_EQ_SR0_MASK		GENMASK(11, 8)
#define RG_CSI0_CDPHY_EQ_SR1_SHIFT		12
#define RG_CSI0_CDPHY_EQ_SR1_MASK		GENMASK(15, 12)

#define CDPHY_RX_ANA_6				0x0018
#define RG_CSI0_CPHY_T0_CDR_AB_WIDTH_SHIFT	0
#define RG_CSI0_CPHY_T0_CDR_AB_WIDTH_MASK	GENMASK(5, 0)
#define RG_CSI0_CPHY_T0_CDR_BC_WIDTH_SHIFT	8
#define RG_CSI0_CPHY_T0_CDR_BC_WIDTH_MASK	GENMASK(13, 8)
#define RG_CSI0_CPHY_T0_CDR_CA_WIDTH_SHIFT	16
#define RG_CSI0_CPHY_T0_CDR_CA_WIDTH_MASK	GENMASK(21, 16)
#define RG_CSI0_CPHY_T0_CDR_CK_DELAY_SHIFT	24
#define RG_CSI0_CPHY_T0_CDR_CK_DELAY_MASK	GENMASK(29, 24)

#define CDPHY_RX_ANA_7				0x001c
#define RG_CSI0_CPHY_T1_CDR_AB_WIDTH_SHIFT	0
#define RG_CSI0_CPHY_T1_CDR_AB_WIDTH_MASK	GENMASK(5, 0)
#define RG_CSI0_CPHY_T1_CDR_BC_WIDTH_SHIFT	8
#define RG_CSI0_CPHY_T1_CDR_BC_WIDTH_MASK	GENMASK(13, 8)
#define RG_CSI0_CPHY_T1_CDR_CA_WIDTH_SHIFT	16
#define RG_CSI0_CPHY_T1_CDR_CA_WIDTH_MASK	GENMASK(21, 16)
#define RG_CSI0_CPHY_T1_CDR_CK_DELAY_SHIFT	24
#define RG_CSI0_CPHY_T1_CDR_CK_DELAY_MASK	GENMASK(29, 24)

#define CDPHY_RX_ANA_8				0x0020
#define RG_CSI0_L0_T0AB_EQ_OS_CAL_EN_SHIFT	16
#define RG_CSI0_L0_T0AB_EQ_OS_CAL_EN_MASK	BIT(16)
#define RG_CSI0_L1_T1AB_EQ_OS_CAL_EN_SHIFT	17
#define RG_CSI0_L1_T1AB_EQ_OS_CAL_EN_MASK	BIT(17)
#define RG_CSI0_L2_T1BC_EQ_OS_CAL_EN_SHIFT	18
#define RG_CSI0_L2_T1BC_EQ_OS_CAL_EN_MASK	BIT(18)
#define RG_CSI0_XX_T0BC_EQ_OS_CAL_EN_SHIFT	19
#define RG_CSI0_XX_T0BC_EQ_OS_CAL_EN_MASK	BIT(19)
#define RG_CSI0_XX_T0CA_EQ_OS_CAL_EN_SHIFT	20
#define RG_CSI0_XX_T0CA_EQ_OS_CAL_EN_MASK	BIT(20)
#define RG_CSI0_XX_T1CA_EQ_OS_CAL_EN_SHIFT	21
#define RG_CSI0_XX_T1CA_EQ_OS_CAL_EN_MASK	BIT(21)
#define RG_CSI0_EQ_OS_CAL_EN_ALL			(0x3f << 16)

#define CDPHY_RX_ANA_9				0x0024
#define RG_CSI0_RESERVE_SHIFT			16
#define RG_CSI0_RESERVE_MASK			GENMASK(31, 16)

#define CDPHY_RX_ANA_SETTING_0			0x00f0
#define CSR_CSI_RST_MODE_SHIFT			16
#define CSR_CSI_RST_MODE_MASK			GENMASK(17, 16)

/* ---------------- CPHY top block (macro + 0x3000) ------------------ */

#define CPHY_RX_DETECT_CTRL_POST		0x0018
#define RG_CPHY_RX_DATA_VALID_POST_EN_SHIFT	4
#define RG_CPHY_RX_DATA_VALID_POST_EN_MASK	BIT(4)

/* stock X6710 HAL values (GC02M1, 840 Mbps per lane, 24 MHz pixel clk) */
#define MT6893_DPHY_DATA_SETTLE			0x27
#define MT6893_DPHY_DATA_TRAIL			0x30
#define MT6893_DPHY_DATA_PREPARE		0x02
#define MT6893_DPHY_CLK_SETTLE			0x13
#define MT6893_CDPHY_HSRT_CODE			0x10

static void mt6893_phy_update_bits(void __iomem *base, u32 offset,
				   u32 mask, u32 val)
{
	u32 v = readl(base + offset);

	v &= ~mask;
	v |= val & mask;
	writel(v, base + offset);
}

#define MT6893_PHY_BITS(base, off, shift, mask, val) \
	mt6893_phy_update_bits((base), (off), (mask), (val) << (shift))

/*
 * hal_csirx_phyA_init(): per-half analog receiver register init.
 */
static void mt6893_phya_init(struct mtk_mipi_cdphy_port *port_ctx)
{
	void __iomem *rx = port_ctx->reg_ana_csi_rx[port_ctx->port];

	/* bandgap receiver voltage references */
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_1, RG_CSI0_BG_LPRX_VTL_SEL_SHIFT,
			RG_CSI0_BG_LPRX_VTL_SEL_MASK, 0x4);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_1, RG_CSI0_BG_LPRX_VTH_SEL_SHIFT,
			RG_CSI0_BG_LPRX_VTH_SEL_MASK, 0x4);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_2, RG_CSI0_BG_ALP_RX_VTH_SEL_SHIFT,
			RG_CSI0_BG_ALP_RX_VTH_SEL_MASK, 0x4);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_2, RG_CSI0_BG_ALP_RX_VTL_SEL_SHIFT,
			RG_CSI0_BG_ALP_RX_VTL_SEL_MASK, 0x4);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_1, RG_CSI0_BG_VREF_SEL_SHIFT,
			RG_CSI0_BG_VREF_SEL_MASK, 0x8);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_1,
			RG_CSI0_CDPHY_EQ_DES_VREF_SEL_SHIFT,
			RG_CSI0_CDPHY_EQ_DES_VREF_SEL_MASK, 0x2);

	/* equalizer defaults */
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_BW_SHIFT,
			RG_CSI0_CDPHY_EQ_BW_MASK, 0x3);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_IS_SHIFT,
			RG_CSI0_CDPHY_EQ_IS_MASK, 0x1);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_LATCH_EN_SHIFT,
			RG_CSI0_CDPHY_EQ_LATCH_EN_MASK, 0x1);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_DG0_EN_SHIFT,
			RG_CSI0_CDPHY_EQ_DG0_EN_MASK, 0x1);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_DG1_EN_SHIFT,
			RG_CSI0_CDPHY_EQ_DG1_EN_MASK, 0x1);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_SR0_SHIFT,
			RG_CSI0_CDPHY_EQ_SR0_MASK, 0x0);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_SR1_SHIFT,
			RG_CSI0_CDPHY_EQ_SR1_MASK, 0x0);

	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_9, RG_CSI0_RESERVE_SHIFT,
			RG_CSI0_RESERVE_MASK, 0x3003);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_SETTING_0, CSR_CSI_RST_MODE_SHIFT,
			CSR_CSI_RST_MODE_MASK, 0x2);

	/* HSRT codes on all six lane pairs (stock default, no efuse) */
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_2, RG_CSI0_L0P_T0A_HSRT_CODE_SHIFT,
			RG_CSI0_L0P_T0A_HSRT_CODE_MASK, MT6893_CDPHY_HSRT_CODE);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_2, RG_CSI0_L0N_T0B_HSRT_CODE_SHIFT,
			RG_CSI0_L0N_T0B_HSRT_CODE_MASK, MT6893_CDPHY_HSRT_CODE);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_3, RG_CSI0_L1P_T0C_HSRT_CODE_SHIFT,
			RG_CSI0_L1P_T0C_HSRT_CODE_MASK, MT6893_CDPHY_HSRT_CODE);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_3, RG_CSI0_L1N_T1A_HSRT_CODE_SHIFT,
			RG_CSI0_L1N_T1A_HSRT_CODE_MASK, MT6893_CDPHY_HSRT_CODE);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_4, RG_CSI0_L2P_T1B_HSRT_CODE_SHIFT,
			RG_CSI0_L2P_T1B_HSRT_CODE_MASK, MT6893_CDPHY_HSRT_CODE);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_4, RG_CSI0_L2N_T1C_HSRT_CODE_SHIFT,
			RG_CSI0_L2N_T1C_HSRT_CODE_MASK, MT6893_CDPHY_HSRT_CODE);

	/* CPHY CDR safe values (inert in DPHY mode, stock writes them) */
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0, BIT(21) | BIT(22), 0);
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_2,
			       RG_CSI0_CPHY_T0_CDR_SELF_CAL_EN_MASK |
			       RG_CSI0_CPHY_T1_CDR_SELF_CAL_EN_MASK, 0);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_6,
			RG_CSI0_CPHY_T0_CDR_CK_DELAY_SHIFT,
			RG_CSI0_CPHY_T0_CDR_CK_DELAY_MASK, 0x0);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_7,
			RG_CSI0_CPHY_T1_CDR_CK_DELAY_SHIFT,
			RG_CSI0_CPHY_T1_CDR_CK_DELAY_MASK, 0x0);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_6,
			RG_CSI0_CPHY_T0_CDR_AB_WIDTH_SHIFT,
			RG_CSI0_CPHY_T0_CDR_AB_WIDTH_MASK, 0x9);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_6,
			RG_CSI0_CPHY_T0_CDR_BC_WIDTH_SHIFT,
			RG_CSI0_CPHY_T0_CDR_BC_WIDTH_MASK, 0x9);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_6,
			RG_CSI0_CPHY_T0_CDR_CA_WIDTH_SHIFT,
			RG_CSI0_CPHY_T0_CDR_CA_WIDTH_MASK, 0x9);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_7,
			RG_CSI0_CPHY_T1_CDR_AB_WIDTH_SHIFT,
			RG_CSI0_CPHY_T1_CDR_AB_WIDTH_MASK, 0x9);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_7,
			RG_CSI0_CPHY_T1_CDR_BC_WIDTH_SHIFT,
			RG_CSI0_CPHY_T1_CDR_BC_WIDTH_MASK, 0x9);
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_7,
			RG_CSI0_CPHY_T1_CDR_CA_WIDTH_SHIFT,
			RG_CSI0_CPHY_T1_CDR_CA_WIDTH_MASK, 0x9);
}

/*
 * Lane bitrate estimate in bps, mirroring the stock HAL computation:
 * pixel rate * bits-per-pixel (RAW10) / number of data lanes.
 */
static u64 mt6893_lane_bitrate(struct mtk_mipi_cdphy_port *port_ctx)
{
	s64 pixel_rate = port_ctx->customized_pixel_rate ?
			 port_ctx->customized_pixel_rate :
			 port_ctx->mipi_pixel_rate;

	if (pixel_rate <= 0 || !port_ctx->num_data_lanes)
		return 0;

	return div_u64((u64)pixel_rate * 10, port_ctx->num_data_lanes);
}

/*
 * hal_csirx_dphy_init(): settle/trail/prepare calibration on the four
 * data lanes and settle on both clock lanes of the shared DPHY top.
 * Stock enables HS_TRAIL_EN when the lane bitrate is <= 800 Mbps;
 * "mipi,hs-trail-en" in DT forces it on (the GC02M1's stock-reported
 * 672 Mbps rate is in that range).
 */
static void mt6893_dphy_init(struct mtk_mipi_cdphy_port *port_ctx)
{
	void __iomem *top = port_ctx->reg_ana_dphy_top[0];
	u64 bitrate = mt6893_lane_bitrate(port_ctx);
	u32 cal, trail_en;
	int i;

	if ((port_ctx->hs_trail_parameter & BIT(31)) ||
	    (bitrate && bitrate <= 800000000ULL))
		trail_en = RG_CDPHY_RX_HS_TRAIL_EN;
	else
		trail_en = 0;

	cal = (port_ctx->dphy_settle_delay_dt << RG_CDPHY_RX_HS_SETTLE_SHIFT) |
	      ((port_ctx->hs_trail_parameter & ~BIT(31)) <<
	       RG_CDPHY_RX_HS_TRAIL_SHIFT) |
	      (MT6893_DPHY_DATA_PREPARE << RG_CDPHY_RX_HS_PREPARE_SHIFT);

	for (i = 0; i < 4; i++)
		mt6893_phy_update_bits(top,
				       DPHY_RX_DATA_LANE0_HS_PARAMETER +
				       DPHY_RX_DATA_LANE_STRIDE * i,
				       RG_CDPHY_RX_HS_CAL_MASK |
				       RG_CDPHY_RX_HS_TRAIL_EN,
				       cal | trail_en);

	for (i = 0; i < 2; i++)
		mt6893_phy_update_bits(top,
				       DPHY_RX_CLOCK_LANE0_HS_PARAMETER +
				       DPHY_RX_DATA_LANE_STRIDE * i,
				       GENMASK(23, 16),
				       port_ctx->settle_delay_ck <<
				       RG_DPHY_RX_LCx_HS_SETTLE_SHIFT);
}

/*
 * hal_csirx_cphy_init(): CPHY top data-valid post enable (stock writes
 * it unconditionally; inert for a DPHY sensor).
 */
static void mt6893_cphy_init(struct mtk_mipi_cdphy_port *port_ctx)
{
	void __iomem *cphy = port_ctx->reg_ana_cphy_top[0];

	mt6893_phy_update_bits(cphy, CPHY_RX_DETECT_CTRL_POST,
			       RG_CPHY_RX_DATA_VALID_POST_EN_MASK,
			       BIT(RG_CPHY_RX_DATA_VALID_POST_EN_SHIFT));
}

/*
 * hal_csirx_phyA_setting(), DPHY split-half branch: clock-lane mode
 * selection and equalizer for this half.
 */
static void mt6893_phya_setting(struct mtk_mipi_cdphy_port *port_ctx)
{
	void __iomem *rx = port_ctx->reg_ana_csi_rx[port_ctx->port];

	/* DPHY: CPHY receiver off */
	MT6893_PHY_BITS(rx, CDPHY_RX_ANA_0, RG_CSI0_CPHY_EN_SHIFT,
			RG_CSI0_CPHY_EN_MASK, 0);

	/* clear the clock-lane mode selects first */
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0,
			       BIT(RG_CSI0_DPHY_L0_CKMODE_EN_SHIFT) |
			       BIT(RG_CSI0_DPHY_L1_CKMODE_EN_SHIFT) |
			       BIT(RG_CSI0_DPHY_L2_CKMODE_EN_SHIFT), 0);
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0,
			       BIT(RG_CSI0_DPHY_L0_CKSEL_SHIFT) |
			       BIT(RG_CSI0_DPHY_L1_CKSEL_SHIFT) |
			       BIT(RG_CSI0_DPHY_L2_CKSEL_SHIFT), 0);

	/* a split half runs its clock lane on L1 in clock mode */
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0,
			       BIT(RG_CSI0_DPHY_L1_CKMODE_EN_SHIFT),
			       BIT(RG_CSI0_DPHY_L1_CKMODE_EN_SHIFT));

	/*
	 * Equalizer profile from stock getEQPara()/phyA_setting():
	 * lane rate < 2.9 Gbps -> ANA_5 = 0x45 (BW=1, IS=1, LATCH=1,
	 * DG0=DG1=0, SR0=SR1=0); >= 2.9 Gbps -> ANA_5 = 0x177
	 * (BW=3, IS=1, LATCH=1, DG0=DG1=1, SR0=1, SR1=0).
	 */
	{
		bool high_rate = mt6893_lane_bitrate(port_ctx) >= 2900000000ULL;
		u32 eq = high_rate ? 0x177 : 0x45;

		MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_BW_SHIFT,
				RG_CSI0_CDPHY_EQ_BW_MASK, eq & 0x3);
		MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_IS_SHIFT,
				RG_CSI0_CDPHY_EQ_IS_MASK, (eq >> 2) & 0x3);
		MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_LATCH_EN_SHIFT,
				RG_CSI0_CDPHY_EQ_LATCH_EN_MASK, (eq >> 6) & 0x1);
		MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_DG0_EN_SHIFT,
				RG_CSI0_CDPHY_EQ_DG0_EN_MASK, (eq >> 4) & 0x1);
		MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_DG1_EN_SHIFT,
				RG_CSI0_CDPHY_EQ_DG1_EN_MASK, (eq >> 5) & 0x1);
		MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_SR0_SHIFT,
				RG_CSI0_CDPHY_EQ_SR0_MASK, (eq >> 8) & 0xf);
		MT6893_PHY_BITS(rx, CDPHY_RX_ANA_5, RG_CSI0_CDPHY_EQ_SR1_SHIFT,
				RG_CSI0_CDPHY_EQ_SR1_MASK, (eq >> 12) & 0xf);
	}
}

/*
 * hal_csirx_phyA_power_on(): the receiver bandgap power-up / power-down
 * sequence with the stock 200/30/1/1 us delays.
 */
static void mt6893_phya_power_on(struct mtk_mipi_cdphy_port *port_ctx,
				 bool on)
{
	void __iomem *rx = port_ctx->reg_ana_csi_rx[port_ctx->port];

	/* offset calibration and bandgap off */
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_8,
			       RG_CSI0_EQ_OS_CAL_EN_ALL, 0);
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0,
			       RG_CSI0_BG_LPF_EN_MASK, 0);
	mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0,
			       RG_CSI0_BG_CORE_EN_MASK, 0);
	usleep_range(200, 300);

	if (on) {
		mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0,
				       RG_CSI0_BG_CORE_EN_MASK,
				       BIT(RG_CSI0_BG_CORE_EN_SHIFT));
		usleep_range(30, 40);
		mt6893_phy_update_bits(rx, CDPHY_RX_ANA_0,
				       RG_CSI0_BG_LPF_EN_MASK,
				       BIT(RG_CSI0_BG_LPF_EN_SHIFT));
		udelay(1);
		mt6893_phy_update_bits(rx, CDPHY_RX_ANA_8,
				       RG_CSI0_EQ_OS_CAL_EN_ALL,
				       RG_CSI0_EQ_OS_CAL_EN_ALL);
		udelay(1);
	}
}

/*
 * hal_csirx_dphy_setting(), split-half branch: lane crossbar and lane
 * enables on the shared DPHY top (identical for both halves of a
 * macro): LC0=1 LC1=4 LD0=0 LD1=2 LD2=3 LD3=5 + CK_DATA_MUX_EN
 * (0x80532041), all six lanes enabled (0xf03).
 */
static void mt6893_dphy_setting(struct mtk_mipi_cdphy_port *port_ctx)
{
	void __iomem *top = port_ctx->reg_ana_dphy_top[0];
	u32 sel;

	sel = DPHY_RX_CK_DATA_MUX_EN |
	      (1U << RG_DPHY_RX_LC0_SEL_SHIFT) |
	      (4U << RG_DPHY_RX_LC1_SEL_SHIFT) |
	      (0U << RG_DPHY_RX_LD0_SEL_SHIFT) |
	      (2U << RG_DPHY_RX_LD1_SEL_SHIFT) |
	      (3U << RG_DPHY_RX_LD2_SEL_SHIFT) |
	      (5U << RG_DPHY_RX_LD3_SEL_SHIFT);

	mt6893_phy_update_bits(top, DPHY_RX_LANE_SELECT,
			       RG_DPHY_RX_SEL_MASK << RG_DPHY_RX_LC0_SEL_SHIFT |
			       RG_DPHY_RX_SEL_MASK << RG_DPHY_RX_LC1_SEL_SHIFT |
			       RG_DPHY_RX_SEL_MASK << RG_DPHY_RX_LD0_SEL_SHIFT |
			       RG_DPHY_RX_SEL_MASK << RG_DPHY_RX_LD1_SEL_SHIFT |
			       RG_DPHY_RX_SEL_MASK << RG_DPHY_RX_LD2_SEL_SHIFT |
			       RG_DPHY_RX_SEL_MASK << RG_DPHY_RX_LD3_SEL_SHIFT |
			       DPHY_RX_CK_DATA_MUX_EN,
			       sel);

	mt6893_phy_update_bits(top, DPHY_RX_LANE_EN,
			       DPHY_RX_LANE_ALL_EN, DPHY_RX_LANE_ALL_EN);
}

static int mt6893_phy_power_on(struct phy *phy)
{
	struct mtk_mipi_cdphy_port *port_ctx = phy_get_drvdata(phy);

	dev_dbg(port_ctx->dev,
		"%s: half %s (settle 0x%x/0x%x, trail 0x%x, lanes %d)\n",
		 __func__, port_ctx->port == CSI_PORT_4 ? "A" : "B",
		 port_ctx->dphy_settle_delay_dt,
		 port_ctx->settle_delay_ck,
		 (u32)(port_ctx->hs_trail_parameter & ~BIT(31)),
		 port_ctx->num_data_lanes);

	/* hal_csirx_phy_init() */
	mt6893_phya_init(port_ctx);
	mt6893_dphy_init(port_ctx);
	mt6893_cphy_init(port_ctx);

	/* hal_csirx_phy_setting() */
	mt6893_phya_setting(port_ctx);
	mt6893_phya_power_on(port_ctx, true);
	mt6893_dphy_setting(port_ctx);

	return 0;
}

static int mt6893_phy_power_off(struct phy *phy)
{
	struct mtk_mipi_cdphy_port *port_ctx = phy_get_drvdata(phy);

	/*
	 * Power down only this half's receiver bandgap; the shared DPHY
	 * top calibration/crossbar is left programmed (the other half may
	 * still be streaming, and the stock HAL leaves it too).
	 */
	dev_dbg(port_ctx->dev, "%s\n", __func__);

	mt6893_phya_power_on(port_ctx, false);

	return 0;
}

static const struct phy_ops mt6893_csi_phy_ops = {
	.power_on	= mt6893_phy_power_on,
	.power_off	= mt6893_phy_power_off,
	.owner		= THIS_MODULE,
};

static struct phy *mt6893_csi_phy_xlate(struct device *dev,
					const struct of_phandle_args *args)
{
	struct mtk_mipi_cdphy_port *port_ctx = dev_get_drvdata(dev);

	if (args->args_count != 1)
		return ERR_PTR(-EINVAL);

	switch (args->args[0]) {
	case PHY_TYPE_DPHY:
		port_ctx->mode = 0;	/* DPHY */
		port_ctx->is_cphy = 0;
		return port_ctx->phy;
	default:
		dev_err(dev, "unsupported phy type: %i\n", args->args[0]);
		return ERR_PTR(-EINVAL);
	}
}

static int mt6893_csi_phy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mtk_mipi_cdphy_port *port_ctx;
	struct phy_provider *provider;
	struct resource *res;
	void __iomem *base;
	u32 num_lanes;
	int ret;

	port_ctx = devm_kzalloc(dev, sizeof(*port_ctx), GFP_KERNEL);
	if (!port_ctx)
		return -ENOMEM;

	port_ctx->dev = dev;
	dev_set_drvdata(dev, port_ctx);

	/*
	 * reg[0] is this half's phyA receiver block.  The two halves of
	 * one macro overlap in the shared +0x2000/+0x3000 blocks, so map
	 * without requesting the region (devm_ioremap, not
	 * devm_platform_ioremap_resource).
	 */
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;
	base = devm_ioremap(dev, res->start, resource_size(res));
	if (!base)
		return -ENOMEM;
	port_ctx->base = base;

	/* the seninf s_stream path compares this with the sensor's count */
	ret = of_property_read_u32(dev->of_node, "num-lanes", &num_lanes);
	if (ret) {
		dev_err(dev, "missing num-lanes property\n");
		return ret;
	}
	port_ctx->num_data_lanes = num_lanes;
	port_ctx->is_cphy = 0;

	/*
	 * Derive the macro layout from the PHYSICAL receiver address
	 * (never from the ioremap result - its virtual alignment is
	 * meaningless and produced a garbage macro base in boot #28,
	 * crashing cphy_init on an unmapped page):
	 *   rx      = macro + 0x0000 (A half, HAL port 4) or
	 *             macro + 0x1000 (B half, HAL port 5)
	 *   dphy    = macro + 0x2000 (shared)
	 *   cphy    = macro + 0x3000 (shared)
	 */
	{
		phys_addr_t rx_phys = res->start;
		phys_addr_t macro = rx_phys & ~0x1fffULL;
		u32 dphy_off = (u32)(macro + 0x2000 - rx_phys);
		u32 cphy_off = (u32)(macro + 0x3000 - rx_phys);
		bool is_b = (rx_phys & 0x1000) != 0;

		if (dphy_off >= resource_size(res) ||
		    cphy_off >= resource_size(res)) {
			dev_err(dev,
				"reg %pap does not cover the macro blocks (dphy +%x cphy +%x size %llx)\n",
				&rx_phys, dphy_off, cphy_off,
				(unsigned long long)resource_size(res));
			return -EINVAL;
		}

		port_ctx->port = is_b ? CSI_PORT_5 : CSI_PORT_4;
		port_ctx->port_a = CSI_PORT_4;
		port_ctx->port_b = CSI_PORT_5;
		port_ctx->port_num = 2;
		port_ctx->is_4d1c = 0;

		port_ctx->reg_ana_csi_rx[CSI_PORT_4] = is_b ? NULL : base;
		port_ctx->reg_ana_csi_rx[CSI_PORT_5] = is_b ? base : NULL;
		port_ctx->reg_ana_dphy_top[0] = base + dphy_off;
		port_ctx->reg_ana_cphy_top[0] = base + cphy_off;
	}

	/* stock defaults, overridable from DT for other sensors */
	port_ctx->dphy_settle_delay_dt = MT6893_DPHY_DATA_SETTLE;
	port_ctx->settle_delay_ck = MT6893_DPHY_CLK_SETTLE;
	port_ctx->hs_trail_parameter = MT6893_DPHY_DATA_TRAIL;

	of_property_read_u32(dev->of_node, "dphy_settle_delay_dt",
			     &port_ctx->dphy_settle_delay_dt);
	of_property_read_u32(dev->of_node, "settle_delay_ck",
			     &port_ctx->settle_delay_ck);
	of_property_read_u32(dev->of_node, "hs_trail_parameter",
			     &port_ctx->hs_trail_parameter);

	/* stock HAL enables HS trail only for lane rates <= 800 Mbps */
	if (of_property_read_bool(dev->of_node, "mipi,hs-trail-en"))
		port_ctx->hs_trail_parameter |= BIT(31);

	port_ctx->phy = devm_phy_create(dev, NULL, &mt6893_csi_phy_ops);
	if (IS_ERR(port_ctx->phy))
		return PTR_ERR(port_ctx->phy);

	phy_set_drvdata(port_ctx->phy, port_ctx);

	provider = devm_of_phy_provider_register(dev, mt6893_csi_phy_xlate);
	if (IS_ERR(provider))
		return PTR_ERR(provider);

	dev_dbg(dev, "MT6893 CSI DPHY half %s registered (rx %pap)\n",
		port_ctx->port == CSI_PORT_4 ? "A" : "B", &res->start);

	return 0;
}

static const struct of_device_id mt6893_csi_phy_of_match[] = {
	{ .compatible = "mediatek,mt6893-csi-rx" },
	{ /* sentinel */ },
};
MODULE_DEVICE_TABLE(of, mt6893_csi_phy_of_match);

static struct platform_driver mt6893_csi_phy_driver = {
	.probe = mt6893_csi_phy_probe,
	.driver = {
		.name = "phy-mtk-mipi-csi-2-1-mt6893",
		.of_match_table = mt6893_csi_phy_of_match,
	},
};
module_platform_driver(mt6893_csi_phy_driver);

MODULE_DESCRIPTION("MediaTek MT6893 MIPI CSI-2 DPHY RX driver");
MODULE_LICENSE("GPL");
