// SPDX-License-Identifier: GPL-2.0+
/* Copyright (C) 2026 Microchip Technology Inc.
 *
 * Shared netlink dispatcher for MCHP_QOS_NETLINK. See mchp_qos_nl.h.
 */

#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <net/genetlink.h>
#include <net/net_namespace.h>
#include <net/sock.h>

#include "mchp_qos_nl.h"
#include "mchp_ui_qos.h"

struct mchp_qos_platform {
	struct list_head list;
	const char *name;
	void *priv;
	const struct mchp_qos_nl_ops *ops;
};

static LIST_HEAD(mchp_qos_platforms);
/* Locking:
 *
 * Genl handlers walk mchp_qos_platforms under rtnl_lock. List-mutating
 * paths (register, unregister and SET_DEFAULT_PLATFORM) and the
 * duplicate-name check therefore also take rtnl_lock, so a handler that
 * has resolved a platform entry cannot race with its removal and
 * UAF-deref p->ops / p->priv.
 *
 * mchp_qos_nl_lock additionally serialises concurrent register/
 * unregister callers (e.g. two drivers probing at the same time) so
 * that the duplicate-name check, the first/last detection, and the
 * genl_register_family/unregister pair are atomic. The mutex cannot
 * cover genl_register_family() alone: that call takes cb_lock, and
 * handlers already hold cb_lock -> rtnl, so taking rtnl under
 * genl_register_family would be the wrong ordering. We sidestep that
 * by doing genl_register_family() while holding only the mutex, and
 * reach for rtnl separately for the plain list_add/list_del.
 */
static DEFINE_MUTEX(mchp_qos_nl_lock);
static struct genl_family mchp_qos_genl_family;

static struct nla_policy mchp_genl_policy[MCHP_GENL_ATTR_END] = {
	[MCHP_GENL_ATTR_NONE] = { .type = NLA_UNSPEC },
	[MCHP_GENL_ATTR_PLATFORM_NAME] = { .type = NLA_NUL_STRING,
					   .len = MCHP_GENL_PLATFORM_NAME_SZ - 1 },
	[MCHP_GENL_ATTR_PLATFORMS] = { .type = NLA_NESTED },
	[MCHP_GENL_ATTR_PLATFORM_ITEM] = { .type = NLA_NESTED },

	/* QOS */
	[MCHP_QOS_ATTR_DEV] = { .type = NLA_U32 },
	[MCHP_QOS_ATTR_PORT_CFG] = {
		.type = NLA_BINARY,
		.len = sizeof(struct mchp_qos_port_conf),
	},
	[MCHP_QOS_ATTR_DSCP] = { .type = NLA_U32 },
	[MCHP_QOS_ATTR_DSCP_PRIO_DPL] = {
		.type = NLA_BINARY,
		.len = sizeof(struct mchp_qos_dscp_prio_dpl),
	},

	/* FP */
	[MCHP_QOS_FP_PORT_ATTR_IDX] = { .type = NLA_U32 },
	[MCHP_QOS_FP_PORT_ATTR_CONF] = {
		.type = NLA_BINARY,
		.len = sizeof(struct mchp_qos_fp_port_conf),
	},
	[MCHP_QOS_FP_PORT_ATTR_STATUS] = {
		.type = NLA_BINARY,
		.len = sizeof(struct mchp_qos_fp_port_status),
	},

};

static struct mchp_qos_platform *mchp_qos_by_name(const char *name)
{
	struct mchp_qos_platform *p;

	ASSERT_RTNL();

	list_for_each_entry(p, &mchp_qos_platforms, list) {
		if (!strncmp(name, p->name, MCHP_GENL_PLATFORM_NAME_SZ))
			return p;
	}
	return NULL;
}

/* Resolve the target platform from the request. If
 * MCHP_GENL_ATTR_PLATFORM_NAME is absent, fall back to the default
 * platform, the head of the list (see SET_DEFAULT_PLATFORM). Callers are
 * expected to hold RTNL.
 */
static struct mchp_qos_platform *mchp_qos_get(struct genl_info *info)
{
	struct mchp_qos_platform *p;
	const char *name;

	if (!info->attrs[MCHP_GENL_ATTR_PLATFORM_NAME])
		return list_first_entry_or_null(&mchp_qos_platforms,
						struct mchp_qos_platform,
						list);

	name = nla_data(info->attrs[MCHP_GENL_ATTR_PLATFORM_NAME]);
	p = mchp_qos_by_name(name);
	if (!p)
		pr_err_ratelimited("mchp_qos_nl: unknown platform '%s'\n",
				   name);
	return p;
}

