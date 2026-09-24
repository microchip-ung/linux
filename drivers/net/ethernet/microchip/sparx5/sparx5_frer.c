// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2026 Microchip Technology Inc. and its subsidiaries.
 */

#include "sparx5_main_regs.h"
#include "sparx5_main.h"
#include "../mchp_ui_qos.h"

int sparx5_frer_vlan_cfg_set(struct sparx5 *sparx5, u16 vid,
			     const struct mchp_frer_vlan_cfg *cfg)
{
	if (vid >= VLAN_N_VID)
		return -EINVAL;

	spx5_rmw(ANA_L3_VLAN_CFG_VLAN_FLOOD_DIS_SET(cfg->flood_disable) |
		 ANA_L3_VLAN_CFG_VLAN_LRN_DIS_SET(cfg->learn_disable),
		 ANA_L3_VLAN_CFG_VLAN_FLOOD_DIS |
		 ANA_L3_VLAN_CFG_VLAN_LRN_DIS,
		 sparx5, ANA_L3_VLAN_CFG(vid));

	return 0;
}

int sparx5_frer_vlan_cfg_get(struct sparx5 *sparx5, u16 vid,
			     struct mchp_frer_vlan_cfg *cfg)
{
	u32 val;

	if (vid >= VLAN_N_VID)
		return -EINVAL;

	val = spx5_rd(sparx5, ANA_L3_VLAN_CFG(vid));
	cfg->flood_disable = !!ANA_L3_VLAN_CFG_VLAN_FLOOD_DIS_GET(val);
	cfg->learn_disable = !!ANA_L3_VLAN_CFG_VLAN_LRN_DIS_GET(val);

	return 0;
}

int sparx5_frer_init(struct sparx5 *sparx5)
{
	return 0;
}
