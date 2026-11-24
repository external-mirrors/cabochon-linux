// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015 MediaTek Inc.
 * Authors:
 *	YT Shen <yt.shen@mediatek.com>
 *	CK Hu <ck.hu@mediatek.com>
 *
 * Major refactoring
 * Copyright (c) 2026 Collabora Ltd.
 *                    AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>
 */

#include <linux/clk.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mtk-cmdq.h>
#include <drm/drm_print.h>

#include "mtk_crtc.h"
#include "mtk_ddp_comp.h"
#include "mtk_disp_drv.h"
#include "mtk_drm_drv.h"
#include "mtk_plane.h"


#define DISP_REG_DITHER_EN			0x0000
#define DITHER_EN				BIT(0)
#define DISP_REG_DITHER_CFG			0x0020
#define DITHER_RELAY_MODE			BIT(0)
#define DITHER_ENGINE_EN			BIT(1)
#define DISP_DITHERING				BIT(2)
#define DISP_REG_DITHER_SIZE			0x0030
#define DISP_REG_DITHER_5			0x0114
#define DISP_REG_DITHER_7			0x011c
#define DISP_REG_DITHER_15			0x013c
#define DITHER_LSB_ERR_SHIFT_R(x)		(((x) & 0x7) << 28)
#define DITHER_ADD_LSHIFT_R(x)			(((x) & 0x7) << 20)
#define DITHER_NEW_BIT_MODE			BIT(0)
#define DISP_REG_DITHER_16			0x0140
#define DITHER_LSB_ERR_SHIFT_B(x)		(((x) & 0x7) << 28)
#define DITHER_ADD_LSHIFT_B(x)			(((x) & 0x7) << 20)
#define DITHER_LSB_ERR_SHIFT_G(x)		(((x) & 0x7) << 12)
#define DITHER_ADD_LSHIFT_G(x)			(((x) & 0x7) << 4)

#define DISP_REG_OD_EN				0x0000
#define DISP_REG_OD_CFG				0x0020
#define OD_RELAYMODE				BIT(0)
#define DISP_REG_OD_SIZE			0x0030

#define DISP_REG_POSTMASK_EN			0x0000
#define POSTMASK_EN					BIT(0)
#define DISP_REG_POSTMASK_CFG			0x0020
#define POSTMASK_RELAY_MODE				BIT(0)
#define POSTMASK_DRAM_MODE				BIT(1)
#define POSTMASK_BGCLR_IN				BIT(2)
#define POSTMASK_GCLAST_EN				BIT(6)
#define POSTMASK_STALL_CG_ON				BIT(8)
#define DISP_REG_POSTMASK_SIZE			0x0030
#define DISP_REG_POSTMASK_BANK_CON		0x0128
#define POSTMASK_BANK_DDREN_REQ_DIS			BIT(5)

#define DISP_REG_RSZ_EN				0x0000
#define DISP_REG_RSZ_INPUT_SIZE			0x0010
#define DISP_REG_RSZ_OUTPUT_SIZE		0x0014

#define DISP_REG_UFO_START			0x0000
#define UFO_BYPASS				BIT(2)

struct mtk_ddp_comp_dev {
	struct clk *clk;
	void __iomem *regs;
	struct cmdq_client_reg cmdq_reg;
};

void mtk_ddp_write(struct cmdq_pkt *cmdq_pkt, unsigned int value,
		   struct cmdq_client_reg *cmdq_reg, void __iomem *regs,
		   unsigned int offset)
{
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	if (cmdq_pkt)
		cmdq_reg->pkt_write(cmdq_pkt, cmdq_reg->subsys, cmdq_reg->pa_base,
			       cmdq_reg->offset + offset, value);
	else
#endif
		writel(value, regs + offset);
}

void mtk_ddp_write_relaxed(struct cmdq_pkt *cmdq_pkt, unsigned int value,
			   struct cmdq_client_reg *cmdq_reg, void __iomem *regs,
			   unsigned int offset)
{
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	if (cmdq_pkt)
		cmdq_reg->pkt_write(cmdq_pkt, cmdq_reg->subsys, cmdq_reg->pa_base,
			       cmdq_reg->offset + offset, value);
	else
#endif
		writel_relaxed(value, regs + offset);
}

void mtk_ddp_write_mask(struct cmdq_pkt *cmdq_pkt, unsigned int value,
			struct cmdq_client_reg *cmdq_reg, void __iomem *regs,
			unsigned int offset, unsigned int mask)
{
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	if (cmdq_pkt) {
		cmdq_reg->pkt_write_mask(cmdq_pkt, cmdq_reg->subsys, cmdq_reg->pa_base,
				    cmdq_reg->offset + offset, value, mask);
	} else {
#endif
		u32 tmp = readl(regs + offset);

		tmp = (tmp & ~mask) | (value & mask);
		writel(tmp, regs + offset);
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	}
#endif
}

