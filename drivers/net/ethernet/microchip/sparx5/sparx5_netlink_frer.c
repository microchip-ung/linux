// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2026 Microchip Technology Inc. and its subsidiaries.
 */

#include <net/genetlink.h>
#include <linux/netdevice.h>
#include <net/net_namespace.h>
#include <net/sock.h>
#include "sparx5_main.h"
#include "../mchp_ui_qos.h"

#undef MCHP_FRER_NETLINK
#define MCHP_FRER_NETLINK "mchp_frer_spx5"

static DEFINE_MUTEX(sparx5_frer_owner_lock);

static struct sparx5 *local_sparx5;
static struct genl_family sparx5_frer_genl_family;

static struct nla_policy sparx5_frer_genl_policy[MCHP_FRER_ATTR_END] = {
	[MCHP_FRER_ATTR_NONE] = { .type = NLA_UNSPEC },
	[MCHP_FRER_ATTR_ID] = { .type = NLA_U32 },
	[MCHP_FRER_ATTR_DEV1] = { .type = NLA_U32 },
	[MCHP_FRER_ATTR_DEV2] = { .type = NLA_U32 },
	[MCHP_FRER_ATTR_STREAM_CFG] =
		NLA_POLICY_EXACT_LEN(sizeof(struct mchp_frer_stream_cfg)),
	[MCHP_FRER_ATTR_STREAM_CNT] =
		NLA_POLICY_EXACT_LEN(sizeof(struct mchp_frer_cnt)),
	[MCHP_FRER_ATTR_IFLOW_CFG] =
		NLA_POLICY_EXACT_LEN(sizeof(struct mchp_frer_iflow_cfg)),
	[MCHP_FRER_ATTR_VLAN_CFG] =
		NLA_POLICY_EXACT_LEN(sizeof(struct mchp_frer_vlan_cfg)),
};

static_assert(sizeof(struct mchp_frer_stream_cfg) == 16);
static_assert(sizeof(struct mchp_frer_cnt) == 56);
static_assert(sizeof(struct mchp_frer_iflow_cfg) == 8);
static_assert(sizeof(struct mchp_frer_vlan_cfg) == 2);

/* Read a wire bool as a u8: userspace can send any byte, and the compiler
 * drops "b = !!b" on a bool.
 */
static bool frer_wire_bool(const bool *b)
{
	u8 v;

	memcpy(&v, b, sizeof(v));
	return v;
}

static void frer_wire_stream_cfg(struct mchp_frer_stream_cfg *cfg)
{
	cfg->enable = frer_wire_bool(&cfg->enable);
	cfg->take_no_seq = frer_wire_bool(&cfg->take_no_seq);
}

