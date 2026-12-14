// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2025 Microchip Technology Inc.
 */

#include <linux/netdevice.h>

#include "lan9645x_main.h"
#include "lan9645x_netlink_qos.h"
#include "lan9645x_netlink_frer.h"
#include "../../../ethernet/microchip/mchp_qos_nl.h"

static void qos_cfg_to_nl(struct mchp_qos_port_conf *dst,
			  struct lan9645x_port_qos *src)
{
	dst->i_default_prio = src->i_default_prio;
	dst->i_default_dpl = src->i_default_dpl;
	dst->i_default_pcp = src->i_default_pcp;
	dst->i_default_dei = src->i_default_dei;
	dst->i_mode.dscp_map_enable = src->i_mode.dscp_map_enable;
	dst->i_mode.tag_map_enable = src->i_mode.tag_map_enable;

	dst->e_default_pcp = src->e_default_pcp;
	dst->e_default_dei = src->e_default_dei;

	switch (src->e_mode) {
	case E_MODE_PORT_PCP_DEI:
		dst->e_mode = MCHP_E_MODE_DEFAULT;
		break;
	case E_MODE_MAPPED:
		dst->e_mode = MCHP_E_MODE_MAPPED;
		break;
	default:
		dst->e_mode = MCHP_E_MODE_CLASSIFIED;
		break;
	}

	dst->pfc_enable = src->pfc_enable;

	for (int prio = 0; prio < 8; prio++) {
		for (int dpl = 0; dpl < 2; dpl++) {
			dst->e_prio_dpl_pcp_dei_map[prio][dpl].pcp =
				src->e_map[prio][dpl].pcp;
			dst->e_prio_dpl_pcp_dei_map[prio][dpl].dei =
				src->e_map[prio][dpl].dei;
		}
	}

	for (int pcp = 0; pcp < 8; pcp++) {
		for (int dei = 0; dei < 2; dei++) {
			dst->i_pcp_dei_prio_dpl_map[pcp][dei].prio =
				src->i_map[pcp][dei].prio;
			dst->i_pcp_dei_prio_dpl_map[pcp][dei].dpl =
				src->i_map[pcp][dei].dpl;
		}
	}
}

static void nl_to_qos_cfg(struct lan9645x_port_qos *dst,
			  struct mchp_qos_port_conf *src)
{
	dst->i_default_prio = src->i_default_prio;
	dst->i_default_dpl = src->i_default_dpl;
	dst->i_default_pcp = src->i_default_pcp;
	dst->i_default_dei = src->i_default_dei;
	dst->i_mode.dscp_map_enable = src->i_mode.dscp_map_enable;
	dst->i_mode.tag_map_enable = src->i_mode.tag_map_enable;

	dst->e_default_pcp = src->e_default_pcp;
	dst->e_default_dei = src->e_default_dei;

	switch (src->e_mode) {
	case MCHP_E_MODE_DEFAULT:
		dst->e_mode = E_MODE_PORT_PCP_DEI;
		break;
	case MCHP_E_MODE_MAPPED:
		dst->e_mode = E_MODE_MAPPED;
		break;
	default:
		dst->e_mode = E_MODE_CLASSIFIED;
		break;
	}

	dst->pfc_enable = src->pfc_enable;

	for (int prio = 0; prio < 8; prio++) {
		for (int dpl = 0; dpl < 2; dpl++) {
			dst->e_map[prio][dpl].pcp =
				src->e_prio_dpl_pcp_dei_map[prio][dpl].pcp;
			dst->e_map[prio][dpl].dei =
				src->e_prio_dpl_pcp_dei_map[prio][dpl].dei;
		}
	}

	for (int pcp = 0; pcp < 8; pcp++) {
		for (int dei = 0; dei < 2; dei++) {
			dst->i_map[pcp][dei].prio =
				src->i_pcp_dei_prio_dpl_map[pcp][dei].prio;
			dst->i_map[pcp][dei].dpl =
				src->i_pcp_dei_prio_dpl_map[pcp][dei].dpl;
		}
	}
}