static int mtk_ddp_clk_enable(struct mtk_ddp_comp *comp)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(comp->dev);

	return clk_prepare_enable(priv->clk);
}

static void mtk_ddp_clk_disable(struct mtk_ddp_comp *comp)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(comp->dev);

	clk_disable_unprepare(priv->clk);
}

void mtk_dither_set_common(void __iomem *regs, struct cmdq_client_reg *cmdq_reg,
			   unsigned int bpc, unsigned int cfg,
			   unsigned int dither_en, struct cmdq_pkt *cmdq_pkt)
{
	/* If bpc equal to 0, the dithering function didn't be enabled */
	if (bpc == 0)
		return;

	if (bpc >= MTK_MIN_BPC) {
		mtk_ddp_write(cmdq_pkt, 0, cmdq_reg, regs, DISP_REG_DITHER_5);
		mtk_ddp_write(cmdq_pkt, 0, cmdq_reg, regs, DISP_REG_DITHER_7);
		mtk_ddp_write(cmdq_pkt,
			      DITHER_LSB_ERR_SHIFT_R(MTK_MAX_BPC - bpc) |
			      DITHER_ADD_LSHIFT_R(MTK_MAX_BPC - bpc) |
			      DITHER_NEW_BIT_MODE,
			      cmdq_reg, regs, DISP_REG_DITHER_15);
		mtk_ddp_write(cmdq_pkt,
			      DITHER_LSB_ERR_SHIFT_B(MTK_MAX_BPC - bpc) |
			      DITHER_ADD_LSHIFT_B(MTK_MAX_BPC - bpc) |
			      DITHER_LSB_ERR_SHIFT_G(MTK_MAX_BPC - bpc) |
			      DITHER_ADD_LSHIFT_G(MTK_MAX_BPC - bpc),
			      cmdq_reg, regs, DISP_REG_DITHER_16);
		mtk_ddp_write(cmdq_pkt, dither_en, cmdq_reg, regs, cfg);
	}
}

static void mtk_dither_config(struct mtk_ddp_comp *comp, unsigned int w,
			      unsigned int h, unsigned int vrefresh,
			      unsigned int bpc, struct cmdq_pkt *cmdq_pkt)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(comp->dev);

	mtk_ddp_write(cmdq_pkt, w << 16 | h, &priv->cmdq_reg, priv->regs, DISP_REG_DITHER_SIZE);
	mtk_ddp_write(cmdq_pkt, DITHER_RELAY_MODE, &priv->cmdq_reg, priv->regs,
		      DISP_REG_DITHER_CFG);
	mtk_dither_set_common(priv->regs, &priv->cmdq_reg, bpc, DISP_REG_DITHER_CFG,
			      DITHER_ENGINE_EN, cmdq_pkt);
}

static void mtk_dither_start(struct device *dev)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(dev);

	writel(DITHER_EN, priv->regs + DISP_REG_DITHER_EN);
}

static void mtk_dither_stop(struct device *dev)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(dev);

	writel_relaxed(0x0, priv->regs + DISP_REG_DITHER_EN);
}

static void mtk_dither_set(struct device *dev, unsigned int bpc,
			   unsigned int cfg, struct cmdq_pkt *cmdq_pkt)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(dev);

	mtk_dither_set_common(priv->regs, &priv->cmdq_reg, bpc, cfg,
			      DISP_DITHERING, cmdq_pkt);
}

static void mtk_od_config(struct mtk_ddp_comp *comp, unsigned int w,
			  unsigned int h, unsigned int vrefresh,
			  unsigned int bpc, struct cmdq_pkt *cmdq_pkt)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(comp->dev);

	mtk_ddp_write(cmdq_pkt, w << 16 | h, &priv->cmdq_reg, priv->regs, DISP_REG_OD_SIZE);
	mtk_ddp_write(cmdq_pkt, OD_RELAYMODE, &priv->cmdq_reg, priv->regs, DISP_REG_OD_CFG);
	mtk_dither_set(comp->dev, bpc, DISP_REG_OD_CFG, cmdq_pkt);
}

static void mtk_od_start(struct device *dev)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(dev);

	writel(1, priv->regs + DISP_REG_OD_EN);
}

