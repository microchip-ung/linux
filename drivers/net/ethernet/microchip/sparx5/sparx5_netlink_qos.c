// SPDX-License-Identifier: GPL-2.0+
/* Copyright (C) 2020 Microchip Technology Inc. */

#include <linux/netdevice.h>
#include "sparx5_main.h"
#include "sparx5_qos.h"
#include "../mchp_qos_nl.h"
#include "../mchp_ui_qos.h"

/* QOS */

static int sparx5_qos_nl_port_cfg_set(void *priv, struct net_device *dev,
				      struct mchp_qos_port_conf *cfg)
{
	struct sparx5 *sparx5 = priv;
	struct sparx5_port *port;

	if (!sparx5_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->sparx5 != sparx5)
		return -EOPNOTSUPP;

	return sparx5_qos_port_conf_set(port, cfg);
}

static int sparx5_qos_nl_port_cfg_get(void *priv, struct net_device *dev,
				      struct mchp_qos_port_conf *cfg)
{
	struct sparx5 *sparx5 = priv;
	struct sparx5_port *port;

	if (!sparx5_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->sparx5 != sparx5)
		return -EOPNOTSUPP;

	return sparx5_qos_port_conf_get(port, cfg);
}

/* FP (Frame Preemption) */

static int sparx5_qos_nl_fp_port_conf_set(void *priv, struct net_device *dev,
					  const struct mchp_qos_fp_port_conf *nl_conf)
{
	struct sparx5_fp_port_conf conf = {};
	struct sparx5 *sparx5 = priv;
	struct sparx5_port *port;

	if (!sparx5_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->sparx5 != sparx5)
		return -EOPNOTSUPP;

	conf.admin_status = nl_conf->admin_status;
	conf.enable_tx = !!nl_conf->enable_tx;
	conf.verify_disable_tx = !!nl_conf->verify_disable_tx;
	conf.verify_time = nl_conf->verify_time;
	conf.add_frag_size = nl_conf->add_frag_size;

	return sparx5_fp_set(port, &conf);
}

static int sparx5_qos_nl_fp_port_conf_get(void *priv, struct net_device *dev,
					  struct mchp_qos_fp_port_conf *nl_conf)
{
	struct sparx5_fp_port_conf conf = {};
	struct sparx5 *sparx5 = priv;
	struct sparx5_port *port;
	int err;

	if (!sparx5_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->sparx5 != sparx5)
		return -EOPNOTSUPP;

	err = sparx5_fp_get(port, &conf);
	if (err)
		return err;

	nl_conf->admin_status = conf.admin_status;
	nl_conf->enable_tx = conf.enable_tx;
	nl_conf->verify_disable_tx = conf.verify_disable_tx;
	nl_conf->verify_time = conf.verify_time;
	nl_conf->add_frag_size = conf.add_frag_size;
	return 0;
}

static int sparx5_qos_nl_fp_port_status_get(void *priv, struct net_device *dev,
					    struct mchp_qos_fp_port_status *status)
{
	struct sparx5 *sparx5 = priv;
	struct sparx5_port *port;

	if (!sparx5_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->sparx5 != sparx5)
		return -EOPNOTSUPP;

	return sparx5_fp_status(port, status);
}

/* FRER */

static DEFINE_MUTEX(sparx5_frer_owner_lock);
static struct sparx5 *sparx5_frer_owner;

static bool sparx5_frer_wire_bool(const bool *b)
{
	u8 v;

	memcpy(&v, b, sizeof(v));
	return v;
}

static void sparx5_frer_wire_stream_cfg(struct mchp_frer_stream_cfg *cfg)
{
	cfg->enable = sparx5_frer_wire_bool(&cfg->enable);
	cfg->take_no_seq = sparx5_frer_wire_bool(&cfg->take_no_seq);
}