static void nl2dscp_cfg(struct lan9645x_ig_dscp *dst,
			struct mchp_qos_dscp_prio_dpl *src)
{
	dst->prio = src->prio;
	dst->dpl = src->dpl;
	dst->trust = src->trust;
}

static void dscp_cfg2nl(struct mchp_qos_dscp_prio_dpl *dst,
			struct lan9645x_ig_dscp *src)
{
	dst->prio = src->prio;
	dst->dpl = src->dpl;
	dst->trust = src->trust;
}

static int lan9645x_qos_nl_port_cfg_set(void *priv, struct net_device *dev,
					struct mchp_qos_port_conf *cfg)
{
	struct lan9645x_port_qos icfg = {};
	struct lan9645x *lan9645x = priv;
	struct lan9645x_port *p;

	if (lan9645x_from_netdev(dev) != lan9645x)
		return -EOPNOTSUPP;

	p = lan9645x_port_from_netdev(dev);
	if (IS_ERR_OR_NULL(p))
		return -EOPNOTSUPP;

	nl_to_qos_cfg(&icfg, cfg);
	return lan9645x_qos_portconf_set(p, &icfg);
}

static int lan9645x_qos_nl_port_cfg_get(void *priv, struct net_device *dev,
					struct mchp_qos_port_conf *cfg)
{
	struct lan9645x_port_qos icfg = {};
	struct lan9645x *lan9645x = priv;
	struct lan9645x_port *p;

	if (lan9645x_from_netdev(dev) != lan9645x)
		return -EOPNOTSUPP;

	p = lan9645x_port_from_netdev(dev);
	if (IS_ERR_OR_NULL(p))
		return -EOPNOTSUPP;

	lan9645x_qos_portconf_get(p, &icfg);
	qos_cfg_to_nl(cfg, &icfg);
	return 0;
}

static int lan9645x_qos_nl_dscp_prio_dpl_set(void *priv, u8 dscp,
					     struct mchp_qos_dscp_prio_dpl *cfg)
{
	struct lan9645x *lan9645x = priv;
	struct lan9645x_ig_dscp dcfg;
	int err;

	if (dscp >= LAN9645X_DSCP_COUNT)
		return -ERANGE;

	nl2dscp_cfg(&dcfg, cfg);

	mutex_lock(&lan9645x->qos_lock);
	err = __lan9645x_qos_dscp_conf_set(lan9645x, dscp, &dcfg);
	mutex_unlock(&lan9645x->qos_lock);

	return err;
}

static int lan9645x_qos_nl_dscp_prio_dpl_get(void *priv, u8 dscp,
					     struct mchp_qos_dscp_prio_dpl *cfg)
{
	struct lan9645x_ig_dscp dcfg = {};
	struct lan9645x *lan9645x = priv;
	int err;

	if (dscp >= LAN9645X_DSCP_COUNT)
		return -ERANGE;

	mutex_lock(&lan9645x->qos_lock);
	err = __lan9645x_qos_dscp_conf_get(lan9645x, dscp, &dcfg);
	mutex_unlock(&lan9645x->qos_lock);

	dscp_cfg2nl(cfg, &dcfg);
	return err;
}

/* FP (Frame Preemption) */

static bool lan9645x_fp_port_link_status(struct lan9645x_port *p)
{
	struct net_device *dev = lan9645x_port_to_ndev(p);

	return dev && netif_carrier_ok(dev);
}

static int lan9645x_qos_nl_fp_port_conf_set(void *priv, struct net_device *dev,
					    const struct mchp_qos_fp_port_conf *nl_conf)
{
	struct lan9645x_fp_port_conf conf = {};
	struct lan9645x *lan9645x = priv;
	struct lan9645x_port *p;

	if (lan9645x_from_netdev(dev) != lan9645x)
		return -EOPNOTSUPP;
	p = lan9645x_port_from_netdev(dev);
	if (IS_ERR_OR_NULL(p))
		return -EOPNOTSUPP;

	conf.admin_status = nl_conf->admin_status;
	conf.enable_tx = !!nl_conf->enable_tx;
	conf.verify_disable_tx = !!nl_conf->verify_disable_tx;
	conf.verify_time = nl_conf->verify_time;
	conf.add_frag_size = nl_conf->add_frag_size;

	return lan9645x_fp_set(p, &conf, lan9645x_fp_port_link_status(p));
}