static void mtk_postmask_config(struct mtk_ddp_comp *comp, unsigned int w,
				unsigned int h, unsigned int vrefresh,
				unsigned int bpc, struct cmdq_pkt *cmdq_pkt)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(comp->dev);

	mtk_ddp_write(cmdq_pkt, w << 16 | h, &priv->cmdq_reg, priv->regs,
		      DISP_REG_POSTMASK_SIZE);

	mtk_ddp_write(cmdq_pkt,
		      POSTMASK_RELAY_MODE | POSTMASK_DRAM_MODE | POSTMASK_BGCLR_IN |
		      POSTMASK_GCLAST_EN | POSTMASK_STALL_CG_ON, &priv->cmdq_reg,
		      priv->regs, DISP_REG_POSTMASK_CFG);

	/* Disable DDREN in Relay Mode */
	mtk_ddp_write_mask(cmdq_pkt, 0, &priv->cmdq_reg, priv->regs,
			   DISP_REG_POSTMASK_BANK_CON, POSTMASK_BANK_DDREN_REQ_DIS);
}

static void mtk_postmask_start(struct device *dev)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(dev);

	writel(POSTMASK_EN, priv->regs + DISP_REG_POSTMASK_EN);
}

static void mtk_postmask_stop(struct device *dev)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(dev);

	writel_relaxed(0x0, priv->regs + DISP_REG_POSTMASK_EN);
}

static void mtk_rsz_config(struct mtk_ddp_comp *comp, unsigned int w,
			   unsigned int h, unsigned int vrefresh,
			   unsigned int bpc, struct cmdq_pkt *cmdq_pkt)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(comp->dev);

	mtk_ddp_write(cmdq_pkt, 0, &priv->cmdq_reg, priv->regs, DISP_REG_RSZ_INPUT_SIZE);
	mtk_ddp_write(cmdq_pkt, 0, &priv->cmdq_reg, priv->regs, DISP_REG_RSZ_OUTPUT_SIZE);
}

static void mtk_ufoe_start(struct device *dev)
{
	struct mtk_ddp_comp_dev *priv = dev_get_drvdata(dev);

	writel(UFO_BYPASS, priv->regs + DISP_REG_UFO_START);
}

static const struct mtk_ddp_comp_funcs ddp_aal = {
	.clk_enable = mtk_aal_clk_enable,
	.clk_disable = mtk_aal_clk_disable,
	.gamma_get_lut_size = mtk_aal_gamma_get_lut_size,
	.gamma_set = mtk_aal_gamma_set,
	.config = mtk_aal_config,
	.start = mtk_aal_start,
	.stop = mtk_aal_stop,
};

static const struct mtk_ddp_comp_funcs ddp_blender = {
	.clk_enable = mtk_blender_clk_enable,
	.clk_disable = mtk_blender_clk_disable,
	.config = mtk_blender_config,
	.start = mtk_blender_start,
	.stop = mtk_blender_stop,
	.layer_config = mtk_blender_layer_config,
	.get_blend_modes = mtk_blender_get_blend_modes,
	.layerstage_nr = mtk_blender_layerstage_nr,
	.connect = mtk_blender_connect,
};

static const struct mtk_ddp_comp_funcs ddp_ccorr = {
	.clk_enable = mtk_ccorr_clk_enable,
	.clk_disable = mtk_ccorr_clk_disable,
	.config = mtk_ccorr_config,
	.start = mtk_ccorr_start,
	.stop = mtk_ccorr_stop,
	.ctm_set = mtk_ccorr_ctm_set,
};

static const struct mtk_ddp_comp_funcs ddp_color = {
	.clk_enable = mtk_color_clk_enable,
	.clk_disable = mtk_color_clk_disable,
	.config = mtk_color_config,
	.start = mtk_color_start,
};

static const struct mtk_ddp_comp_funcs ddp_direct_link = {
	.add = mtk_direct_link_add,
	.remove = mtk_direct_link_mtx_remove,
	.connect = mtk_direct_link_connect,
	.disconnect = mtk_direct_link_disconnect,
	.clk_enable = mtk_direct_link_clk_enable,
	.clk_disable = mtk_direct_link_clk_disable,
	.config = mtk_direct_link_config,
};

static const struct mtk_ddp_comp_funcs ddp_dither = {
	.clk_enable = mtk_ddp_clk_enable,
	.clk_disable = mtk_ddp_clk_disable,
	.config = mtk_dither_config,
	.start = mtk_dither_start,
	.stop = mtk_dither_stop,
};

static const struct mtk_ddp_comp_funcs ddp_dpi = {
	.start = mtk_dpi_start,
	.stop = mtk_dpi_stop,
	.encoder_index = mtk_dpi_encoder_index,
};

static const struct mtk_ddp_comp_funcs ddp_dsc = {
	.clk_enable = mtk_dsc_clk_enable,
	.clk_disable = mtk_dsc_clk_disable,
	.dsc_setup = mtk_dsc_setup,
	.start = mtk_dsc_start,
	.stop = mtk_dsc_stop,
};

