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

/* Egress ports per stream; the u16 uAPI split_mask cannot hold ports >= 16. */
static DECLARE_BITMAP(sparx5_frer_iflow_ports[SPX5_FRER_ISDX_CNT], SPX5_PORTS);

/* Enable the FRER sequence number generator for this ISDX. */
static void sparx5_frer_gen_update(struct sparx5 *sparx5, u16 isdx, bool reset)
{
	bool gen = sparx5_frer_iflow_cfg[isdx].frer.generation;

	spx5_wr(ANA_AC_FRER_GEN_RESET_SET(reset) |
		ANA_AC_FRER_GEN_ENABLE_SET(gen),
		sparx5, ANA_AC_FRER_GEN(isdx));
}

static void sparx5_frer_port_mask_write(struct sparx5 *sparx5, u16 isdx,
					const unsigned long *ports)
{
	u32 mask[3] = {0};

	bitmap_to_arr32(mask, ports, SPX5_PORTS);
	spx5_wr(mask[0], sparx5, ANA_L2_PORT_MASK_CFG(isdx));

	if (is_sparx5(sparx5)) {
		spx5_wr(mask[1], sparx5, ANA_L2_PORT_MASK_CFG1(isdx));
		spx5_wr(mask[2], sparx5, ANA_L2_PORT_MASK_CFG2(isdx));
	}
}

/* Replicate a stream through its ISDX port mask. */
static void sparx5_frer_split_update(struct sparx5 *sparx5, u16 isdx,
				     const unsigned long *ports,
				     const unsigned long *old)
{
	DECLARE_BITMAP(mask, SPX5_PORTS);

	if (bitmap_empty(ports, SPX5_PORTS)) {
		spx5_rmw(ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA_SET(0),
			 ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA,
			 sparx5, ANA_L2_SERVICE_CTRL(isdx));

		/* Restore the mask to its reset value, all ports. */
		bitmap_zero(mask, SPX5_PORTS);
		bitmap_set(mask, 0, sparx5->data->consts->n_ports);
		sparx5_frer_port_mask_write(sparx5, isdx, mask);
		return;
	}

	/* sparx5 holds the mask in three registers. Write old | new first, so
	 * no partly written mask drops a port the stream should reach. On
	 * lan969x the mask is one register, and a single write is atomic.
	 */
	if (is_sparx5(sparx5)) {
		bitmap_or(mask, old, ports, SPX5_PORTS);
		sparx5_frer_port_mask_write(sparx5, isdx, mask);
	}

	sparx5_frer_port_mask_write(sparx5, isdx, ports);

	spx5_rmw(ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA_SET(1),
		 ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA,
		 sparx5, ANA_L2_SERVICE_CTRL(isdx));
}

int sparx5_frer_iflow_cfg_get(struct sparx5 *sparx5, u16 id,
			      struct mchp_iflow_cfg *cfg,
			      unsigned long *ports)
{
	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN] || id >= SPX5_FRER_ISDX_CNT)
		return -EINVAL;

	*cfg = sparx5_frer_iflow_cfg[id];
	bitmap_copy(ports, sparx5_frer_iflow_ports[id], SPX5_PORTS);

	return 0;
}

int sparx5_frer_iflow_cfg_set(struct sparx5 *sparx5, u16 id,
			      const struct mchp_iflow_cfg *cfg,
			      const unsigned long *ports)
{
	DECLARE_BITMAP(old_ports, SPX5_PORTS);
	bool was_gen;

	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN])
		return -EINVAL;

	if (bitmap_weight(ports, SPX5_PORTS) > MCHP_FRER_MAX_PORTS)
		return -EINVAL;

	was_gen = sparx5_frer_iflow_cfg[id].frer.generation;
	bitmap_copy(old_ports, sparx5_frer_iflow_ports[id], SPX5_PORTS);

	sparx5_frer_iflow_cfg[id] = *cfg;
	bitmap_copy(sparx5_frer_iflow_ports[id], ports, SPX5_PORTS);
	sparx5_frer_gen_update(sparx5, id, was_gen != cfg->frer.generation);
	sparx5_frer_split_update(sparx5, id, ports, old_ports);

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
