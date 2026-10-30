// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2015 MediaTek Inc.
 * Copyright (c) 2026 Collabora Ltd.
 *                    AngeloGioacchino Del Regno <angelogioacchino.delregno@collabora.com>
 */

#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/mailbox_controller.h>
#include <linux/minmax.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/soc/mediatek/mtk-cmdq.h>
#include <linux/soc/mediatek/mtk-mmsys.h>
#include <linux/soc/mediatek/mtk-mutex.h>

#include <asm/barrier.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>

#include "mtk_crtc.h"
#include "mtk_ddp_comp.h"
#include "mtk_disp_drv.h"
#include "mtk_drm_drv.h"
#include "mtk_plane.h"

/*
 * struct mtk_crtc_hw_layer - MediaTek specific layer structure
 * @plane:           DRM Plane
 * @layer_stages:    HW Components layer stage indices to form one full layer/plane
 * @layer_stages_nr: Number of layer stages in array
 */
struct mtk_crtc_hw_layer {
	struct drm_plane plane;
	u8 *layer_stages;
	u8 layer_stages_nr;
};

/**
 * struct mtk_crtc - MediaTek specific crtc structure.
 * @base:            CRTC object
 * @enabled:         Records whether crtc_enable succeeded
 * @controller_idmap:Array that maps a controller's MMSYS ID to mtk_crtc per-controller
 *                   arrays indices; this array is counted by num_controllers.
 * @num_controllers: Records number of display controllers used by this pipeline
 * @pending_needs_vblank: Records whether pending config operation needs a VBlank to finish
 * @event:           VBlank event to signal upon completion of state update
 * @hwlayers:        Array of mtk_crtc_hw_layer structures, one for each overlay plane
 * @hwlayer_nr:      Number of hwlayers
 * @pending_planes:  Planes pending atomic configuration operation
 * @pending_async_planes: Planes pending asynchronous configuration operation
 * @cmdq_client:     CMDQ Mailbox Client structure
 * @cmdq_handle:     Handle to CMDQ Packet structure, used to send a packet
 * @cmdq_event:      Bitmask of GCE Events that CMDQ listens to (to send packets on event)
 * @cmdq_vblank_cnt: Number of VBlanks after which CMDQ packet sending operation times out
 * @cb_blocking_queue: Wait queue for sending blocking command packet through CMDQ Mailbox
 * @mmsys_dev:       Pointer to the MMSYS device for configuration registers
 * @dma_dev:         Pointer to the DMA device (usually linked to an IOMMU)
 * @mutex:           Pointer to the MediaTek MuteX devices for HW triggers mute/unmuting
 * @vblank_comp_idx: Index of HW component where to enable sending VBlanks
 * @config_comp_idx: Index of main HW component to use for plane configuration
 * @ddp_comp_nr:     Number of HW components in ddp_comp structure
 * @num_conn_routes: Number of alternative connection routes for a pipeline
 * @conn_routes:     Array of HW components usable as alternative connection route
 * @hw_lock:         Display HW access mutex lock
 * @config_updating: Tracks whether an asynchronous config update operation is in progress
 * @config_lock:     Spinlock to protect config_updating variable
 * @ddp_comp:        Array of HW components used in one Display Controller pipeline
 */
struct mtk_crtc {
	struct drm_crtc			base;
	bool				enabled;
	u8				*controller_idmap;
	u8				num_controllers;

	bool				pending_needs_vblank;
	struct drm_pending_vblank_event	*event;

	struct mtk_crtc_hw_layer	*hwlayers;
	unsigned int			hwlayer_nr;
	bool				pending_planes;
	bool				pending_async_planes;

#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	struct cmdq_client		cmdq_client;
	struct cmdq_pkt			cmdq_handle;
	u32				cmdq_event;
	u32				cmdq_vblank_cnt;
	wait_queue_head_t		cb_blocking_queue;
#endif

	struct device			*mmsys_dev;
	struct device			*dma_dev;
	struct mtk_mutex		**mutex;
	s8				vblank_comp_idx;
	s8				config_comp_idx;
	unsigned int			ddp_comp_nr;
	unsigned int			num_conn_routes;
	const struct mtk_drm_route	*conn_routes;

	struct mutex			hw_lock;
	bool				config_updating;
	spinlock_t			config_lock;

	struct mtk_ddp_comp		*ddp_comp[];
};

struct mtk_crtc_state {
	struct drm_crtc_state		base;

	bool				pending_config;
	unsigned int			pending_width;
	unsigned int			pending_height;
	unsigned int			pending_vrefresh;
};

static inline struct mtk_crtc *to_mtk_crtc(struct drm_crtc *c)
{
	return container_of(c, struct mtk_crtc, base);
}

static inline struct mtk_crtc_state *to_mtk_crtc_state(struct drm_crtc_state *s)
{
	return container_of(s, struct mtk_crtc_state, base);
}

static void mtk_crtc_finish_page_flip(struct mtk_crtc *mtk_crtc)
{
	struct drm_crtc *crtc = &mtk_crtc->base;
	unsigned long flags;

	if (mtk_crtc->event) {
		spin_lock_irqsave(&crtc->dev->event_lock, flags);
		drm_crtc_send_vblank_event(crtc, mtk_crtc->event);
		drm_crtc_vblank_put(crtc);
		mtk_crtc->event = NULL;
		spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
	}
}

static void mtk_drm_finish_page_flip(struct mtk_crtc *mtk_crtc)
{
	unsigned long flags;

	drm_crtc_handle_vblank(&mtk_crtc->base);

#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	if (mtk_crtc->cmdq_client.chan)
		return;
#endif

	spin_lock_irqsave(&mtk_crtc->config_lock, flags);
	if (!mtk_crtc->config_updating && mtk_crtc->pending_needs_vblank) {
		mtk_crtc_finish_page_flip(mtk_crtc);
		mtk_crtc->pending_needs_vblank = false;
	}
	spin_unlock_irqrestore(&mtk_crtc->config_lock, flags);
}

static void mtk_crtc_destroy(struct drm_crtc *crtc)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	int i;

	for (i = 0; i < mtk_crtc->num_controllers; i++)
		mtk_mutex_put(mtk_crtc->mutex[i]);
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	if (mtk_crtc->cmdq_client.chan) {
		cmdq_pkt_destroy(&mtk_crtc->cmdq_client, &mtk_crtc->cmdq_handle);
		mbox_free_channel(mtk_crtc->cmdq_client.chan);
		mtk_crtc->cmdq_client.chan = NULL;
	}
#endif

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		struct mtk_ddp_comp *comp;

		comp = mtk_crtc->ddp_comp[i];
		mtk_ddp_comp_unregister_vblank_cb(comp);
	}

	drm_crtc_cleanup(crtc);
}

static struct drm_crtc_state *mtk_crtc_create_state(struct drm_crtc *crtc)
{
	struct mtk_crtc_state *state;

	state = kzalloc_obj(*state);
	if (!state)
		return ERR_PTR(-ENOMEM);

	__drm_atomic_helper_crtc_state_init(&state->base, crtc);

	return &state->base;
}

static struct drm_crtc_state *mtk_crtc_duplicate_state(struct drm_crtc *crtc)
{
	struct mtk_crtc_state *state;

	state = kmalloc_obj(*state);
	if (!state)
		return NULL;

	__drm_atomic_helper_crtc_duplicate_state(crtc, &state->base);

	WARN_ON(state->base.crtc != crtc);
	state->base.crtc = crtc;
	state->pending_config = false;

	return &state->base;
}

static void mtk_crtc_destroy_state(struct drm_crtc *crtc,
				   struct drm_crtc_state *state)
{
	__drm_atomic_helper_crtc_destroy_state(state);
	kfree(to_mtk_crtc_state(state));
}

static enum drm_mode_status
mtk_crtc_mode_valid(struct drm_crtc *crtc, const struct drm_display_mode *mode)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	enum drm_mode_status status = MODE_OK;
	int i;

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		status = mtk_ddp_comp_mode_valid(mtk_crtc->ddp_comp[i], mode);
		if (status != MODE_OK)
			break;
	}
	return status;
}

static bool mtk_crtc_mode_fixup(struct drm_crtc *crtc,
				const struct drm_display_mode *mode,
				struct drm_display_mode *adjusted_mode)
{
	/* Nothing to do here, but this callback is mandatory. */
	return true;
}

static void mtk_crtc_mode_set_nofb(struct drm_crtc *crtc)
{
	struct mtk_crtc_state *state = to_mtk_crtc_state(crtc->state);

	state->pending_width = crtc->mode.hdisplay;
	state->pending_height = crtc->mode.vdisplay;
	state->pending_vrefresh = drm_mode_vrefresh(&crtc->mode);
	wmb();	/* Make sure the above parameters are set before update */
	state->pending_config = true;
}

