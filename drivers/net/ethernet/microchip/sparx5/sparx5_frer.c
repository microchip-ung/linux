// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2026 Microchip Technology Inc. and its subsidiaries.
 */

#include "sparx5_main_regs.h"
#include "sparx5_main.h"
#include "../mchp_ui_qos.h"

#define SPX5_FRER_ISDX_CNT 4096

#define SPX5_FRER_RTAG_RULE_ID_OFFSET 100000
#define SPX5_FRER_RTAG_PUSH_INNER 3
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

/* R-TAG push/pop is an ES0 action, so a stream gets one ES0 rule, keyed on its
 * ISDX, per egress port (the default ES0 fields key on the egress port).
 */
static u32 sparx5_frer_rtag_rule_id(struct sparx5 *sparx5, u16 isdx, int portno)
{
	return SPX5_FRER_RTAG_RULE_ID_OFFSET +
	       isdx * sparx5->data->consts->n_ports + portno;
}

static int sparx5_frer_rtag_actions_set(struct vcap_rule *vrule, bool push,
					bool pop)
{
	int err;

	/* Inner position, so the R-TAG never displaces the VLAN tag. */
	err = vcap_rule_mod_action_u32(vrule, VCAP_AF_RTAG_PUSH_SEL,
				       push ? SPX5_FRER_RTAG_PUSH_INNER : 0);
	if (err)
		return err;

	return vcap_rule_mod_action_bit(vrule, VCAP_AF_RTAG_POP_ENA,
					pop ? VCAP_BIT_1 : VCAP_BIT_0);
}

/* Install, update or remove (neither push nor pop) the stream's R-TAG rule
 * on @portno. An existing rule is updated in place, so traffic on it is never
 * left without a rule.
 */
static int sparx5_frer_rtag_rule_update(struct sparx5 *sparx5, u16 isdx,
					int portno, bool push, bool pop)
{
	u32 rule_id = sparx5_frer_rtag_rule_id(sparx5, isdx, portno);
	struct sparx5_port *port = sparx5->ports[portno];
	struct vcap_control *vctrl = sparx5->vcap_ctrl;
	struct vcap_rule *vrule;
	int err;

	if (!port)
		return -ENODEV;

	if (!push && !pop) {
		vcap_del_rule(vctrl, port->ndev, rule_id);
		return 0;
	}

	vrule = vcap_get_rule(vctrl, rule_id);
	if (IS_ERR(vrule) && PTR_ERR(vrule) != -ENOENT)
		return PTR_ERR(vrule);
	if (!IS_ERR(vrule)) {
		err = sparx5_frer_rtag_actions_set(vrule, push, pop);
		if (!err)
			err = vcap_mod_rule(vrule);
		goto out_free;
	}

	vrule = vcap_alloc_rule(vctrl, port->ndev, SPARX5_VCAP_CID_ES0_L0,
				VCAP_USER_FRER, isdx, rule_id);
	if (IS_ERR(vrule))
		return PTR_ERR(vrule);

	err = vcap_rule_add_key_u32(vrule, VCAP_KF_ISDX_CLS, isdx, ~0);
	if (err)
		goto out_free;

	err = vcap_set_rule_set_actionset(vrule, VCAP_AFS_ES0);
	if (err)
		goto out_free;

	err = sparx5_frer_rtag_actions_set(vrule, push, pop);
	if (err)
		goto out_free;

	err = vcap_val_rule(vrule, ETH_P_ALL);
	if (err)
		goto out_free;

	err = vcap_add_rule(vrule);

out_free:
	vcap_free_rule(vrule);
	return err;
}

/* Install or update the stream's R-TAG rules on @ports. @installed is the set
 * of ports with a rule and is updated as rules change. Rules on other ports
 * are left for sparx5_frer_rtag_rules_prune(). On error every rule is removed.
 */
static int sparx5_frer_rtag_rules_set(struct sparx5 *sparx5, u16 isdx,
				      const unsigned long *ports,
				      unsigned long *installed,
				      bool push, bool pop)
{
	u8 portno;
	int err;

	for_each_set_bit(portno, ports, SPX5_PORTS) {
		/* Set first: a failed vcap_add_rule() may leave a rule
		 * behind.
		 */
		set_bit(portno, installed);

		err = sparx5_frer_rtag_rule_update(sparx5, isdx, portno, push,
						   pop);
		if (err)
			goto err_remove;
	}

	return 0;

err_remove:
	/* FRER rules are live once added, so remove all of them, including the
	 * previous config's; the caller restores that.
	 */
	for_each_set_bit(portno, installed, SPX5_PORTS) {
		sparx5_frer_rtag_rule_update(sparx5, isdx, portno, false,
					     false);
		clear_bit(portno, installed);
	}

	return err;
}

/* Remove the R-TAG rules on the ports in @installed but not in @ports. */
static void sparx5_frer_rtag_rules_prune(struct sparx5 *sparx5, u16 isdx,
					 const unsigned long *ports,
					 unsigned long *installed)
{
	DECLARE_BITMAP(stale, SPX5_PORTS);
	u8 portno;

	bitmap_andnot(stale, installed, ports, SPX5_PORTS);

	for_each_set_bit(portno, stale, SPX5_PORTS) {
		sparx5_frer_rtag_rule_update(sparx5, isdx, portno, false,
					     false);
		clear_bit(portno, installed);
	}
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
	int err;

	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN])
		return -EINVAL;

	if (cfg->frer.generation && cfg->frer.pop)
		return -EINVAL;

	/* No ports is accepted: the uAPI has no disable command. */
	if (bitmap_weight(ports, SPX5_PORTS) > MCHP_FRER_MAX_PORTS)
		return -EINVAL;

	/* On failure only the rules have changed, so restoring them restores
	 * the stream.
	 */
	bitmap_copy(old_ports, sparx5_frer_iflow_ports[id], SPX5_PORTS);
	was_gen = sparx5_frer_iflow_cfg[id].frer.generation;

	err = sparx5_frer_rtag_rules_set(sparx5, id, ports,
					 sparx5_frer_iflow_ports[id],
					 cfg->frer.generation, cfg->frer.pop);
	if (err) {
		const struct mchp_frer_iflow_cfg *old =
			&sparx5_frer_iflow_cfg[id].frer;

		if (!sparx5_frer_rtag_rules_set(sparx5, id, old_ports,
						sparx5_frer_iflow_ports[id],
						old->generation, old->pop))
			return err;

		/* The rollback failed too; tear the stream down. */
		dev_err(sparx5->dev,
			"FRER: ISDX %u torn down; R-TAG rules not restored\n",
			id);

		memset(&sparx5_frer_iflow_cfg[id], 0,
		       sizeof(sparx5_frer_iflow_cfg[id]));

		sparx5_frer_gen_update(sparx5, id, true);
		sparx5_frer_split_update(sparx5, id,
					 sparx5_frer_iflow_ports[id],
					 old_ports);

		return err;
	}

	sparx5_frer_iflow_cfg[id] = *cfg;
	sparx5_frer_gen_update(sparx5, id, was_gen != cfg->frer.generation);

	/* Ports leaving the split keep their rule until the mask drops them. */
	sparx5_frer_split_update(sparx5, id, ports, old_ports);
	sparx5_frer_rtag_rules_prune(sparx5, id, ports,
				     sparx5_frer_iflow_ports[id]);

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
