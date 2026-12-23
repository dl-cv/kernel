/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _RKCIF_CSI2_ERR_H
#define _RKCIF_CSI2_ERR_H

#include <linux/bits.h>
#include <linux/notifier.h>
#include <linux/types.h>

#define RKCIF_CSI2_FRAME_ERR2_FLAG	BIT(31)
#define RKCIF_CSI2_FRAME_SIZE_ERR_FLAG	BIT(23)

#define RKCIF_CSI2_ERR1_FATAL_MASK	(0x0000000fU | 0x000000f0U | \
					 0x00000f00U | 0x0000f000U | \
					 0x000f0000U | 0x0f000000U | \
					 0x10000000U)
#define RKCIF_CSI2_ERR1_SYNC_MASK	(0x0000000fU | 0x000000f0U | 0x00000f00U)
#define RKCIF_CSI2_ERR2_WARN_MASK	(0x000000f0U | 0x00000f00U)

#if IS_REACHABLE(CONFIG_VIDEO_ROCKCHIP_CIF)
int rkcif_csi2_register_frame_err_notifier(struct notifier_block *nb);
int rkcif_csi2_unregister_frame_err_notifier(struct notifier_block *nb);
void rkcif_csi2_notify_frame_err(u32 err_mask, u32 csi_idx);
#else
static inline int rkcif_csi2_register_frame_err_notifier(struct notifier_block *nb)
{
	return 0;
}

static inline int rkcif_csi2_unregister_frame_err_notifier(struct notifier_block *nb)
{
	return 0;
}

static inline void rkcif_csi2_notify_frame_err(u32 err_mask, u32 csi_idx)
{
}
#endif

#endif
