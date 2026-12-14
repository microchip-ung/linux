// SPDX-License-Identifier: GPL-2.0+
/* Copyright (C) 2020 Microchip Technology Inc. */

#include <linux/netdevice.h>
#include "lan966x_main.h"
#include "../mchp_qos_nl.h"
#include "../mchp_ui_qos.h"

/* QOS */

static int lan966x_qos_nl_port_cfg_set(void *priv, struct net_device *dev,
				       struct mchp_qos_port_conf *cfg)
{
	struct lan966x *lan966x = priv;
	struct lan966x_port *port;

	if (!lan966x_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->lan966x != lan966x)
		return -EOPNOTSUPP;

	return lan966x_qos_port_conf_set(port, cfg);
}

static int lan966x_qos_nl_port_cfg_get(void *priv, struct net_device *dev,
				       struct mchp_qos_port_conf *cfg)
{
	struct lan966x *lan966x = priv;
	struct lan966x_port *port;

	if (!lan966x_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->lan966x != lan966x)
		return -EOPNOTSUPP;

	return lan966x_qos_port_conf_get(port, cfg);
}

static int lan966x_qos_nl_dscp_prio_dpl_set(void *priv, u8 dscp,
					    struct mchp_qos_dscp_prio_dpl *cfg)
{
	struct lan966x *lan966x = priv;

	return lan966x_qos_dscp_prio_dpl_set(lan966x, dscp, cfg);
}

static int lan966x_qos_nl_dscp_prio_dpl_get(void *priv, u8 dscp,
					    struct mchp_qos_dscp_prio_dpl *cfg)
{
	struct lan966x *lan966x = priv;

	return lan966x_qos_dscp_prio_dpl_get(lan966x, dscp, cfg);
}

/* FP (Frame Preemption) */

static int lan966x_qos_nl_fp_port_conf_set(void *priv, struct net_device *dev,
					   const struct mchp_qos_fp_port_conf *nl_conf)
{
	struct lan966x_fp_port_conf conf = {};
	struct lan966x *lan966x = priv;
	struct lan966x_port *port;

	if (!lan966x_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->lan966x != lan966x)
		return -EOPNOTSUPP;

	conf.admin_status = nl_conf->admin_status;
	conf.enable_tx = !!nl_conf->enable_tx;
	conf.verify_disable_tx = !!nl_conf->verify_disable_tx;
	conf.verify_time = nl_conf->verify_time;
	conf.add_frag_size = nl_conf->add_frag_size;

	return lan966x_fp_set(port, &conf);
}

static int lan966x_qos_nl_fp_port_conf_get(void *priv, struct net_device *dev,
					   struct mchp_qos_fp_port_conf *nl_conf)
{
	struct lan966x_fp_port_conf conf = {};
	struct lan966x *lan966x = priv;
	struct lan966x_port *port;
	int err;

	if (!lan966x_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->lan966x != lan966x)
		return -EOPNOTSUPP;

	err = lan966x_fp_get(port, &conf);
	if (err)
		return err;

	nl_conf->admin_status = conf.admin_status;
	nl_conf->enable_tx = conf.enable_tx;
	nl_conf->verify_disable_tx = conf.verify_disable_tx;
	nl_conf->verify_time = conf.verify_time;
	nl_conf->add_frag_size = conf.add_frag_size;
	return 0;
}

static int lan966x_qos_nl_fp_port_status_get(void *priv, struct net_device *dev,
					     struct mchp_qos_fp_port_status *status)
{
	struct lan966x *lan966x = priv;
	struct lan966x_port *port;

	if (!lan966x_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->lan966x != lan966x)
		return -EOPNOTSUPP;

	return lan966x_fp_status(port, status);
}

static struct lan966x_port *
lan966x_frer_port_from_dev(struct lan966x *lan966x, struct net_device *dev)
{
	struct lan966x_port *port;

	if (!lan966x_netdevice_check(dev))
		return NULL;
	port = netdev_priv(dev);
	if (port->lan966x != lan966x)
		return NULL;
	return port;
}