static int mtk_crtc_ddp_clk_enable(struct mtk_crtc *mtk_crtc)
{
	struct drm_device *dev = mtk_crtc->base.dev;
	int ret;
	int i;

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		ret = mtk_ddp_comp_clk_enable(mtk_crtc->ddp_comp[i]);
		if (ret) {
			drm_err(dev, "Failed to enable clock %d: %d\n", i, ret);
			goto err;
		}
	}

	return 0;
err:
	while (--i >= 0)
		mtk_ddp_comp_clk_disable(mtk_crtc->ddp_comp[i]);
	return ret;
}

static void mtk_crtc_ddp_clk_disable(struct mtk_crtc *mtk_crtc)
{
	int i;

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++)
		mtk_ddp_comp_clk_disable(mtk_crtc->ddp_comp[i]);
}

#if IS_REACHABLE(CONFIG_MTK_CMDQ)
static void ddp_cmdq_cb(struct mbox_client *cl, void *mssg)
{
	struct cmdq_cb_data *data = mssg;
	struct cmdq_client *cmdq_cl = container_of(cl, struct cmdq_client, client);
	struct mtk_crtc *mtk_crtc = container_of(cmdq_cl, struct mtk_crtc, cmdq_client);
	struct mtk_crtc_state *state;
	unsigned int i;
	unsigned long flags;
	bool cfg_updating;

	/* release GCE HW usage and start autosuspend */
	pm_runtime_mark_last_busy(cmdq_cl->chan->mbox->dev);
	pm_runtime_put_autosuspend(cmdq_cl->chan->mbox->dev);

	if (data->sta < 0)
		return;

	state = to_mtk_crtc_state(mtk_crtc->base.state);

	spin_lock_irqsave(&mtk_crtc->config_lock, flags);
	cfg_updating = mtk_crtc->config_updating;
	spin_unlock_irqrestore(&mtk_crtc->config_lock, flags);

	if (cfg_updating)
		goto ddp_cmdq_cb_out;

	state->pending_config = false;

	if (mtk_crtc->pending_planes) {
		for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
			struct drm_plane *plane = &mtk_crtc->hwlayers[i].plane;
			struct mtk_plane_state *plane_state;

			plane_state = to_mtk_plane_state(plane->state);

			plane_state->pending.config = false;
		}
		mtk_crtc->pending_planes = false;
	}

	if (mtk_crtc->pending_async_planes) {
		for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
			struct drm_plane *plane = &mtk_crtc->hwlayers[i].plane;
			struct mtk_plane_state *plane_state;

			plane_state = to_mtk_plane_state(plane->state);

			plane_state->pending.async_config = false;
		}
		mtk_crtc->pending_async_planes = false;
	}

ddp_cmdq_cb_out:
	if (mtk_crtc->pending_needs_vblank) {
		mtk_crtc_finish_page_flip(mtk_crtc);
		mtk_crtc->pending_needs_vblank = false;
	}

	mtk_crtc->cmdq_vblank_cnt = 0;
	wake_up(&mtk_crtc->cb_blocking_queue);
}
#endif

static void mtk_crtc_config_layer(struct mtk_crtc *mtk_crtc,
				  struct mtk_plane_state *plane_state,
				  int layer_num, struct cmdq_pkt *cmdq_pkt)
{
	u8 *layer_stages = mtk_crtc->hwlayers[layer_num].layer_stages;
	u8 i = 0;

	do {
		mtk_ddp_comp_layer_config(mtk_crtc->ddp_comp[layer_stages[i]],
					  layer_num, plane_state, cmdq_pkt);
	} while (++i < mtk_crtc->hwlayers[layer_num].layer_stages_nr);

	return;
}

static struct mtk_drm_private
*mtk_crtc_get_comp_priv(struct mtk_crtc *mtk_crtc, struct mtk_ddp_comp *comp)
{
	struct drm_crtc *crtc = &mtk_crtc->base;
	struct mtk_drm_private *main_priv = crtc->dev->dev_private;

	for (int i = 0; i < main_priv->data->mmsys_dev_num; i++) {
		struct mtk_drm_private *priv = main_priv->all_drm_private[i];
		bool comp_found;

		if (!priv)
			continue;

		comp_found = mtk_ddp_find_comp_dev_in_table(&priv->hlist,
							    comp->type,
							    comp->dev);
		if (comp_found)
			return priv;
	}

	drm_warn(mtk_crtc->base.dev,
		 "Could not find priv for component %u-%u - trying with main...\n",
		 comp->type, comp->inst_id);

	return main_priv;
}

static struct mtk_drm_private
*mtk_crtc_get_controller_priv(struct mtk_crtc *mtk_crtc, unsigned int controller_id)
{
	struct drm_crtc *crtc = &mtk_crtc->base;
	struct mtk_drm_private *main_priv = crtc->dev->dev_private;

	for (int i = 0; i < main_priv->data->mmsys_dev_num; i++) {
		struct mtk_drm_private *priv = main_priv->all_drm_private[i];

		if (priv->data->mmsys_id == controller_id)
			return priv;
	}

	/* This should never happen */
	drm_warn(mtk_crtc->base.dev,
		 "Could not find priv for Controller %u - trying with main..\n",
		 controller_id);

	return main_priv;
}

static unsigned int mtk_crtc_get_controller_map_idx(struct mtk_crtc *mtk_crtc,
						    unsigned int controller_id)
{
	for (int i = 0; i < mtk_crtc->num_controllers; i++)
		if (mtk_crtc->controller_idmap[i] == controller_id)
			return i;

	return 0;
}

static void mtk_crtc_set_output_sof(struct mtk_crtc *mtk_crtc, struct mtk_ddp_comp *out_comp)
{
	/*
	 * All controllers take their SOF from the output interface; only the
	 * one hosting it also enables it as a MOD trigger (done by the caller),
	 * as in the vendor pipeline.
	 */
	for (int i = 0; i < mtk_crtc->num_controllers; i++)
		mtk_mutex_set_sof_source(mtk_crtc->mutex[i], out_comp->type,
					 out_comp->inst_id);
}

static int mtk_crtc_mmsys_get(struct mtk_crtc *mtk_crtc)
{
	struct mtk_drm_private *priv;
	int i, ret;

	for (i = 0; i < mtk_crtc->num_controllers; i++) {
		priv = mtk_crtc_get_controller_priv(mtk_crtc, mtk_crtc->controller_idmap[i]);
		if (!priv) {
			ret = -ENODEV;
			goto err;
		}

		ret = pm_runtime_resume_and_get(priv->mmsys_dev);
		if (ret < 0)
			goto err;
	}

	return 0;
err:
	while (--i >= 0) {
		priv = mtk_crtc_get_controller_priv(mtk_crtc, mtk_crtc->controller_idmap[i]);
		pm_runtime_put(priv->mmsys_dev);
	}
	return ret;
}

static void mtk_crtc_mmsys_put(struct mtk_crtc *mtk_crtc)
{
	struct mtk_drm_private *priv;
	int i;

	for (i = 0; i < mtk_crtc->num_controllers; i++) {
		priv = mtk_crtc_get_controller_priv(mtk_crtc, mtk_crtc->controller_idmap[i]);
		if (priv)
			pm_runtime_put(priv->mmsys_dev);
	}
}