static struct net_device *mchp_qos_dev_from_info(struct genl_info *info)
{
	struct net *net = genl_info_net(info);
	u32 ifindex;

	if (!info->attrs[MCHP_QOS_ATTR_DEV])
		return NULL;

	ifindex = nla_get_u32(info->attrs[MCHP_QOS_ATTR_DEV]);
	return __dev_get_by_index(net, ifindex);
}

static int mchp_qos_genl_port_cfg_set(struct sk_buff *skb,
				      struct genl_info *info)
{
	struct mchp_qos_port_conf cfg = {};
	struct mchp_qos_platform *p;
	struct net_device *dev;
	int err;

	if (!info->attrs[MCHP_QOS_ATTR_PORT_CFG]) {
		pr_err("MCHP_QOS_ATTR_PORT_CFG is missing\n");
		return -EINVAL;
	}

	nla_memcpy(&cfg, info->attrs[MCHP_QOS_ATTR_PORT_CFG],
		   nla_len(info->attrs[MCHP_QOS_ATTR_PORT_CFG]));

	rtnl_lock();
	dev = mchp_qos_dev_from_info(info);
	if (!dev) {
		err = -EINVAL;
		goto out;
	}

	p = mchp_qos_get(info);
	if (!p || !p->ops->port_cfg_set) {
		err = -ENODEV;
		goto out;
	}

	err = p->ops->port_cfg_set(p->priv, dev, &cfg);
out:
	rtnl_unlock();
	return err;
}

static int mchp_qos_genl_port_cfg_get(struct sk_buff *skb,
				      struct genl_info *info)
{
	struct mchp_qos_port_conf cfg = {};
	struct mchp_qos_platform *p;
	struct net_device *dev;
	struct sk_buff *msg;
	void *hdr;
	int err;

	rtnl_lock();
	dev = mchp_qos_dev_from_info(info);
	if (!dev) {
		rtnl_unlock();
		return -EINVAL;
	}

	p = mchp_qos_get(info);
	if (!p || !p->ops->port_cfg_get) {
		rtnl_unlock();
		return -ENODEV;
	}

	err = p->ops->port_cfg_get(p->priv, dev, &cfg);
	rtnl_unlock();
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &mchp_qos_genl_family, 0, MCHP_QOS_GENL_PORT_CFG_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_free;
	}

	if (nla_put(msg, MCHP_QOS_ATTR_PORT_CFG, sizeof(cfg), &cfg)) {
		err = -EMSGSIZE;
		goto err_cancel;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

err_cancel:
	genlmsg_cancel(msg, hdr);
err_free:
	nlmsg_free(msg);
	return err;
}

static int mchp_qos_genl_dscp_prio_dpl_set(struct sk_buff *skb,
					   struct genl_info *info)
{
	struct mchp_qos_dscp_prio_dpl cfg = {};
	struct mchp_qos_platform *p;
	u32 dscp;
	int err;

	if (!info->attrs[MCHP_QOS_ATTR_DSCP]) {
		pr_err("MCHP_QOS_ATTR_DSCP is missing\n");
		return -EINVAL;
	}
	if (!info->attrs[MCHP_QOS_ATTR_DSCP_PRIO_DPL]) {
		pr_err("MCHP_QOS_ATTR_DSCP_PRIO_DPL is missing\n");
		return -EINVAL;
	}

	dscp = nla_get_u32(info->attrs[MCHP_QOS_ATTR_DSCP]);
	if (dscp > 63) /* DSCP is 6 bits */
		return -ERANGE;
	nla_memcpy(&cfg, info->attrs[MCHP_QOS_ATTR_DSCP_PRIO_DPL],
		   nla_len(info->attrs[MCHP_QOS_ATTR_DSCP_PRIO_DPL]));

	rtnl_lock();
	p = mchp_qos_get(info);
	if (!p || !p->ops->dscp_prio_dpl_set) {
		rtnl_unlock();
		return -ENODEV;
	}
	err = p->ops->dscp_prio_dpl_set(p->priv, dscp, &cfg);
	rtnl_unlock();
	return err;
}

static int mchp_qos_genl_dscp_prio_dpl_get(struct sk_buff *skb,
					   struct genl_info *info)
{
	struct mchp_qos_dscp_prio_dpl cfg = {};
	struct mchp_qos_platform *p;
	struct sk_buff *msg;
	void *hdr;
	u32 dscp;
	int err;