static const struct mtk_ddp_comp_funcs ddp_dsi = {
	.start = mtk_dsi_ddp_start,
	.stop = mtk_dsi_ddp_stop,
	.encoder_index = mtk_dsi_encoder_index,
};

static const struct mtk_ddp_comp_funcs ddp_dvo = {
	.start = mtk_dvo_start,
	.stop = mtk_dvo_stop,
	.encoder_index = mtk_dvo_encoder_index,
};

static const struct mtk_ddp_comp_funcs ddp_exdma = {
	.clk_enable = mtk_exdma_clk_enable,
	.clk_disable = mtk_exdma_clk_disable,
	.config = mtk_exdma_config,
	.start = mtk_exdma_start,
	.stop = mtk_exdma_stop,
	.layer_config = mtk_exdma_layer_config,
	.layer_nr = mtk_exdma_layer_nr,
	.get_formats = mtk_exdma_get_formats,
	.get_num_formats = mtk_exdma_get_num_formats,
};

static const struct mtk_ddp_comp_funcs ddp_gamma = {
	.clk_enable = mtk_gamma_clk_enable,
	.clk_disable = mtk_gamma_clk_disable,
	.gamma_get_lut_size = mtk_gamma_get_lut_size,
	.gamma_set = mtk_gamma_set,
	.config = mtk_gamma_config,
	.start = mtk_gamma_start,
	.stop = mtk_gamma_stop,
};

static const struct mtk_ddp_comp_funcs ddp_merge = {
	.clk_enable = mtk_merge_clk_enable,
	.clk_disable = mtk_merge_clk_disable,
	.start = mtk_merge_start,
	.stop = mtk_merge_stop,
	.config = mtk_merge_config,
};

static const struct mtk_ddp_comp_funcs ddp_od = {
	.clk_enable = mtk_ddp_clk_enable,
	.clk_disable = mtk_ddp_clk_disable,
	.config = mtk_od_config,
	.start = mtk_od_start,
};

static const struct mtk_ddp_comp_funcs ddp_outproc = {
	.clk_enable = mtk_outproc_clk_enable,
	.clk_disable = mtk_outproc_clk_disable,
	.start = mtk_outproc_start,
	.stop = mtk_outproc_stop,
	.config = mtk_outproc_config,
	.register_vblank_cb = mtk_outproc_register_vblank_cb,
	.unregister_vblank_cb = mtk_outproc_unregister_vblank_cb,
	.enable_vblank = mtk_outproc_enable_vblank,
	.disable_vblank = mtk_outproc_disable_vblank,
};

static const struct mtk_ddp_comp_funcs ddp_ovl = {
	.clk_enable = mtk_ovl_clk_enable,
	.clk_disable = mtk_ovl_clk_disable,
	.config = mtk_ovl_config,
	.start = mtk_ovl_start,
	.stop = mtk_ovl_stop,
	.register_vblank_cb = mtk_ovl_register_vblank_cb,
	.unregister_vblank_cb = mtk_ovl_unregister_vblank_cb,
	.enable_vblank = mtk_ovl_enable_vblank,
	.disable_vblank = mtk_ovl_disable_vblank,
	.supported_rotations = mtk_ovl_supported_rotations,
	.layer_nr = mtk_ovl_layer_nr,
	.layer_check = mtk_ovl_layer_check,
	.layer_config = mtk_ovl_layer_config,
	.bgclr_in_on = mtk_ovl_bgclr_in_on,
	.bgclr_in_off = mtk_ovl_bgclr_in_off,
	.get_blend_modes = mtk_ovl_get_blend_modes,
	.get_formats = mtk_ovl_get_formats,
	.get_num_formats = mtk_ovl_get_num_formats,
	.is_afbc_supported = mtk_ovl_is_afbc_supported,
};

static const struct mtk_ddp_comp_funcs ddp_postmask = {
	.clk_enable = mtk_ddp_clk_enable,
	.clk_disable = mtk_ddp_clk_disable,
	.config = mtk_postmask_config,
	.start = mtk_postmask_start,
	.stop = mtk_postmask_stop,
};

static const struct mtk_ddp_comp_funcs ddp_rdma = {
	.clk_enable = mtk_rdma_clk_enable,
	.clk_disable = mtk_rdma_clk_disable,
	.config = mtk_rdma_config,
	.start = mtk_rdma_start,
	.stop = mtk_rdma_stop,
	.register_vblank_cb = mtk_rdma_register_vblank_cb,
	.unregister_vblank_cb = mtk_rdma_unregister_vblank_cb,
	.enable_vblank = mtk_rdma_enable_vblank,
	.disable_vblank = mtk_rdma_disable_vblank,
	.layer_nr = mtk_rdma_layer_nr,
	.layer_config = mtk_rdma_layer_config,
	.get_formats = mtk_rdma_get_formats,
	.get_num_formats = mtk_rdma_get_num_formats,
};