/* Also name the attribute, for clients without a spec such as qos-utils. */
#define frer_attr_miss(info, attr)					\
	do {								\
		struct netlink_ext_ack *_extack = (info)->extack;	\
		NL_SET_ERR_ATTR_MISS(_extack, NULL, (attr));		\
		NL_SET_ERR_MSG_MOD(_extack,				\
				   "missing attribute: " #attr);	\
	} while (0)

/* Ids are u32 on the wire but u16 in hardware; reject rather than truncate. */
static int frer_get_id(struct genl_info *info, u16 *id)
{
	u32 val;

	if (!info->attrs[MCHP_FRER_ATTR_ID]) {
		frer_attr_miss(info, MCHP_FRER_ATTR_ID);
		return -EINVAL;
	}

	val = nla_get_u32(info->attrs[MCHP_FRER_ATTR_ID]);
	if (val > U16_MAX) {
		NL_SET_ERR_MSG_MOD(info->extack, "id out of range");
		return -ERANGE;
	}

	*id = val;

	return 0;
}

/* Resolve an ifindex to a port of the instance serving the family. */
static int frer_get_portno(struct genl_info *info, u32 ifindex, u8 *portno)
{
	struct sparx5_port *port;
	struct net_device *dev;
	int err = 0;

	rcu_read_lock();

	dev = dev_get_by_index_rcu(genl_info_net(info), ifindex);
	if (!sparx5_netdevice_check(dev)) {
		NL_SET_ERR_MSG_MOD(info->extack,
				   "interface is not a sparx5 switch port");
		err = -EOPNOTSUPP;
		goto out;
	}

	port = netdev_priv(dev);
	if (port->sparx5 != local_sparx5) {
		NL_SET_ERR_MSG_MOD(info->extack,
				   "interface belongs to a different switch instance");
		err = -ENODEV;
		goto out;
	}

	*portno = port->portno;

out:
	rcu_read_unlock();

	return err;
}

static int sparx5_frer_genl_cs_cfg_set(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct mchp_frer_stream_cfg cfg = {};
	u16 cs_id;
	int err;

	err = frer_get_id(info, &cs_id);
	if (err)
		return err;
	if (!info->attrs[MCHP_FRER_ATTR_STREAM_CFG]) {
		frer_attr_miss(info, MCHP_FRER_ATTR_STREAM_CFG);
		return -EINVAL;
	}

	nla_memcpy(&cfg, info->attrs[MCHP_FRER_ATTR_STREAM_CFG], sizeof(cfg));
	frer_wire_stream_cfg(&cfg);

	err = sparx5_frer_cs_cfg_set(local_sparx5, cs_id, &cfg);
	if (err)
		NL_SET_ERR_MSG_FMT_MOD(info->extack,
				       "compound stream %u rejected: bad id, history or reset time",
				       cs_id);

	return err;
}

static int sparx5_frer_genl_cs_cfg_get(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct mchp_frer_stream_cfg cfg = {};
	struct sk_buff *msg;
	u16 cs_id;
	void *hdr;
	int err;

	err = frer_get_id(info, &cs_id);
	if (err)
		return err;

	err = sparx5_frer_cs_cfg_get(local_sparx5, cs_id, &cfg);
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_CS_CFG_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put(msg, MCHP_FRER_ATTR_STREAM_CFG, sizeof(cfg), &cfg)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
	return err;
}

static int sparx5_frer_genl_cs_cnt_get(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct mchp_frer_cnt cnt = {};
	struct sk_buff *msg;
	u16 cs_id;
	void *hdr;
	int err;

	err = frer_get_id(info, &cs_id);
	if (err)
		return err;

	err = sparx5_frer_cs_cnt_get(local_sparx5, cs_id, &cnt);
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_CS_CNT_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put(msg, MCHP_FRER_ATTR_STREAM_CNT, sizeof(cnt), &cnt)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
	return err;
}

static int sparx5_frer_genl_cs_cnt_clr(struct sk_buff *skb,
				       struct genl_info *info)
{
	u16 cs_id;
	int err;

	err = frer_get_id(info, &cs_id);
	if (err)
		return err;

	err = sparx5_frer_cs_cnt_clear(local_sparx5, cs_id);
	if (err)
		NL_SET_ERR_MSG_FMT_MOD(info->extack,
				       "no compound stream %u on this chip",
				       cs_id);

	return err;
}

static int sparx5_frer_genl_ms_alloc(struct sk_buff *skb,
				     struct genl_info *info)
{
	DECLARE_BITMAP(port_mask, SPX5_PORTS) = {};
	struct sk_buff *msg;
	u32 ifindex;
	u16 ms_id;
	void *hdr;
	u8 portno;
	int err;

	if (!info->attrs[MCHP_FRER_ATTR_DEV1]) {
		frer_attr_miss(info, MCHP_FRER_ATTR_DEV1);
		return -EINVAL;
	}

	ifindex = nla_get_u32(info->attrs[MCHP_FRER_ATTR_DEV1]);
	err = frer_get_portno(info, ifindex, &portno);
	if (err)
		return err;

	set_bit(portno, port_mask);

	if (info->attrs[MCHP_FRER_ATTR_DEV2]) {
		ifindex = nla_get_u32(info->attrs[MCHP_FRER_ATTR_DEV2]);
		if (ifindex) {
			err = frer_get_portno(info, ifindex, &portno);
			if (err)
				return err;
			set_bit(portno, port_mask);
		}
	}

	err = sparx5_frer_ms_alloc(local_sparx5, port_mask, &ms_id);
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		err = -ENOMEM;
		goto err_free_ms;
	}

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_MS_ALLOC);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put_u32(msg, MCHP_FRER_ATTR_ID, ms_id)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);

	/* genlmsg_reply() frees @msg even on failure. */
	err = genlmsg_reply(msg, info);
	if (err)
		goto err_free_ms;

	return 0;

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
err_free_ms:
	/* Userspace never learned the block, so it cannot free it. */
	sparx5_frer_ms_free(local_sparx5, ms_id);

	return err;
}