static int mtk_crtc_ddp_hw_init(struct mtk_crtc *mtk_crtc)
{
	struct drm_crtc *crtc = &mtk_crtc->base;
	struct drm_connector *connector;
	struct drm_encoder *encoder;
	struct drm_connector_list_iter conn_iter;
	struct mtk_ddp_comp *comp_dsi = NULL, *comp_dsc = NULL;
	struct drm_dsc_config *dsc_cfg;
	struct drm_device *dev = mtk_crtc->base.dev;
	unsigned int width, height, vrefresh, bpc = MTK_MAX_BPC;
	struct mtk_drm_private *priv;
	struct mtk_mutex *mtk_mutex;
	u8 mutex_idx;
	int ret;
	int i;

	if (WARN_ON(!crtc->state))
		return -EINVAL;

	width = crtc->state->adjusted_mode.hdisplay;
	height = crtc->state->adjusted_mode.vdisplay;
	vrefresh = drm_mode_vrefresh(&crtc->state->adjusted_mode);

	drm_for_each_encoder(encoder, crtc->dev) {
		if (encoder->crtc != crtc)
			continue;

		drm_connector_list_iter_begin(crtc->dev, &conn_iter);
		drm_for_each_connector_iter(connector, &conn_iter) {
			if (connector->encoder != encoder)
				continue;
			if (connector->display_info.bpc != 0 &&
			    bpc > connector->display_info.bpc)
				bpc = connector->display_info.bpc;
		}
		drm_connector_list_iter_end(&conn_iter);
	}

	ret = pm_runtime_resume_and_get(crtc->dev->dev);
	if (ret < 0) {
		drm_err(dev, "Failed to enable power domain: %d\n", ret);
		return ret;
	}

	ret = mtk_crtc_mmsys_get(mtk_crtc);
	if (ret < 0) {
		drm_err(dev, "Failed to enable display controllers: %d\n", ret);
		goto err_pm_runtime_put;
	}

	/* Check if SysTOP dev is present while all SoCs get migrated to it */
	for (i = 0; i < mtk_crtc->num_controllers; i++) {
		u8 controller_num = mtk_crtc->controller_idmap[i];
		struct mtk_drm_private *priv;

		priv = mtk_crtc_get_controller_priv(mtk_crtc, controller_num);
		if (!priv) {
			ret = -ENODEV;
			goto err_mmsys_put;
		}

		if (!priv->systop_dev)
			continue;

		mtk_drm_sys_top_start(priv->systop_dev);
	}

	for (i = 0; i < mtk_crtc->num_controllers; i++) {
		ret = mtk_mutex_prepare(mtk_crtc->mutex[i]);
		if (ret < 0) {
			drm_err(dev, "Failed to enable mutex clock: %d\n", ret);
			goto err_mmsys_put;
		}
	}

	ret = mtk_crtc_ddp_clk_enable(mtk_crtc);
	if (ret < 0) {
		drm_err(dev, "Failed to enable component clocks: %d\n", ret);
		goto err_mutex_unprepare;
	}

	for (i = 0; i < mtk_crtc->ddp_comp_nr - 1; i++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[i];
		struct mtk_ddp_comp *next = mtk_crtc->ddp_comp[i + 1];
		struct device *mmsys_dev;

		priv = mtk_crtc_get_comp_priv(mtk_crtc, comp);
		mutex_idx = mtk_crtc_get_controller_map_idx(mtk_crtc,
							    priv->data->mmsys_id);
		mtk_mutex = mtk_crtc->mutex[mutex_idx];
		mmsys_dev = priv->mmsys_dev;

		if (!mtk_ddp_comp_connect(comp, mmsys_dev, next))
			mtk_mmsys_hw_connect(mmsys_dev,
					     comp->type, comp->inst_id,
					     next->type, next->inst_id);

		if (!mtk_ddp_comp_add(comp, mtk_mutex))
			mtk_mutex_add_trigger(mtk_mutex,
					      comp->type, comp->inst_id,
					      comp->mtx_trig_id);
	}

	priv = mtk_crtc_get_comp_priv(mtk_crtc, mtk_crtc->ddp_comp[i]);
	mutex_idx = mtk_crtc_get_controller_map_idx(mtk_crtc, priv->data->mmsys_id);
	mtk_mutex = mtk_crtc->mutex[mutex_idx];

	if (!mtk_ddp_comp_add(mtk_crtc->ddp_comp[i], mtk_mutex))
		mtk_mutex_add_trigger(mtk_mutex,
				      mtk_crtc->ddp_comp[i]->type,
				      mtk_crtc->ddp_comp[i]->inst_id,
				      mtk_crtc->ddp_comp[i]->mtx_trig_id);

	mtk_crtc_set_output_sof(mtk_crtc, mtk_crtc->ddp_comp[mtk_crtc->ddp_comp_nr - 1]);

	for (i = 0; i < mtk_crtc->num_controllers; i++)
		mtk_mutex_enable(mtk_crtc->mutex[i]);

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[i];

		/* For DSC only single DSI is supported at the moment */
		if (comp->type == MTK_DISP_DSI && !comp_dsi)
			comp_dsi = mtk_crtc->ddp_comp[i];

		if (comp->type == MTK_DISP_DSC && !comp_dsc)
			comp_dsc = mtk_crtc->ddp_comp[i];

		if (i == 1)
			mtk_ddp_comp_bgclr_in_on(comp);

		mtk_ddp_comp_config(comp, width, height, vrefresh, bpc, NULL);
		mtk_ddp_comp_start(comp);
	}

	/* Setup the DSC if present, with the config coming from DSI */
	if (comp_dsc && comp_dsi) {
		dsc_cfg = mtk_dsi_get_dsc_config(comp_dsi->dev);
		if (dsc_cfg)
			mtk_ddp_comp_dsc_setup(comp_dsc, dsc_cfg);
	}

	/* Initially configure all planes */
	for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
		struct drm_plane *plane = &mtk_crtc->hwlayers[i].plane;
		struct mtk_plane_state *plane_state;

		plane_state = to_mtk_plane_state(plane->state);

		/* should not enable layer before crtc enabled */
		plane_state->pending.enable = false;

		mtk_crtc_config_layer(mtk_crtc, plane_state, i, NULL);
	}

	return 0;

err_mutex_unprepare:
	for (i = 0; i < mtk_crtc->num_controllers; i++)
		mtk_mutex_unprepare(mtk_crtc->mutex[i]);
err_mmsys_put:
	mtk_crtc_mmsys_put(mtk_crtc);
err_pm_runtime_put:
	pm_runtime_put(crtc->dev->dev);
	return ret;
}

static void mtk_crtc_ddp_hw_fini(struct mtk_crtc *mtk_crtc)
{
	struct drm_device *drm = mtk_crtc->base.dev;
	struct drm_crtc *crtc = &mtk_crtc->base;
	struct mtk_drm_private *priv;
	struct mtk_mutex *mtk_mutex;
	unsigned long flags;
	u8 mutex_idx;
	int i;


	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		mtk_ddp_comp_stop(mtk_crtc->ddp_comp[i]);
		if (i == 1)
			mtk_ddp_comp_bgclr_in_off(mtk_crtc->ddp_comp[i]);
	}

	for (i = 0; i < mtk_crtc->num_controllers; i++)
		mtk_mutex_disable(mtk_crtc->mutex[i]);

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[i];

		priv = mtk_crtc_get_comp_priv(mtk_crtc, comp);
		mutex_idx = mtk_crtc_get_controller_map_idx(mtk_crtc,
							    priv->data->mmsys_id);
		mtk_mutex = mtk_crtc->mutex[mutex_idx];

		if (!mtk_ddp_comp_remove(mtk_crtc->ddp_comp[i], mtk_mutex))
			mtk_mutex_remove_trigger(mtk_mutex,
						 mtk_crtc->ddp_comp[i]->type,
						 mtk_crtc->ddp_comp[i]->inst_id,
						 mtk_crtc->ddp_comp[i]->mtx_trig_id);
	}

	for (i = 0; i < mtk_crtc->ddp_comp_nr - 1; i++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[i];
		struct mtk_ddp_comp *next = mtk_crtc->ddp_comp[i + 1];
		struct device *mmsys_dev;

		priv = mtk_crtc_get_comp_priv(mtk_crtc, comp);
		mutex_idx = mtk_crtc_get_controller_map_idx(mtk_crtc,
							    priv->data->mmsys_id);
		mtk_mutex = mtk_crtc->mutex[mutex_idx];
		mmsys_dev = priv->mmsys_dev;

		if (!mtk_ddp_comp_disconnect(comp, mmsys_dev, next))
			mtk_mmsys_hw_disconnect(mmsys_dev,
						comp->type, comp->inst_id,
						next->type, next->inst_id);

		if (!mtk_ddp_comp_remove(mtk_crtc->ddp_comp[i], mtk_mutex))
			mtk_mutex_remove_trigger(mtk_mutex,
						 mtk_crtc->ddp_comp[i]->type,
						 mtk_crtc->ddp_comp[i]->inst_id,
						 mtk_crtc->ddp_comp[i]->mtx_trig_id);
	}
	priv = mtk_crtc_get_comp_priv(mtk_crtc, mtk_crtc->ddp_comp[i]);
	mutex_idx = mtk_crtc_get_controller_map_idx(mtk_crtc, priv->data->mmsys_id);
	mtk_mutex = mtk_crtc->mutex[mutex_idx];
	if (!mtk_ddp_comp_remove(mtk_crtc->ddp_comp[i], mtk_mutex))
		mtk_mutex_remove_trigger(mtk_mutex,
					 mtk_crtc->ddp_comp[i]->type,
					 mtk_crtc->ddp_comp[i]->inst_id,
					 mtk_crtc->ddp_comp[i]->mtx_trig_id);

	mtk_crtc_ddp_clk_disable(mtk_crtc);

	for (i = 0; i < mtk_crtc->num_controllers; i++)
		mtk_mutex_unprepare(mtk_crtc->mutex[i]);

	for (i = 0; i < mtk_crtc->num_controllers; i++) {
		u8 controller_num = mtk_crtc->controller_idmap[i];
		struct mtk_drm_private *priv;

		priv = mtk_crtc_get_controller_priv(mtk_crtc, controller_num);
		if (!priv)
			continue;

		if (!priv->systop_dev)
			continue;

		mtk_drm_sys_top_stop(priv->systop_dev);
	}

	mtk_crtc_mmsys_put(mtk_crtc);
	pm_runtime_put(drm->dev);

	if (crtc->state->event && !crtc->state->active) {
		spin_lock_irqsave(&crtc->dev->event_lock, flags);
		drm_crtc_send_vblank_event(crtc, crtc->state->event);
		crtc->state->event = NULL;
		spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
	}
}

