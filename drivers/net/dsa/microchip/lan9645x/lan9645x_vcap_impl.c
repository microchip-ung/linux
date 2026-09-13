// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2025 Microchip Technology Inc.
 */

#include <linux/err.h>
#include <net/dsa.h>

#include "vcap_api_debugfs.h"
#include "vcap_netlink.h"
#include "vcap_api_client.h"
#include "lan9645x_main.h"
#include "lan9645x_stats.h"
#include "lan9645x_vcap_ag_api.h"
#include "lan9645x_vcap_utils.h"

#define STREAMSIZE (64 * 4)

#define LAN9645X_IS1_LOOKUPS 3
#define LAN9645X_IS2_LOOKUPS 2
#define LAN9645X_ES0_LOOKUPS 1

#define LAN9645X_STAT_ESDX_GRN_BYTES 0x300
#define LAN9645X_STAT_ESDX_GRN_PKTS 0x301
#define LAN9645X_STAT_ESDX_YEL_BYTES 0x302
#define LAN9645X_STAT_ESDX_YEL_PKTS 0x303

static struct lan9645x_vcap_inst {
	enum vcap_type vtype; /* type of vcap */
	int tgt_inst; /* hardware instance number */
	int lookups; /* number of lookups in this vcap type */
	int first_cid; /* first chain id in this vcap */
	int last_cid; /* last chain id in this vcap */
	int count; /* number of available addresses */
	bool ingress; /* is vcap in the ingress path */
} lan9645x_vcap_inst_cfg[] = {
	{
		.vtype = VCAP_TYPE_ES0,
		.tgt_inst = 0,
		.lookups = LAN9645X_ES0_LOOKUPS,
		.first_cid = LAN9645X_VCAP_CID_ES0_L0,
		.last_cid = LAN9645X_VCAP_CID_ES0_MAX,
		.count = 128,
	},
	{
		.vtype = VCAP_TYPE_IS1, /* IS1-0 */
		.tgt_inst = 1,
		.lookups = LAN9645X_IS1_LOOKUPS,
		.first_cid = LAN9645X_VCAP_CID_IS1_L0,
		.last_cid = LAN9645X_VCAP_CID_IS1_MAX,
		.count = 256,
		.ingress = true,
	},
	{
		.vtype = VCAP_TYPE_IS2, /* IS2-0 */
		.tgt_inst = 2,
		.lookups = LAN9645X_IS2_LOOKUPS,
		.first_cid = LAN9645X_VCAP_CID_IS2_L0,
		.last_cid = LAN9645X_VCAP_CID_IS2_MAX,
		.count = 256,
		.ingress = true,
	},
};

static void lan9645x_vcap_wait_update(struct lan9645x *lan9645x, int instance)
{
	u32 val;

	lan9645x_rd_poll_timeout(lan9645x, VCAP_UPDATE_CTRL(instance), val,
				 (val & VCAP_UPDATE_CTRL_UPDATE_SHOT) == 0);
}

static int lan9645x_vcap_is1_cid_to_lookup(int cid)
{
	int lookup = 0;

	if (cid >= LAN9645X_VCAP_CID_IS1_L1 &&
	    cid < LAN9645X_VCAP_CID_IS1_L2)
		lookup = 1;
	else if (cid >= LAN9645X_VCAP_CID_IS1_L2 &&
		 cid < LAN9645X_VCAP_CID_IS1_MAX)
		lookup = 2;

	return lookup;
}

static int lan9645x_vcap_is2_cid_to_lookup(int cid)
{
	if (cid >= LAN9645X_VCAP_CID_IS2_L1 &&
	    cid < LAN9645X_VCAP_CID_IS2_MAX)
		return 1;

	return 0;
}

static int lan9645x_vcap_es0_get_port_keysets(struct net_device *ndev,
					      struct vcap_keyset_list *keysetlist)
{
	struct lan9645x_port *port = lan9645x_port_from_netdev(ndev);
	struct lan9645x *lan9645x = port->lan9645x;
	int portno = port->chip_port;
	u32 value;

	/* Check if the port keyset selection is enabled */
	value = lan_rd(lan9645x, REW_PORT_CFG(portno));
	if (!REW_PORT_CFG_ES0_EN_GET(value))
		return -ENOENT;

	vcap_keyset_list_add(keysetlist, VCAP_KFS_VID);

	return 0;
}

static bool lan9645x_vcap_is2_is_first_chain(struct vcap_rule *rule)
{
	return (rule->vcap_chain_id >= LAN9645X_VCAP_CID_IS2_L0 &&
		rule->vcap_chain_id < LAN9645X_VCAP_CID_IS2_L1);
}

static void lan9645x_vcap_is1_add_default_fields(struct lan9645x_port *port,
						 struct vcap_admin *admin,
						 struct vcap_rule *rule)
{
	u32 value, mask;
	u32 lookup;

	if (vcap_rule_get_key_u32(rule, VCAP_KF_IF_IGR_PORT_MASK, &value,
				  &mask))
		vcap_rule_add_key_u32(rule, VCAP_KF_IF_IGR_PORT_MASK, 0,
				      ~BIT(port->chip_port));

	lookup = lan9645x_vcap_is1_cid_to_lookup(rule->vcap_chain_id);
	vcap_rule_add_key_u32(rule, VCAP_KF_LOOKUP_INDEX, lookup, 0x3);
}

static void lan9645x_vcap_is2_add_default_fields(struct lan9645x_port *port,
						 struct vcap_admin *admin,
						 struct vcap_rule *rule)
{
	u32 value, mask;

	if (vcap_rule_get_key_u32(rule, VCAP_KF_IF_IGR_PORT_MASK, &value,
				  &mask))
		vcap_rule_add_key_u32(rule, VCAP_KF_IF_IGR_PORT_MASK, 0,
				      ~BIT(port->chip_port));

	if (lan9645x_vcap_is2_is_first_chain(rule))
		vcap_rule_add_key_bit(rule, VCAP_KF_LOOKUP_FIRST_IS,
				      VCAP_BIT_1);
	else
		vcap_rule_add_key_bit(rule, VCAP_KF_LOOKUP_FIRST_IS,
				      VCAP_BIT_0);
}

static void lan9645x_vcap_es0_add_default_fields(struct lan9645x_port *port,
						 struct vcap_admin *admin,
						 struct vcap_rule *rule)
{
	vcap_rule_add_key_u32(rule, VCAP_KF_IF_EGR_PORT_NO, port->chip_port,
			      GENMASK(4, 0));
}

static void lan9645x_vcap_add_default_fields(struct net_device *dev,
					     struct vcap_admin *admin,
					     struct vcap_rule *rule)
{
	struct lan9645x_port *port = lan9645x_port_from_netdev(dev);