	if (!info->attrs[MCHP_QOS_ATTR_DSCP]) {
		pr_err("MCHP_QOS_ATTR_DSCP is missing\n");
		return -EINVAL;
	}

	dscp = nla_get_u32(info->attrs[MCHP_QOS_ATTR_DSCP]);
	if (dscp > 63) /* DSCP is 6 bits */
		return -ERANGE;

	rtnl_lock();
	p = mchp_qos_get(info);
	if (!p || !p->ops->dscp_prio_dpl_get) {
		rtnl_unlock();
		return -ENODEV;
	}
	err = p->ops->dscp_prio_dpl_get(p->priv, dscp, &cfg);
	rtnl_unlock();
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &mchp_qos_genl_family, 0,
			  MCHP_QOS_GENL_DSCP_PRIO_DPL_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_free;
	}

	if (nla_put(msg, MCHP_QOS_ATTR_DSCP_PRIO_DPL, sizeof(cfg), &cfg)) {
		err = -EMSGSIZE;
		goto err_cancel;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

err_cancel:
	genlmsg_cancel(msg, hdr);
err_free:
	nlmsg_free(msg);
	return err;
}

static struct net_device *mchp_fp_dev_from_info(struct genl_info *info)
{
	struct net *net = genl_info_net(info);
	u32 ifindex;

	if (!info->attrs[MCHP_QOS_FP_PORT_ATTR_IDX])
		return NULL;

	ifindex = nla_get_u32(info->attrs[MCHP_QOS_FP_PORT_ATTR_IDX]);
	return __dev_get_by_index(net, ifindex);
}

static int mchp_qos_genl_fp_port_conf_set(struct sk_buff *skb,
					  struct genl_info *info)
{
	struct mchp_qos_fp_port_conf conf = {};
	struct mchp_qos_platform *p;
	struct net_device *dev;
	int err;

	if (!info->attrs[MCHP_QOS_FP_PORT_ATTR_CONF]) {
		pr_err("MCHP_QOS_FP_PORT_ATTR_CONF is missing\n");
		return -EINVAL;
	}

	nla_memcpy(&conf, info->attrs[MCHP_QOS_FP_PORT_ATTR_CONF],
		   nla_len(info->attrs[MCHP_QOS_FP_PORT_ATTR_CONF]));

	rtnl_lock();
	dev = mchp_fp_dev_from_info(info);
	if (!dev) {
		err = -EINVAL;
		goto out;
	}

	p = mchp_qos_get(info);
	if (!p || !p->ops->fp_port_conf_set) {
		err = -ENODEV;
		goto out;
	}

	err = p->ops->fp_port_conf_set(p->priv, dev, &conf);
out:
	rtnl_unlock();
	return err;
}

static int mchp_qos_genl_fp_port_conf_get(struct sk_buff *skb,
					  struct genl_info *info)
{
	struct mchp_qos_fp_port_conf conf = {};
	struct mchp_qos_platform *p;
	struct net_device *dev;
	struct sk_buff *msg;
	void *hdr;
	int err;

	rtnl_lock();
	dev = mchp_fp_dev_from_info(info);
	if (!dev) {
		rtnl_unlock();
		return -EINVAL;
	}

	p = mchp_qos_get(info);
	if (!p || !p->ops->fp_port_conf_get) {
		rtnl_unlock();
		return -ENODEV;
	}

	err = p->ops->fp_port_conf_get(p->priv, dev, &conf);
	rtnl_unlock();
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &mchp_qos_genl_family, 0,
			  MCHP_QOS_FP_PORT_GENL_CONF_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_free;
	}

	if (nla_put(msg, MCHP_QOS_FP_PORT_ATTR_CONF, sizeof(conf), &conf)) {
		err = -EMSGSIZE;
		goto err_cancel;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

err_cancel:
	genlmsg_cancel(msg, hdr);
err_free:
	nlmsg_free(msg);
	return err;
}

static int mchp_qos_genl_fp_port_status_get(struct sk_buff *skb,
					    struct genl_info *info)
{
	struct mchp_qos_fp_port_status status = {};
	struct mchp_qos_platform *p;
	struct net_device *dev;
	struct sk_buff *msg;
	void *hdr;
	int err;

	rtnl_lock();
	dev = mchp_fp_dev_from_info(info);
	if (!dev) {
		rtnl_unlock();
		return -EINVAL;
	}

	p = mchp_qos_get(info);
	if (!p || !p->ops->fp_port_status_get) {
		rtnl_unlock();
		return -ENODEV;
	}