static void mtk_crtc_ddp_config(struct drm_crtc *crtc,
				struct cmdq_pkt *cmdq_handle)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct mtk_crtc_state *state = to_mtk_crtc_state(mtk_crtc->base.state);
	struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[mtk_crtc->config_comp_idx];
	unsigned int i;

	/*
	 * TODO: instead of updating the registers here, we should prepare
	 * working registers in atomic_commit and let the hardware command
	 * queue update module registers on vblank.
	 */
	if (state->pending_config) {
		mtk_ddp_comp_config(comp, state->pending_width,
				    state->pending_height,
				    state->pending_vrefresh, 0,
				    cmdq_handle);

		if (!cmdq_handle)
			state->pending_config = false;
	}

	if (mtk_crtc->pending_planes) {
		for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
			struct drm_plane *plane = &mtk_crtc->hwlayers[i].plane;
			struct mtk_plane_state *plane_state;

			plane_state = to_mtk_plane_state(plane->state);

			if (!plane_state->pending.config)
				continue;

			mtk_crtc_config_layer(mtk_crtc, plane_state, i, cmdq_handle);

			if (!cmdq_handle)
				plane_state->pending.config = false;
		}

		if (!cmdq_handle)
			mtk_crtc->pending_planes = false;
	}

	if (mtk_crtc->pending_async_planes) {
		for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
			struct drm_plane *plane = &mtk_crtc->hwlayers[i].plane;
			struct mtk_plane_state *plane_state;

			plane_state = to_mtk_plane_state(plane->state);

			if (!plane_state->pending.async_config)
				continue;

			mtk_crtc_config_layer(mtk_crtc, plane_state, i, cmdq_handle);

			if (!cmdq_handle)
				plane_state->pending.async_config = false;
		}

		if (!cmdq_handle)
			mtk_crtc->pending_async_planes = false;
	}
}

static void mtk_crtc_update_config(struct mtk_crtc *mtk_crtc, bool needs_vblank)
{
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	struct cmdq_pkt *cmdq_handle = &mtk_crtc->cmdq_handle;
#endif
	struct drm_crtc *crtc = &mtk_crtc->base;
	struct mtk_drm_private *priv = crtc->dev->dev_private;
	unsigned int pending_planes = 0, pending_async_planes = 0;
	int i;
	unsigned long flags;

	mutex_lock(&mtk_crtc->hw_lock);

	spin_lock_irqsave(&mtk_crtc->config_lock, flags);
	mtk_crtc->config_updating = true;
	spin_unlock_irqrestore(&mtk_crtc->config_lock, flags);

	if (needs_vblank)
		mtk_crtc->pending_needs_vblank = true;

	for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
		struct drm_plane *plane = &mtk_crtc->hwlayers[i].plane;
		struct mtk_plane_state *plane_state;

		plane_state = to_mtk_plane_state(plane->state);
		if (plane_state->pending.dirty) {
			plane_state->pending.config = true;
			plane_state->pending.dirty = false;
			pending_planes |= BIT(i);
		} else if (plane_state->pending.async_dirty) {
			plane_state->pending.async_config = true;
			plane_state->pending.async_dirty = false;
			pending_async_planes |= BIT(i);
		}
	}
	if (pending_planes)
		mtk_crtc->pending_planes = true;
	if (pending_async_planes)
		mtk_crtc->pending_async_planes = true;

	if (priv->data->shadow_register) {
		for (i = 0; i < mtk_crtc->num_controllers; i++)
			mtk_mutex_acquire(mtk_crtc->mutex[i]);

		mtk_crtc_ddp_config(crtc, NULL);

		for (i = 0; i < mtk_crtc->num_controllers; i++)
			mtk_mutex_release(mtk_crtc->mutex[i]);
	}
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	if (mtk_crtc->cmdq_client.chan) {
		mbox_flush(mtk_crtc->cmdq_client.chan, 2000);
		cmdq_handle->cmd_buf_size = 0;
		cmdq_pkt_clear_event(cmdq_handle, mtk_crtc->cmdq_event);
		cmdq_pkt_wfe(cmdq_handle, mtk_crtc->cmdq_event, false);
		mtk_crtc_ddp_config(crtc, cmdq_handle);
		cmdq_pkt_eoc(cmdq_handle);
		dma_sync_single_for_device(mtk_crtc->cmdq_client.chan->mbox->dev,
					   cmdq_handle->pa_base,
					   cmdq_handle->cmd_buf_size,
					   DMA_TO_DEVICE);
		/*
		 * CMDQ command should execute in next 3 vblank.
		 * One vblank interrupt before send message (occasionally)
		 * and one vblank interrupt after cmdq done,
		 * so it's timeout after 3 vblank interrupt.
		 * If it fail to execute in next 3 vblank, timeout happen.
		 */
		mtk_crtc->cmdq_vblank_cnt = 3;

		spin_lock_irqsave(&mtk_crtc->config_lock, flags);
		mtk_crtc->config_updating = false;
		spin_unlock_irqrestore(&mtk_crtc->config_lock, flags);

		if (pm_runtime_resume_and_get(mtk_crtc->cmdq_client.chan->mbox->dev) < 0)
			goto update_config_out;

		mbox_send_message(mtk_crtc->cmdq_client.chan, cmdq_handle);
		mbox_client_txdone(mtk_crtc->cmdq_client.chan, 0);
		goto update_config_out;
	}
#endif
	spin_lock_irqsave(&mtk_crtc->config_lock, flags);
	mtk_crtc->config_updating = false;
	spin_unlock_irqrestore(&mtk_crtc->config_lock, flags);

#if IS_REACHABLE(CONFIG_MTK_CMDQ)
update_config_out:
#endif
	mutex_unlock(&mtk_crtc->hw_lock);
}

static void mtk_crtc_ddp_irq(void *data)
{
	struct drm_crtc *crtc = data;
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct mtk_drm_private *priv = crtc->dev->dev_private;

#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	struct drm_device *dev = mtk_crtc->base.dev;
	if (!priv->data->shadow_register && !mtk_crtc->cmdq_client.chan)
		mtk_crtc_ddp_config(crtc, NULL);
	else if (mtk_crtc->cmdq_vblank_cnt > 0 && --mtk_crtc->cmdq_vblank_cnt == 0)
		drm_err(dev, "mtk_crtc %d CMDQ execute command timeout!\n",
			drm_crtc_index(&mtk_crtc->base));
#else
	if (!priv->data->shadow_register)
		mtk_crtc_ddp_config(crtc, NULL);
#endif
	mtk_drm_finish_page_flip(mtk_crtc);
}

static int mtk_crtc_enable_vblank(struct drm_crtc *crtc)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct mtk_ddp_comp *comp;

	/* Pipelines without a component able to report vblank cannot enable it */
	if (mtk_crtc->vblank_comp_idx < 0)
		return -EINVAL;

	comp = mtk_crtc->ddp_comp[mtk_crtc->vblank_comp_idx];

	mtk_ddp_comp_enable_vblank(comp);

	return 0;
}

static void mtk_crtc_disable_vblank(struct drm_crtc *crtc)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);

	if (mtk_crtc->vblank_comp_idx < 0)
		return;

	mtk_ddp_comp_disable_vblank(mtk_crtc->ddp_comp[mtk_crtc->vblank_comp_idx]);
}