	if (WARN_ON(IS_ERR_OR_NULL(port)))
		return;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		lan9645x_vcap_is1_add_default_fields(port, admin, rule);
		break;
	case VCAP_TYPE_IS2:
		lan9645x_vcap_is2_add_default_fields(port, admin, rule);
		break;
	case VCAP_TYPE_ES0:
		lan9645x_vcap_es0_add_default_fields(port, admin, rule);
		break;
	default:
		pr_err("vcap type: %s not supported\n",
		       lan9645x_vcaps[admin->vtype].name);
		break;
	}
}

const char *lan9645x_vcap_keyset_name(struct lan9645x *lan9645x,
				      enum vcap_keyfield_set keyset)
{
	struct vcap_control *vctrl = lan9645x->vcap_ctrl;

	return vctrl->stats->keyfield_set_names[keyset];
}

const char *lan9645x_vcap_keyset_name_short(struct lan9645x *lan9645x,
					    enum vcap_keyfield_set keyset)
{
	struct vcap_control *vctrl = lan9645x->vcap_ctrl;
	const char *name;

	name = vctrl->stats->keyfield_set_names[keyset];

	if (strstarts(name, "VCAP_KFS_"))
		return name + 9;

	return name;
}

static void lan9645x_vcap_cache_erase(struct vcap_admin *admin)
{
	memset(admin->cache.keystream, 0, STREAMSIZE);
	memset(admin->cache.maskstream, 0, STREAMSIZE);
	memset(admin->cache.actionstream, 0, STREAMSIZE);
	memset(&admin->cache.counter, 0, sizeof(admin->cache.counter));
}

/* The ESDX counter is only used/incremented if the frame has been classified
 * with an ISDX > 0 (e.g by a rule in IS0).  This is not mentioned in the
 * datasheet.
 */
static void lan9645x_es0_read_esdx_counter(struct lan9645x *lan9645x,
					   struct vcap_admin *admin, u32 id)
{
	u64 *esdx_cnt;
	u32 counter;

	id = id & 0xff; /* counter limit */

	esdx_cnt = lan9645x_stats_view_idx_update(lan9645x, LAN9645X_STAT_ESDX,
						  id);

	spin_lock(&lan9645x->stats->sw_lock);
	counter = esdx_cnt[SCNT_ESDX_GREEN_PKT] + esdx_cnt[SCNT_ESDX_YELLOW_PKT];
	spin_unlock(&lan9645x->stats->sw_lock);
	if (counter)
		admin->cache.counter = counter;
}

static void lan9645x_es0_write_esdx_counter(struct lan9645x *lan9645x,
					    struct vcap_admin *admin, u32 id)
{
	u64 *esdx_cnt;

	id = id & 0xff; /* counter limit */

	mutex_lock(&lan9645x->stats->hw_lock);
	lan_wr(SYS_STAT_CFG_STAT_VIEW_SET(id), lan9645x, SYS_STAT_CFG);
	lan_wr(0, lan9645x, SYS_CNT(LAN9645X_STAT_ESDX_GRN_BYTES));
	lan_wr(admin->cache.counter, lan9645x,
	       SYS_CNT(LAN9645X_STAT_ESDX_GRN_PKTS));
	lan_wr(0, lan9645x, SYS_CNT(LAN9645X_STAT_ESDX_YEL_BYTES));
	lan_wr(0, lan9645x, SYS_CNT(LAN9645X_STAT_ESDX_YEL_PKTS));

	spin_lock(&lan9645x->stats->sw_lock);
	esdx_cnt = STAT_COUNTERS(lan9645x, LAN9645X_STAT_ESDX, id);
	esdx_cnt[SCNT_ESDX_GREEN_OCT] = 0;
	esdx_cnt[SCNT_ESDX_GREEN_PKT] = admin->cache.counter;
	esdx_cnt[SCNT_ESDX_YELLOW_OCT] = 0;
	esdx_cnt[SCNT_ESDX_YELLOW_PKT] = 0;
	spin_unlock(&lan9645x->stats->sw_lock);

	mutex_unlock(&lan9645x->stats->hw_lock);
}

static void lan9645x_vcap_cache_write(struct net_device *dev,
				      struct vcap_admin *admin,
				      enum vcap_selection sel, u32 start,
				      u32 count)
{
	u32 *keystr, *mskstr, *actstr;
	struct lan9645x *lan9645x;

	lan9645x = lan9645x_from_netdev(dev);
	if (IS_ERR_OR_NULL(lan9645x)) {
		dev_err(&dev->dev, "net device is not a DSA port.\n");
		return;
	}

	keystr = &admin->cache.keystream[start];
	mskstr = &admin->cache.maskstream[start];
	actstr = &admin->cache.actionstream[start];

	switch (sel) {
	case VCAP_SEL_ENTRY:
		for (int i = 0; i < count; ++i) {
			lan_wr(keystr[i] & mskstr[i], lan9645x,
			       VCAP_ENTRY_DAT(admin->tgt_inst, i));
			lan_wr(~mskstr[i], lan9645x,
			       VCAP_MASK_DAT(admin->tgt_inst, i));
		}
		break;
	case VCAP_SEL_ACTION:
		for (int i = 0; i < count; ++i)
			lan_wr(actstr[i], lan9645x,
			       VCAP_ACTION_DAT(admin->tgt_inst, i));
		break;
	case VCAP_SEL_COUNTER:
		admin->cache.sticky = admin->cache.counter > 0;
		lan_wr(admin->cache.counter, lan9645x,
		       VCAP_CNT_DAT(admin->tgt_inst, 0));

		if (admin->vtype == VCAP_TYPE_ES0)
			lan9645x_es0_write_esdx_counter(lan9645x, admin, start);
		break;
	default:
		break;
	}
}

static void lan9645x_vcap_cache_read(struct net_device *dev,
				     struct vcap_admin *admin,
				     enum vcap_selection sel, u32 start,
				     u32 count)
{
	int instance = admin->tgt_inst;
	u32 *keystr, *mskstr, *actstr;
	struct lan9645x *lan9645x;

	lan9645x = lan9645x_from_netdev(dev);
	if (IS_ERR_OR_NULL(lan9645x)) {
		dev_err(&dev->dev, "net device is not a DSA port.\n");
		return;
	}

	keystr = &admin->cache.keystream[start];
	mskstr = &admin->cache.maskstream[start];
	actstr = &admin->cache.actionstream[start];

	if (sel & VCAP_SEL_ENTRY) {
		for (int i = 0; i < count; ++i) {
			keystr[i] = lan_rd(lan9645x,
					   VCAP_ENTRY_DAT(instance, i));
			mskstr[i] = ~lan_rd(lan9645x,
					    VCAP_MASK_DAT(instance, i));
		}
	}

	if (sel & VCAP_SEL_ACTION)
		for (int i = 0; i < count; ++i)
			actstr[i] = lan_rd(lan9645x,
					   VCAP_ACTION_DAT(instance, i));

	if (sel & VCAP_SEL_COUNTER) {
		admin->cache.counter =
			lan_rd(lan9645x, VCAP_CNT_DAT(instance, 0));
		admin->cache.sticky = admin->cache.counter > 0;

		if (admin->vtype == VCAP_TYPE_ES0)
			lan9645x_es0_read_esdx_counter(lan9645x, admin, start);
	}
}