static int lan9645x_qos_nl_fp_port_conf_get(void *priv, struct net_device *dev,
					    struct mchp_qos_fp_port_conf *nl_conf)
{
	struct lan9645x_fp_port_conf conf = {};
	struct lan9645x *lan9645x = priv;
	struct lan9645x_port *p;
	int err;

	if (lan9645x_from_netdev(dev) != lan9645x)
		return -EOPNOTSUPP;
	p = lan9645x_port_from_netdev(dev);
	if (IS_ERR_OR_NULL(p))
		return -EOPNOTSUPP;

	err = lan9645x_fp_get(p, &conf);
	if (err)
		return err;

	nl_conf->admin_status = conf.admin_status;
	nl_conf->enable_tx = conf.enable_tx;
	nl_conf->verify_disable_tx = conf.verify_disable_tx;
	nl_conf->verify_time = conf.verify_time;
	nl_conf->add_frag_size = conf.add_frag_size;
	return 0;
}

static int lan9645x_qos_nl_fp_port_status_get(void *priv, struct net_device *dev,
					      struct mchp_qos_fp_port_status *nl_status)
{
	struct lan9645x_fp_port_status status = {};
	struct lan9645x *lan9645x = priv;
	struct lan9645x_port *p;
	int err;

	if (lan9645x_from_netdev(dev) != lan9645x)
		return -EOPNOTSUPP;
	p = lan9645x_port_from_netdev(dev);
	if (IS_ERR_OR_NULL(p))
		return -EOPNOTSUPP;

	err = lan9645x_fp_status(p, &status);
	if (err)
		return err;

	nl_status->hold_advance = status.hold_advance;
	nl_status->release_advance = status.release_advance;
	nl_status->preemption_active = status.preemption_active;
	nl_status->hold_request = status.hold_request;
	nl_status->status_verify = status.status_verify;
	return 0;
}

static struct lan9645x_nl_frer *lan9645x_frer_from_priv(void *priv)
{
	struct lan9645x *lan9645x = priv;

	return lan9645x->frer;
}

static int lan9645x_qos_nl_frer_cs_cfg_set(void *priv, u16 cs_id,
					   const struct mchp_frer_stream_cfg *cfg)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_cs_cfg_set(frer, cs_id, cfg);
}

static int lan9645x_qos_nl_frer_cs_cfg_get(void *priv, u16 cs_id,
					   struct mchp_frer_stream_cfg *cfg)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_cs_cfg_get(frer, cs_id, cfg);
}

static int lan9645x_qos_nl_frer_cs_cnt_get(void *priv, u16 cs_id,
					   struct mchp_frer_cnt *cnt)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_cs_cnt_get(frer, cs_id, cnt);
}

static int lan9645x_qos_nl_frer_cs_cnt_clear(void *priv, u16 cs_id)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_cs_cnt_clear(frer, cs_id);
}

static bool lan9645x_qos_nl_frer_ms_dev_ok(struct lan9645x *lan9645x,
					   struct net_device *dev)
{
	return netif_is_bridge_master(dev) ||
	       lan9645x_from_netdev(dev) == lan9645x;
}

static int lan9645x_qos_nl_frer_ms_alloc(void *priv, struct net_device *dev1,
					 struct net_device *dev2, u16 *ms_id_out)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	struct lan9645x *lan9645x = priv;

	if (!frer)
		return -ENODEV;
	if (dev1 && !lan9645x_qos_nl_frer_ms_dev_ok(lan9645x, dev1))
		return -EOPNOTSUPP;
	if (dev2 && !lan9645x_qos_nl_frer_ms_dev_ok(lan9645x, dev2))
		return -EOPNOTSUPP;

	return lan9645x_frer_ms_alloc(frer, dev1, dev2, ms_id_out);
}