static void mtk_crtc_update_output(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	int crtc_index = drm_crtc_index(crtc);
	int i;
	struct device *dev;
	struct drm_crtc_state *crtc_state = state->crtcs[crtc_index].new_state;
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct mtk_drm_private *priv;
	unsigned int encoder_mask = crtc_state->encoder_mask;

	if (!crtc_state->connectors_changed)
		return;

	if (!mtk_crtc->num_conn_routes)
		return;

	priv = ((struct mtk_drm_private *)crtc->dev->dev_private)->all_drm_private[crtc_index];
	dev = priv->dev;

	dev_dbg(dev, "connector change:%d, encoder mask:0x%x for crtc:%d\n",
		crtc_state->connectors_changed, encoder_mask, crtc_index);

	for (i = 0; i < mtk_crtc->num_conn_routes; i++) {
		const struct mtk_drm_route *conn_route = &mtk_crtc->conn_routes[i];
		struct mtk_ddp_comp *comp;

		comp = mtk_ddp_comp_find_by_id(&priv->hlist, conn_route->route_ddp_type,
					       conn_route->route_ddp_inst_id);
		if (!comp)
			continue;

		if (comp->encoder_index >= 0 &&
		    (encoder_mask & BIT(comp->encoder_index))) {
			mtk_crtc->ddp_comp[mtk_crtc->ddp_comp_nr - 1] = comp;
			dev_dbg(dev, "Add comp %u-%u at path index %d\n",
				comp->type, comp->inst_id, mtk_crtc->ddp_comp_nr - 1);
			break;
		}
	}
}

int mtk_crtc_plane_check(struct drm_crtc *crtc, struct drm_plane *plane,
			 struct mtk_plane_state *state)
{
	struct mtk_crtc_hw_layer *hwlayer = container_of(plane, struct mtk_crtc_hw_layer, plane);
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	u8 *layer_stages = hwlayer->layer_stages;
	int i, ret;

	for (i = 0; i < hwlayer->layer_stages_nr; i++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[layer_stages[i]];

		ret = mtk_ddp_comp_layer_check(comp, 0, state);
		if (ret)
			return ret;
	}

	return 0;
}

void mtk_crtc_plane_disable(struct drm_crtc *crtc, struct drm_plane *plane)
{
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct mtk_plane_state *plane_state = to_mtk_plane_state(plane->state);
	int i;

	/* no need to wait for disabling the plane by CPU */
	if (!mtk_crtc->cmdq_client.chan)
		return;

	if (!mtk_crtc->enabled)
		return;

	/* set pending plane state to disabled */
	for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
		struct drm_plane *mtk_plane = &mtk_crtc->hwlayers[i].plane;
		struct mtk_plane_state *mtk_plane_state = to_mtk_plane_state(mtk_plane->state);

		if (mtk_plane->index == plane->index) {
			memcpy(mtk_plane_state, plane_state, sizeof(*plane_state));
			break;
		}
	}
	mtk_crtc_update_config(mtk_crtc, false);

	/* wait for planes to be disabled by CMDQ */
	wait_event_timeout(mtk_crtc->cb_blocking_queue,
			   mtk_crtc->cmdq_vblank_cnt == 0,
			   msecs_to_jiffies(500));
#endif
}

void mtk_crtc_async_update(struct drm_crtc *crtc, struct drm_plane *plane,
			   struct drm_atomic_commit *state)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);

	if (!mtk_crtc->enabled)
		return;

	mtk_crtc_update_config(mtk_crtc, false);
}

static void mtk_crtc_atomic_enable(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[mtk_crtc->config_comp_idx];
	struct mtk_drm_private *priv = crtc->dev->dev_private;
	struct drm_device *dev = mtk_crtc->base.dev;
	int ret;

	drm_dbg_driver(dev, "%s %d\n", __func__, crtc->base.id);

	ret = pm_runtime_resume_and_get(priv->mmsys_dev);
	if (ret)
		dev_warn(dev->dev, "Could not enable MMSYS device!\n");

	ret = mtk_ddp_comp_power_on(comp);
	if (ret < 0) {
		DRM_DEV_ERROR(comp->dev, "Failed to enable power domain: %d\n", ret);
		return;
	}

	mtk_crtc_update_output(crtc, state);

	ret = mtk_crtc_ddp_hw_init(mtk_crtc);
	if (ret) {
		mtk_ddp_comp_power_off(comp);
		return;
	}

	drm_crtc_vblank_on(crtc);
	mtk_crtc->enabled = true;
}

static void mtk_crtc_atomic_disable(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[mtk_crtc->config_comp_idx];
	struct mtk_drm_private *priv = crtc->dev->dev_private;
	struct drm_device *dev = mtk_crtc->base.dev;
	int i;

	drm_dbg_driver(dev, "%s %d\n", __func__, crtc->base.id);
	if (!mtk_crtc->enabled)
		return;

	/* Set all pending plane state to disabled */
	for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
		struct drm_plane *plane = &mtk_crtc->hwlayers[i].plane;
		struct mtk_plane_state *plane_state;

		plane_state = to_mtk_plane_state(plane->state);
		plane_state->pending.enable = false;
		plane_state->pending.config = true;
	}
	mtk_crtc->pending_planes = true;

	mtk_crtc_update_config(mtk_crtc, false);
#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	/* Wait for planes to be disabled by cmdq */
	if (mtk_crtc->cmdq_client.chan) {
		if (!wait_event_timeout(mtk_crtc->cb_blocking_queue,
					mtk_crtc->cmdq_vblank_cnt == 0,
					msecs_to_jiffies(500))) {
			/*
			 * Don't leave the GCE thread parked on a stream-done
			 * event that may never come: it would survive suspend
			 * and race with the teardown below.
			 */
			drm_dbg_driver(dev, "crtc %u: config did not retire, flushing\n",
				       crtc->base.id);
			mbox_flush(mtk_crtc->cmdq_client.chan, 2000);
		}
	}
#endif
	/* Wait for planes to be disabled */
	drm_crtc_wait_one_vblank(crtc);

	drm_crtc_vblank_off(crtc);
	mtk_crtc_ddp_hw_fini(mtk_crtc);
	mtk_ddp_comp_power_off(comp);

	pm_runtime_put(priv->mmsys_dev);

	mtk_crtc->enabled = false;
}

static void mtk_crtc_atomic_begin(struct drm_crtc *crtc,
				  struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state,
									  crtc);
	struct mtk_crtc_state *mtk_crtc_state = to_mtk_crtc_state(crtc_state);
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	struct drm_device *dev = mtk_crtc->base.dev;
	unsigned long flags;

	if (mtk_crtc->event && mtk_crtc_state->base.event)
		drm_err(dev, "new event while there is still a pending event\n");

	if (mtk_crtc_state->base.event) {
		mtk_crtc_state->base.event->pipe = drm_crtc_index(crtc);
		WARN_ON(drm_crtc_vblank_get(crtc) != 0);

		spin_lock_irqsave(&crtc->dev->event_lock, flags);
		mtk_crtc->event = mtk_crtc_state->base.event;
		spin_unlock_irqrestore(&crtc->dev->event_lock, flags);

		mtk_crtc_state->base.event = NULL;
	}
}

static void mtk_crtc_atomic_flush(struct drm_crtc *crtc,
				  struct drm_atomic_commit *state)
{
	struct mtk_crtc *mtk_crtc = to_mtk_crtc(crtc);
	int i;

	if (crtc->state->color_mgmt_changed)
		for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
			mtk_ddp_gamma_set(mtk_crtc->ddp_comp[i], crtc->state);
			mtk_ddp_ctm_set(mtk_crtc->ddp_comp[i], crtc->state);
		}
	mtk_crtc_update_config(mtk_crtc, !!mtk_crtc->event);
}

static const struct drm_crtc_funcs mtk_crtc_funcs = {
	.set_config		= drm_atomic_helper_set_config,
	.page_flip		= drm_atomic_helper_page_flip,
	.destroy		= mtk_crtc_destroy,
	.atomic_create_state	= mtk_crtc_create_state,
	.atomic_duplicate_state	= mtk_crtc_duplicate_state,
	.atomic_destroy_state	= mtk_crtc_destroy_state,
	.enable_vblank		= mtk_crtc_enable_vblank,
	.disable_vblank		= mtk_crtc_disable_vblank,
};

static const struct drm_crtc_helper_funcs mtk_crtc_helper_funcs = {
	.mode_fixup	= mtk_crtc_mode_fixup,
	.mode_set_nofb	= mtk_crtc_mode_set_nofb,
	.mode_valid	= mtk_crtc_mode_valid,
	.atomic_begin	= mtk_crtc_atomic_begin,
	.atomic_flush	= mtk_crtc_atomic_flush,
	.atomic_enable	= mtk_crtc_atomic_enable,
	.atomic_disable	= mtk_crtc_atomic_disable,
};