static void __lan9645x_vcap_range_init(struct lan9645x *lan9645x,
				       struct vcap_admin *admin, u32 addr,
				       u32 count)
{
	lan_wr(VCAP_MV_CFG_MV_NUM_POS_SET(0) |
	       VCAP_MV_CFG_MV_SIZE_SET(count - 1),
	       lan9645x, VCAP_MV_CFG(admin->tgt_inst));

	lan_wr(VCAP_UPDATE_CTRL_UPDATE_CMD_SET(VCAP_CMD_INITIALIZE) |
	       VCAP_UPDATE_CTRL_UPDATE_ENTRY_DIS_SET(0) |
	       VCAP_UPDATE_CTRL_UPDATE_ACTION_DIS_SET(0) |
	       VCAP_UPDATE_CTRL_UPDATE_CNT_DIS_SET(0) |
	       VCAP_UPDATE_CTRL_UPDATE_ADDR_SET(addr) |
	       VCAP_UPDATE_CTRL_CLEAR_CACHE_SET(true) |
	       VCAP_UPDATE_CTRL_UPDATE_SHOT_SET(1),
	       lan9645x, VCAP_UPDATE_CTRL(admin->tgt_inst));

	lan9645x_vcap_wait_update(lan9645x, admin->tgt_inst);
}

static void lan9645x_vcap_range_init(struct net_device *dev,
				     struct vcap_admin *admin, u32 addr,
				     u32 count)
{
	struct lan9645x *lan9645x;

	lan9645x = lan9645x_from_netdev(dev);
	if (IS_ERR_OR_NULL(lan9645x)) {
		dev_err(&dev->dev, "net device is not a DSA port.\n");
		return;
	}

	__lan9645x_vcap_range_init(lan9645x, admin, addr, count);
}

static void lan9645x_vcap_update(struct net_device *dev,
				 struct vcap_admin *admin,
				 enum vcap_command cmd,
				 enum vcap_selection sel,
				 u32 addr)
{
	struct lan9645x *lan9645x;
	bool clear;

	lan9645x = lan9645x_from_netdev(dev);
	if (IS_ERR_OR_NULL(lan9645x)) {
		dev_err(&dev->dev, "net device is not a DSA port.\n");
		return;
	}

	clear = (cmd == VCAP_CMD_INITIALIZE);

	lan_wr(VCAP_MV_CFG_MV_NUM_POS_SET(0) |
	       VCAP_MV_CFG_MV_SIZE_SET(0),
	       lan9645x, VCAP_MV_CFG(admin->tgt_inst));

	lan_wr(VCAP_UPDATE_CTRL_UPDATE_CMD_SET(cmd) |
	       VCAP_UPDATE_CTRL_UPDATE_ENTRY_DIS_SET((VCAP_SEL_ENTRY & sel) == 0) |
	       VCAP_UPDATE_CTRL_UPDATE_ACTION_DIS_SET((VCAP_SEL_ACTION & sel) == 0) |
	       VCAP_UPDATE_CTRL_UPDATE_CNT_DIS_SET((VCAP_SEL_COUNTER & sel) == 0) |
	       VCAP_UPDATE_CTRL_UPDATE_ADDR_SET(addr) |
	       VCAP_UPDATE_CTRL_CLEAR_CACHE_SET(clear) |
	       VCAP_UPDATE_CTRL_UPDATE_SHOT,
	       lan9645x, VCAP_UPDATE_CTRL(admin->tgt_inst));

	lan9645x_vcap_wait_update(lan9645x, admin->tgt_inst);
}

static void lan9645x_vcap_move(struct net_device *dev,
			       struct vcap_admin *admin,
			       u32 addr, int offset, int count)
{
	struct lan9645x *lan9645x;
	enum vcap_command cmd;
	u16 mv_num_pos;
	u16 mv_size;

	lan9645x = lan9645x_from_netdev(dev);
	if (IS_ERR_OR_NULL(lan9645x)) {
		dev_err(&dev->dev, "net device is not a DSA port.\n");
		return;
	}

	/* The move.offset is applied uniformly for insertion/deletion with
	 * elem.addr += move.offset. Therefore, we move down for negative
	 * offsets and up for positive offsets
	 */
	mv_size = count - 1;
	if (offset > 0) {
		mv_num_pos = offset - 1;
		cmd = VCAP_CMD_MOVE_UP;
	} else {
		mv_num_pos = -offset - 1;
		cmd = VCAP_CMD_MOVE_DOWN;
	}

	lan_wr(VCAP_MV_CFG_MV_NUM_POS_SET(mv_num_pos) |
	       VCAP_MV_CFG_MV_SIZE_SET(mv_size),
	       lan9645x, VCAP_MV_CFG(admin->tgt_inst));

	lan_wr(VCAP_UPDATE_CTRL_UPDATE_CMD_SET(cmd) |
	       VCAP_UPDATE_CTRL_UPDATE_ENTRY_DIS_SET(0) |
	       VCAP_UPDATE_CTRL_UPDATE_ACTION_DIS_SET(0) |
	       VCAP_UPDATE_CTRL_UPDATE_CNT_DIS_SET(0) |
	       VCAP_UPDATE_CTRL_UPDATE_ADDR_SET(addr) |
	       VCAP_UPDATE_CTRL_CLEAR_CACHE_SET(false) |
	       VCAP_UPDATE_CTRL_UPDATE_SHOT,
	       lan9645x, VCAP_UPDATE_CTRL(admin->tgt_inst));

	lan9645x_vcap_wait_update(lan9645x, admin->tgt_inst);
}

