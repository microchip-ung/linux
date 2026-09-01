/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2026 Microchip Technology Inc. */

#ifndef _MCHP_MACT_DEBUGFS_H_
#define _MCHP_MACT_DEBUGFS_H_

#include <linux/if_ether.h>
#include <linux/types.h>

struct dentry;
struct device;

#define MCHP_MACT_RAW_MAX	4

enum mchp_mact_type {
	MCHP_MACT_TYPE_NORMAL,
	MCHP_MACT_TYPE_LOCKED,
	MCHP_MACT_TYPE_MACV4,
	MCHP_MACT_TYPE_MACV6,
};

struct mchp_mact_entry {
	unsigned char mac[ETH_ALEN];
	u16 vid;
	u16 dest;
	enum mchp_mact_type type;
	u8 age;
	bool cpu_copy;
	u32 raw[MCHP_MACT_RAW_MAX];
};

struct mchp_mact_cmd {
	unsigned char mac[ETH_ALEN];
	u16 vid;
	u16 dest;
	enum mchp_mact_type type;
	bool cpu_copy;
};

typedef int (*mchp_mact_cb_t)(void *data, const struct mchp_mact_entry *entry);

struct mchp_mact_ops {
	const char *raw_header;
	u8 n_raw;
	u16 max_vid;
	u16 max_dest;
	u32 max_entries;
	int (*walk)(void *priv, mchp_mact_cb_t cb, void *data);
	int (*learn)(void *priv, const struct mchp_mact_cmd *cmd);
	int (*forget)(void *priv, const struct mchp_mact_cmd *cmd);
};

#if IS_ENABLED(CONFIG_MCHP_MACT_DEBUGFS)
int mchp_mact_debugfs_create(struct device *dev, struct dentry *parent,
			     void *priv, const struct mchp_mact_ops *ops);
#else
static inline int mchp_mact_debugfs_create(struct device *dev,
					   struct dentry *parent, void *priv,
					   const struct mchp_mact_ops *ops)
{
	return 0;
}
#endif

#endif /* _MCHP_MACT_DEBUGFS_H_ */