static const struct mtk_ddp_comp_funcs ddp_rsz = {
	.clk_enable = mtk_ddp_clk_enable,
	.clk_disable = mtk_ddp_clk_disable,
	.config = mtk_rsz_config,
};

static const struct mtk_ddp_comp_funcs ddp_tdshp = {
	.clk_enable = mtk_tdshp_clk_enable,
	.clk_disable = mtk_tdshp_clk_disable,
	.config = mtk_tdshp_config,
	.start = mtk_tdshp_start,
	.stop = mtk_tdshp_stop,
};

static const struct mtk_ddp_comp_funcs ddp_systop = {
	.start = mtk_drm_sys_top_start,
	.stop = mtk_drm_sys_top_stop,
};

static const struct mtk_ddp_comp_funcs ddp_wdma = {
	.clk_enable = mtk_wdma_clk_enable,
	.clk_disable = mtk_wdma_clk_disable,
	.config = mtk_wdma_config,
	.start = mtk_wdma_start,
	.stop = mtk_wdma_stop,
	.register_vblank_cb = mtk_wdma_register_vblank_cb,
	.unregister_vblank_cb = mtk_wdma_unregister_vblank_cb,
	.enable_vblank = mtk_wdma_enable_vblank,
	.disable_vblank = mtk_wdma_disable_vblank,
	.layer_nr = mtk_wdma_layer_nr,
	.layer_config = mtk_wdma_layer_config,
	.get_formats = mtk_wdma_get_formats,
	.get_num_formats = mtk_wdma_get_num_formats,
};

static const struct mtk_ddp_comp_funcs ddp_ufoe = {
	.clk_enable = mtk_ddp_clk_enable,
	.clk_disable = mtk_ddp_clk_disable,
	.start = mtk_ufoe_start,
};

static const struct mtk_ddp_comp_funcs ddp_ovl_adaptor = {
	.power_on = mtk_ovl_adaptor_power_on,
	.power_off = mtk_ovl_adaptor_power_off,
	.clk_enable = mtk_ovl_adaptor_clk_enable,
	.clk_disable = mtk_ovl_adaptor_clk_disable,
	.config = mtk_ovl_adaptor_config,
	.start = mtk_ovl_adaptor_start,
	.stop = mtk_ovl_adaptor_stop,
	.layer_nr = mtk_ovl_adaptor_layer_nr,
	.layer_config = mtk_ovl_adaptor_layer_config,
	.register_vblank_cb = mtk_ovl_adaptor_register_vblank_cb,
	.unregister_vblank_cb = mtk_ovl_adaptor_unregister_vblank_cb,
	.enable_vblank = mtk_ovl_adaptor_enable_vblank,
	.disable_vblank = mtk_ovl_adaptor_disable_vblank,
	.dma_dev_get = mtk_ovl_adaptor_dma_dev_get,
	.connect = mtk_ovl_adaptor_connect,
	.disconnect = mtk_ovl_adaptor_disconnect,
	.add = mtk_ovl_adaptor_add_comp,
	.remove = mtk_ovl_adaptor_remove_comp,
	.get_blend_modes = mtk_ovl_adaptor_get_blend_modes,
	.get_formats = mtk_ovl_adaptor_get_formats,
	.get_num_formats = mtk_ovl_adaptor_get_num_formats,
	.mode_valid = mtk_ovl_adaptor_mode_valid,
};

static const char * const mtk_ddp_comp_stem[MTK_DDP_COMP_TYPE_MAX] = {
	[MTK_DISP_AAL] = "aal",
	[MTK_DISP_BLENDER] = "blender",
	[MTK_DISP_BLS] = "bls",
	[MTK_DISP_CCORR] = "ccorr",
	[MTK_DISP_COLOR] = "color",
	[MTK_DISP_DITHER] = "dither",
	[MTK_DISP_DSC] = "dsc",
	[MTK_DISP_EXDMA] = "exdma",
	[MTK_DISP_GAMMA] = "gamma",
	[MTK_DISP_MERGE] = "merge",
	[MTK_DISP_MUTEX] = "mutex",
	[MTK_DISP_OD] = "od",
	[MTK_DISP_OUTPROC] = "outproc",
	[MTK_DISP_OVL] = "ovl",
	[MTK_DISP_OVL_2L] = "ovl-2l",
	[MTK_DISP_OVL_ADAPTOR] = "ovl_adaptor",
	[MTK_DISP_POSTMASK] = "postmask",
	[MTK_DISP_PWM] = "pwm",
	[MTK_DISP_RDMA] = "rdma",
	[MTK_DISP_RSZ] = "resizer",
	[MTK_DISP_TDSHP] = "tdshp",
	[MTK_DISP_UFOE] = "ufoe",
	[MTK_DISP_WDMA] = "wdma",
	[MTK_DISP_DP_INTF] = "dp-intf",
	[MTK_DISP_DPI] = "dpi",
	[MTK_DISP_DSI] = "dsi",
	[MTK_DISP_DVO] = "dvo",
};