	err = p->ops->fp_port_status_get(p->priv, dev, &status);
	rtnl_unlock();
	if (err)
		return err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &mchp_qos_genl_family, 0,
			  MCHP_QOS_FP_PORT_GENL_STATUS_GET);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_free;
	}

	if (nla_put(msg, MCHP_QOS_FP_PORT_ATTR_STATUS, sizeof(status),
		    &status)) {
		err = -EMSGSIZE;
		goto err_cancel;
	}

	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

err_cancel:
	genlmsg_cancel(msg, hdr);
err_free:
	nlmsg_free(msg);
	return err;
}

/* Move the named platform to the head of the list, which is where
 * mchp_qos_get() falls back to when MCHP_GENL_ATTR_PLATFORM_NAME is
 * absent. Mirrors vcap_netlink.c's VCAP_GENL_CMD_SET_DEFAULT_PLATFORM.
 */
static int mchp_qos_genl_set_default_platform(struct sk_buff *skb,
					      struct genl_info *info)
{
	struct mchp_qos_platform *p;
	const char *name;

	if (!info->attrs[MCHP_GENL_ATTR_PLATFORM_NAME])
		return -EINVAL;

	name = nla_data(info->attrs[MCHP_GENL_ATTR_PLATFORM_NAME]);

	rtnl_lock();
	p = mchp_qos_by_name(name);
	if (!p) {
		rtnl_unlock();
		return -ENODEV;
	}
	list_move(&p->list, &mchp_qos_platforms);
	rtnl_unlock();

	pr_info("mchp_qos_nl: default platform set to '%s'\n", name);
	return 0;
}

static int mchp_qos_genl_get_platforms(struct sk_buff *skb,
				       struct genl_info *info)
{
	struct mchp_qos_platform *p;
	struct nlattr *plats, *item;
	struct sk_buff *msg;
	void *hdr;
	int err;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;

	hdr = genlmsg_put(msg, info->snd_portid, info->snd_seq,
			  &mchp_qos_genl_family, 0,
			  MCHP_GENL_GET_PLATFORMS);
	if (!hdr) {
		err = -EMSGSIZE;
		goto err_free;
	}

	plats = nla_nest_start(msg, MCHP_GENL_ATTR_PLATFORMS);
	if (!plats) {
		err = -EMSGSIZE;
		goto err_cancel;
	}

	rtnl_lock();
	list_for_each_entry(p, &mchp_qos_platforms, list) {
		item = nla_nest_start(msg, MCHP_GENL_ATTR_PLATFORM_ITEM);
		if (!item)
			goto err_unlock;
		if (nla_put_string(msg, MCHP_GENL_ATTR_PLATFORM_NAME, p->name))
			goto err_unlock;
		nla_nest_end(msg, item);
	}
	rtnl_unlock();

	nla_nest_end(msg, plats);
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);

err_unlock:
	rtnl_unlock();
	err = -EMSGSIZE;
err_cancel:
	genlmsg_cancel(msg, hdr);
err_free:
	nlmsg_free(msg);
	return err;
}