static int mtk_crtc_init_drm_crtc(struct drm_device *drm, struct mtk_crtc *mtk_crtc,
				  unsigned int pipe)
{
	struct drm_plane *primary = NULL;
	struct drm_plane *cursor = NULL;
	int i, ret;

	for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
		if (mtk_crtc->hwlayers[i].plane.type == DRM_PLANE_TYPE_PRIMARY)
			primary = &mtk_crtc->hwlayers[i].plane;
		else if (mtk_crtc->hwlayers[i].plane.type == DRM_PLANE_TYPE_CURSOR)
			cursor = &mtk_crtc->hwlayers[i].plane;
	}

	ret = drm_crtc_init_with_planes(drm, &mtk_crtc->base, primary, cursor,
					&mtk_crtc_funcs, NULL);
	if (ret)
		goto err_cleanup_crtc;

	drm_crtc_helper_add(&mtk_crtc->base, &mtk_crtc_helper_funcs);

	return 0;

err_cleanup_crtc:
	drm_crtc_cleanup(&mtk_crtc->base);
	return ret;
}

static inline
enum drm_plane_type mtk_crtc_plane_type(unsigned int plane_idx,
					unsigned int num_planes)
{
	if (plane_idx == 0)
		return DRM_PLANE_TYPE_PRIMARY;
	else if (plane_idx == (num_planes - 1))
		return DRM_PLANE_TYPE_CURSOR;
	else
		return DRM_PLANE_TYPE_OVERLAY;

}

static int mtk_crtc_init_hwlayers(struct drm_device *drm_dev,
				     struct mtk_crtc *mtk_crtc,
				     int comp_idx, int pipe)
{
	struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[comp_idx];
	unsigned int num_planes = mtk_ddp_comp_layer_nr(comp, comp_idx);
	int i;

	for (i = 0; i < num_planes; i++) {
		struct mtk_crtc_hw_layer *hwlayer = &mtk_crtc->hwlayers[mtk_crtc->hwlayer_nr];

		hwlayer->layer_stages[hwlayer->layer_stages_nr] = comp_idx;
		hwlayer->layer_stages_nr++;

		mtk_crtc->hwlayer_nr++;
	}
	return 0;
}

static struct mtk_crtc_hw_layer
*mtk_crtc_find_hwlayer_with_comp(struct mtk_crtc *mtk_crtc, int comp)
{
	struct mtk_crtc_hw_layer *hwlayer;
	int i, j;

	for (i = 0; i < mtk_crtc->hwlayer_nr; i++) {
		hwlayer = &mtk_crtc->hwlayers[i];

		for (j = 0; j < hwlayer->layer_stages_nr; j++) {
			if (hwlayer->layer_stages[j] == comp)
				return hwlayer;
		}
	}

	return NULL;
}

static int mtk_crtc_init_layer_stages(struct drm_device *drm_dev, struct mtk_crtc *mtk_crtc, int pipe)
{
	unsigned int prev_master_layer_component = UINT_MAX;
	unsigned int master_layer_component = 0;
	unsigned int comp_idx;

	for (comp_idx = 0; comp_idx < mtk_crtc->ddp_comp_nr; comp_idx++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[comp_idx];
		struct mtk_crtc_hw_layer *hwlayer = NULL;

		/*
		 * A hardware IP represented as a component with layer_nr > 0
		 * is the master (and also the first layer stage), which may
		 * then be composed of other multiple hardware-configurable
		 * layer stages that are directly connected to it.
		 *
		 * Only quirk here is that, in some cases, some layer stages
		 * may be connected together and hence not directly connected
		 * to the master: this corner case is not getting a perfectly
		 * accurate representation in the following code, as it treats
		 * all of the additional layer stages as if they are directly
		 * connected to the master.
		 * That doesn't matter, because any special configuration for
		 * this corner case is handled in the .connect handler of each
		 * specific component driver.
		 *
		 * For example, this is a multi-component layer stage layout:
		 *    FRAME_IN ->   _____ LAYER_MASTER ______
		 *                 /       |        |        \  -> BLEND -> NEXT
		 *              HW_STG1  HW_STG2  HW_STG3  HW_STGx    HW    HWIP
		 *
		 * And following, another one that gets handled (to simplify the
		 * code) anyway like the first:
		 * FRAME_IN -> LAYER_MASTER -> HW_STG1 -> HW_STG(x) -> NEXT HWIP
		 *
		 * For the moment, this also supposes that a component cannot be
		 * both primary and secondary (so if it has layer_nr, stage_nr
		 * will not be evaluated for such component).
		 */
		if (mtk_ddp_comp_layer_nr(comp, comp_idx)) {
			master_layer_component = comp_idx;
			continue;
		}

		/* If this component doesn't provide any stages, keep searching */
		if (!mtk_ddp_comp_stage_nr(comp))
			continue;

		/*
		 * If the index of the master layer component changed, find it
		 * in the stack of registered layer components
		 */
		if (master_layer_component != prev_master_layer_component) {
			hwlayer = mtk_crtc_find_hwlayer_with_comp(mtk_crtc, master_layer_component);
			if (!hwlayer) {
				drm_err(mtk_crtc->base.dev,
					"Could not find layer master for %d!\n",
					master_layer_component);
				continue;
			}
			prev_master_layer_component = master_layer_component;
		}

		/* Add the newly found layer stage to the correct layer master */
		hwlayer->layer_stages[hwlayer->layer_stages_nr] = comp_idx;
		hwlayer->layer_stages_nr++;
	}
	return 0;
}

static int mtk_crtc_init_comp_planes(struct drm_device *drm_dev,
				     struct mtk_crtc *mtk_crtc,
				     int comp_idx, int pipe,
				     int plane_cur)
{
	struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[comp_idx];
	unsigned int num_master_layers = mtk_ddp_comp_layer_nr(comp, comp_idx);
	unsigned int num_new_planes = 0;
	int i, j, ret;

	for (i = 0; i < num_master_layers; i++) {
		unsigned int blend_mode = 0;
		unsigned int plane_num = plane_cur + num_new_planes;
		struct mtk_crtc_hw_layer *hwlayer = &mtk_crtc->hwlayers[plane_num];

		/* On Multi-Stage HW the blending HW is in a different component */
		for (j = 0; j < hwlayer->layer_stages_nr; j++) {
			unsigned int stage_comp_idx = hwlayer->layer_stages[j];
			struct mtk_ddp_comp *stg = mtk_crtc->ddp_comp[stage_comp_idx];

			blend_mode = mtk_ddp_comp_get_blend_modes(stg);
			if (!blend_mode)
				continue;
		}

		ret = mtk_plane_init(drm_dev, &hwlayer->plane, BIT(pipe),
				mtk_crtc_plane_type(plane_num, mtk_crtc->hwlayer_nr),
				mtk_ddp_comp_supported_rotations(comp),
				blend_mode,
				mtk_ddp_comp_get_formats(comp),
				mtk_ddp_comp_get_num_formats(comp),
				mtk_ddp_comp_is_afbc_supported(comp), plane_num);
		if (ret)
			return ret;

		num_new_planes++;
	}

	return num_new_planes;
}

struct device *mtk_crtc_dma_dev_get(struct drm_crtc *crtc)
{
	struct mtk_crtc *mtk_crtc = NULL;

	if (!crtc)
		return NULL;

	mtk_crtc = to_mtk_crtc(crtc);
	if (!mtk_crtc)
		return NULL;

	return mtk_crtc->dma_dev;
}

static int mtk_crtc_find_suitable_dma_dev(struct mtk_crtc *mtk_crtc)
{
	struct mtk_ddp_comp *dma_comp = NULL, *dma_comp_mmu = NULL;
	int i;

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[i];

		/*
		 * Check if this is a legacy OVL_ADAPTOR component and, if so, this
		 * has to forcefully be the DMA device for this CRTC: assign it to
		 * dma_comp_mmu to force that.
		 */
		if (comp->type == MTK_DISP_OVL_ADAPTOR) {
			dma_comp_mmu = comp;
			break;
		}

		if (!comp->dev || !comp->dev->of_node)
			continue;

		/* Find the first device provides DMA... */
		if (!dma_comp) {
			if (of_property_present(comp->dev->of_node, "#dma-cells"))
				dma_comp = comp;
		}

		/* ...and check if that device is also behind an IOMMU */
		if (!of_property_present(comp->dev->of_node, "iommus"))
			continue;

		/* If a device behind IOMMU is found, this is the best outcome */
		dma_comp_mmu = comp;
		break;
	}

	if (dma_comp_mmu)
		mtk_crtc->dma_dev = mtk_ddp_comp_dma_dev_get(dma_comp_mmu);
	else if (dma_comp)
		mtk_crtc->dma_dev = mtk_ddp_comp_dma_dev_get(dma_comp);
	else
		return -EINVAL;

	return 0;
}

