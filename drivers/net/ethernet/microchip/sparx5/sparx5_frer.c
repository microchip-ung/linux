// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2026 Microchip Technology Inc. and its subsidiaries.
 */

#include "sparx5_main_regs.h"
#include "sparx5_main.h"
#include "../mchp_ui_qos.h"

#define SPX5_FRER_ISDX_CNT 4096
static struct mchp_iflow_cfg sparx5_frer_iflow_cfg[SPX5_FRER_ISDX_CNT];

/* Enable the FRER sequence number generator for this ISDX. */
static void sparx5_frer_gen_update(struct sparx5 *sparx5, u16 isdx, bool reset)
{
	bool gen = sparx5_frer_iflow_cfg[isdx].frer.generation;

	spx5_wr(ANA_AC_FRER_GEN_RESET_SET(reset) |
		ANA_AC_FRER_GEN_ENABLE_SET(gen),
		sparx5, ANA_AC_FRER_GEN(isdx));
}

int sparx5_frer_iflow_cfg_get(struct sparx5 *sparx5, u16 id,
			      struct mchp_iflow_cfg *cfg)
{
	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN])
		return -EINVAL;

	*cfg = sparx5_frer_iflow_cfg[id];

	return 0;
}

int sparx5_frer_iflow_cfg_set(struct sparx5 *sparx5, u16 id,
			      const struct mchp_iflow_cfg *cfg)
{
	bool was_gen;

	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN])
		return -EINVAL;

	was_gen = sparx5_frer_iflow_cfg[id].frer.generation;

	sparx5_frer_iflow_cfg[id] = *cfg;
	sparx5_frer_gen_update(sparx5, id, was_gen != cfg->frer.generation);

	return 0;
}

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
	/* Enable R-Tagging and disable HSR tagging as they are mutually
	 * exclusive.
	 */
	spx5_rmw(ANA_CL_RTAG_CFG_RTAG_TPID_ENA_SET(1) |
		 ANA_CL_RTAG_CFG_HSR_TPID_ENA_SET(0),
		 ANA_CL_RTAG_CFG_RTAG_TPID_ENA |
		 ANA_CL_RTAG_CFG_HSR_TPID_ENA, sparx5, ANA_CL_RTAG_CFG);

	spx5_rmw(EACL_RTAG_CFG_RTAG_TPID_ENA_SET(1) |
		 EACL_RTAG_CFG_HSR_TPID_ENA_SET(0),
		 EACL_RTAG_CFG_RTAG_TPID_ENA |
		 EACL_RTAG_CFG_HSR_TPID_ENA, sparx5, EACL_RTAG_CFG);

	spx5_rmw(REW_COMMON_CTRL_RTAG_TPID_ENA_SET(1) |
		 REW_COMMON_CTRL_ETAG_TPID_ENA_SET(0),
		 REW_COMMON_CTRL_RTAG_TPID_ENA |
		 REW_COMMON_CTRL_ETAG_TPID_ENA, sparx5, REW_COMMON_CTRL);

	return 0;
}