static const struct genl_ops mchp_qos_genl_ops[] = {
	{
		.cmd = MCHP_QOS_GENL_PORT_CFG_SET,
		.doit = mchp_qos_genl_port_cfg_set,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_QOS_GENL_PORT_CFG_GET,
		.doit = mchp_qos_genl_port_cfg_get,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_QOS_GENL_DSCP_PRIO_DPL_SET,
		.doit = mchp_qos_genl_dscp_prio_dpl_set,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_QOS_GENL_DSCP_PRIO_DPL_GET,
		.doit = mchp_qos_genl_dscp_prio_dpl_get,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_QOS_FP_PORT_GENL_CONF_SET,
		.doit = mchp_qos_genl_fp_port_conf_set,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_QOS_FP_PORT_GENL_CONF_GET,
		.doit = mchp_qos_genl_fp_port_conf_get,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_QOS_FP_PORT_GENL_STATUS_GET,
		.doit = mchp_qos_genl_fp_port_status_get,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_GENL_GET_PLATFORMS,
		.doit = mchp_qos_genl_get_platforms,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
	{
		.cmd = MCHP_GENL_SET_DEFAULT_PLATFORM,
		.doit = mchp_qos_genl_set_default_platform,
		.validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP,
		.flags = GENL_ADMIN_PERM,
	},
};

static struct genl_family mchp_qos_genl_family = {
	.name = MCHP_QOS_NETLINK,
	.hdrsize = 0,
	.version = 1,
	.maxattr = MCHP_GENL_ATTR_MAX,
	.policy = mchp_genl_policy,
	.parallel_ops = true,
	.ops = mchp_qos_genl_ops,
	.n_ops = ARRAY_SIZE(mchp_qos_genl_ops),
	.resv_start_op = MCHP_GENL_SET_DEFAULT_PLATFORM + 1,
};

static const char *mchp_qos_platform_name(struct device *dev)
{
	struct device_node *np = dev->of_node;
	struct device *d = dev;
	const char *s, *at;

	while (!np && d->parent) {
		d = d->parent;
		np = d->of_node;
	}

	if (np && !of_property_read_string(np, "label", &s))
		return kstrdup(s, GFP_KERNEL);

	if (np && !of_property_read_string_index(np, "compatible", 0, &s)) {
		at = strrchr(of_node_full_name(np), '@');
		return kasprintf(GFP_KERNEL, "%s%s", s, at ? at : "");
	}

	return kstrdup(dev_name(dev), GFP_KERNEL);
}

int mchp_qos_nl_register(void *priv, struct device *dev,
			 const struct mchp_qos_nl_ops *ops)
{
	struct mchp_qos_platform *p, *dup;
	const char *name;
	int err = 0;
	bool first;

	if (!priv || !dev || !ops)
		return -EINVAL;

	name = mchp_qos_platform_name(dev);
	if (!name)
		return -ENOMEM;
	if (strlen(name) >= MCHP_GENL_PLATFORM_NAME_SZ) {
		err = -ENAMETOOLONG;
		goto free_name;
	}

	p = kzalloc(sizeof(*p), GFP_KERNEL);
	if (!p) {
		err = -ENOMEM;
		goto free_name;
	}

	p->priv = priv;
	p->name = name;
	p->ops = ops;

	mutex_lock(&mchp_qos_nl_lock);
	rtnl_lock();
	dup = mchp_qos_by_name(name);
	first = list_empty(&mchp_qos_platforms);
	rtnl_unlock();
	if (dup) {
		err = -EEXIST;
		goto unlock;
	}

	if (first) {
		/* Don't hold rtnl across genl_register_family(); it takes
		 * cb_lock, and handlers already hold cb_lock -> rtnl, so
		 * rtnl -> cb_lock here would deadlock.
		 */
		err = genl_register_family(&mchp_qos_genl_family);
		if (err)
			goto unlock;
	}
	/* rtnl serialises us against in-flight handlers which also walk
	 * the list under rtnl. Without this, a handler holding rtnl
	 * could observe an entry mid-insert and deref a half-initialised
	 * p, or (on the unregister side) deref a kfree()d p.
	 */
	rtnl_lock();
	list_add_tail(&p->list, &mchp_qos_platforms);
	rtnl_unlock();

	mutex_unlock(&mchp_qos_nl_lock);
	pr_info("mchp_qos_nl: registered platform '%s'\n", name);
	return 0;

unlock:
	mutex_unlock(&mchp_qos_nl_lock);
	kfree(p);
free_name:
	kfree(name);
	return err;
}
EXPORT_SYMBOL_GPL(mchp_qos_nl_register);

void mchp_qos_nl_unregister(void *priv)
{
	struct mchp_qos_platform *p, *tmp, *found = NULL;
	bool last = false;

	mutex_lock(&mchp_qos_nl_lock);
	rtnl_lock();
	list_for_each_entry_safe(p, tmp, &mchp_qos_platforms, list) {
		if (p->priv == priv) {
			list_del(&p->list);
			found = p;
			break;
		}
	}
	last = found && list_empty(&mchp_qos_platforms);
	rtnl_unlock();

	/* After rtnl_unlock above, any handler that was mid-walk has
	 * already returned, as handlers hold rtnl for the whole lookup and
	 * dispatch. @found is unreachable from any new lookup, so freeing it
	 * is safe here.
	 */
	if (last)
		genl_unregister_family(&mchp_qos_genl_family);
	if (found) {
		pr_info("mchp_qos_nl: unregistered platform '%s'\n",
			found->name);
		kfree(found->name);
		kfree(found);
	}
	mutex_unlock(&mchp_qos_nl_lock);
}
EXPORT_SYMBOL_GPL(mchp_qos_nl_unregister);

MODULE_DESCRIPTION("Microchip shared QOS netlink dispatcher");
MODULE_LICENSE("GPL");