static int mtk_crtc_init_multi_controller_properties(struct device *dev,
						     struct mtk_crtc *mtk_crtc)
{
	struct drm_crtc *crtc = &mtk_crtc->base;
	unsigned long controllers_mask = 0;
	struct mtk_drm_private *priv;
	unsigned int i, j, k, z;

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		u8 controller_id = mtk_crtc->ddp_comp[i]->controller_id;

		if (controller_id > MTK_DISP_CONTROLLER_MAX_CONTROLLERS_NUM) {
			dev_err(mtk_crtc->mmsys_dev, "Bad controller ID %u\n",
				controller_id);
			return -EINVAL;
		}

		if (!(controllers_mask & BIT(controller_id)))
			mtk_crtc->num_controllers++;

		controllers_mask |= BIT(controller_id);

	}

	mtk_crtc->controller_idmap = devm_kmalloc_array(dev, mtk_crtc->num_controllers,
							sizeof(*mtk_crtc->controller_idmap),
							GFP_KERNEL | __GFP_ZERO);
	if (!mtk_crtc->controller_idmap)
		return -ENOMEM;

	dev_info(dev, "Bringing up %d Display Controllers for CRTC %u\n",
		 mtk_crtc->num_controllers, crtc->base.id);

	/* Shortcut: if this is a single controller pipelines, avoid iterating */
	if (mtk_crtc->num_controllers == 1) {
		mtk_crtc->controller_idmap[0] = mtk_crtc->ddp_comp[0]->controller_id;
		return 0;
	}

	priv = crtc->dev->dev_private;
	z = 0;

	for_each_set_bit(i, &controllers_mask, MTK_DISP_CONTROLLER_MAX_CONTROLLERS_NUM) {
		for (j = 0; j < mtk_crtc->ddp_comp_nr; j++) {
			struct mtk_drm_private *controller_priv;

			if (mtk_crtc->ddp_comp[j]->controller_id != i)
				continue;

			/* Find the matching Controller ID's mmsys device */
			for (k = 0; k < priv->data->mmsys_dev_num; k++) {
				controller_priv = priv->all_drm_private[k];

				if (controller_priv->data->mmsys_id ==
				    mtk_crtc->ddp_comp[j]->controller_id)
					break;
			}
			if (k == priv->data->mmsys_dev_num)
				continue;

			mtk_crtc->controller_idmap[z] = mtk_crtc->ddp_comp[j]->controller_id;
			z++;

			/*
			 * If this is a multi-controller path, link the follower
			 * with the leader controller to make sure that any call
			 * to Runtime PM acts on both.
			 */
			if (controller_priv->mmsys_dev != mtk_crtc->mmsys_dev)
				device_link_add(controller_priv->mmsys_dev,
						mtk_crtc->mmsys_dev,
						DL_FLAG_PM_RUNTIME);

			if (controller_priv->mutex_dev != priv->mutex_dev)
				device_link_add(controller_priv->mutex_dev,
						priv->mutex_dev,
						DL_FLAG_PM_RUNTIME);
			break;
		}
	}

	return 0;
}

static int mtk_crtc_init_mutex(struct device *dev, struct mtk_crtc *mtk_crtc)
{
	unsigned int i;
	int ret;

	mtk_crtc->mutex = devm_kmalloc_array(dev, mtk_crtc->num_controllers,
					     sizeof(*mtk_crtc->mutex), GFP_KERNEL);
	if (!mtk_crtc->mutex)
		return -ENOMEM;

	for (i = 0; i < mtk_crtc->num_controllers; i++) {
		u8 controller_num = mtk_crtc->controller_idmap[i];
		struct mtk_drm_private *priv;

		priv = mtk_crtc_get_controller_priv(mtk_crtc, controller_num);
		if (!priv)
			return -ENODEV;

		if (!priv->mutex_dev) {
			dev_err(dev, "MuteX device not present for Controller %u!\n", i);
			return -ENODEV;
		}

		mtk_crtc->mutex[i] = mtk_mutex_get(priv->mutex_dev);
		if (IS_ERR(mtk_crtc->mutex[i])) {
			ret = PTR_ERR(mtk_crtc->mutex[i]);
			dev_err(dev, "Failed to get Controller %u MuteX: %d\n", i, ret);
			return ret;
		}
	}

	return 0;
}