static const struct mtk_ddp_comp_funcs *mtk_ddp_funcs[MTK_DDP_COMP_TYPE_MAX] = {
	[MTK_DISP_AAL]			= &ddp_aal,
	[MTK_DISP_BLENDER]		= &ddp_blender,
	[MTK_DISP_BLS]			= NULL,
	[MTK_DISP_CCORR]		= &ddp_ccorr,
	[MTK_DISP_COLOR]		= &ddp_color,
	[MTK_DISP_DITHER]		= &ddp_dither,
	[MTK_DISP_DSC]			= &ddp_dsc,
	[MTK_DISP_EXDMA]		= &ddp_exdma,
	[MTK_DISP_GAMMA]		= &ddp_gamma,
	[MTK_DISP_MERGE]		= &ddp_merge,
	[MTK_DISP_OD]			= &ddp_od,
	[MTK_DISP_OUTPROC]		= &ddp_outproc,
	[MTK_DISP_OVL]			= &ddp_ovl,
	[MTK_DISP_OVL_2L]		= &ddp_ovl,
	[MTK_DISP_OVL_ADAPTOR]		= &ddp_ovl_adaptor,
	[MTK_DISP_POSTMASK]		= &ddp_postmask,
	[MTK_DISP_PWM]			= NULL,
	[MTK_DISP_RDMA]			= &ddp_rdma,
	[MTK_DISP_RSZ]			= &ddp_rsz,
	[MTK_DISP_TDSHP]		= &ddp_tdshp,
	[MTK_DISP_TOP]			= &ddp_systop,
	[MTK_DISP_UFOE]			= &ddp_ufoe,
	[MTK_DISP_WDMA]			= &ddp_wdma,
	[MTK_DISP_DPI]			= &ddp_dpi,
	[MTK_DISP_DP_INTF]		= &ddp_dpi,
	[MTK_DISP_DSI]			= &ddp_dsi,
	[MTK_DISP_DVO]			= &ddp_dvo,
	[MTK_DISP_DIRECT_LINK_OUT]	= &ddp_direct_link,
	[MTK_DISP_DIRECT_LINK_IN]	= &ddp_direct_link,
};

bool mtk_ddp_find_comp_dev_in_table(const struct mtk_drm_comp_list *hlist,
				    const unsigned int comp_type,
				    struct device *dev)
{
	struct mtk_ddp_comp *ddp_comp;

	hash_for_each_possible(hlist->ddp_list, ddp_comp, lnode, comp_type) {
		if (ddp_comp->dev == dev)
			return true;
	}

	return false;
}

static bool mtk_ddp_find_comp_inst_in_table(const struct mtk_drm_comp_list *hlist,
					    const unsigned int comp_type,
					    const unsigned short inst_id,
					    struct device *dev)
{
	struct mtk_ddp_comp *ddp_comp;

	hash_for_each_possible(hlist->ddp_list, ddp_comp, lnode, comp_type) {
		if (ddp_comp->dev == dev && ddp_comp->inst_id == inst_id)
			return true;
	}

	return false;
}

static bool mtk_ddp_comp_find(struct device *dev,
			      const struct mtk_drm_path_definition *output_path,
			      const struct mtk_drm_comp_list *hlist)
{
	unsigned int i;

	for (i = 0U; i < output_path->len; i++) {
		const struct mtk_drm_comp_definition *comp = &output_path->comp[i];

		if (mtk_ddp_find_comp_inst_in_table(hlist, comp->type, comp->inst_id, dev))
			return true;
	}

	return false;
}

static int mtk_ddp_comp_find_in_route(struct device *dev,
				      const struct mtk_drm_route *routes,
				      unsigned int num_routes,
				      const struct mtk_drm_comp_list *hlist)
{
	unsigned int i;

	if (!routes)
		return -EINVAL;

	for (i = 0; i < num_routes; i++) {
		if (mtk_ddp_find_comp_inst_in_table(hlist,
						    routes[i].route_ddp_type,
						    routes[i].route_ddp_inst_id, dev))
			return BIT(routes[i].crtc_id);
	}

	return -ENODEV;
}