static int sparx5_frer_genl_ms_free(struct sk_buff *skb,
				    struct genl_info *info)
{
	u16 ms_id;
	int err;

	err = frer_get_id(info, &ms_id);
	if (err)
		return err;

	err = sparx5_frer_ms_free(local_sparx5, ms_id);
	if (err == -EBUSY)
		NL_SET_ERR_MSG_FMT_MOD(info->extack,
				       "member stream %u is still used by an ingress flow",
				       ms_id);
	else if (err)
		NL_SET_ERR_MSG_FMT_MOD(info->extack,
				       "member stream %u is not an allocated block base",
				       ms_id);

	return err;
}

/* Return DEV1's slot in the member block at @ms_id. */
static int sparx5_frer_ms_resolve(struct genl_info *info, u16 ms_id)
{
	u32 ifindex;
	u8 portno;
	int err;

	if (!info->attrs[MCHP_FRER_ATTR_DEV1]) {
		frer_attr_miss(info, MCHP_FRER_ATTR_DEV1);
		return -EINVAL;
	}

	ifindex = nla_get_u32(info->attrs[MCHP_FRER_ATTR_DEV1]);
	err = frer_get_portno(info, ifindex, &portno);
	if (err)
		return err;

	return sparx5_frer_ms_check(local_sparx5, portno, ms_id);
}

static int sparx5_frer_genl_ms_cfg_set(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct mchp_frer_stream_cfg cfg = {};
	int slot, err;
	u16 ms_id;

	err = frer_get_id(info, &ms_id);
	if (err)
		return err;

	if (!info->attrs[MCHP_FRER_ATTR_STREAM_CFG]) {
		frer_attr_miss(info, MCHP_FRER_ATTR_STREAM_CFG);
		return -EINVAL;
	}

	slot = sparx5_frer_ms_resolve(info, ms_id);
	if (slot < 0)
		return slot;

	nla_memcpy(&cfg, info->attrs[MCHP_FRER_ATTR_STREAM_CFG], sizeof(cfg));
	frer_wire_stream_cfg(&cfg);

	return sparx5_frer_ms_cfg_set(local_sparx5, ms_id + slot, &cfg);
}

static int sparx5_frer_genl_ms_cfg_get(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct mchp_frer_stream_cfg cfg = {};
	struct sk_buff *msg;
	int slot, err;
	u16 ms_id;
	void *hdr;

	err = frer_get_id(info, &ms_id);
	if (err)
		return err;

	slot = sparx5_frer_ms_resolve(info, ms_id);
	if (slot < 0)
		return slot;

	err = sparx5_frer_ms_cfg_get(local_sparx5, ms_id + slot, &cfg);
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_MS_CFG_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put(msg, MCHP_FRER_ATTR_STREAM_CFG, sizeof(cfg), &cfg)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
	return err;
}

static int sparx5_frer_genl_ms_cnt_get(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct mchp_frer_cnt cnt = {};
	struct sk_buff *msg;
	int slot, err;
	u16 ms_id;
	void *hdr;

	err = frer_get_id(info, &ms_id);
	if (err)
		return err;

	slot = sparx5_frer_ms_resolve(info, ms_id);
	if (slot < 0)
		return slot;

	err = sparx5_frer_ms_cnt_get(local_sparx5, ms_id + slot, &cnt);
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_MS_CNT_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put(msg, MCHP_FRER_ATTR_STREAM_CNT, sizeof(cnt), &cnt)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
	return err;
}

