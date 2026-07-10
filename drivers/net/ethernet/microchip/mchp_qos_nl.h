/* SPDX-License-Identifier: GPL-2.0+ */
/* Copyright (C) 2026 Microchip Technology Inc.
 *
 * Shared netlink machinery for the Microchip QOS genl family
 * (MCHP_QOS_NETLINK, "mchp_qos_nl"). Every driver that wants to expose
 * the QOS API (sparx5, lan966x, lan9645x, ...) implements the ops below
 * and registers a unique platform name at probe. Commands dispatch to
 * the matching platform based on MCHP_GENL_ATTR_PLATFORM_NAME, or to the
 * default platform when the attribute is absent. The default is the
 * first-registered platform unless SET_DEFAULT_PLATFORM changed it.
 *
 * The first successful register installs the genl family, and the last
 * unregister tears it down, mirroring vcap_netlink.c.
 */

#ifndef _MCHP_QOS_NL_H_
#define _MCHP_QOS_NL_H_

#include <linux/netdevice.h>
#include "mchp_ui_qos.h"

/* Driver-provided backends. Each receives the same @priv the driver
 * passed to mchp_qos_nl_register(). The @dev in port ops is the netdev
 * resolved from MCHP_QOS_ATTR_DEV; the backend is responsible for
 * verifying it belongs to this platform instance and returning
 * -EOPNOTSUPP otherwise (one chip must not accidentally service
 * commands addressed at another).
 */
struct mchp_qos_nl_ops {
	/* QOS */
	int (*port_cfg_set)(void *priv, struct net_device *dev,
			    struct mchp_qos_port_conf *cfg);
	int (*port_cfg_get)(void *priv, struct net_device *dev,
			    struct mchp_qos_port_conf *cfg);
	int (*dscp_prio_dpl_set)(void *priv, u8 dscp,
				 struct mchp_qos_dscp_prio_dpl *cfg);
	int (*dscp_prio_dpl_get)(void *priv, u8 dscp,
				 struct mchp_qos_dscp_prio_dpl *cfg);

	/* FP (Frame Preemption / IEEE 802.1Qbu + 802.3br).
	 * @dev is resolved from MCHP_QOS_FP_PORT_ATTR_IDX. Ownership
	 * validation contract is the same as for the QOS port ops
	 * above.
	 */
	int (*fp_port_conf_set)(void *priv, struct net_device *dev,
				const struct mchp_qos_fp_port_conf *conf);
	int (*fp_port_conf_get)(void *priv, struct net_device *dev,
				struct mchp_qos_fp_port_conf *conf);
	int (*fp_port_status_get)(void *priv, struct net_device *dev,
				  struct mchp_qos_fp_port_status *status);

	/* FRER (IEEE 802.1CB).
	 *
	 * Per-port ops receive @dev (resolved from MCHP_FRER_ATTR_DEV1)
	 * and must apply the same ownership check as the QOS/FP port
	 * ops. Chip-global ops (the ones without a @dev argument) rely
	 * entirely on MCHP_GENL_ATTR_PLATFORM_NAME to pick a chip; the
	 * dispatcher calls them on the right platform's priv.
	 */
	int (*frer_cs_cfg_set)(void *priv, u16 cs_id,
			       const struct mchp_frer_stream_cfg *cfg);
	int (*frer_cs_cfg_get)(void *priv, u16 cs_id,
			       struct mchp_frer_stream_cfg *cfg);
	int (*frer_cs_cnt_get)(void *priv, u16 cs_id,
			       struct mchp_frer_cnt *cnt);
	int (*frer_cs_cnt_clear)(void *priv, u16 cs_id);

	int (*frer_ms_alloc)(void *priv, struct net_device *dev1,
			     struct net_device *dev2, u16 *ms_id_out);
	int (*frer_ms_free)(void *priv, u16 ms_id);
	int (*frer_ms_cfg_set)(void *priv, struct net_device *dev, u16 ms_id,
			       struct mchp_frer_stream_cfg *cfg);
	int (*frer_ms_cfg_get)(void *priv, struct net_device *dev, u16 ms_id,
			       struct mchp_frer_stream_cfg *cfg);
	int (*frer_ms_cnt_get)(void *priv, struct net_device *dev, u16 ms_id,
			       struct mchp_frer_cnt *cnt);
	int (*frer_ms_cnt_clear)(void *priv, struct net_device *dev, u16 ms_id);

	int (*frer_iflow_cfg_set)(void *priv, struct net_device *dev1,
				  struct net_device *dev2, u16 isdx,
				  struct mchp_iflow_cfg *cfg);
	/* The iflow get reply carries the ifindexes of the egress ports
	 * encoded in split_mask. The backend fills @dev1_ifindex_out /
	 * @dev2_ifindex_out while rtnl is held (via ndev->ifindex, which
	 * is stable while rtnl is held) and returns them as plain u32 so
	 * the dispatcher can drop rtnl before building the reply. Zero
	 * means "no such port".
	 */
	int (*frer_iflow_cfg_get)(void *priv, u16 isdx,
				  struct mchp_iflow_cfg *cfg,
				  u32 *dev1_ifindex_out,
				  u32 *dev2_ifindex_out);

	int (*frer_vlan_cfg_set)(void *priv, u16 vid,
				 const struct mchp_frer_vlan_cfg *cfg);
	int (*frer_vlan_cfg_get)(void *priv, u16 vid,
				 struct mchp_frer_vlan_cfg *cfg);

	int (*frer_isdx_alloc)(void *priv, u32 *isdx_out);
	int (*frer_isdx_free)(void *priv, u32 isdx);
};

int mchp_qos_nl_register(void *priv, struct device *dev,
			 const struct mchp_qos_nl_ops *ops);

/* Unregister the platform identified by @priv. Safe to call if @priv
 * was never registered (no-op).
 */
void mchp_qos_nl_unregister(void *priv);

#endif /* _MCHP_QOS_NL_H_ */