static bool mtk_ddp_comp_is_disp_controller_child(struct device_node *node)
{
	struct device_node *parent_np = of_get_parent(node);
	bool ret;

	if (!parent_np)
		return false;

	/*
	 * In older devicetrees the display controller components are flat
	 * in the soc node, while on newer ones they are children of their
	 * relative display controller node.
	 */
	if (of_node_is_root(parent_np) || of_device_is_compatible(parent_np, "simple-bus"))
		ret = false;
	else
		ret = true;

	of_node_put(parent_np);
	return ret;
}

static int mtk_ddp_comp_calc_inst_id(struct device_node *node)
{
	struct device_node *disp_controller, *soc_node, *np;
	const struct mtk_mmsys_driver_data *data;
	struct resource res_node;
	const char *compatible;
	unsigned short inst_id;
	int ret;

	ret = of_property_read_string(node, "compatible", &compatible);
	if (ret)
		return -EINVAL;

	ret = of_address_to_resource(node, 0, &res_node); 
	if (ret)
		return -EINVAL;

	disp_controller = of_get_parent(node);
	if (!disp_controller)
		return -ENODEV;

	data = mtk_drm_get_controller_match_data(disp_controller);
	if (!data) {
		of_node_put(disp_controller);
		return -EINVAL;
	}

	soc_node = of_get_parent(disp_controller);
	of_node_put(disp_controller);
	if (!soc_node)
		return -ENODEV;

	inst_id = 0;

	/* For all of the display controllers in this SoC... */
	for_each_child_of_node(soc_node, np) {
		const struct mtk_mmsys_driver_data *np_data;
		struct device_node *np_comp_node;

		np_data = mtk_drm_get_controller_match_data(np);
		if (!np_data || np_data->mmsys_id > data->mmsys_id)
			continue;

		/* ...check between all of the Sub-IPs of the found display controller... */
		for_each_child_of_node(np, np_comp_node) {
			struct resource res;
			int ret;

			if (np_comp_node == node)
				continue;

			/* ...to find a Sub-IP of the same type as the one passed as `node`... */
			if (!of_device_is_compatible(np_comp_node, compatible))
				continue;

			ret = of_address_to_resource(np_comp_node, 0, &res);
			if (ret)
				continue;

			if (of_device_is_compatible(np_comp_node, compatible) &&
			    !of_address_to_resource(np_comp_node, 0, &res) &&
			    (np_data->mmsys_id < data->mmsys_id ||
			     res.start < res_node.start)) {
				/* ...and, if found, increment the hardware instance ID number. */
				inst_id++;
			}
		}
	}

	of_node_put(soc_node);
	return inst_id;
}

int mtk_ddp_comp_get_id(struct device_node *node, struct device_node *ep_node,
			enum mtk_ddp_comp_type comp_type)
{
	/* If there's an alias, return the ID from that */
	if (mtk_ddp_comp_stem[comp_type]) {
		int alias_id = of_alias_get_id(node, mtk_ddp_comp_stem[comp_type]);
		if (alias_id >= 0)
			return alias_id;
	}

	/*
	 * Alias ID -1 means that hardcoded IDs are not supported and
	 * must be taken from the endpoint.
	 */
	if ((comp_type == MTK_DISP_DIRECT_LINK_IN ||
	     comp_type == MTK_DISP_DIRECT_LINK_OUT) && ep_node) {
		struct of_endpoint endpoint;
		int ret;

		ret = of_graph_parse_endpoint(ep_node, &endpoint);
		if (ret) {
			pr_err("Cannot parse endpoint for node %pOF\n", ep_node);
			return ret;
		}

		return endpoint.id;
	}

	/*
	 * This is not DirectLink and there's no alias!
	 * On newer devicetrees, the display controller components are finally
	 * correctly expressed as children of their own display controller:
	 * dynamically find the hardware instance ID by walking the DT.
	 */
	if (mtk_ddp_comp_is_disp_controller_child(node)) {
		int comp_inst_id = mtk_ddp_comp_calc_inst_id(node);
		if (comp_inst_id >= 0)
			return comp_inst_id;
	}

	return 0;
}

int mtk_find_possible_crtcs(struct drm_device *drm, struct device *dev)
{
	struct mtk_drm_private *private = drm->dev_private;
	const struct mtk_mmsys_driver_data *data;
	struct mtk_drm_private *priv_n;
	int i, j;
	int ret;

	for (i = 0; i < MAX_CRTC; i++) {
		for (j = 0; j < private->data->mmsys_dev_num; j++) {
			priv_n = private->all_drm_private[j];
			if (!priv_n)
				continue;

			data = priv_n->data;

			if (!data->output_paths[i].len)
				continue;

			ret = mtk_ddp_comp_find(dev, &data->output_paths[i],
						&priv_n->hlist);
			if (ret)
				return BIT(i);
		}
	}

	ret = mtk_ddp_comp_find_in_route(dev,
					 private->data->conn_routes,
					 private->data->num_conn_routes,
					 &private->hlist);

	if (ret < 0)
		DRM_INFO("Failed to find comp in ddp table, ret = %d\n", ret);

	return ret;
}