/* Return the list of keysets for the vcap port configuration */
static int lan9645x_vcap_is1_get_port_keysets(struct net_device *ndev, int lookup,
					      struct vcap_keyset_list *keysetlist,
					      u16 l3_proto)
{
	struct lan9645x_port *port = lan9645x_port_from_netdev(ndev);
	struct lan9645x *lan9645x = port->lan9645x;
	u32 val, vcap_cfg;

	val = lan_rd(lan9645x, ANA_VCAP_S1_CFG(port->chip_port, lookup));
	vcap_cfg = lan_rd(lan9645x, ANA_VCAP_CFG(port->chip_port));

	/* Collect all keysets for the port in a list */
	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_IP) {
		switch (ANA_VCAP_S1_CFG_KEY_IP4_CFG_GET(val)) {
		case VCAP_IS1_PS_IPV4_7TUPLE:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_7TUPLE);
			break;
		case VCAP_IS1_PS_IPV4_5TUPLE_IP4:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_5TUPLE_IP4);
			break;
		case VCAP_IS1_PS_IPV4_NORMAL:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_NORMAL);
			vcap_keyset_list_add(keysetlist, VCAP_KFS_NORMAL_DMAC);
			break;
		case VCAP_IS1_PS_IPV4_DBL_VID:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_DBL_VID);
			break;
		case VCAP_IS1_PS_IPV4_DMAC_VID:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_DMAC_VID);
			break;
		}
	}

	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_IPV6) {
		switch (ANA_VCAP_S1_CFG_KEY_IP6_CFG_GET(val)) {
		case VCAP_IS1_PS_IPV6_NORMAL:
		case VCAP_IS1_PS_IPV6_NORMAL_IP6:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_NORMAL);
			vcap_keyset_list_add(keysetlist, VCAP_KFS_NORMAL_IP6);
			vcap_keyset_list_add(keysetlist, VCAP_KFS_NORMAL_IP6_DMAC);
			break;
		case VCAP_IS1_PS_IPV6_5TUPLE_IP6:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_5TUPLE_IP6);
			break;
		case VCAP_IS1_PS_IPV6_7TUPLE:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_7TUPLE);
			break;
		case VCAP_IS1_PS_IPV6_5TUPLE_IP4:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_5TUPLE_IP4);
			break;
		case VCAP_IS1_PS_IPV6_DMAC_VID:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_DMAC_VID);
			break;
		case VCAP_IS1_PS_IPV6_DBL_VID:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_DBL_VID);
			break;
		}
	}

	switch (ANA_VCAP_S1_CFG_KEY_OTHER_CFG_GET(val)) {
	case VCAP_IS1_PS_OTHER_7TUPLE:
		vcap_keyset_list_add(keysetlist, VCAP_KFS_7TUPLE);
		break;
	case VCAP_IS1_PS_OTHER_NORMAL:
		if (ANA_VCAP_CFG_S1_DMAC_DIP_ENA_GET(vcap_cfg) & BIT(lookup))
			vcap_keyset_list_add(keysetlist, VCAP_KFS_NORMAL_DMAC);
		else
			vcap_keyset_list_add(keysetlist, VCAP_KFS_NORMAL);
		break;
	case VCAP_IS1_PS_OTHER_DBL_VID:
		vcap_keyset_list_add(keysetlist, VCAP_KFS_DBL_VID);
		break;
	case VCAP_IS1_PS_OTHER_DMAC_VID:
		vcap_keyset_list_add(keysetlist, VCAP_KFS_DMAC_VID);
		break;
	}

	return 0;
}

static int
lan9645x_vcap_is2_get_port_keysets(struct net_device *dev, int lookup,
				   struct vcap_keyset_list *keysetlist,
				   u16 l3_proto)
{
	struct dsa_port *dp = dsa_port_from_netdev(dev);
	struct lan9645x *lan9645x = lan9645x_from_netdev(dev);
	struct lan9645x_port *port = lan9645x->ports[dp->index];
	bool found = false;
	u32 val;

	val = lan_rd(lan9645x, ANA_VCAP_S2_CFG(port->chip_port));

	/* Collect all keysets for the port in a list */
	if (l3_proto == ETH_P_ALL)
		vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_ETYPE);

	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_802_2) {
		vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_LLC);
		found = true;
	}

	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_SNAP) {
		if (ANA_VCAP_S2_CFG_SNAP_DIS_GET(val) & (BIT(0) << lookup))
			vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_LLC);
		else
			vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_SNAP);

		found = true;
	}

	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_CFM ||
	    l3_proto == ETH_P_SLOW || l3_proto == 0x88ee) {
		if (ANA_VCAP_S2_CFG_OAM_DIS_GET(val) & (BIT(0) << lookup))
			vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_ETYPE);
		else
			vcap_keyset_list_add(keysetlist, VCAP_KFS_OAM);

		found = true;
	}

	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_ARP) {
		if (ANA_VCAP_S2_CFG_ARP_DIS_GET(val) & (BIT(0) << lookup))
			vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_ETYPE);
		else
			vcap_keyset_list_add(keysetlist, VCAP_KFS_ARP);

		found = true;
	}

	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_IP) {
		if (ANA_VCAP_S2_CFG_IP_OTHER_DIS_GET(val) & (BIT(0) << lookup))
			vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_ETYPE);
		else
			vcap_keyset_list_add(keysetlist, VCAP_KFS_IP4_OTHER);

		if (ANA_VCAP_S2_CFG_IP_TCPUDP_DIS_GET(val) & (BIT(0) << lookup))
			vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_ETYPE);
		else
			vcap_keyset_list_add(keysetlist, VCAP_KFS_IP4_TCP_UDP);

		found = true;
	}

	if (l3_proto == ETH_P_ALL || l3_proto == ETH_P_IPV6) {
		switch (ANA_VCAP_S2_CFG_IP6_CFG_GET(val) & (0x3 << lookup)) {
		case VCAP_IS2_PS_IPV6_TCPUDP_OTHER:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_IP6_OTHER);
			vcap_keyset_list_add(keysetlist, VCAP_KFS_IP6_TCP_UDP);
			break;
		case VCAP_IS2_PS_IPV6_STD:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_IP6_STD);
			break;
		case VCAP_IS2_PS_IPV6_IP4_TCPUDP_IP4_OTHER:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_IP4_OTHER);
			vcap_keyset_list_add(keysetlist, VCAP_KFS_IP4_TCP_UDP);
			break;
		case VCAP_IS2_PS_IPV6_MAC_ETYPE:
			vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_ETYPE);
			break;
		}

		found = true;
	}

	if (!found)
		vcap_keyset_list_add(keysetlist, VCAP_KFS_MAC_ETYPE);

	return 0;
}

static enum vcap_keyfield_set
lan9645x_vcap_validate_keyset(struct net_device *dev, struct vcap_admin *admin,
			      struct vcap_rule *rule,
			      struct vcap_keyset_list *kslist, u16 l3_proto)
{
	struct vcap_keyset_list keysetlist = {};
	enum vcap_keyfield_set keysets[10] = {};
	int lookup;
	int err;

	if (!kslist || kslist->cnt == 0)
		return -ENOENT;