static int sparx5_frer_genl_ms_cnt_clr(struct sk_buff *skb,
				       struct genl_info *info)
{
	int slot, err;
	u16 ms_id;

	err = frer_get_id(info, &ms_id);
	if (err)
		return err;

	slot = sparx5_frer_ms_resolve(info, ms_id);
	if (slot < 0)
		return slot;

	return sparx5_frer_ms_cnt_clear(local_sparx5, ms_id + slot);
}

static int sparx5_frer_genl_iflow_cfg_set(struct sk_buff *skb,
					  struct genl_info *info)
{
	DECLARE_BITMAP(ports, SPX5_PORTS) = {};
	struct mchp_iflow_cfg cfg = {};
	u32 ifindex;
	u8 portno;
	int err;
	u16 id;

	err = frer_get_id(info, &id);
	if (err)
		return err;

	if (!info->attrs[MCHP_FRER_ATTR_IFLOW_CFG]) {
		frer_attr_miss(info, MCHP_FRER_ATTR_IFLOW_CFG);
		return -EINVAL;
	}

	nla_memcpy(&cfg, info->attrs[MCHP_FRER_ATTR_IFLOW_CFG], sizeof(cfg));
	cfg.frer.ms_enable = frer_wire_bool(&cfg.frer.ms_enable);
	cfg.frer.generation = frer_wire_bool(&cfg.frer.generation);
	cfg.frer.pop = frer_wire_bool(&cfg.frer.pop);

	if (info->attrs[MCHP_FRER_ATTR_DEV1]) {
		ifindex = nla_get_u32(info->attrs[MCHP_FRER_ATTR_DEV1]);
		if (ifindex) {
			err = frer_get_portno(info, ifindex, &portno);
			if (err)
				return err;
			set_bit(portno, ports);
		}
	}

	if (info->attrs[MCHP_FRER_ATTR_DEV2]) {
		ifindex = nla_get_u32(info->attrs[MCHP_FRER_ATTR_DEV2]);
		if (ifindex) {
			err = frer_get_portno(info, ifindex, &portno);
			if (err)
				return err;
			set_bit(portno, ports);
		}
	}

	/* Reporting only; it cannot hold ports >= 16. */
	cfg.frer.split_mask = bitmap_get_value8(ports, 0) |
			      (bitmap_get_value8(ports, 8) << 8);

	err = sparx5_frer_iflow_cfg_set(local_sparx5, id, &cfg, ports);
	if (err)
		NL_SET_ERR_MSG_FMT_MOD(info->extack,
				       "ISDX %u rejected: unowned, no egress port, or bad flag mix",
				       id);

	return err;
}

static int sparx5_frer_genl_iflow_cfg_get(struct sk_buff *skb,
					  struct genl_info *info)
{
	DECLARE_BITMAP(ports, SPX5_PORTS) = {};
	u32 ifindex[MCHP_FRER_MAX_PORTS] = {};
	struct mchp_iflow_cfg cfg = {};
	struct sk_buff *msg;
	int nports = 0, err;
	u8 chip_port;
	void *hdr;
	u16 id;

	err = frer_get_id(info, &id);
	if (err)
		return err;

	err = sparx5_frer_iflow_cfg_get(local_sparx5, id, &cfg, ports);
	if (err)
		return err;

	/* Report the ports from @ports, not split_mask, which misses ports
	 * >= 16.
	 */
	for_each_set_bit(chip_port, ports, SPX5_PORTS) {
		if (chip_port < ARRAY_SIZE(local_sparx5->ports) &&
		    local_sparx5->ports[chip_port])
			ifindex[nports] =
				local_sparx5->ports[chip_port]->ndev->ifindex;
		if (++nports >= MCHP_FRER_MAX_PORTS)
			break;
	}

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_IFLOW_CFG_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put(msg, MCHP_FRER_ATTR_IFLOW_CFG, sizeof(cfg), &cfg)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}
	if (nla_put_u32(msg, MCHP_FRER_ATTR_DEV1, ifindex[0])) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}
	if (nla_put_u32(msg, MCHP_FRER_ATTR_DEV2, ifindex[1])) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
	return err;
}