static int lan9645x_qos_nl_frer_ms_free(void *priv, u16 ms_id)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_ms_free(frer, ms_id);
}

static int lan9645x_qos_nl_frer_ms_cfg_set(void *priv, struct net_device *dev,
					   u16 ms_id,
					   struct mchp_frer_stream_cfg *cfg)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	struct lan9645x *lan9645x = priv;

	if (!frer)
		return -ENODEV;
	if (!lan9645x_qos_nl_frer_ms_dev_ok(lan9645x, dev))
		return -EOPNOTSUPP;
	return lan9645x_frer_ms_cfg_set(frer, dev, ms_id, cfg);
}

static int lan9645x_qos_nl_frer_ms_cfg_get(void *priv, struct net_device *dev,
					   u16 ms_id,
					   struct mchp_frer_stream_cfg *cfg)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	struct lan9645x *lan9645x = priv;

	if (!frer)
		return -ENODEV;
	if (!lan9645x_qos_nl_frer_ms_dev_ok(lan9645x, dev))
		return -EOPNOTSUPP;
	return lan9645x_frer_ms_cfg_get(frer, dev, ms_id, cfg);
}

static int lan9645x_qos_nl_frer_ms_cnt_get(void *priv, struct net_device *dev,
					   u16 ms_id, struct mchp_frer_cnt *cnt)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	struct lan9645x *lan9645x = priv;

	if (!frer)
		return -ENODEV;
	if (!lan9645x_qos_nl_frer_ms_dev_ok(lan9645x, dev))
		return -EOPNOTSUPP;
	return lan9645x_frer_ms_cnt_get(frer, dev, ms_id, cnt);
}

static int lan9645x_qos_nl_frer_ms_cnt_clear(void *priv, struct net_device *dev,
					     u16 ms_id)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	struct lan9645x *lan9645x = priv;

	if (!frer)
		return -ENODEV;
	if (!lan9645x_qos_nl_frer_ms_dev_ok(lan9645x, dev))
		return -EOPNOTSUPP;
	return lan9645x_frer_ms_cnt_clear(frer, dev, ms_id);
}

static int lan9645x_qos_nl_frer_iflow_cfg_set(void *priv,
					      struct net_device *dev1,
					      struct net_device *dev2,
					      u16 isdx,
					      struct mchp_iflow_cfg *cfg)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	struct lan9645x *lan9645x = priv;

	if (!frer)
		return -ENODEV;
	if (dev1 && lan9645x_from_netdev(dev1) != lan9645x)
		return -EOPNOTSUPP;
	if (dev2 && lan9645x_from_netdev(dev2) != lan9645x)
		return -EOPNOTSUPP;
	return lan9645x_iflow_cfg_set(frer, dev1, dev2, isdx, cfg);
}

static int lan9645x_qos_nl_frer_iflow_cfg_get(void *priv, u16 isdx,
					      struct mchp_iflow_cfg *cfg,
					      u32 *dev1_ifindex_out,
					      u32 *dev2_ifindex_out)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	struct lan9645x *lan9645x = priv;
	unsigned long split_mask;
	int i = 0, err;
	u8 chip_port;

	if (!frer)
		return -ENODEV;

	err = lan9645x_iflow_cfg_get(frer, isdx, cfg);
	if (err)
		return err;

	/* Decode split_mask into ifindexes. Reading ->ifindex here is
	 * safe because the shared dispatcher calls us under rtnl.
	 */
	split_mask = cfg->frer.split_mask;
	for_each_set_bit(chip_port, &split_mask, 8) {
		struct net_device *dev = lan9645x_chipport_to_ndev(lan9645x,
								   chip_port);
		u32 ifindex = dev ? dev->ifindex : 0;

		if (i == 0)
			*dev1_ifindex_out = ifindex;
		else if (i == 1)
			*dev2_ifindex_out = ifindex;
		if (++i >= MCHP_FRER_MAX_PORTS)
			break;
	}
	return 0;
}