static int sparx5_frer_portno(struct sparx5 *sparx5, struct net_device *dev,
			      u8 *portno)
{
	struct sparx5_port *port;

	if (!sparx5_netdevice_check(dev))
		return -EOPNOTSUPP;
	port = netdev_priv(dev);
	if (port->sparx5 != sparx5)
		return -EOPNOTSUPP;

	*portno = port->portno;

	return 0;
}

static int sparx5_frer_ms_slot(struct sparx5 *sparx5, struct net_device *dev,
			       u16 ms_id)
{
	u8 portno;
	int err;

	err = sparx5_frer_portno(sparx5, dev, &portno);
	if (err)
		return err;

	return sparx5_frer_ms_check(sparx5, portno, ms_id);
}

static int sparx5_qos_nl_frer_cs_cfg_set(void *priv, u16 cs_id,
					 const struct mchp_frer_stream_cfg *cfg)
{
	struct mchp_frer_stream_cfg c = *cfg;

	sparx5_frer_wire_stream_cfg(&c);

	return sparx5_frer_cs_cfg_set(priv, cs_id, &c);
}

static int sparx5_qos_nl_frer_cs_cfg_get(void *priv, u16 cs_id,
					 struct mchp_frer_stream_cfg *cfg)
{
	return sparx5_frer_cs_cfg_get(priv, cs_id, cfg);
}

static int sparx5_qos_nl_frer_cs_cnt_get(void *priv, u16 cs_id,
					 struct mchp_frer_cnt *cnt)
{
	return sparx5_frer_cs_cnt_get(priv, cs_id, cnt);
}

static int sparx5_qos_nl_frer_cs_cnt_clear(void *priv, u16 cs_id)
{
	return sparx5_frer_cs_cnt_clear(priv, cs_id);
}

static int sparx5_qos_nl_frer_ms_alloc(void *priv, struct net_device *dev1,
				       struct net_device *dev2, u16 *ms_id_out)
{
	DECLARE_BITMAP(port_mask, SPX5_PORTS) = {};
	struct sparx5 *sparx5 = priv;
	u8 portno;
	int err;

	err = sparx5_frer_portno(sparx5, dev1, &portno);
	if (err)
		return err;
	set_bit(portno, port_mask);

	if (dev2) {
		err = sparx5_frer_portno(sparx5, dev2, &portno);
		if (err)
			return err;
		set_bit(portno, port_mask);
	}

	return sparx5_frer_ms_alloc(sparx5, port_mask, ms_id_out);
}

static int sparx5_qos_nl_frer_ms_free(void *priv, u16 ms_id)
{
	return sparx5_frer_ms_free(priv, ms_id);
}

static int sparx5_qos_nl_frer_ms_cfg_set(void *priv, struct net_device *dev,
					 u16 ms_id,
					 struct mchp_frer_stream_cfg *cfg)
{
	int slot;

	slot = sparx5_frer_ms_slot(priv, dev, ms_id);
	if (slot < 0)
		return slot;

	sparx5_frer_wire_stream_cfg(cfg);

	return sparx5_frer_ms_cfg_set(priv, ms_id + slot, cfg);
}

static int sparx5_qos_nl_frer_ms_cfg_get(void *priv, struct net_device *dev,
					 u16 ms_id,
					 struct mchp_frer_stream_cfg *cfg)
{
	int slot;

	slot = sparx5_frer_ms_slot(priv, dev, ms_id);
	if (slot < 0)
		return slot;

	return sparx5_frer_ms_cfg_get(priv, ms_id + slot, cfg);
}

static int sparx5_qos_nl_frer_ms_cnt_get(void *priv, struct net_device *dev,
					 u16 ms_id, struct mchp_frer_cnt *cnt)
{
	int slot;

	slot = sparx5_frer_ms_slot(priv, dev, ms_id);
	if (slot < 0)
		return slot;

	return sparx5_frer_ms_cnt_get(priv, ms_id + slot, cnt);
}

static int sparx5_qos_nl_frer_ms_cnt_clear(void *priv, struct net_device *dev,
					   u16 ms_id)
{
	int slot;

	slot = sparx5_frer_ms_slot(priv, dev, ms_id);
	if (slot < 0)
		return slot;

	return sparx5_frer_ms_cnt_clear(priv, ms_id + slot);
}