static int sparx5_frer_genl_vlan_cfg_set(struct sk_buff *skb,
					 struct genl_info *info)
{
	struct mchp_frer_vlan_cfg cfg = {};
	u16 vid;
	int err;

	err = frer_get_id(info, &vid);
	if (err)
		return err;

	if (!info->attrs[MCHP_FRER_ATTR_VLAN_CFG]) {
		frer_attr_miss(info, MCHP_FRER_ATTR_VLAN_CFG);
		return -EINVAL;
	}

	nla_memcpy(&cfg, info->attrs[MCHP_FRER_ATTR_VLAN_CFG], sizeof(cfg));
	cfg.flood_disable = frer_wire_bool(&cfg.flood_disable);
	cfg.learn_disable = frer_wire_bool(&cfg.learn_disable);

	/* The router read-modify-writes the same register under RTNL. */
	rtnl_lock();
	err = sparx5_frer_vlan_cfg_set(local_sparx5, vid, &cfg);
	rtnl_unlock();

	return err;
}

static int sparx5_frer_genl_vlan_cfg_get(struct sk_buff *skb,
					 struct genl_info *info)
{
	struct mchp_frer_vlan_cfg cfg = {};
	struct sk_buff *msg;
	void *hdr;
	int err;
	u16 vid;

	err = frer_get_id(info, &vid);
	if (err)
		return err;

	err = sparx5_frer_vlan_cfg_get(local_sparx5, vid, &cfg);
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_VLAN_CFG_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put(msg, MCHP_FRER_ATTR_VLAN_CFG, sizeof(cfg), &cfg)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
	return err;
}

static int sparx5_frer_genl_isdx_alloc(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct sk_buff *msg;
	void *hdr;
	u16 isdx;
	int err;

	err = sparx5_frer_isdx_alloc(local_sparx5, &isdx);
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg) {
		err = -ENOMEM;
		goto err_free_isdx;
	}

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &sparx5_frer_genl_family, 0,
			  MCHP_FRER_GENL_ISDX_ALLOC);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_msg_free;
	}

	if (nla_put_u32(msg, MCHP_FRER_ATTR_ID, isdx)) {
		err = -EMSGSIZE;
		goto nla_put_failure;
	}

	genlmsg_end(msg, hdr);

	/* genlmsg_reply() frees @msg even on failure. */
	err = genlmsg_reply(msg, info);
	if (err)
		goto err_free_isdx;

	return 0;

nla_put_failure:
	genlmsg_cancel(msg, hdr);
err_msg_free:
	nlmsg_free(msg);
err_free_isdx:
	/* Userspace never learned the index, so it cannot free it. */
	sparx5_frer_isdx_free(local_sparx5, isdx);

	return err;
}

static int sparx5_frer_genl_isdx_free(struct sk_buff *skb,
				      struct genl_info *info)
{
	u16 isdx;
	int err;

	err = frer_get_id(info, &isdx);
	if (err)
		return err;

	err = sparx5_frer_isdx_free(local_sparx5, isdx);
	if (err)
		NL_SET_ERR_MSG_FMT_MOD(info->extack,
				       "ISDX %u is not allocated to FRER",
				       isdx);

	return err;
}