	keysetlist.max = ARRAY_SIZE(keysets);
	keysetlist.keysets = keysets;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		lookup = lan9645x_vcap_is1_cid_to_lookup(rule->vcap_chain_id);
		err = lan9645x_vcap_is1_get_port_keysets(dev, lookup, &keysetlist,
							 l3_proto);
		break;
	case VCAP_TYPE_IS2:
		lookup = lan9645x_vcap_is2_cid_to_lookup(rule->vcap_chain_id);
		err = lan9645x_vcap_is2_get_port_keysets(dev, lookup, &keysetlist,
							 l3_proto);
		break;
	case VCAP_TYPE_ES0:
		return kslist->keysets[0];
	default:
		pr_err("vcap type: %s not supported\n",
		       lan9645x_vcaps[admin->vtype].name);
		return -ENOENT;
	}

	if (err)
		return -ENOENT;

	/* Check if there is a match and return the match */
	for (int i = 0; i < kslist->cnt; ++i) {
		for (int j = 0; j < keysetlist.cnt; ++j) {
			if (kslist->keysets[i] == keysets[j])
				return kslist->keysets[i];
		}
	}

	return -ENOENT;
}

static struct vcap_operations lan9645x_vcap_ops = {
	.validate_keyset = lan9645x_vcap_validate_keyset,
	.add_default_fields = lan9645x_vcap_add_default_fields,
	.cache_erase = lan9645x_vcap_cache_erase,
	.cache_write = lan9645x_vcap_cache_write,
	.cache_read = lan9645x_vcap_cache_read,
	.init = lan9645x_vcap_range_init,
	.update = lan9645x_vcap_update,
	.move = lan9645x_vcap_move,
	.port_info = lan9645x_vcap_port_info,
};

static void lan9645x_vcap_admin_free(struct vcap_admin *admin)
{
	if (!admin)
		return;

	kfree(admin->cache.keystream);
	kfree(admin->cache.maskstream);
	kfree(admin->cache.actionstream);
	kfree(admin);
}

static struct vcap_admin *
lan9645x_vcap_admin_alloc(struct lan9645x *lan9645x, struct vcap_control *ctrl,
			  const struct lan9645x_vcap_inst *cfg)
{
	struct vcap_admin *admin;

	admin = kzalloc(sizeof(*admin), GFP_KERNEL);
	if (!admin)
		return ERR_PTR(-ENOMEM);

	admin->vctrl = ctrl;
	INIT_LIST_HEAD(&admin->list);
	INIT_LIST_HEAD(&admin->rules);
	INIT_LIST_HEAD(&admin->enabled);

	admin->vtype = cfg->vtype;
	admin->vinst = 0;
	admin->ingress = cfg->ingress;
	admin->w32be = true;
	admin->tgt_inst = cfg->tgt_inst;

	admin->lookups = cfg->lookups;
	admin->lookups_per_instance = cfg->lookups;

	admin->first_cid = cfg->first_cid;
	admin->last_cid = cfg->last_cid;

	admin->cache.keystream = kzalloc(STREAMSIZE, GFP_KERNEL);
	admin->cache.maskstream = kzalloc(STREAMSIZE, GFP_KERNEL);
	admin->cache.actionstream = kzalloc(STREAMSIZE, GFP_KERNEL);
	if (!admin->cache.keystream ||
	    !admin->cache.maskstream ||
	    !admin->cache.actionstream) {
		lan9645x_vcap_admin_free(admin);
		return ERR_PTR(-ENOMEM);
	}

	return admin;
}

static void lan9645x_vcap_block_init(struct lan9645x *lan9645x,
				     struct vcap_admin *admin,
				     struct lan9645x_vcap_inst *cfg)
{
	admin->first_valid_addr = 0;
	admin->last_used_addr = cfg->count;
	admin->last_valid_addr = cfg->count - 1;

	lan_wr(VCAP_CORE_IDX_CORE_IDX_SET(0),
	       lan9645x, VCAP_CORE_IDX(admin->tgt_inst));
	lan_wr(VCAP_CORE_MAP_CORE_MAP_SET(1),
	       lan9645x, VCAP_CORE_MAP(admin->tgt_inst));

	__lan9645x_vcap_range_init(lan9645x, admin, admin->first_valid_addr,
				   admin->last_valid_addr -
				   admin->first_valid_addr + 1);
}

static void lan9645x_vcap_port_key_init(struct lan9645x *lan9645x,
					struct vcap_admin *admin)
{
	u32 val;
	int p;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		/* We effectively disable the KEY_RT frame type classification by
		 * configuring it to 0x7. This ensures KEY_RT frames will use the
		 * same keyset as KEY_OTHER.
		 */
		val = ANA_VCAP_S1_CFG_KEY_IP6_CFG_SET(VCAP_IS1_PS_IPV6_5TUPLE_IP6) |
			ANA_VCAP_S1_CFG_KEY_IP4_CFG_SET(VCAP_IS1_PS_IPV4_5TUPLE_IP4) |
			ANA_VCAP_S1_CFG_KEY_OTHER_CFG_SET(VCAP_IS1_PS_OTHER_NORMAL) |
			ANA_VCAP_S1_CFG_KEY_RT_CFG_SET(0x7);

		lan9645x_for_each_chipport(lan9645x, p) {
			for (int l = 0; l < LAN9645X_IS1_LOOKUPS; ++l)
				lan_wr(val, lan9645x, ANA_VCAP_S1_CFG(p, l));

			lan_rmw(ANA_VCAP_CFG_S1_ENA_SET(true),
				ANA_VCAP_CFG_S1_ENA, lan9645x,
				ANA_VCAP_CFG(p));
		}

		for (int l = 0; l < LAN9645X_IS1_LOOKUPS; ++l)
			lan_wr(val, lan9645x, ANA_VCAP_S1_CFG(CPU_PORT, l));

		lan_rmw(ANA_VCAP_CFG_S1_ENA_SET(true),
			ANA_VCAP_CFG_S1_ENA, lan9645x,
			ANA_VCAP_CFG(CPU_PORT));

		break;
	case VCAP_TYPE_IS2:
		val = ANA_VCAP_S2_CFG_ENA_SET(true) |
			ANA_VCAP_S2_CFG_ISDX_ENA_SET(0x3) |
			ANA_VCAP_S2_CFG_IP6_CFG_LOOKUP1_SET(VCAP_IS2_PS_IPV6_TCPUDP_OTHER) |
			ANA_VCAP_S2_CFG_IP6_CFG_LOOKUP2_SET(VCAP_IS2_PS_IPV6_TCPUDP_OTHER);

		lan9645x_for_each_chipport(lan9645x, p)
			lan_wr(val, lan9645x, ANA_VCAP_S2_CFG(p));

		lan_wr(val, lan9645x, ANA_VCAP_S2_CFG(CPU_PORT));
		break;
	case VCAP_TYPE_ES0:
		lan9645x_for_each_chipport(lan9645x, p)
			lan_rmw(REW_PORT_CFG_ES0_EN_SET(true),
				REW_PORT_CFG_ES0_EN, lan9645x,
				REW_PORT_CFG(p));

