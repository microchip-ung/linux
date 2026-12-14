// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2026 Microchip Technology Inc.
 */

#include <linux/bitfield.h>
#include <linux/if_vlan.h>

#include "lan9645x_main.h"
#include "lan9645x_mac_debugfs.h"

#define MACT_CMD_GET_NEXT		4

#define MACT_BUCKETS			\
	((ANA_MACTINDX_BUCKET >> __bf_shf(ANA_MACTINDX_BUCKET)) + 1)
#define MACT_MAX_ENTRIES		(LAN9645X_NUM_MACT_ROWS * MACT_BUCKETS)

static enum macaccess_entry_type
lan9645x_mact_dbg_type(enum mchp_mact_type type)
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

static enum mchp_mact_type lan9645x_mact_dbg_entrytype(u32 entrytype)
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

static int lan9645x_mact_dbg_walk(void *priv, mchp_mact_cb_t cb, void *data)
{
	struct mchp_mact_entry entry = {};
	struct lan9645x *lan9645x = priv;
	bool complete = false;
	u32 mach, macl, maca;
	unsigned int cnt;
	int err = 0;
	u32 type;

	mutex_lock(&lan9645x->mact_lock);

	lan_wr(0, lan9645x, ANA_ANAGEFIL);

	lan_wr(0, lan9645x, ANA_MACHDATA);
	lan_wr(0, lan9645x, ANA_MACLDATA);
	type = ENTRYTYPE_NORMAL;

	for (cnt = 0; cnt <= MACT_MAX_ENTRIES; cnt++) {
		lan_wr(ANA_MACACCESS_ENTRYTYPE_SET(type) |
		       ANA_MACACCESS_MAC_TABLE_CMD_SET(MACT_CMD_GET_NEXT),
		       lan9645x, ANA_MACACCESS);

		err = lan9645x_mac_wait_for_completion(lan9645x, &maca);
		if (err)
			break;

		if (!ANA_MACACCESS_VALID_GET(maca)) {
			complete = true;
			break;
		}

		mach = lan_rd(lan9645x, ANA_MACHDATA);
		macl = lan_rd(lan9645x, ANA_MACLDATA);
		type = ANA_MACACCESS_ENTRYTYPE_GET(maca);

		entry.mac[0] = (mach >> 8) & 0xff;
		entry.mac[1] = mach & 0xff;
		entry.mac[2] = (macl >> 24) & 0xff;
		entry.mac[3] = (macl >> 16) & 0xff;
		entry.mac[4] = (macl >> 8) & 0xff;
		entry.mac[5] = macl & 0xff;
		entry.vid = ANA_MACHDATA_VID_GET(mach);
		entry.dest = ANA_MACACCESS_DEST_IDX_GET(maca);
		entry.type = lan9645x_mact_dbg_entrytype(type);
		entry.age = ANA_MACACCESS_AGED_FLAG_GET(maca);
		entry.cpu_copy = ANA_MACACCESS_MAC_CPU_COPY_GET(maca);
		entry.raw[0] = maca;

		err = cb(data, &entry);
		if (err)
			break;
	}

	mutex_unlock(&lan9645x->mact_lock);

	if (!err && !complete)
		err = -ELOOP;

	return err;
}

static int lan9645x_mact_dbg_learn(void *priv, const struct mchp_mact_cmd *cmd)
{
	struct lan9645x *lan9645x = priv;

	return lan9645x_mact_learn_cpu_copy(lan9645x, cmd->dest, cmd->mac,
					    cmd->vid,
					    lan9645x_mact_dbg_type(cmd->type),
					    cmd->cpu_copy);
}

static int lan9645x_mact_dbg_forget(void *priv, const struct mchp_mact_cmd *cmd)
{
	struct lan9645x *lan9645x = priv;

	return lan9645x_mact_forget(lan9645x, cmd->mac, cmd->vid,
				    lan9645x_mact_dbg_type(cmd->type));
}

static const struct mchp_mact_ops lan9645x_mact_dbg_ops = {
	.raw_header = "MACACCESS",
	.n_raw = 1,
	.max_vid = VLAN_N_VID - 1,
	.max_dest = PGID_AGGR - 1,
	.max_entries = MACT_MAX_ENTRIES,
	.walk = lan9645x_mact_dbg_walk,
	.learn = lan9645x_mact_dbg_learn,
	.forget = lan9645x_mact_dbg_forget,
};

void lan9645x_mac_debugfs_init(struct lan9645x *lan9645x)
{
	int err;

	err = mchp_mact_debugfs_create(lan9645x->dev, lan9645x->debugfs_root,
				       lan9645x, &lan9645x_mact_dbg_ops);
	if (err)
		dev_warn(lan9645x->dev, "Failed to create mact debugfs: %pe\n",
			 ERR_PTR(err));
}