static int lan966x_qos_nl_frer_cs_cfg_set(void *priv, u16 cs_id,
					  const struct mchp_frer_stream_cfg *cfg)
{
	return lan966x_frer_cs_cfg_set(priv, cs_id, cfg);
}

static int lan966x_qos_nl_frer_cs_cfg_get(void *priv, u16 cs_id,
					  struct mchp_frer_stream_cfg *cfg)
{
	return lan966x_frer_cs_cfg_get(priv, cs_id, cfg);
}

static int lan966x_qos_nl_frer_cs_cnt_get(void *priv, u16 cs_id,
					  struct mchp_frer_cnt *cnt)
{
	return lan966x_frer_cs_cnt_get(priv, cs_id, cnt);
}

static int lan966x_qos_nl_frer_cs_cnt_clear(void *priv, u16 cs_id)
{
	return lan966x_frer_cs_cnt_clear(priv, cs_id);
}

static int lan966x_qos_nl_frer_ms_alloc(void *priv, struct net_device *dev1,
					struct net_device *dev2,
					u16 *ms_id_out)
{
	struct lan966x *lan966x = priv;
	struct lan966x_port *p;
	u8 port_mask = 0;

	if (!dev1)
		return -EINVAL;
	p = lan966x_frer_port_from_dev(lan966x, dev1);
	if (!p)
		return -EOPNOTSUPP;
	port_mask |= BIT(p->chip_port);

	if (dev2) {
		p = lan966x_frer_port_from_dev(lan966x, dev2);
		if (!p)
			return -EOPNOTSUPP;
		port_mask |= BIT(p->chip_port);
	}

	return lan966x_frer_ms_alloc(lan966x, port_mask, ms_id_out);
}

static int lan966x_qos_nl_frer_ms_free(void *priv, u16 ms_id)
{
	return lan966x_frer_ms_free(priv, ms_id);
}

static int lan966x_qos_nl_frer_ms_cfg_set(void *priv, struct net_device *dev,
					  u16 ms_id,
					  struct mchp_frer_stream_cfg *cfg)
{
	struct lan966x_port *p = lan966x_frer_port_from_dev(priv, dev);

	if (!p)
		return -EOPNOTSUPP;
	return lan966x_frer_ms_cfg_set(p, ms_id, cfg);
}

static int lan966x_qos_nl_frer_ms_cfg_get(void *priv, struct net_device *dev,
					  u16 ms_id,
					  struct mchp_frer_stream_cfg *cfg)
{
	struct lan966x_port *p = lan966x_frer_port_from_dev(priv, dev);

	if (!p)
		return -EOPNOTSUPP;
	return lan966x_frer_ms_cfg_get(p, ms_id, cfg);
}

static int lan966x_qos_nl_frer_ms_cnt_get(void *priv, struct net_device *dev,
					  u16 ms_id, struct mchp_frer_cnt *cnt)
{
	struct lan966x_port *p = lan966x_frer_port_from_dev(priv, dev);

	if (!p)
		return -EOPNOTSUPP;
	return lan966x_frer_ms_cnt_get(p, ms_id, cnt);
}

static int lan966x_qos_nl_frer_ms_cnt_clear(void *priv, struct net_device *dev,
					    u16 ms_id)
{
	struct lan966x_port *p = lan966x_frer_port_from_dev(priv, dev);

	if (!p)
		return -EOPNOTSUPP;
	return lan966x_frer_ms_cnt_clear(p, ms_id);
}

static int lan966x_qos_nl_frer_iflow_cfg_set(void *priv,
					     struct net_device *dev1,
					     struct net_device *dev2,
					     u16 isdx,
					     struct mchp_iflow_cfg *cfg)
{
	struct lan966x *lan966x = priv;
	u8 split_mask = 0;

	/* lan966x's iflow config derives split_mask from DEV1/DEV2 rather
	 * than taking it directly out of the cfg blob. Merge them in here.
	 */
	if (dev1) {
		struct lan966x_port *p = lan966x_frer_port_from_dev(lan966x, dev1);

		if (!p)
			return -EOPNOTSUPP;
		split_mask |= BIT(p->chip_port);
	}
	if (dev2) {
		struct lan966x_port *p = lan966x_frer_port_from_dev(lan966x, dev2);

		if (!p)
			return -EOPNOTSUPP;
		split_mask |= BIT(p->chip_port);
	}
	cfg->frer.split_mask = split_mask;