		lan_rmw(REW_PORT_CFG_ES0_EN_SET(true),
			REW_PORT_CFG_ES0_EN, lan9645x,
			REW_PORT_CFG(CPU_PORT));
		break;
	default:
		pr_err("vcap type: %s not supported\n",
		       lan9645x_vcaps[admin->vtype].name);
		break;
	}
}

static void lan9645x_vcap_port_key_disable(struct lan9645x *lan9645x,
					   struct vcap_admin *admin)
{
	int p;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		lan9645x_for_each_chipport(lan9645x, p)
			lan_rmw(ANA_VCAP_CFG_S1_ENA_SET(false),
				ANA_VCAP_CFG_S1_ENA, lan9645x,
				ANA_VCAP_CFG(p));

		lan_rmw(ANA_VCAP_CFG_S1_ENA_SET(false),
			ANA_VCAP_CFG_S1_ENA, lan9645x,
			ANA_VCAP_CFG(CPU_PORT));

		break;
	case VCAP_TYPE_IS2:
		lan9645x_for_each_chipport(lan9645x, p)
			lan_wr(0, lan9645x, ANA_VCAP_S2_CFG(p));

		break;
	case VCAP_TYPE_ES0:
		lan9645x_for_each_chipport(lan9645x, p)
			lan_rmw(REW_PORT_CFG_ES0_EN_SET(false),
				REW_PORT_CFG_ES0_EN, lan9645x,
				REW_PORT_CFG(p));
		break;
	default:
		pr_err("vcap type: %s not supported\n",
		       lan9645x_vcaps[admin->vtype].name);
		break;
	}
}

/* Get the port keyset for the vcap lookup */
int lan9645x_vcap_get_port_keyset(struct net_device *ndev,
				  struct vcap_admin *admin, int cid, u16 l3_proto,
				  struct vcap_keyset_list *keysetlist)
{
	int err = 0;
	int lookup;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		lookup = lan9645x_vcap_is1_cid_to_lookup(cid);
		err = lan9645x_vcap_is1_get_port_keysets(ndev, lookup,
							 keysetlist, l3_proto);
		break;
	case VCAP_TYPE_IS2:
		lookup = lan9645x_vcap_is2_cid_to_lookup(cid);
		err = lan9645x_vcap_is2_get_port_keysets(ndev, lookup,
							 keysetlist, l3_proto);
		break;
	case VCAP_TYPE_ES0:
		err = lan9645x_vcap_es0_get_port_keysets(ndev, keysetlist);
		break;
	default:
		pr_err("%s:%d: vcap type: %d not supported\n", __func__,
		       __LINE__, admin->vtype);
		break;
	}
	return err;
}

/* The keyset_to_*_ps() helpers are the inverse of the decoding done in
 * lan9645x_vcap_is1/is2_get_port_keysets(): they map a chosen keyset back to
 * the port-keyset-selection value programmed into the hardware registers.
 */
static u32 lan9645x_vcap_is1_keyset_to_ipv4_ps(enum vcap_keyfield_set keyset)
{
	switch (keyset) {
	case VCAP_KFS_7TUPLE:
		return VCAP_IS1_PS_IPV4_7TUPLE;
	case VCAP_KFS_5TUPLE_IP4:
		return VCAP_IS1_PS_IPV4_5TUPLE_IP4;
	case VCAP_KFS_NORMAL:
	case VCAP_KFS_NORMAL_DMAC:
		return VCAP_IS1_PS_IPV4_NORMAL;
	case VCAP_KFS_DBL_VID:
		return VCAP_IS1_PS_IPV4_DBL_VID;
	case VCAP_KFS_DMAC_VID:
		return VCAP_IS1_PS_IPV4_DMAC_VID;
	default:
		return VCAP_IS1_PS_IPV4_7TUPLE;
	}
}

static u32 lan9645x_vcap_is1_keyset_to_ipv6_ps(enum vcap_keyfield_set keyset)
{
	switch (keyset) {
	case VCAP_KFS_NORMAL:
		return VCAP_IS1_PS_IPV6_NORMAL;
	case VCAP_KFS_NORMAL_IP6:
	case VCAP_KFS_NORMAL_IP6_DMAC:
		return VCAP_IS1_PS_IPV6_NORMAL_IP6;
	case VCAP_KFS_5TUPLE_IP6:
		return VCAP_IS1_PS_IPV6_5TUPLE_IP6;
	case VCAP_KFS_7TUPLE:
		return VCAP_IS1_PS_IPV6_7TUPLE;
	case VCAP_KFS_5TUPLE_IP4:
		return VCAP_IS1_PS_IPV6_5TUPLE_IP4;
	case VCAP_KFS_DMAC_VID:
		return VCAP_IS1_PS_IPV6_DMAC_VID;
	case VCAP_KFS_DBL_VID:
		return VCAP_IS1_PS_IPV6_DBL_VID;
	default:
		return VCAP_IS1_PS_IPV6_7TUPLE;
	}
}

static u32 lan9645x_vcap_is1_keyset_to_other_ps(enum vcap_keyfield_set keyset)
{
	switch (keyset) {
	case VCAP_KFS_7TUPLE:
		return VCAP_IS1_PS_OTHER_7TUPLE;
	case VCAP_KFS_NORMAL:
	case VCAP_KFS_NORMAL_DMAC:
		return VCAP_IS1_PS_OTHER_NORMAL;
	case VCAP_KFS_DBL_VID:
		return VCAP_IS1_PS_OTHER_DBL_VID;
	case VCAP_KFS_DMAC_VID:
		return VCAP_IS1_PS_OTHER_DMAC_VID;
	default:
		return VCAP_IS1_PS_OTHER_NORMAL;
	}
}

static void lan9645x_vcap_is1_dmac_enable(struct lan9645x_port *port, int lookup,
					  bool enable)
{
	struct lan9645x *lan9645x = port->lan9645x;
	u32 val = enable ? BIT(lookup) : 0;

	lan_rmw(ANA_VCAP_CFG_S1_DMAC_DIP_ENA_SET(val),
		ANA_VCAP_CFG_S1_DMAC_DIP_ENA_SET(BIT(lookup)),
		lan9645x, ANA_VCAP_CFG(port->chip_port));
}

static void lan9645x_vcap_is1_set_ipv4(struct lan9645x_port *port, int lookup,
				       enum vcap_keyfield_set keyset)
{
	lan_rmw(ANA_VCAP_S1_CFG_KEY_IP4_CFG_SET(lan9645x_vcap_is1_keyset_to_ipv4_ps(keyset)),
		ANA_VCAP_S1_CFG_KEY_IP4_CFG, port->lan9645x,
		ANA_VCAP_S1_CFG(port->chip_port, lookup));