/* No .validate flags: a new family validates strictly. */
static struct genl_ops sparx5_frer_genl_ops[] = {
	{
		.cmd    = MCHP_FRER_GENL_CS_CFG_SET,
		.doit   = sparx5_frer_genl_cs_cfg_set,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_CS_CFG_GET,
		.doit   = sparx5_frer_genl_cs_cfg_get,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_CS_CNT_GET,
		.doit   = sparx5_frer_genl_cs_cnt_get,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_CS_CNT_CLR,
		.doit   = sparx5_frer_genl_cs_cnt_clr,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_MS_ALLOC,
		.doit   = sparx5_frer_genl_ms_alloc,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_MS_FREE,
		.doit   = sparx5_frer_genl_ms_free,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_MS_CFG_SET,
		.doit   = sparx5_frer_genl_ms_cfg_set,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_MS_CFG_GET,
		.doit   = sparx5_frer_genl_ms_cfg_get,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_MS_CNT_GET,
		.doit   = sparx5_frer_genl_ms_cnt_get,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_MS_CNT_CLR,
		.doit   = sparx5_frer_genl_ms_cnt_clr,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_IFLOW_CFG_SET,
		.doit   = sparx5_frer_genl_iflow_cfg_set,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_IFLOW_CFG_GET,
		.doit   = sparx5_frer_genl_iflow_cfg_get,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_VLAN_CFG_SET,
		.doit   = sparx5_frer_genl_vlan_cfg_set,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_VLAN_CFG_GET,
		.doit   = sparx5_frer_genl_vlan_cfg_get,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_ISDX_ALLOC,
		.doit   = sparx5_frer_genl_isdx_alloc,
		.flags  = GENL_ADMIN_PERM,
	},
	{
		.cmd    = MCHP_FRER_GENL_ISDX_FREE,
		.doit   = sparx5_frer_genl_isdx_free,
		.flags  = GENL_ADMIN_PERM,
	},
};

/* The name must fit GENL_NAMSIZ with its NUL, or userspace cannot
 * resolve it.
 */
static_assert(sizeof(MCHP_FRER_NETLINK) <= GENL_NAMSIZ,
	      "FRER genl family name does not fit in GENL_NAMSIZ");

static struct genl_family sparx5_frer_genl_family = {
	.name		= MCHP_FRER_NETLINK,
	.hdrsize	= 0,
	.version	= 1,
	.maxattr	= MCHP_FRER_ATTR_MAX,
	.policy		= sparx5_frer_genl_policy,
	.ops		= sparx5_frer_genl_ops,
	.n_ops		= ARRAY_SIZE(sparx5_frer_genl_ops),
};

/* The uAPI has no device selector, so the first instance to probe owns the
 * family. local_sparx5 is set before registering, since commands can arrive as
 * soon as the family is registered.
 */
int sparx5_netlink_frer_init(struct sparx5 *sparx5)
{
	int err = 0;

	mutex_lock(&sparx5_frer_owner_lock);

	if (local_sparx5) {
		dev_warn(sparx5->dev,
			 "FRER netlink family already serves %s; this instance is not reachable through it\n",
			 dev_name(local_sparx5->dev));
		goto out;
	}

	local_sparx5 = sparx5;

	err = genl_register_family(&sparx5_frer_genl_family);
	if (err) {
		local_sparx5 = NULL;
		dev_err(sparx5->dev, "genl_register_family '%s' failed: %d\n",
			MCHP_FRER_NETLINK, err);
	}

out:
	mutex_unlock(&sparx5_frer_owner_lock);

	return err;
}

/* Called from the stats work. The counter state belongs to the family
 * owner, so only the owner polls it.
 */
void sparx5_netlink_frer_update_stats(struct sparx5 *sparx5)
{
	if (READ_ONCE(local_sparx5) == sparx5)
		sparx5_frer_update_stats(sparx5);
}

/* Only the owner unregisters. Unregistering waits for in-flight commands, so
 * the state can be released before local_sparx5 is cleared.
 */
void sparx5_netlink_frer_uninit(struct sparx5 *sparx5)
{
	mutex_lock(&sparx5_frer_owner_lock);

	if (local_sparx5 == sparx5) {
		genl_unregister_family(&sparx5_frer_genl_family);
		sparx5_frer_release_all(sparx5);
		local_sparx5 = NULL;
	}

	mutex_unlock(&sparx5_frer_owner_lock);
}