	return lan966x_iflow_cfg_set(lan966x, isdx, cfg);
}

static int lan966x_qos_nl_frer_iflow_cfg_get(void *priv, u16 isdx,
					     struct mchp_iflow_cfg *cfg,
					     u32 *dev1_ifindex_out,
					     u32 *dev2_ifindex_out)
{
	struct lan966x *lan966x = priv;
	unsigned long split_mask;
	int err, i = 0;
	u8 chip_port;

	err = lan966x_iflow_cfg_get(lan966x, isdx, cfg);
	if (err)
		return err;

	/* Backend runs under rtnl; read ->ifindex here and return it as
	 * a plain u32 so the dispatcher can drop rtnl before building
	 * the reply.
	 */
	split_mask = cfg->frer.split_mask;
	for_each_set_bit(chip_port, &split_mask, 8) {
		struct net_device *dev = lan966x->ports[chip_port]->dev;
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

static int lan966x_qos_nl_frer_vlan_cfg_set(void *priv, u16 vid,
					    const struct mchp_frer_vlan_cfg *cfg)
{
	return lan966x_frer_vlan_cfg_set(priv, vid, cfg);
}

static int lan966x_qos_nl_frer_vlan_cfg_get(void *priv, u16 vid,
					    struct mchp_frer_vlan_cfg *cfg)
{
	return lan966x_frer_vlan_cfg_get(priv, vid, cfg);
}

static const struct mchp_qos_nl_ops lan966x_qos_nl_ops = {
	.port_cfg_set = lan966x_qos_nl_port_cfg_set,
	.port_cfg_get = lan966x_qos_nl_port_cfg_get,
	.dscp_prio_dpl_set = lan966x_qos_nl_dscp_prio_dpl_set,
	.dscp_prio_dpl_get = lan966x_qos_nl_dscp_prio_dpl_get,
	.fp_port_conf_set = lan966x_qos_nl_fp_port_conf_set,
	.fp_port_conf_get = lan966x_qos_nl_fp_port_conf_get,
	.fp_port_status_get = lan966x_qos_nl_fp_port_status_get,
	.frer_cs_cfg_set = lan966x_qos_nl_frer_cs_cfg_set,
	.frer_cs_cfg_get = lan966x_qos_nl_frer_cs_cfg_get,
	.frer_cs_cnt_get = lan966x_qos_nl_frer_cs_cnt_get,
	.frer_cs_cnt_clear = lan966x_qos_nl_frer_cs_cnt_clear,
	.frer_ms_alloc = lan966x_qos_nl_frer_ms_alloc,
	.frer_ms_free = lan966x_qos_nl_frer_ms_free,
	.frer_ms_cfg_set = lan966x_qos_nl_frer_ms_cfg_set,
	.frer_ms_cfg_get = lan966x_qos_nl_frer_ms_cfg_get,
	.frer_ms_cnt_get = lan966x_qos_nl_frer_ms_cnt_get,
	.frer_ms_cnt_clear = lan966x_qos_nl_frer_ms_cnt_clear,
	.frer_iflow_cfg_set = lan966x_qos_nl_frer_iflow_cfg_set,
	.frer_iflow_cfg_get = lan966x_qos_nl_frer_iflow_cfg_get,
	.frer_vlan_cfg_set = lan966x_qos_nl_frer_vlan_cfg_set,
	.frer_vlan_cfg_get = lan966x_qos_nl_frer_vlan_cfg_get,
	/* lan966x doesn't implement isdx_alloc/free; left NULL */
};

int lan966x_netlink_qos_init(struct lan966x *lan966x)
{
	int err;

	err = mchp_qos_nl_register(lan966x, lan966x->dev, &lan966x_qos_nl_ops);
	if (err)
		dev_err(lan966x->dev,
			"mchp_qos_nl_register failed: %d\n", err);
	return err;
}

void lan966x_netlink_qos_uninit(struct lan966x *lan966x)
{
	mchp_qos_nl_unregister(lan966x);
}