	lan9645x_vcap_is1_dmac_enable(port, lookup,
				      keyset == VCAP_KFS_NORMAL_DMAC);
}

static void lan9645x_vcap_is1_set_ipv6(struct lan9645x_port *port, int lookup,
				       enum vcap_keyfield_set keyset)
{
	lan_rmw(ANA_VCAP_S1_CFG_KEY_IP6_CFG_SET(lan9645x_vcap_is1_keyset_to_ipv6_ps(keyset)),
		ANA_VCAP_S1_CFG_KEY_IP6_CFG, port->lan9645x,
		ANA_VCAP_S1_CFG(port->chip_port, lookup));

	lan9645x_vcap_is1_dmac_enable(port, lookup,
				      keyset == VCAP_KFS_NORMAL_IP6_DMAC);
}

static void lan9645x_vcap_is1_set_other(struct lan9645x_port *port, int lookup,
					enum vcap_keyfield_set keyset)
{
	lan_rmw(ANA_VCAP_S1_CFG_KEY_OTHER_CFG_SET(lan9645x_vcap_is1_keyset_to_other_ps(keyset)),
		ANA_VCAP_S1_CFG_KEY_OTHER_CFG, port->lan9645x,
		ANA_VCAP_S1_CFG(port->chip_port, lookup));

	lan9645x_vcap_is1_dmac_enable(port, lookup,
				      keyset == VCAP_KFS_NORMAL_DMAC);
}

static void lan9645x_vcap_is1_set_port_keyset(struct net_device *ndev, int lookup,
					      enum vcap_keyfield_set keyset,
					      u16 l3_proto)
{
	struct lan9645x_port *port = lan9645x_port_from_netdev(ndev);

	switch (l3_proto) {
	case ETH_P_IP:
		lan9645x_vcap_is1_set_ipv4(port, lookup, keyset);
		break;
	case ETH_P_IPV6:
		lan9645x_vcap_is1_set_ipv6(port, lookup, keyset);
		break;
	case ETH_P_ALL:
		lan9645x_vcap_is1_set_ipv4(port, lookup, keyset);
		lan9645x_vcap_is1_set_ipv6(port, lookup, keyset);
		lan9645x_vcap_is1_set_other(port, lookup, keyset);
		break;
	default:
		lan9645x_vcap_is1_set_other(port, lookup, keyset);
		break;
	}
}

static u32 lan9645x_vcap_is2_keyset_to_ip6_ps(enum vcap_keyfield_set keyset)
{
	switch (keyset) {
	case VCAP_KFS_IP6_OTHER:
	case VCAP_KFS_IP6_TCP_UDP:
		return VCAP_IS2_PS_IPV6_TCPUDP_OTHER;
	case VCAP_KFS_IP6_STD:
		return VCAP_IS2_PS_IPV6_STD;
	case VCAP_KFS_IP4_OTHER:
	case VCAP_KFS_IP4_TCP_UDP:
		return VCAP_IS2_PS_IPV6_IP4_TCPUDP_IP4_OTHER;
	default:
		return VCAP_IS2_PS_IPV6_MAC_ETYPE;
	}
}

static void lan9645x_vcap_is2_set_ip6(struct lan9645x *lan9645x, int portno,
				      int lookup, u32 ps)
{
	u32 val, mask;

	if (lookup == 0) {
		val = ANA_VCAP_S2_CFG_IP6_CFG_LOOKUP1_SET(ps);
		mask = ANA_VCAP_S2_CFG_IP6_CFG_LOOKUP1;
	} else {
		val = ANA_VCAP_S2_CFG_IP6_CFG_LOOKUP2_SET(ps);
		mask = ANA_VCAP_S2_CFG_IP6_CFG_LOOKUP2;
	}

	lan_rmw(val, mask, lan9645x, ANA_VCAP_S2_CFG(portno));
}

static void lan9645x_vcap_is2_set_port_keyset(struct net_device *ndev, int lookup,
					      enum vcap_keyfield_set keyset,
					      u16 l3_proto)
{
	struct lan9645x_port *port = lan9645x_port_from_netdev(ndev);
	struct lan9645x *lan9645x = port->lan9645x;
	int portno = port->chip_port;
	u32 lk_bit = BIT(lookup);
	u32 dis, val, mask;

	switch (l3_proto) {
	case ETH_P_ARP:
		dis = keyset == VCAP_KFS_MAC_ETYPE ? lk_bit : 0;
		lan_rmw(ANA_VCAP_S2_CFG_ARP_DIS_SET(dis),
			ANA_VCAP_S2_CFG_ARP_DIS_SET(lk_bit),
			lan9645x, ANA_VCAP_S2_CFG(portno));
		break;
	case ETH_P_IP:
		dis = keyset == VCAP_KFS_MAC_ETYPE ? lk_bit : 0;
		lan_rmw(ANA_VCAP_S2_CFG_IP_TCPUDP_DIS_SET(dis) |
			ANA_VCAP_S2_CFG_IP_OTHER_DIS_SET(dis),
			ANA_VCAP_S2_CFG_IP_TCPUDP_DIS_SET(lk_bit) |
			ANA_VCAP_S2_CFG_IP_OTHER_DIS_SET(lk_bit),
			lan9645x, ANA_VCAP_S2_CFG(portno));
		break;
	case ETH_P_IPV6:
		lan9645x_vcap_is2_set_ip6(lan9645x, portno, lookup,
					  lan9645x_vcap_is2_keyset_to_ip6_ps(keyset));
		break;
	default:
		/* ETH_P_ALL and unhandled protocols: classify everything as
		 * MAC_ETYPE (SNAP/LLC frames keep their MAC_LLC/MAC_SNAP type).
		 */
		val = ANA_VCAP_S2_CFG_ARP_DIS_SET(lk_bit) |
		      ANA_VCAP_S2_CFG_IP_TCPUDP_DIS_SET(lk_bit) |
		      ANA_VCAP_S2_CFG_IP_OTHER_DIS_SET(lk_bit) |
		      ANA_VCAP_S2_CFG_OAM_DIS_SET(lk_bit);
		mask = val;
		lan_rmw(val, mask, lan9645x, ANA_VCAP_S2_CFG(portno));
		lan9645x_vcap_is2_set_ip6(lan9645x, portno, lookup,
					  VCAP_IS2_PS_IPV6_MAC_ETYPE);
		break;
	}
}

