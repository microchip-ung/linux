// SPDX-License-Identifier: GPL-2.0+
/* Copyright (C) 2026 Microchip Technology Inc.
 */

#include <linux/bitfield.h>
#include <linux/if_vlan.h>

#include "lan966x_main.h"
#include "mact_debugfs.h"

#define MACT_CMD_GET_NEXT		4

#define MACT_ROWS			\
	((ANA_MACTINDX_M_INDEX >> __bf_shf(ANA_MACTINDX_M_INDEX)) + 1)
#define MACT_BUCKETS			\
	((ANA_MACTINDX_BUCKET >> __bf_shf(ANA_MACTINDX_BUCKET)) + 1)
#define MACT_MAX_ENTRIES		(MACT_ROWS * MACT_BUCKETS)

static enum macaccess_entry_type
lan966x_mac_dbg_type(enum mchp_mact_type type)
{
	switch (type) {
	case MCHP_MACT_TYPE_NORMAL:
		return ENTRYTYPE_NORMAL;
	case MCHP_MACT_TYPE_LOCKED:
		return ENTRYTYPE_LOCKED;
	case MCHP_MACT_TYPE_MACV4:
		return ENTRYTYPE_MACV4;
	case MCHP_MACT_TYPE_MACV6:
		return ENTRYTYPE_MACV6;
	}

	return ENTRYTYPE_NORMAL;
}

static enum mchp_mact_type lan966x_mac_dbg_entrytype(u32 entrytype)
{
	switch (entrytype) {
	case ENTRYTYPE_LOCKED:
		return MCHP_MACT_TYPE_LOCKED;
	case ENTRYTYPE_MACV4:
		return MCHP_MACT_TYPE_MACV4;
	case ENTRYTYPE_MACV6:
		return MCHP_MACT_TYPE_MACV6;
	default:
		return MCHP_MACT_TYPE_NORMAL;
	}
}

static int lan966x_mac_dbg_walk(void *priv, mchp_mact_cb_t cb, void *data)
{
	enum macaccess_entry_type type = ENTRYTYPE_NORMAL;
	struct mchp_mact_entry entry = {};
	struct lan966x *lan966x = priv;
	bool complete = false;
	u32 mach, macl, maca;
	unsigned int cnt;
	int err = 0;

	for (cnt = 0; cnt <= MACT_MAX_ENTRIES; cnt++) {
		spin_lock_bh(&lan966x->mac_lock);

		lan966x_mac_select(lan966x, entry.mac, entry.vid);
		lan_wr(ANA_MACACCESS_ENTRYTYPE_SET(type) |
		       ANA_MACACCESS_MAC_TABLE_CMD_SET(MACT_CMD_GET_NEXT),
		       lan966x, ANA_MACACCESS);

		err = lan966x_mac_wait_for_completion(lan966x);
		if (err) {
			spin_unlock_bh(&lan966x->mac_lock);
			break;
		}

		maca = lan_rd(lan966x, ANA_MACACCESS);
		mach = lan_rd(lan966x, ANA_MACHDATA);
		macl = lan_rd(lan966x, ANA_MACLDATA);

		spin_unlock_bh(&lan966x->mac_lock);

		if (!ANA_MACACCESS_VALID_GET(maca)) {
			complete = true;
			break;
		}

		type = ANA_MACACCESS_ENTRYTYPE_GET(maca);

		entry.mac[0] = (mach >> 8) & 0xff;
		entry.mac[1] = mach & 0xff;
		entry.mac[2] = (macl >> 24) & 0xff;
		entry.mac[3] = (macl >> 16) & 0xff;
		entry.mac[4] = (macl >> 8) & 0xff;
		entry.mac[5] = macl & 0xff;
		entry.vid = ANA_MACHDATA_VID_GET(mach);
		entry.dest = ANA_MACACCESS_DEST_IDX_GET(maca);
		entry.type = lan966x_mac_dbg_entrytype(type);
		entry.age = ANA_MACACCESS_AGED_FLAG_GET(maca);
		entry.cpu_copy = ANA_MACACCESS_MAC_CPU_COPY_GET(maca);
		entry.raw[0] = maca;

		err = cb(data, &entry);
		if (err)
			break;
	}

	if (!err && !complete)
		err = -ELOOP;

	return err;
}

static int lan966x_mac_dbg_learn(void *priv, const struct mchp_mact_cmd *cmd)
{
	struct lan966x *lan966x = priv;

	return lan966x_mac_learn_cpu_copy(lan966x, cmd->dest, cmd->cpu_copy,
					  cmd->mac, cmd->vid,
					  lan966x_mac_dbg_type(cmd->type));
}

static int lan966x_mac_dbg_forget(void *priv, const struct mchp_mact_cmd *cmd)
{
	struct lan966x *lan966x = priv;

	return lan966x_mac_forget(lan966x, cmd->mac, cmd->vid,
				  lan966x_mac_dbg_type(cmd->type));
}

static const struct mchp_mact_ops lan966x_mac_dbg_ops = {
	.raw_header = "MACACCESS",
	.n_raw = 1,
	.max_vid = VLAN_N_VID - 1,
	.max_dest = PGID_AGGR - 1,
	.max_entries = MACT_MAX_ENTRIES,
	.walk = lan966x_mac_dbg_walk,
	.learn = lan966x_mac_dbg_learn,
	.forget = lan966x_mac_dbg_forget,
};

void lan966x_mac_debugfs_init(struct lan966x *lan966x)
{
	int err;

	err = mchp_mact_debugfs_create(lan966x->dev, lan966x->debugfs_root,
				       lan966x, &lan966x_mac_dbg_ops);
	if (err)
		dev_warn(lan966x->dev, "Failed to create mact debugfs: %pe\n",
			 ERR_PTR(err));
}