static int sparx5_qos_nl_frer_iflow_cfg_set(void *priv,
					    struct net_device *dev1,
					    struct net_device *dev2, u16 isdx,
					    struct mchp_iflow_cfg *cfg)
{
	DECLARE_BITMAP(ports, SPX5_PORTS) = {};
	struct sparx5 *sparx5 = priv;
	u8 portno;
	int err;

	cfg->frer.ms_enable = sparx5_frer_wire_bool(&cfg->frer.ms_enable);
	cfg->frer.generation = sparx5_frer_wire_bool(&cfg->frer.generation);
	cfg->frer.pop = sparx5_frer_wire_bool(&cfg->frer.pop);

	if (dev1) {
		err = sparx5_frer_portno(sparx5, dev1, &portno);
		if (err)
			return err;
		set_bit(portno, ports);
	}

	if (dev2) {
		err = sparx5_frer_portno(sparx5, dev2, &portno);
		if (err)
			return err;
		set_bit(portno, ports);
	}

	cfg->frer.split_mask = bitmap_get_value8(ports, 0) |
			       (bitmap_get_value8(ports, 8) << 8);

	return sparx5_frer_iflow_cfg_set(sparx5, isdx, cfg, ports);
}

static int sparx5_qos_nl_frer_iflow_cfg_get(void *priv, u16 isdx,
					    struct mchp_iflow_cfg *cfg,
					    u32 *dev1_ifindex_out,
					    u32 *dev2_ifindex_out)
{
	DECLARE_BITMAP(ports, SPX5_PORTS) = {};
	u32 ifindex[MCHP_FRER_MAX_PORTS] = {};
	struct sparx5 *sparx5 = priv;
	int nports = 0, err;
	u8 portno;

	err = sparx5_frer_iflow_cfg_get(sparx5, isdx, cfg, ports);
	if (err)
		return err;

	for_each_set_bit(portno, ports, SPX5_PORTS) {
		if (portno < ARRAY_SIZE(sparx5->ports) && sparx5->ports[portno])
			ifindex[nports] = sparx5->ports[portno]->ndev->ifindex;
		if (++nports >= MCHP_FRER_MAX_PORTS)
			break;
	}

	*dev1_ifindex_out = ifindex[0];
	*dev2_ifindex_out = ifindex[1];

	return 0;
}

static int sparx5_qos_nl_frer_vlan_cfg_set(void *priv, u16 vid,
					   const struct mchp_frer_vlan_cfg *cfg)
{
	struct mchp_frer_vlan_cfg c = *cfg;

	c.flood_disable = sparx5_frer_wire_bool(&c.flood_disable);
	c.learn_disable = sparx5_frer_wire_bool(&c.learn_disable);

	return sparx5_frer_vlan_cfg_set(priv, vid, &c);
}

static int sparx5_qos_nl_frer_vlan_cfg_get(void *priv, u16 vid,
					   struct mchp_frer_vlan_cfg *cfg)
{
	return sparx5_frer_vlan_cfg_get(priv, vid, cfg);
}

static int sparx5_qos_nl_frer_isdx_alloc(void *priv, u32 *isdx_out)
{
	u16 isdx;
	int err;

	err = sparx5_frer_isdx_alloc(priv, &isdx);
	if (err)
		return err;

	*isdx_out = isdx;

	return 0;
}

static int sparx5_qos_nl_frer_isdx_free(void *priv, u32 isdx)
{
	if (isdx > U16_MAX)
		return -ERANGE;

	return sparx5_frer_isdx_free(priv, isdx);
}