/* Set the port keyset for the vcap lookup. */
void lan9645x_vcap_set_port_keyset(struct net_device *ndev,
				   struct vcap_admin *admin, int cid,
				   u16 l3_proto, enum vcap_keyfield_set keyset)
{
	int lookup;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		lookup = lan9645x_vcap_is1_cid_to_lookup(cid);
		lan9645x_vcap_is1_set_port_keyset(ndev, lookup, keyset, l3_proto);
		break;
	case VCAP_TYPE_IS2:
		lookup = lan9645x_vcap_is2_cid_to_lookup(cid);
		lan9645x_vcap_is2_set_port_keyset(ndev, lookup, keyset, l3_proto);
		break;
	case VCAP_TYPE_ES0:
		/* No keyset selection */
		break;
	default:
		pr_err("%s:%d: vcap type: %d not supported\n", __func__,
		       __LINE__, admin->vtype);
		break;
	}
}

/* Snapshot the raw port keyset-selection registers for the lookup that cid
 * maps to. Setting a template keyset can reprogram several frame-type
 * selectors at once (e.g. forcing the whole lookup to MAC_ETYPE), which a
 * per-keyset restore cannot undo, so save and replay the registers verbatim.
 */
void lan9645x_vcap_save_port_keyset(struct net_device *ndev,
				    struct vcap_admin *admin, int cid,
				    struct lan9645x_port_keyset_snapshot *snap)
{
	struct lan9645x_port *port = lan9645x_port_from_netdev(ndev);
	struct lan9645x *lan9645x = port->lan9645x;
	int portno = port->chip_port;
	int lookup;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		lookup = lan9645x_vcap_is1_cid_to_lookup(cid);
		snap->cfg = lan_rd(lan9645x, ANA_VCAP_S1_CFG(portno, lookup));
		snap->dmac = lan_rd(lan9645x, ANA_VCAP_CFG(portno));
		break;
	case VCAP_TYPE_IS2:
		snap->cfg = lan_rd(lan9645x, ANA_VCAP_S2_CFG(portno));
		break;
	default:
		break;
	}
}

void lan9645x_vcap_restore_port_keyset(struct net_device *ndev,
				       struct vcap_admin *admin, int cid,
				       const struct lan9645x_port_keyset_snapshot *snap)
{
	struct lan9645x_port *port = lan9645x_port_from_netdev(ndev);
	struct lan9645x *lan9645x = port->lan9645x;
	int portno = port->chip_port;
	int lookup;

	switch (admin->vtype) {
	case VCAP_TYPE_IS1:
		lookup = lan9645x_vcap_is1_cid_to_lookup(cid);
		lan_wr(snap->cfg, lan9645x, ANA_VCAP_S1_CFG(portno, lookup));
		/* Restore only S1_DMAC_DIP_ENA - the only ANA_VCAP_CFG field the
		 * keyset path changes. S1_SMAC_ENA and the rest are owned by
		 * other features (e.g. HSR/PRP) and must be left untouched.
		 */
		lan_rmw(snap->dmac, ANA_VCAP_CFG_S1_DMAC_DIP_ENA, lan9645x,
			ANA_VCAP_CFG(portno));
		break;
	case VCAP_TYPE_IS2:
		lan_wr(snap->cfg, lan9645x, ANA_VCAP_S2_CFG(portno));
		break;
	default:
		break;
	}
}

static struct net_device *nl_to_ndev(void *priv)
{
	struct lan9645x *lan9645x = priv;
	struct net_device *ndev;
	int p;

	lan9645x_for_each_chipport(lan9645x, p) {
		ndev = lan9645x_chipport_to_ndev(lan9645x, p);
		if (ndev)
			return ndev;
	}
	return NULL;
}

int lan9645x_vcap_init(struct lan9645x *lan9645x)
{
	struct vcap_admin *admin, *admin_next;
	struct lan9645x_vcap_inst *cfg;
	struct vcap_control *ctrl;
	struct dentry *dir;
	int p, err;

	ctrl = kzalloc(sizeof(*ctrl), GFP_KERNEL);
	if (!ctrl)
		return -ENOMEM;

	ctrl->vcaps = lan9645x_vcaps;
	ctrl->stats = &lan9645x_vcap_stats;
	ctrl->ops = &lan9645x_vcap_ops;

	INIT_LIST_HEAD(&ctrl->list);
	mutex_init(&ctrl->lock);
	for (int i = 0; i < ARRAY_SIZE(lan9645x_vcap_inst_cfg); ++i) {
		cfg = &lan9645x_vcap_inst_cfg[i];

		admin = lan9645x_vcap_admin_alloc(lan9645x, ctrl, cfg);
		if (IS_ERR(admin)) {
			err = PTR_ERR(admin);
			goto err_free;
		}

		lan9645x_vcap_block_init(lan9645x, admin, cfg);
		lan9645x_vcap_port_key_init(lan9645x, admin);

		list_add_tail(&admin->list, &ctrl->list);
	}

	dir = vcap_debugfs(lan9645x->dev, lan9645x->debugfs_root, ctrl);
	lan9645x_for_each_chipport(lan9645x, p) {
		lan_rmw(ANA_VCAP_S2_CFG_ENA_SET(true),
			ANA_VCAP_S2_CFG_ENA, lan9645x,
			ANA_VCAP_S2_CFG(p));

		lan_rmw(ANA_VCAP_CFG_S1_ENA_SET(true),
			ANA_VCAP_CFG_S1_ENA, lan9645x,
			ANA_VCAP_CFG(p));

		lan_rmw(REW_PORT_CFG_ES0_EN_SET(true),
			REW_PORT_CFG_ES0_EN, lan9645x,
			REW_PORT_CFG(p));
	}

	/* Start the netlink service with any available port */
	err = vcap_netlink_init_from_priv(lan9645x, nl_to_ndev, ctrl);
	if (err < 0)
		goto err_free;

	/* Statistics: Use ESDX from ES0 if hit, otherwise no counting */
	lan_rmw(REW_STAT_CFG_STAT_MODE_SET(1),
		REW_STAT_CFG_STAT_MODE, lan9645x,
		REW_STAT_CFG);

	lan9645x->vcap_ctrl = ctrl;

	return 0;

err_free:
	list_for_each_entry_safe(admin, admin_next, &ctrl->list, list) {
		list_del(&admin->list);
		lan9645x_vcap_admin_free(admin);
	}
	mutex_destroy(&ctrl->lock);
	kfree(ctrl);
	return err;
}

void lan9645x_vcap_deinit(struct lan9645x *lan9645x)
{
	struct vcap_control *ctrl = lan9645x->vcap_ctrl;
	struct vcap_admin *admin, *admin_next;

	if (!ctrl)
		return;

	vcap_netlink_uninit(ctrl);

	list_for_each_entry_safe(admin, admin_next, &ctrl->list, list) {
		lan9645x_vcap_port_key_disable(lan9645x, admin);
		vcap_del_rules(ctrl, admin);
		list_del(&admin->list);
		lan9645x_vcap_admin_free(admin);
	}
	mutex_destroy(&ctrl->lock);
	kfree(ctrl);
}
