// SPDX-License-Identifier: GPL-2.0

#include "../decoder/mtk_vcodec_dec_drv.h"
#include "../encoder/mtk_vcodec_enc_drv.h"
#include "mtk_vcodec_fw_priv.h"
#include "mtk_vcodec_fw_vcp.h"

int mtk_vcodec_fw_get_ipi(enum mtk_vcodec_fw_type type, int hw_id)
{
	switch (type) {
	case SCP:
		return hw_id == MTK_VDEC_LAT0 ? SCP_IPI_VDEC_LAT : SCP_IPI_VDEC_CORE;
	case VCP:
		return hw_id == MTK_VDEC_LAT0 ? VCP_IPI_LAT_DECODER : VCP_IPI_CORE_DECODER;
	default:
		return -EINVAL;
	}
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_get_ipi);

struct mtk_vcodec_fw *mtk_vcodec_fw_select(void *priv, enum mtk_vcodec_fw_use fw_use,
					   mtk_vcodec_fw_init_func fw_init)
{
	if (!fw_init)
		return ERR_PTR(-EINVAL);

	if (fw_use != ENCODER && fw_use != DECODER) {
		pr_err("Invalid firmware use %d\n", fw_use);
		return ERR_PTR(-EINVAL);
	}

	return fw_init(priv, fw_use);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_select);

void mtk_vcodec_fw_release(struct mtk_vcodec_fw *fw)
{
	fw->ops->release(fw);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_release);

/*
 * Drop the VCP feature when the last context is closed: the VCP refuses
 * to suspend while a codec feature is registered. The next open loads
 * it again.
 */
void mtk_vcodec_fw_idle(struct mtk_vcodec_fw *fw)
{
	if (fw->type == VCP && fw->vcp->is_init_done)
		fw->ops->release(fw);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_idle);

int mtk_vcodec_fw_load_firmware(struct mtk_vcodec_fw *fw)
{
	return fw->ops->load_firmware(fw);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_load_firmware);

unsigned int mtk_vcodec_fw_get_vdec_capa(struct mtk_vcodec_fw *fw)
{
	return fw->ops->get_vdec_capa(fw);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_get_vdec_capa);

unsigned int mtk_vcodec_fw_get_venc_capa(struct mtk_vcodec_fw *fw)
{
	return fw->ops->get_venc_capa(fw);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_get_venc_capa);

void *mtk_vcodec_fw_map_dm_addr(struct mtk_vcodec_fw *fw, u32 mem_addr)
{
	return fw->ops->map_dm_addr(fw, mem_addr);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_map_dm_addr);

int mtk_vcodec_fw_ipi_register(struct mtk_vcodec_fw *fw, int id,
			       mtk_vcodec_ipi_handler handler,
			       const char *name, void *priv)
{
	return fw->ops->ipi_register(fw, id, handler, name, priv);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_ipi_register);

int mtk_vcodec_fw_ipi_send(struct mtk_vcodec_fw *fw, int id, void *buf,
			   unsigned int len, unsigned int wait)
{
	return fw->ops->ipi_send(fw, id, buf, len, wait);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_ipi_send);

int mtk_vcodec_fw_get_type(struct mtk_vcodec_fw *fw)
{
	return fw->type;
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_get_type);

struct device *mtk_vcodec_fw_get_dev(struct mtk_vcodec_fw *fw)
{
	return fw->ops->get_fw_dev(fw);
}
EXPORT_SYMBOL_GPL(mtk_vcodec_fw_get_dev);