static void mtk_ddp_comp_put_device(void *_dev)
{
	struct device *dev = _dev;

	put_device(dev);
}

static void mtk_ddp_comp_clk_put(void *_clk)
{
	struct clk *clk = _clk;

	clk_put(clk);
}

int mtk_ddp_comp_get_mutex_trigger(struct device_node *node, unsigned int index)
{
	struct fwnode_reference_args mutex_trigger;
	int ret;

	ret = fwnode_property_get_reference_args(of_fwnode_handle(node),
						 "trigger-sources",
						 "#trigger-source-cells",
						 0, index, &mutex_trigger);
	if (ret < 0)
		return ret;

	return mutex_trigger.args[0];
}

static bool mtk_ddp_comp_is_backlight_comp(enum mtk_ddp_comp_type type)
{
	return type == MTK_DISP_BLS || type == MTK_DISP_PWM;
}

bool mtk_ddp_comp_is_internal_comp(enum mtk_ddp_comp_type type)
{
	switch (type) {
	case MTK_DISP_DITHER:
	case MTK_DISP_OD:
	case MTK_DISP_POSTMASK:
	case MTK_DISP_RSZ:
	case MTK_DISP_TOP:
	case MTK_DISP_UFOE:
		return true;
	default:
		break;
	};


	return false;
}

static int mtk_ddp_comp_init_internal_comp(struct device *dev, struct device *comp_dev)
{
	struct device_node *comp_node = comp_dev->of_node;
	struct mtk_ddp_comp_dev *priv;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->regs = devm_of_iomap(dev, comp_node, 0, NULL);
	if (IS_ERR(priv->regs))
		return PTR_ERR(priv->regs);

	priv->clk = of_clk_get(comp_node, 0);
	if (IS_ERR(priv->clk))
		return PTR_ERR(priv->clk);

	ret = devm_add_action_or_reset(dev, mtk_ddp_comp_clk_put, priv->clk);
	if (ret)
		return ret;

#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	ret = cmdq_dev_get_client_reg(comp_dev, &priv->cmdq_reg, 0);
	if (ret)
		dev_dbg(comp_dev, "get mediatek,gce-client-reg fail!\n");
#endif
	dev_set_drvdata(comp_dev, priv);

	return 0;
};

int mtk_ddp_comp_init(struct device *dev, struct device_node *node,
		      struct mtk_drm_comp_list *hlist,
		      u8 comp_controller_id,
		      enum mtk_ddp_comp_type comp_type, int comp_inst_id)
{
	struct platform_device *comp_pdev;
	struct mtk_ddp_comp *comp;
	int ret;

	if (comp_type >= MTK_DDP_COMP_TYPE_MAX)
		return -EINVAL;

	comp = devm_kzalloc(dev, sizeof(*comp), GFP_KERNEL);
	if (!comp)
		return -ENOMEM;

	comp->type = comp_type;
	comp->inst_id = comp_inst_id;
	comp->controller_id = comp_controller_id;
	comp->funcs = mtk_ddp_funcs[comp_type];

	/*
	 * For DirectLink components, call the DirectLink-specific connection
	 * and disconnection callbacks regardless of whether it is a source or
	 * a destination component during the pipeline setup.
	 */
	if (comp->type == MTK_DISP_DIRECT_LINK_OUT || comp->type == MTK_DISP_DIRECT_LINK_IN)
		comp->special_connect = true;

	/* Not all drm components have a DTS device node, such as ovl_adaptor,
	 * which is the drm bring up sub driver
	 */
	if (!node) {
		comp->dev = dev;
		goto end;
	}

	comp_pdev = of_find_device_by_node(node);
	if (!comp_pdev) {
		DRM_INFO("Waiting for device %s\n", node->full_name);
		return -EPROBE_DEFER;
	}
	comp->dev = &comp_pdev->dev;

	ret = devm_add_action_or_reset(dev, mtk_ddp_comp_put_device, comp->dev);
	if (ret)
		return ret;

	ret = mtk_ddp_comp_get_mutex_trigger(node, 0);
	if (ret >= 0)
		comp->mtx_trig_id = ret;

	/* If there's no external driver for this component, allocate and init now */
	if (mtk_ddp_comp_is_internal_comp(comp->type) &&
	    !mtk_ddp_comp_is_backlight_comp(comp->type)) {
		ret = mtk_ddp_comp_init_internal_comp(dev, comp->dev);
		if (ret)
			return ret;
	}
end:
	hash_add(hlist->ddp_list, &comp->lnode, comp->type);

	return 0;
}