static const struct mchp_qos_nl_ops sparx5_qos_nl_frer_ops = {
	.port_cfg_set = sparx5_qos_nl_port_cfg_set,
	.port_cfg_get = sparx5_qos_nl_port_cfg_get,
	.fp_port_conf_set = sparx5_qos_nl_fp_port_conf_set,
	.fp_port_conf_get = sparx5_qos_nl_fp_port_conf_get,
	.fp_port_status_get = sparx5_qos_nl_fp_port_status_get,
	.frer_cs_cfg_set = sparx5_qos_nl_frer_cs_cfg_set,
	.frer_cs_cfg_get = sparx5_qos_nl_frer_cs_cfg_get,
	.frer_cs_cnt_get = sparx5_qos_nl_frer_cs_cnt_get,
	.frer_cs_cnt_clear = sparx5_qos_nl_frer_cs_cnt_clear,
	.frer_ms_alloc = sparx5_qos_nl_frer_ms_alloc,
	.frer_ms_free = sparx5_qos_nl_frer_ms_free,
	.frer_ms_cfg_set = sparx5_qos_nl_frer_ms_cfg_set,
	.frer_ms_cfg_get = sparx5_qos_nl_frer_ms_cfg_get,
	.frer_ms_cnt_get = sparx5_qos_nl_frer_ms_cnt_get,
	.frer_ms_cnt_clear = sparx5_qos_nl_frer_ms_cnt_clear,
	.frer_iflow_cfg_set = sparx5_qos_nl_frer_iflow_cfg_set,
	.frer_iflow_cfg_get = sparx5_qos_nl_frer_iflow_cfg_get,
	.frer_vlan_cfg_set = sparx5_qos_nl_frer_vlan_cfg_set,
	.frer_vlan_cfg_get = sparx5_qos_nl_frer_vlan_cfg_get,
	.frer_isdx_alloc = sparx5_qos_nl_frer_isdx_alloc,
	.frer_isdx_free = sparx5_qos_nl_frer_isdx_free,
};

static const struct mchp_qos_nl_ops sparx5_qos_nl_ops = {
	.port_cfg_set = sparx5_qos_nl_port_cfg_set,
	.port_cfg_get = sparx5_qos_nl_port_cfg_get,
	/* DSCP ops not implemented on sparx5 */
	.fp_port_conf_set = sparx5_qos_nl_fp_port_conf_set,
	.fp_port_conf_get = sparx5_qos_nl_fp_port_conf_get,
	.fp_port_status_get = sparx5_qos_nl_fp_port_status_get,
};

int sparx5_netlink_qos_init(struct sparx5 *sparx5)
{
	const struct mchp_qos_nl_ops *ops = &sparx5_qos_nl_ops;
	int err;

	mutex_lock(&sparx5_frer_owner_lock);

	if (sparx5_has_feature(sparx5, SPX5_FEATURE_FRER)) {
		if (!sparx5_frer_owner) {
			WRITE_ONCE(sparx5_frer_owner, sparx5);
			ops = &sparx5_qos_nl_frer_ops;
		} else {
			dev_warn(sparx5->dev,
				 "FRER is served by %s, not by this instance\n",
				 dev_name(sparx5_frer_owner->dev));
		}
	}

	err = mchp_qos_nl_register(sparx5, sparx5->dev, ops);
	if (err) {
		if (sparx5_frer_owner == sparx5)
			WRITE_ONCE(sparx5_frer_owner, NULL);
		dev_err(sparx5->dev,
			"mchp_qos_nl_register failed: %d\n", err);
	}

	mutex_unlock(&sparx5_frer_owner_lock);

	return err;
}

void sparx5_netlink_qos_uninit(struct sparx5 *sparx5)
{
	mutex_lock(&sparx5_frer_owner_lock);

	mchp_qos_nl_unregister(sparx5);

	if (sparx5_frer_owner == sparx5) {
		sparx5_frer_release_all(sparx5);
		WRITE_ONCE(sparx5_frer_owner, NULL);
	}

	mutex_unlock(&sparx5_frer_owner_lock);
}

void sparx5_netlink_frer_update_stats(struct sparx5 *sparx5)
{
	if (READ_ONCE(sparx5_frer_owner) == sparx5)
		sparx5_frer_update_stats(sparx5);
}