static int lan9645x_qos_nl_frer_vlan_cfg_set(void *priv, u16 vid,
					     const struct mchp_frer_vlan_cfg *cfg)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_vlan_cfg_set(frer, vid, cfg);
}

static int lan9645x_qos_nl_frer_vlan_cfg_get(void *priv, u16 vid,
					     struct mchp_frer_vlan_cfg *cfg)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_vlan_cfg_get(frer, vid, cfg);
}

static int lan9645x_qos_nl_frer_isdx_alloc(void *priv, u32 *isdx_out)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);
	int isdx;

	if (!frer)
		return -ENODEV;
	isdx = lan9645x_frer_isdx_alloc(frer);
	if (isdx < 0)
		return isdx;
	*isdx_out = isdx;
	return 0;
}

static int lan9645x_qos_nl_frer_isdx_free(void *priv, u32 isdx)
{
	struct lan9645x_nl_frer *frer = lan9645x_frer_from_priv(priv);

	if (!frer)
		return -ENODEV;
	return lan9645x_frer_isdx_free(frer, isdx);
}

static const struct mchp_qos_nl_ops lan9645x_qos_nl_ops = {
	.port_cfg_set = lan9645x_qos_nl_port_cfg_set,
	.port_cfg_get = lan9645x_qos_nl_port_cfg_get,
	.dscp_prio_dpl_set = lan9645x_qos_nl_dscp_prio_dpl_set,
	.dscp_prio_dpl_get = lan9645x_qos_nl_dscp_prio_dpl_get,
	.fp_port_conf_set = lan9645x_qos_nl_fp_port_conf_set,
	.fp_port_conf_get = lan9645x_qos_nl_fp_port_conf_get,
	.fp_port_status_get = lan9645x_qos_nl_fp_port_status_get,
	.frer_cs_cfg_set = lan9645x_qos_nl_frer_cs_cfg_set,
	.frer_cs_cfg_get = lan9645x_qos_nl_frer_cs_cfg_get,
	.frer_cs_cnt_get = lan9645x_qos_nl_frer_cs_cnt_get,
	.frer_cs_cnt_clear = lan9645x_qos_nl_frer_cs_cnt_clear,
	.frer_ms_alloc = lan9645x_qos_nl_frer_ms_alloc,
	.frer_ms_free = lan9645x_qos_nl_frer_ms_free,
	.frer_ms_cfg_set = lan9645x_qos_nl_frer_ms_cfg_set,
	.frer_ms_cfg_get = lan9645x_qos_nl_frer_ms_cfg_get,
	.frer_ms_cnt_get = lan9645x_qos_nl_frer_ms_cnt_get,
	.frer_ms_cnt_clear = lan9645x_qos_nl_frer_ms_cnt_clear,
	.frer_iflow_cfg_set = lan9645x_qos_nl_frer_iflow_cfg_set,
	.frer_iflow_cfg_get = lan9645x_qos_nl_frer_iflow_cfg_get,
	.frer_vlan_cfg_set = lan9645x_qos_nl_frer_vlan_cfg_set,
	.frer_vlan_cfg_get = lan9645x_qos_nl_frer_vlan_cfg_get,
	.frer_isdx_alloc = lan9645x_qos_nl_frer_isdx_alloc,
	.frer_isdx_free = lan9645x_qos_nl_frer_isdx_free,
};

int lan9645x_qos_chip_init(struct lan9645x *lan9645x)
{
	int err;

	err = mchp_qos_nl_register(lan9645x, lan9645x->dev->parent,
				   &lan9645x_qos_nl_ops);
	if (err)
		dev_err(lan9645x->dev,
			"mchp_qos_nl_register failed: %d\n", err);
	return err;
}

void lan9645x_qos_chip_uninit(struct lan9645x *lan9645x)
{
	mchp_qos_nl_unregister(lan9645x);
}