int mtk_crtc_create(struct drm_device *drm_dev,
		    enum mtk_crtc_path path_sel, int priv_data_index,
		    const struct mtk_drm_route *conn_routes,
		    unsigned int num_conn_routes)
{
	struct mtk_drm_private *priv = drm_dev->dev_private;
	struct device *dev = drm_dev->dev;
	struct mtk_crtc *mtk_crtc;
	unsigned int num_comp_planes = 0;
	unsigned int max_comp_stages = 0;
	unsigned int output_path_len = 0;
	unsigned int plane_num = 0;
	int ret;
	int i, j, k;
	bool has_ctm = false;
	uint gamma_lut_size = 0;
	struct drm_crtc *tmp;
	int crtc_i = 0;

	priv = priv->all_drm_private[priv_data_index];

	drm_for_each_crtc(tmp, drm_dev)
		crtc_i++;

	for (j = 0; j < priv->data->mmsys_dev_num; j++) {
		for (k = 0; k < priv->data->mmsys_dev_num; k++) {
			struct mtk_drm_private *subsys_priv = priv->all_drm_private[k];
			const struct mtk_drm_path_definition *ctrlr_path;

			if (!subsys_priv)
				continue;

			ctrlr_path = &subsys_priv->data->output_paths[path_sel];
			if (j != ctrlr_path->order)
				continue;

			output_path_len += ctrlr_path->len;
		}
	}
	if (!output_path_len)
		return 0;

	mtk_crtc = devm_kzalloc(dev,
				struct_size(mtk_crtc, ddp_comp,
					    output_path_len + (conn_routes ? 1 : 0)),
				GFP_KERNEL);
	if (!mtk_crtc)
		return -ENOMEM;

	mtk_crtc->ddp_comp_nr = output_path_len;
	mtk_crtc->mmsys_dev = priv->mmsys_dev;

	/*
	 * Reusing path_len to initialize the structure in the next loop to
	 * reduce stack size of this function at least a little.
	 */
	output_path_len = 0;

	for (j = 0; j < priv->data->mmsys_dev_num; j++) {
		for (k = 0; k < priv->data->mmsys_dev_num; k++) {
			struct mtk_drm_private *subsys_priv = priv->all_drm_private[k];
			const struct mtk_drm_path_definition *ctrlr_path;

			subsys_priv = priv->all_drm_private[k];
			if (!subsys_priv)
				continue;

			ctrlr_path = &subsys_priv->data->output_paths[path_sel];

			if (!ctrlr_path->len || ctrlr_path->order != j)
				continue;

			for (i = 0; i < ctrlr_path->len; i++) {
				struct mtk_ddp_comp *comp;

				comp = mtk_ddp_comp_find_by_id(&subsys_priv->hlist,
							       ctrlr_path->comp[i].type,
							       ctrlr_path->comp[i].inst_id);
				if (!comp || !comp->dev) {
					dev_err(dev,
						"CRTC%d: Component %u-%u not initialized\n",
						crtc_i, ctrlr_path->comp[i].type,
						ctrlr_path->comp[i].inst_id);
					ret = -ENODEV;
					goto err_free_crtc;
				}
				mtk_crtc->ddp_comp[output_path_len] = comp;
				output_path_len++;
			}
		}
	}

	/* Component 0 would be valid so initialize vblank and config idx to -EINVAL */
	mtk_crtc->vblank_comp_idx = -EINVAL;
	mtk_crtc->config_comp_idx = -EINVAL;

	for (j = 0; j < mtk_crtc->ddp_comp_nr; j++) {
		struct mtk_ddp_comp *comp = mtk_crtc->ddp_comp[j];

		if (!comp->funcs)
			continue;

		if (comp->funcs->gamma_set && comp->funcs->gamma_get_lut_size) {
			unsigned int lut_sz = mtk_ddp_gamma_get_lut_size(comp);

			if (lut_sz)
				gamma_lut_size = lut_sz;
		}

		if (comp->funcs->ctm_set)
			has_ctm = true;

		/*
		 * Assumes that there can only be one vblank enabler per CRTC,
		 * and that should there be more than one, the one that should
		 * handle vblanks has to be the bottom-most HW component.
		 */
		if (mtk_crtc->vblank_comp_idx < 0 && comp->funcs->enable_vblank)
			mtk_crtc->vblank_comp_idx = j;

		/*
		 * Assumes that there can only be one main configuration
		 * component per CRTC, and that if more than one has to
		 * be configured for at each frame, the main one would
		 * take care of the config chain.
		 *
		 * As a note, such component has specific characteristics:
		 * - It is configurable, and supports per-layer properties;
		 * - It is a main layer component and not a layer stage;
		 * - It is always the first one (the bottom-most) in the
		 *   pipeline that has the characteristics explaned above.
		 *
		 * Such hardware is usually an OVL, RDMA or exDMA.
		 *
		 * This may change in the future with more complex pipelines.
		 */
		if (mtk_crtc->config_comp_idx < 0 && comp->funcs->config &&
		    comp->funcs->layer_config && comp->funcs->layer_nr)
			mtk_crtc->config_comp_idx = j;

		num_comp_planes += mtk_ddp_comp_layer_nr(comp, 0);
		max_comp_stages = MAX(mtk_ddp_comp_stage_nr(comp), max_comp_stages);

		mtk_ddp_comp_register_vblank_cb(comp, mtk_crtc_ddp_irq,
						&mtk_crtc->base);
	}

	if (mtk_crtc->config_comp_idx < 0) {
		dev_err(dev, "No HW component for layer configuration. Bailing out.\n");
		ret = -EINVAL;
		goto err_free_crtc;
	}

	if (mtk_crtc->vblank_comp_idx < 0) {
		dev_info(dev, "No vblank enabler component found! Expect timeouts.\n");
		mtk_crtc->vblank_comp_idx = 0;
	}

	/*
	 * On the older and/or simpler display controllers, each layer is single
	 * stage, while newer ones are more complex and may have multiple stages
	 * to form one full layer.
	 *
	 * In both cases, anyway, in order to form a complete layer for plane,
	 * there will always be at least one layer stage, so the maximum number
	 * of stages is always (1 + max_comp_stages): for this reason, just add 1.
	 */
	max_comp_stages++;

	mtk_crtc->hwlayers = devm_kcalloc(dev, num_comp_planes,
					  sizeof(*mtk_crtc->hwlayers),
					  GFP_KERNEL);
	if (!mtk_crtc->hwlayers) {
		ret = -ENOMEM;
		goto err_free_crtc;
	}

	for (i = 0; i < num_comp_planes; i++) {
		struct mtk_crtc_hw_layer *comp_plane = &mtk_crtc->hwlayers[i];
		comp_plane->layer_stages = devm_kcalloc(dev, max_comp_stages,
							sizeof(*comp_plane->layer_stages),
							GFP_KERNEL);
		if (!comp_plane->layer_stages) {
			ret = -ENOMEM;
			goto err_free_layer_stages;
		}
	}

	/* Initialize HW Layer Master arrays */
	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		ret = mtk_crtc_init_hwlayers(drm_dev, mtk_crtc, i, crtc_i);
		if (ret)
			goto err_free_layer_stages;
	}

	/* Initialize multi-stage only if present */
	if (max_comp_stages > 1) {
		ret = mtk_crtc_init_layer_stages(drm_dev, mtk_crtc, crtc_i);
		if (ret)
			goto err_free_layer_stages;
	}
	dev_dbg(dev, "Found %u layers composed by maximum of %u stage(s) each.\n",
		mtk_crtc->hwlayer_nr, max_comp_stages);

	for (i = 0; i < mtk_crtc->ddp_comp_nr; i++) {
		ret = mtk_crtc_init_comp_planes(drm_dev, mtk_crtc, i, crtc_i, plane_num);
		if (ret < 0)
			goto err_free_layer_stages;

		plane_num += ret;
	}

	ret = mtk_crtc_find_suitable_dma_dev(mtk_crtc);
	if (ret) {
		dev_err(dev, "Could not find appropriate DMA device!\n");
		return -EINVAL;
	}
	dev_dbg(dev, "Using DMA device %pOF\n", mtk_crtc->dma_dev->of_node);

	ret = mtk_crtc_init_drm_crtc(drm_dev, mtk_crtc, crtc_i);
	if (ret < 0)
		goto err_free_layer_stages;

	ret = mtk_crtc_init_multi_controller_properties(dev, mtk_crtc);
	if (ret)
		goto err_free_layer_stages;

	ret = mtk_crtc_init_mutex(dev, mtk_crtc);
	if (ret)
		goto err_free_idmap;

	if (gamma_lut_size)
		drm_mode_crtc_set_gamma_size(&mtk_crtc->base, gamma_lut_size);
	drm_crtc_enable_color_mgmt(&mtk_crtc->base, 0, has_ctm, gamma_lut_size);
	mutex_init(&mtk_crtc->hw_lock);
	spin_lock_init(&mtk_crtc->config_lock);

#if IS_REACHABLE(CONFIG_MTK_CMDQ)
	i = priv->mbox_index++;
	mtk_crtc->cmdq_client.client.dev = mtk_crtc->mmsys_dev;
	mtk_crtc->cmdq_client.client.tx_block = false;
	mtk_crtc->cmdq_client.client.knows_txdone = true;
	mtk_crtc->cmdq_client.client.rx_callback = ddp_cmdq_cb;
	mtk_crtc->cmdq_client.chan =
			mbox_request_channel(&mtk_crtc->cmdq_client.client, i);
	if (IS_ERR(mtk_crtc->cmdq_client.chan)) {
		dev_dbg(dev, "mtk_crtc %d failed to create mailbox client, writing register by CPU now\n",
			drm_crtc_index(&mtk_crtc->base));
		mtk_crtc->cmdq_client.chan = NULL;
	}

	if (mtk_crtc->cmdq_client.chan) {
		ret = of_property_read_u32_index(priv->mutex_node,
						 "mediatek,gce-events",
						 i,
						 &mtk_crtc->cmdq_event);
		if (!ret && mtk_crtc->cmdq_event >= CMDQ_MAX_EVENT)
			ret = -ENOENT;
		if (ret) {
			dev_dbg(dev, "mtk_crtc %d failed to get mediatek,gce-events property\n",
				drm_crtc_index(&mtk_crtc->base));
			mbox_free_channel(mtk_crtc->cmdq_client.chan);
			mtk_crtc->cmdq_client.chan = NULL;
		} else {
			ret = cmdq_pkt_create(&mtk_crtc->cmdq_client,
					      &mtk_crtc->cmdq_handle,
					      PAGE_SIZE);
			if (ret) {
				dev_dbg(dev, "mtk_crtc %d failed to create cmdq packet\n",
					drm_crtc_index(&mtk_crtc->base));
				mbox_free_channel(mtk_crtc->cmdq_client.chan);
				mtk_crtc->cmdq_client.chan = NULL;
			}
		}

		/* for sending blocking cmd in crtc disable */
		init_waitqueue_head(&mtk_crtc->cb_blocking_queue);
	}
#endif

	if (conn_routes) {
		for (i = 0; i < num_conn_routes; i++) {
			enum mtk_ddp_comp_type comp_type = conn_routes[i].route_ddp_type;
			u8 comp_inst = conn_routes[i].route_ddp_inst_id;
			struct mtk_ddp_comp *comp;

			comp = mtk_ddp_comp_find_by_id(&priv->hlist, comp_type, comp_inst);
			if (!comp || !comp->dev) {
				dev_dbg(dev, "Cannot find conn_route component %u-%u.\n",
					comp_type, comp_inst);

				/* mark encoder_index to -1, if route comp device is not enabled */
				if (comp)
					comp->encoder_index = -1;
				continue;
			}

			mtk_ddp_comp_encoder_index_set(comp);
		}

		mtk_crtc->num_conn_routes = num_conn_routes;
		mtk_crtc->conn_routes = conn_routes;

		/* increase ddp_comp_nr at the end of mtk_crtc_create */
		mtk_crtc->ddp_comp_nr++;
	}

	return 0;

err_free_idmap:
	devm_kfree(dev, mtk_crtc->controller_idmap);
err_free_layer_stages:
	for (i = 0; i < num_comp_planes; i++) {
		struct mtk_crtc_hw_layer *comp_plane = &mtk_crtc->hwlayers[i];

		if (comp_plane->layer_stages)
			devm_kfree(dev, comp_plane->layer_stages);
	}
	devm_kfree(dev, mtk_crtc->hwlayers);
err_free_crtc:
	devm_kfree(dev, mtk_crtc);

	return ret;
}
