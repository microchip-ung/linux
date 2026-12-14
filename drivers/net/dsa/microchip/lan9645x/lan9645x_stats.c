// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2025 Microchip Technology Inc.
 */

#include <linux/debugfs.h>
#include <linux/ethtool_netlink.h>
#include <linux/spinlock.h>

#include "lan9645x_main.h"
#include "lan9645x_stats.h"

#define LAN9645X_STATS_CHECK_DELAY	(3 * HZ)
#define LAN9645X_STATS_FULL_DELAY	(60 * HZ)
#define LAN9645X_STATS_REFRESH_AGE	(HZ / 2)
#define LAN9645X_VCAP_STATS_CHECK_DELAY	(300 * HZ)

static const struct lan9645x_stat_layout lan9645x_isdx_stats_layout[] = {
	{ .name = "frer_sid_in_pkt",       .offset = 0x180 },
	{ .name = "isdx_green_oct",        .offset = 0x280, .fast = true },
	{ .name = "isdx_green_pkt",        .offset = 0x281 },
	{ .name = "isdx_yellow_oct",       .offset = 0x282, .fast = true },
	{ .name = "isdx_yellow_pkt",       .offset = 0x283 },
	{ .name = "isdx_red_oct",          .offset = 0x284, .fast = true },
	{ .name = "isdx_red_pkt",          .offset = 0x285 },
	{ .name = "isdx_drop_green_oct",   .offset = 0x286, .fast = true },
	{ .name = "isdx_drop_green_pkt",   .offset = 0x287 },
	{ .name = "isdx_drop_yellow_oct",  .offset = 0x288, .fast = true },
	{ .name = "isdx_drop_yellow_pkt",  .offset = 0x289 },
};

static const struct lan9645x_stat_layout lan9645x_sfid_stats_layout[] = {
	{ .name = "sf_matching_frames_count", .offset = 0x200 },
	{ .name = "sf_not_passing_frames_count", .offset = 0x201 },
	{ .name = "sf_not_passing_sdu_count", .offset = 0x202 },
	{ .name = "sf_red_frames_count",   .offset = 0x203 },
	{ .name = "sf_stream_block_count", .offset = 0x204 },
};

static const struct lan9645x_stat_layout lan9645x_esdx_stats_layout[] = {
	{ .name = "esdx_green_oct",        .offset = 0x300, .fast = true },
	{ .name = "esdx_green_pkt",        .offset = 0x301 },
	{ .name = "esdx_yellow_oct",       .offset = 0x302, .fast = true },
	{ .name = "esdx_yellow_pkt",       .offset = 0x303 },
};

static const struct lan9645x_stat_layout lan9645x_port_stats_layout[] = {
	{ .name = "rx_oct",                .offset = 0x0, .fast = true },
	{ .name = "rx_uc",                 .offset = 0x1 },
	{ .name = "rx_mc",                 .offset = 0x2 },
	{ .name = "rx_bc",                 .offset = 0x3 },
	{ .name = "rx_short",              .offset = 0x4 },
	{ .name = "rx_frag",               .offset = 0x5 },
	{ .name = "rx_jabber",             .offset = 0x6 },
	{ .name = "rx_crc",                .offset = 0x7 },
	{ .name = "rx_symbol_err",         .offset = 0x8 },
	{ .name = "rx_sz_64",              .offset = 0x9 },
	{ .name = "rx_sz_65_127",          .offset = 0xa },
	{ .name = "rx_sz_128_255",         .offset = 0xb },
	{ .name = "rx_sz_256_511",         .offset = 0xc },
	{ .name = "rx_sz_512_1023",        .offset = 0xd },
	{ .name = "rx_sz_1024_1526",       .offset = 0xe },
	{ .name = "rx_sz_jumbo",           .offset = 0xf },
	{ .name = "rx_pause",              .offset = 0x10 },
	{ .name = "rx_control",            .offset = 0x11 },
	{ .name = "rx_long",               .offset = 0x12 },
	{ .name = "rx_cat_drop",           .offset = 0x13 },
	{ .name = "rx_red_prio_0",         .offset = 0x14 },
	{ .name = "rx_red_prio_1",         .offset = 0x15 },
	{ .name = "rx_red_prio_2",         .offset = 0x16 },
	{ .name = "rx_red_prio_3",         .offset = 0x17 },
	{ .name = "rx_red_prio_4",         .offset = 0x18 },
	{ .name = "rx_red_prio_5",         .offset = 0x19 },
	{ .name = "rx_red_prio_6",         .offset = 0x1a },
	{ .name = "rx_red_prio_7",         .offset = 0x1b },
	{ .name = "rx_yellow_prio_0",      .offset = 0x1c },
	{ .name = "rx_yellow_prio_1",      .offset = 0x1d },
	{ .name = "rx_yellow_prio_2",      .offset = 0x1e },
	{ .name = "rx_yellow_prio_3",      .offset = 0x1f },
	{ .name = "rx_yellow_prio_4",      .offset = 0x20 },
	{ .name = "rx_yellow_prio_5",      .offset = 0x21 },
	{ .name = "rx_yellow_prio_6",      .offset = 0x22 },
	{ .name = "rx_yellow_prio_7",      .offset = 0x23 },
	{ .name = "rx_green_prio_0",       .offset = 0x24 },
	{ .name = "rx_green_prio_1",       .offset = 0x25 },
	{ .name = "rx_green_prio_2",       .offset = 0x26 },
	{ .name = "rx_green_prio_3",       .offset = 0x27 },
	{ .name = "rx_green_prio_4",       .offset = 0x28 },
	{ .name = "rx_green_prio_5",       .offset = 0x29 },
	{ .name = "rx_green_prio_6",       .offset = 0x2a },
	{ .name = "rx_green_prio_7",       .offset = 0x2b },
	{ .name = "rx_assembly_err",       .offset = 0x2c },
	{ .name = "rx_smd_err",            .offset = 0x2d },
	{ .name = "rx_assembly_ok",        .offset = 0x2e },
	{ .name = "rx_merge_frag",         .offset = 0x2f },
	{ .name = "rx_pmac_oct",           .offset = 0x30, .fast = true },
	{ .name = "rx_pmac_uc",            .offset = 0x31 },
	{ .name = "rx_pmac_mc",            .offset = 0x32 },
	{ .name = "rx_pmac_bc",            .offset = 0x33 },
	{ .name = "rx_pmac_short",         .offset = 0x34 },
	{ .name = "rx_pmac_frag",          .offset = 0x35 },
	{ .name = "rx_pmac_jabber",        .offset = 0x36 },
	{ .name = "rx_pmac_crc",           .offset = 0x37 },
	{ .name = "rx_pmac_symbol_err",    .offset = 0x38 },
	{ .name = "rx_pmac_sz_64",         .offset = 0x39 },
	{ .name = "rx_pmac_sz_65_127",     .offset = 0x3a },
	{ .name = "rx_pmac_sz_128_255",    .offset = 0x3b },
	{ .name = "rx_pmac_sz_256_511",    .offset = 0x3c },
	{ .name = "rx_pmac_sz_512_1023",   .offset = 0x3d },
	{ .name = "rx_pmac_sz_1024_1526",  .offset = 0x3e },
	{ .name = "rx_pmac_sz_jumbo",      .offset = 0x3f },
	{ .name = "rx_pmac_pause",         .offset = 0x40 },
	{ .name = "rx_pmac_control",       .offset = 0x41 },
	{ .name = "rx_pmac_long",          .offset = 0x42 },
	{ .name = "tx_oct",                .offset = 0x80, .fast = true },
	{ .name = "tx_uc",                 .offset = 0x81 },
	{ .name = "tx_mc",                 .offset = 0x82 },
	{ .name = "tx_bc",                 .offset = 0x83 },
	{ .name = "tx_col",                .offset = 0x84 },
	{ .name = "tx_drop",               .offset = 0x85 },
	{ .name = "tx_pause",              .offset = 0x86 },
	{ .name = "tx_sz_64",              .offset = 0x87 },
	{ .name = "tx_sz_65_127",          .offset = 0x88 },
	{ .name = "tx_sz_128_255",         .offset = 0x89 },
	{ .name = "tx_sz_256_511",         .offset = 0x8a },
	{ .name = "tx_sz_512_1023",        .offset = 0x8b },
	{ .name = "tx_sz_1024_1526",       .offset = 0x8c },
	{ .name = "tx_sz_jumbo",           .offset = 0x8d },
	{ .name = "tx_yellow_prio_0",      .offset = 0x8e },
	{ .name = "tx_yellow_prio_1",      .offset = 0x8f },
	{ .name = "tx_yellow_prio_2",      .offset = 0x90 },
	{ .name = "tx_yellow_prio_3",      .offset = 0x91 },
	{ .name = "tx_yellow_prio_4",      .offset = 0x92 },
	{ .name = "tx_yellow_prio_5",      .offset = 0x93 },
	{ .name = "tx_yellow_prio_6",      .offset = 0x94 },
	{ .name = "tx_yellow_prio_7",      .offset = 0x95 },
	{ .name = "tx_green_prio_0",       .offset = 0x96 },
	{ .name = "tx_green_prio_1",       .offset = 0x97 },
	{ .name = "tx_green_prio_2",       .offset = 0x98 },
	{ .name = "tx_green_prio_3",       .offset = 0x99 },
	{ .name = "tx_green_prio_4",       .offset = 0x9a },
	{ .name = "tx_green_prio_5",       .offset = 0x9b },
	{ .name = "tx_green_prio_6",       .offset = 0x9c },
	{ .name = "tx_green_prio_7",       .offset = 0x9d },
	{ .name = "tx_aged",               .offset = 0x9e },
	{ .name = "tx_llct",               .offset = 0x9f },
	{ .name = "tx_ct",                 .offset = 0xa0 },
	{ .name = "tx_bufdrop",            .offset = 0xa1 },
	{ .name = "tx_mm_hold",            .offset = 0xa2 },
	{ .name = "tx_merge_frag",         .offset = 0xa3 },
	{ .name = "tx_pmac_oct",           .offset = 0xa4, .fast = true },
	{ .name = "tx_pmac_uc",            .offset = 0xa5 },
	{ .name = "tx_pmac_mc",            .offset = 0xa6 },
	{ .name = "tx_pmac_bc",            .offset = 0xa7 },
	{ .name = "tx_pmac_pause",         .offset = 0xa8 },
	{ .name = "tx_pmac_sz_64",         .offset = 0xa9 },
	{ .name = "tx_pmac_sz_65_127",     .offset = 0xaa },
	{ .name = "tx_pmac_sz_128_255",    .offset = 0xab },
	{ .name = "tx_pmac_sz_256_511",    .offset = 0xac },
	{ .name = "tx_pmac_sz_512_1023",   .offset = 0xad },
	{ .name = "tx_pmac_sz_1024_1526",  .offset = 0xae },
	{ .name = "tx_pmac_sz_jumbo",      .offset = 0xaf },
	{ .name = "dr_local",              .offset = 0x100 },
	{ .name = "dr_tail",               .offset = 0x101 },
	{ .name = "dr_yellow_prio_0",      .offset = 0x102 },
	{ .name = "dr_yellow_prio_1",      .offset = 0x103 },
	{ .name = "dr_yellow_prio_2",      .offset = 0x104 },
	{ .name = "dr_yellow_prio_3",      .offset = 0x105 },
	{ .name = "dr_yellow_prio_4",      .offset = 0x106 },
	{ .name = "dr_yellow_prio_5",      .offset = 0x107 },
	{ .name = "dr_yellow_prio_6",      .offset = 0x108 },
	{ .name = "dr_yellow_prio_7",      .offset = 0x109 },
	{ .name = "dr_green_prio_0",       .offset = 0x10a },
	{ .name = "dr_green_prio_1",       .offset = 0x10b },
	{ .name = "dr_green_prio_2",       .offset = 0x10c },
	{ .name = "dr_green_prio_3",       .offset = 0x10d },
	{ .name = "dr_green_prio_4",       .offset = 0x10e },
	{ .name = "dr_green_prio_5",       .offset = 0x10f },
	{ .name = "dr_green_prio_6",       .offset = 0x110 },
	{ .name = "dr_green_prio_7",       .offset = 0x111 },
};

static const struct lan9645x_view_stats lan9645x_view_stat_cfgs[] = {
	[LAN9645X_STAT_PORTS] = {
	  .name = "ports",
	  .type = LAN9645X_STAT_PORTS,
	  .layout = lan9645x_port_stats_layout,
	  .num_cnts = ARRAY_SIZE(lan9645x_port_stats_layout),
	  .num_indexes = NUM_PHYS_PORTS,
	},
	[LAN9645X_STAT_ISDX] = {
	  .name = "isdx",
	  .type = LAN9645X_STAT_ISDX,
	  .layout = lan9645x_isdx_stats_layout,
	  .num_cnts = ARRAY_SIZE(lan9645x_isdx_stats_layout),
	  .num_indexes = LAN9645X_ISDX_MAX,
	},
	[LAN9645X_STAT_ESDX] = {
	  .name = "esdx",
	  .type = LAN9645X_STAT_ESDX,
	  .layout = lan9645x_esdx_stats_layout,
	  .num_cnts = ARRAY_SIZE(lan9645x_esdx_stats_layout),
	  .num_indexes = LAN9645X_ESDX_MAX,
	},
	[LAN9645X_STAT_SFID] = {
	  .name = "sfid",
	  .type = LAN9645X_STAT_SFID,
	  .layout = lan9645x_sfid_stats_layout,
	  .num_cnts = ARRAY_SIZE(lan9645x_sfid_stats_layout),
	  .num_indexes = LAN9645X_SFID_MAX,
	},
};

static_assert(ARRAY_SIZE(lan9645x_view_stat_cfgs) == LAN9645X_STAT_NUM);

/* Add a possibly wrapping 32 bit value to a 64 bit counter */
static void lan9645x_stats_update_counter(u64 *sw, u32 hw)
{
	if (hw < (*sw & U32_MAX))
		*sw += (u64)1 << 32; /* value has wrapped */

	*sw = (*sw & ~(u64)U32_MAX) + hw;
}

static void lan9645x_stats_regions(struct lan9645x_view_stats *vstats,
				   bool full,
				   const struct lan9645x_stat_region **regions,
				   size_t *num_regions)
{
	if (full) {
		*regions = vstats->regions;
		*num_regions = vstats->num_regions;
	} else {
		*regions = vstats->fast_regions;
		*num_regions = vstats->num_fast_regions;
	}
}

static int __lan9645x_stats_view_idx_hw_read(struct lan9645x *lan9645x,
					     enum lan9645x_view_stat_type vtype,
					     int idx, bool full)
{
	const struct lan9645x_stat_region *regions;
	struct lan9645x_view_stats *vstats;
	size_t num_regions;
	int err;

	lockdep_assert_held(&lan9645x->stats->hw_lock);

	vstats = lan9645x_get_vstats(lan9645x, vtype);
	if (!vstats || idx < 0 || idx >= vstats->num_indexes)
		return -EINVAL;

	lan9645x_stats_regions(vstats, full, &regions, &num_regions);
	if (!num_regions)
		return 0;

	lan_wr(SYS_STAT_CFG_STAT_VIEW_SET(idx), lan9645x, SYS_STAT_CFG);

	for (int r = 0; r < num_regions; r++) {
		err = lan_bulk_rd(&vstats->buf[regions[r].cnts_base_idx],
				  regions[r].cnt, lan9645x,
				  SYS_CNT(regions[r].base_offset));
		if (err) {
			dev_err_ratelimited(lan9645x->dev,
					    "stats bulk read err vtype=%d idx=%d err=%d\n",
					    vtype, idx, err);
			return err;
		}
	}

	return 0;
}

static void
__lan9645x_stats_view_idx_transfer(struct lan9645x *lan9645x,
				   enum lan9645x_view_stat_type vtype, int idx,
				   bool full)
{
	const struct lan9645x_stat_region *regions;
	struct lan9645x_view_stats *vstats;
	size_t num_regions;
	u64 *idx_counters;
	u32 cntr;

	lockdep_assert_held(&lan9645x->stats->sw_lock);

	vstats = lan9645x_get_vstats(lan9645x, vtype);
	idx_counters = STATS_INDEX(vstats, idx);

	lan9645x_stats_regions(vstats, full, &regions, &num_regions);

	for (int r = 0; r < num_regions; r++) {
		for (cntr = regions[r].cnts_base_idx;
		     cntr < regions[r].cnts_base_idx + regions[r].cnt; cntr++)
			lan9645x_stats_update_counter(&idx_counters[cntr],
						      vstats->buf[cntr]);
	}

	if (full)
		vstats->updated[idx] = get_jiffies_64();
}

static void __lan9645x_stats_view_idx_update(struct lan9645x *lan9645x,
					     enum lan9645x_view_stat_type vtype,
					     int idx, bool full)
{
	struct lan9645x_stats *s = lan9645x->stats;

	lockdep_assert_held(&s->hw_lock);

	if (!__lan9645x_stats_view_idx_hw_read(lan9645x, vtype, idx, full)) {
		spin_lock(&s->sw_lock);
		__lan9645x_stats_view_idx_transfer(lan9645x, vtype, idx, full);
		spin_unlock(&s->sw_lock);
	}
}

u64 *lan9645x_stats_view_idx_update(struct lan9645x *lan9645x,
				    enum lan9645x_view_stat_type vtype, int idx)
{
	struct lan9645x_stats *s = lan9645x->stats;

	mutex_lock(&s->hw_lock);
	__lan9645x_stats_view_idx_update(lan9645x, vtype, idx, true);
	mutex_unlock(&s->hw_lock);

	return STAT_COUNTERS(lan9645x, vtype, idx);
}

static u64 *lan9645x_stats_port_update(struct lan9645x *lan9645x, int port)
{
	return lan9645x_stats_view_idx_update(lan9645x, LAN9645X_STAT_PORTS,
					      port);
}

static bool lan9645x_stats_idx_stale(struct lan9645x_view_stats *vstats,
				     int idx, unsigned long age)
{
	return time_after_eq64(get_jiffies_64(), vstats->updated[idx] + age);
}

static void lan9645x_stats_view_idx_poll(struct lan9645x *lan9645x,
					 enum lan9645x_view_stat_type vtype,
					 int idx, bool poll)
{
	struct lan9645x_view_stats *vstats;
	bool full = true;

	if (poll) {
		vstats = lan9645x_get_vstats(lan9645x, vtype);
		full = lan9645x_stats_idx_stale(vstats, idx,
						LAN9645X_STATS_FULL_DELAY);
	}

	__lan9645x_stats_view_idx_update(lan9645x, vtype, idx, full);
}

static void __lan9645x_stats_view_update(struct lan9645x *lan9645x,
					 enum lan9645x_view_stat_type vtype,
					 bool poll)
{
	struct lan9645x_stats *s = lan9645x->stats;
	struct lan9645x_view_stats *vstats;
	int idx = 0;

	vstats = lan9645x_get_vstats(lan9645x, vtype);
	if (!vstats)
		return;

	switch (vtype) {
	case LAN9645X_STAT_PORTS:
		mutex_lock(&s->hw_lock);
		for (idx = 0; idx < vstats->num_indexes; idx++) {
			if (lan9645x_port_is_used(lan9645x, idx))
				lan9645x_stats_view_idx_poll(lan9645x, vtype,
							     idx, poll);
		}
		mutex_unlock(&s->hw_lock);
		return;
	case LAN9645X_STAT_ISDX:
		mutex_lock(&lan9645x->stream->lock);
		mutex_lock(&s->hw_lock);
		idx = 1;
		for_each_set_bit_from(idx, lan9645x->stream->isdx_mask,
				      LAN9645X_ISDX_MAX) {
			lan9645x_stats_view_idx_poll(lan9645x, vtype, idx,
						     poll);
		}
		mutex_unlock(&s->hw_lock);
		mutex_unlock(&lan9645x->stream->lock);
		return;
	case LAN9645X_STAT_ESDX:
		mutex_lock(&lan9645x->esdx_lock);
		mutex_lock(&s->hw_lock);
		idx = 1;
		for_each_set_bit_from(idx, lan9645x->esdx_mask,
				      LAN9645X_ESDX_MAX) {
			lan9645x_stats_view_idx_poll(lan9645x, vtype, idx,
						     poll);
		}
		mutex_unlock(&s->hw_lock);
		mutex_unlock(&lan9645x->esdx_lock);
		return;
	case LAN9645X_STAT_SFID:
		mutex_lock(&lan9645x->psfp_lock);
		mutex_lock(&s->hw_lock);
		for_each_set_bit_from(idx, lan9645x->sfi_idx_mask,
				      LAN9645X_SFID_MAX)
			lan9645x_stats_view_idx_poll(lan9645x, vtype, idx,
						     poll);
		mutex_unlock(&s->hw_lock);
		mutex_unlock(&lan9645x->psfp_lock);
		return;
	default:
		return;
	}
}

void lan9645x_stats_view_update(struct lan9645x *lan9645x,
				enum lan9645x_view_stat_type vtype)
{
	__lan9645x_stats_view_update(lan9645x, vtype, false);
}

static void lan9645x_stats_poll(struct lan9645x *lan9645x)
{
	for (int vtype = 0; vtype < LAN9645X_STAT_NUM; vtype++)
		__lan9645x_stats_view_update(lan9645x, vtype, true);
}

void lan9645x_stats_get_strings(struct lan9645x *lan9645x, int port,
				u32 stringset, u8 *data)
{
	struct lan9645x_view_stats *port_stats;
	int i;

	if (stringset != ETH_SS_STATS)
		return;

	port_stats = lan9645x_get_vstats(lan9645x, LAN9645X_STAT_PORTS);

	for (i = 0; i < port_stats->num_cnts; i++)
		memcpy(data + i * ETH_GSTRING_LEN, port_stats->layout[i].name,
		       ETH_GSTRING_LEN);
}

int lan9645x_stats_get_sset_count(struct lan9645x *lan9645x, int port, int sset)
{
	struct lan9645x_view_stats *port_stats;

	if (sset != ETH_SS_STATS)
		return -EOPNOTSUPP;

	port_stats = lan9645x_get_vstats(lan9645x, LAN9645X_STAT_PORTS);

	return port_stats->num_cnts;
}

void lan9645x_stats_get_ethtool_stats(struct lan9645x *lan9645x, int port,
				      u64 *data)
{
	struct lan9645x_stats *s = lan9645x->stats;
	struct lan9645x_view_stats *port_stats;
	int cntr;
	u64 *c;

	dev_dbg(lan9645x->dev, "port=%d", port);

	port_stats = lan9645x_get_vstats(lan9645x, LAN9645X_STAT_PORTS);

	c = lan9645x_stats_port_update(lan9645x, port);

	spin_lock(&s->sw_lock);
	for (cntr = 0; cntr < port_stats->num_cnts; cntr++)
		*data++ = c[cntr];
	spin_unlock(&s->sw_lock);
}

struct lan9645x_mac_cnt_idx {
	u16 rx_oct;
	u16 rx_uc;
	u16 rx_mc;
	u16 rx_bc;
	u16 rx_short;
	u16 rx_jabber;
	u16 rx_crc;
	u16 rx_symbol_err;
	u16 rx_sz_64;
	u16 rx_pause;
	u16 rx_control;
	u16 rx_long;
	u16 tx_oct;
	u16 tx_uc;
	u16 tx_mc;
	u16 tx_bc;
	u16 tx_pause;
	u16 tx_sz_64;
};

static const struct lan9645x_mac_cnt_idx lan9645x_emac_cnt_idx = {
	.rx_oct        = SCNT_RX_OCT,
	.rx_uc         = SCNT_RX_UC,
	.rx_mc         = SCNT_RX_MC,
	.rx_bc         = SCNT_RX_BC,
	.rx_short      = SCNT_RX_SHORT,
	.rx_jabber     = SCNT_RX_JABBER,
	.rx_crc        = SCNT_RX_CRC,
	.rx_symbol_err = SCNT_RX_SYMBOL_ERR,
	.rx_sz_64      = SCNT_RX_SZ_64,
	.rx_pause      = SCNT_RX_PAUSE,
	.rx_control    = SCNT_RX_CONTROL,
	.rx_long       = SCNT_RX_LONG,
	.tx_oct        = SCNT_TX_OCT,
	.tx_uc         = SCNT_TX_UC,
	.tx_mc         = SCNT_TX_MC,
	.tx_bc         = SCNT_TX_BC,
	.tx_pause      = SCNT_TX_PAUSE,
	.tx_sz_64      = SCNT_TX_SZ_64,
};

static const struct lan9645x_mac_cnt_idx lan9645x_pmac_cnt_idx = {
	.rx_oct        = SCNT_RX_PMAC_OCT,
	.rx_uc         = SCNT_RX_PMAC_UC,
	.rx_mc         = SCNT_RX_PMAC_MC,
	.rx_bc         = SCNT_RX_PMAC_BC,
	.rx_short      = SCNT_RX_PMAC_SHORT,
	.rx_jabber     = SCNT_RX_PMAC_JABBER,
	.rx_crc        = SCNT_RX_PMAC_CRC,
	.rx_symbol_err = SCNT_RX_PMAC_SYMBOL_ERR,
	.rx_sz_64      = SCNT_RX_PMAC_SZ_64,
	.rx_pause      = SCNT_RX_PMAC_PAUSE,
	.rx_control    = SCNT_RX_PMAC_CONTROL,
	.rx_long       = SCNT_RX_PMAC_LONG,
	.tx_oct        = SCNT_TX_PMAC_OCT,
	.tx_uc         = SCNT_TX_PMAC_UC,
	.tx_mc         = SCNT_TX_PMAC_MC,
	.tx_bc         = SCNT_TX_PMAC_BC,
	.tx_pause      = SCNT_TX_PMAC_PAUSE,
	.tx_sz_64      = SCNT_TX_PMAC_SZ_64,
};

static_assert(SCNT_RX_SZ_JUMBO - SCNT_RX_SZ_64 == 6);
static_assert(SCNT_RX_PMAC_SZ_JUMBO - SCNT_RX_PMAC_SZ_64 == 6);
static_assert(SCNT_TX_SZ_JUMBO - SCNT_TX_SZ_64 == 6);
static_assert(SCNT_TX_PMAC_SZ_JUMBO - SCNT_TX_PMAC_SZ_64 == 6);

static const struct lan9645x_mac_cnt_idx *
lan9645x_stats_src_idx(enum ethtool_mac_stats_src src)
{
	if (src == ETHTOOL_MAC_STATS_SRC_PMAC)
		return &lan9645x_pmac_cnt_idx;

	return &lan9645x_emac_cnt_idx;
}

static struct net_device *lan9645x_stats_port_dev(struct lan9645x *lan9645x,
						  int port)
{
	return dsa_to_port(lan9645x->ds, port)->user;
}

void lan9645x_stats_get_eth_mac_stats(struct lan9645x *lan9645x, int port,
				      struct ethtool_eth_mac_stats *mac_stats)
{
	struct lan9645x_stats *s = lan9645x->stats;
	const struct lan9645x_mac_cnt_idx *x;
	u64 *c;

	dev_dbg(lan9645x->dev, "port=%d src=%d", port, mac_stats->src);

	if (mac_stats->src == ETHTOOL_MAC_STATS_SRC_AGGREGATE) {
		ethtool_aggregate_mac_stats(lan9645x_stats_port_dev(lan9645x,
								    port),
					    mac_stats);
		return;
	}

	x = lan9645x_stats_src_idx(mac_stats->src);

	c = lan9645x_stats_port_update(lan9645x, port);

	spin_lock(&s->sw_lock);

	mac_stats->FramesTransmittedOK = c[x->tx_uc] + c[x->tx_mc] +
					 c[x->tx_bc];
	mac_stats->FramesReceivedOK = c[x->rx_uc] + c[x->rx_mc] +
				      c[x->rx_bc];
	mac_stats->FrameCheckSequenceErrors = c[x->rx_crc];
	mac_stats->OctetsTransmittedOK = c[x->tx_oct];
	mac_stats->OctetsReceivedOK = c[x->rx_oct];
	mac_stats->MulticastFramesXmittedOK = c[x->tx_mc];
	mac_stats->BroadcastFramesXmittedOK = c[x->tx_bc];
	mac_stats->MulticastFramesReceivedOK = c[x->rx_mc];
	mac_stats->BroadcastFramesReceivedOK = c[x->rx_bc];
	mac_stats->FrameTooLongErrors = c[x->rx_jabber] + c[x->rx_long];

	spin_unlock(&s->sw_lock);
}

static const struct ethtool_rmon_hist_range lan9645x_rmon_ranges[] = {
	{   64,     64 },
	{   65,    127 },
	{  128,    255 },
	{  256,    511 },
	{  512,   1023 },
	{ 1024,   1526 },
	{ 1527, 0xffff },
	{}
};

void lan9645x_stats_get_rmon_stats(struct lan9645x *lan9645x, int port,
				   struct ethtool_rmon_stats *rmon_stats,
				   const struct ethtool_rmon_hist_range **ranges)
{
	struct lan9645x_stats *s = lan9645x->stats;
	const struct lan9645x_mac_cnt_idx *x;
	u64 *c;

	dev_dbg(lan9645x->dev, "port=%d src=%d", port, rmon_stats->src);

	*ranges = lan9645x_rmon_ranges;

	if (rmon_stats->src == ETHTOOL_MAC_STATS_SRC_AGGREGATE) {
		ethtool_aggregate_rmon_stats(lan9645x_stats_port_dev(lan9645x,
								     port),
					     rmon_stats);
		return;
	}

	x = lan9645x_stats_src_idx(rmon_stats->src);

	c = lan9645x_stats_port_update(lan9645x, port);

	spin_lock(&s->sw_lock);

	rmon_stats->undersize_pkts = c[x->rx_short];
	rmon_stats->oversize_pkts = c[x->rx_long];
	if (rmon_stats->src == ETHTOOL_MAC_STATS_SRC_PMAC)
		rmon_stats->fragments = c[SCNT_RX_PMAC_FRAG];
	rmon_stats->jabbers = c[x->rx_jabber];

	for (int i = 0; i < ARRAY_SIZE(lan9645x_rmon_ranges) - 1; i++) {
		rmon_stats->hist[i] = c[x->rx_sz_64 + i];
		rmon_stats->hist_tx[i] = c[x->tx_sz_64 + i];
	}

	spin_unlock(&s->sw_lock);
}

/* Called in atomic context */
void lan9645x_stats_get_stats64(struct lan9645x *lan9645x, int port,
				struct rtnl_link_stats64 *stats)
{
	u64 *port_cnt = STAT_COUNTERS(lan9645x, LAN9645X_STAT_PORTS, port);
	struct lan9645x_stats *s = lan9645x->stats;
	struct lan9645x_view_stats *vstats;
	bool stale;

	vstats = lan9645x_get_vstats(lan9645x, LAN9645X_STAT_PORTS);

	/* Avoid stats update, as this is called very often by DSA. */
	spin_lock(&s->sw_lock);

	stale = lan9645x_stats_idx_stale(vstats, port,
					 LAN9645X_STATS_REFRESH_AGE);

	stats->rx_bytes = port_cnt[SCNT_RX_OCT] +
			  port_cnt[SCNT_RX_PMAC_OCT];

	stats->rx_packets = port_cnt[SCNT_RX_SHORT] +
			    port_cnt[SCNT_RX_JABBER] +
			    port_cnt[SCNT_RX_SZ_64] +
			    port_cnt[SCNT_RX_SZ_65_127] +
			    port_cnt[SCNT_RX_SZ_128_255] +
			    port_cnt[SCNT_RX_SZ_256_511] +
			    port_cnt[SCNT_RX_SZ_512_1023] +
			    port_cnt[SCNT_RX_SZ_1024_1526] +
			    port_cnt[SCNT_RX_SZ_JUMBO] +
			    port_cnt[SCNT_RX_LONG] +
			    port_cnt[SCNT_RX_PMAC_SHORT] +
			    port_cnt[SCNT_RX_PMAC_FRAG] +
			    port_cnt[SCNT_RX_PMAC_JABBER] +
			    port_cnt[SCNT_RX_PMAC_SZ_64] +
			    port_cnt[SCNT_RX_PMAC_SZ_65_127] +
			    port_cnt[SCNT_RX_PMAC_SZ_128_255] +
			    port_cnt[SCNT_RX_PMAC_SZ_256_511] +
			    port_cnt[SCNT_RX_PMAC_SZ_512_1023] +
			    port_cnt[SCNT_RX_PMAC_SZ_1024_1526] +
			    port_cnt[SCNT_RX_PMAC_SZ_JUMBO] +
			    port_cnt[SCNT_RX_PMAC_LONG];

	stats->multicast = port_cnt[SCNT_RX_MC] +
			   port_cnt[SCNT_RX_PMAC_MC];

	stats->rx_errors = port_cnt[SCNT_RX_SHORT] +
			   port_cnt[SCNT_RX_JABBER] +
			   port_cnt[SCNT_RX_CRC] +
			   port_cnt[SCNT_RX_LONG] +
			   port_cnt[SCNT_RX_PMAC_SHORT] +
			   port_cnt[SCNT_RX_PMAC_JABBER] +
			   port_cnt[SCNT_RX_PMAC_CRC] +
			   port_cnt[SCNT_RX_PMAC_LONG];

	stats->rx_length_errors = port_cnt[SCNT_RX_JABBER] +
				  port_cnt[SCNT_RX_LONG] +
				  port_cnt[SCNT_RX_PMAC_JABBER] +
				  port_cnt[SCNT_RX_PMAC_LONG];

	stats->rx_crc_errors = port_cnt[SCNT_RX_CRC] +
			       port_cnt[SCNT_RX_PMAC_CRC];

	stats->rx_missed_errors = port_cnt[SCNT_DR_TAIL];

	stats->rx_dropped = port_cnt[SCNT_DR_LOCAL];

	for (int i = 0; i < NUM_PRIO_QUEUES; i++) {
		stats->rx_dropped += port_cnt[SCNT_RX_RED_PRIO_0 + i] +
				     port_cnt[SCNT_DR_YELLOW_PRIO_0 + i] +
				     port_cnt[SCNT_DR_GREEN_PRIO_0 + i];
	}

	stats->tx_bytes = port_cnt[SCNT_TX_OCT] +
			  port_cnt[SCNT_TX_PMAC_OCT];

	stats->tx_packets = port_cnt[SCNT_TX_SZ_64] +
			    port_cnt[SCNT_TX_SZ_65_127] +
			    port_cnt[SCNT_TX_SZ_128_255] +
			    port_cnt[SCNT_TX_SZ_256_511] +
			    port_cnt[SCNT_TX_SZ_512_1023] +
			    port_cnt[SCNT_TX_SZ_1024_1526] +
			    port_cnt[SCNT_TX_SZ_JUMBO] +
			    port_cnt[SCNT_TX_PMAC_SZ_64] +
			    port_cnt[SCNT_TX_PMAC_SZ_65_127] +
			    port_cnt[SCNT_TX_PMAC_SZ_128_255] +
			    port_cnt[SCNT_TX_PMAC_SZ_256_511] +
			    port_cnt[SCNT_TX_PMAC_SZ_512_1023] +
			    port_cnt[SCNT_TX_PMAC_SZ_1024_1526] +
			    port_cnt[SCNT_TX_PMAC_SZ_JUMBO];

	stats->tx_dropped = port_cnt[SCNT_TX_DROP] +
			    port_cnt[SCNT_TX_AGED] +
			    port_cnt[SCNT_TX_BUFDROP];

	stats->collisions = port_cnt[SCNT_TX_COL];

	spin_unlock(&s->sw_lock);

	if (stale)
		queue_work(s->queue, &s->refresh_work);
}

void lan9645x_stats_get_eth_phy_stats(struct lan9645x *lan9645x, int port,
				      struct ethtool_eth_phy_stats *phy_stats)
{
	struct lan9645x_stats *s = lan9645x->stats;
	const struct lan9645x_mac_cnt_idx *x;
	u64 *c;

	dev_dbg(lan9645x->dev, "port=%d src=%d", port, phy_stats->src);

	if (phy_stats->src == ETHTOOL_MAC_STATS_SRC_AGGREGATE) {
		ethtool_aggregate_phy_stats(lan9645x_stats_port_dev(lan9645x,
								    port),
					    phy_stats);
		return;
	}

	x = lan9645x_stats_src_idx(phy_stats->src);

	c = lan9645x_stats_port_update(lan9645x, port);

	spin_lock(&s->sw_lock);
	phy_stats->SymbolErrorDuringCarrier = c[x->rx_symbol_err];
	spin_unlock(&s->sw_lock);
}

void lan9645x_stats_get_eth_ctrl_stats(struct lan9645x *lan9645x, int port,
				       struct ethtool_eth_ctrl_stats *ctrl_stats)
{
	struct lan9645x_stats *s = lan9645x->stats;
	const struct lan9645x_mac_cnt_idx *x;
	u64 *c;

	dev_dbg(lan9645x->dev, "port=%d src=%d", port, ctrl_stats->src);

	if (ctrl_stats->src == ETHTOOL_MAC_STATS_SRC_AGGREGATE) {
		ethtool_aggregate_ctrl_stats(lan9645x_stats_port_dev(lan9645x,
								     port),
					     ctrl_stats);
		return;
	}

	x = lan9645x_stats_src_idx(ctrl_stats->src);

	c = lan9645x_stats_port_update(lan9645x, port);

	spin_lock(&s->sw_lock);
	ctrl_stats->MACControlFramesReceived = c[x->rx_control];
	spin_unlock(&s->sw_lock);
}

void lan9645x_stats_get_pause_stats(struct lan9645x *lan9645x, int port,
				    struct ethtool_pause_stats *ps)
{
	struct lan9645x_stats *s = lan9645x->stats;
	const struct lan9645x_mac_cnt_idx *x;
	u64 *c;

	dev_dbg(lan9645x->dev, "port=%d src=%d", port, ps->src);

	if (ps->src == ETHTOOL_MAC_STATS_SRC_AGGREGATE) {
		ethtool_aggregate_pause_stats(lan9645x_stats_port_dev(lan9645x,
								      port),
					      ps);
		return;
	}

	x = lan9645x_stats_src_idx(ps->src);

	c = lan9645x_stats_port_update(lan9645x, port);

	spin_lock(&s->sw_lock);
	ps->tx_pause_frames = c[x->tx_pause];
	ps->rx_pause_frames = c[x->rx_pause];
	spin_unlock(&s->sw_lock);
}

void lan9645x_stats_get_mm_stats(struct lan9645x *lan9645x, int port,
				 struct ethtool_mm_stats *stats)
{
	struct lan9645x_stats *s = lan9645x->stats;
	u64 *port_cnt;

	dev_dbg(lan9645x->dev, "port=%d", port);

	port_cnt = lan9645x_stats_port_update(lan9645x, port);

	spin_lock(&s->sw_lock);

	stats->MACMergeFrameAssErrorCount = port_cnt[SCNT_RX_ASSEMBLY_ERR];
	stats->MACMergeFrameSmdErrorCount = port_cnt[SCNT_RX_SMD_ERR];
	stats->MACMergeFrameAssOkCount = port_cnt[SCNT_RX_ASSEMBLY_OK];
	stats->MACMergeFragCountRx = port_cnt[SCNT_RX_MERGE_FRAG];
	stats->MACMergeFragCountTx = port_cnt[SCNT_TX_MERGE_FRAG];
	stats->MACMergeHoldCount = port_cnt[SCNT_TX_MM_HOLD];

	spin_unlock(&s->sw_lock);
}

static int lan9645x_stats_clear_view(struct lan9645x *lan9645x, u32 idx,
				     u32 groups)
{
	u32 val;

	lockdep_assert_held(&lan9645x->stats->hw_lock);

	lan_wr(SYS_STAT_CFG_STAT_VIEW_SET(idx) |
	       SYS_STAT_CFG_STAT_CLEAR_SHOT_SET(groups),
	       lan9645x, SYS_STAT_CFG);

	return lan9645x_rd_poll_timeout(lan9645x, SYS_STAT_CFG, val,
					!SYS_STAT_CFG_STAT_CLEAR_SHOT_GET(val));
}

static u32 lan9645x_stats_view_groups(enum lan9645x_view_stat_type type)
{
	switch (type) {
	case LAN9645X_STAT_PORTS:
		/* Drop, TX and RX counters */
		return BIT(2) | BIT(1) | BIT(0);
	case LAN9645X_STAT_ISDX:
		/* ISDX and FRER seq gen */
		return BIT(5) | BIT(3);
	case LAN9645X_STAT_ESDX:
		/* ESDX */
		return BIT(6);
	case LAN9645X_STAT_SFID:
		/* Stream filter */
		return BIT(4);
	default:
		return 0;
	}
}

void lan9645x_stats_clear_counters(struct lan9645x *lan9645x,
				   enum lan9645x_view_stat_type type, int idx)
{
	struct lan9645x_view_stats *vstats =
		lan9645x_get_vstats(lan9645x, type);
	u32 groups = lan9645x_stats_view_groups(type);
	u64 *idx_grp;
	int cntr;

	if (!groups)
		return;

	mutex_lock(&lan9645x->stats->hw_lock);

	if (lan9645x_stats_clear_view(lan9645x, idx, groups))
		dev_err_ratelimited(lan9645x->dev,
				    "Timeout clearing %s counters %d\n",
				    vstats->name, idx);

	spin_lock(&lan9645x->stats->sw_lock);
	idx_grp = STATS_INDEX(vstats, idx);
	for (cntr = 0; cntr < vstats->num_cnts; cntr++)
		idx_grp[cntr] = 0;
	vstats->updated[idx] = get_jiffies_64();
	spin_unlock(&lan9645x->stats->sw_lock);

	mutex_unlock(&lan9645x->stats->hw_lock);
}

static void lan9645x_check_stats_work(struct work_struct *work)
{
	struct delayed_work *del_work = to_delayed_work(work);
	struct lan9645x_stats *stats =
		container_of(del_work, struct lan9645x_stats, work);

	lan9645x_stats_poll(stats->lan9645x);

	queue_delayed_work(stats->queue, &stats->work,
			   LAN9645X_STATS_CHECK_DELAY);
}

static void lan9645x_stats_refresh_work(struct work_struct *work)
{
	struct lan9645x_stats *s =
		container_of(work, struct lan9645x_stats, refresh_work);
	struct lan9645x *lan9645x = s->lan9645x;
	struct lan9645x_view_stats *vstats;

	vstats = lan9645x_get_vstats(lan9645x, LAN9645X_STAT_PORTS);

	mutex_lock(&s->hw_lock);
	for (int port = 0; port < vstats->num_indexes; port++) {
		if (!lan9645x_port_is_used(lan9645x, port) ||
		    !lan9645x_stats_idx_stale(vstats, port,
					      LAN9645X_STATS_REFRESH_AGE))
			continue;

		__lan9645x_stats_view_idx_update(lan9645x, LAN9645X_STAT_PORTS,
						 port, true);
	}
	mutex_unlock(&s->hw_lock);
}

static void lan9645x_check_vcap_stats_work(struct work_struct *work)
{
	struct delayed_work *del_work = to_delayed_work(work);
	struct lan9645x_stats *stats =
		container_of(del_work, struct lan9645x_stats, vcap_work);

	vcap_update_counters(stats->lan9645x->vcap_ctrl);

	queue_delayed_work(stats->queue, &stats->vcap_work,
			   LAN9645X_VCAP_STATS_CHECK_DELAY);
}

static int lan9645x_stats_debugfs_show(struct seq_file *m, void *unused)
{
	struct lan9645x_view_stats *vstats = m->private;
	int idx, cntr;
	size_t total;
	u64 *snap;

	total = vstats->num_cnts * vstats->num_indexes;

	lan9645x_stats_view_update(vstats->stats->lan9645x, vstats->type);

	/* Snapshot counters under lock to avoid holding sw_lock during
	 * slow seq_printf output. Allocation sizes per view:
	 *   ports:   9 × 133 × 8 =  ~9.5 KB
	 *   isdx:  128 ×  11 × 8 = ~11.0 KB
	 *   esdx:  128 ×   4 × 8 =  ~4.0 KB
	 *   sfid:  256 ×   5 × 8 = ~10.0 KB
	 */
	snap = kmalloc_array(total, sizeof(u64), GFP_KERNEL);
	if (!snap)
		return -ENOMEM;

	spin_lock(&vstats->stats->sw_lock);
	memcpy(snap, vstats->cnts, total * sizeof(u64));
	spin_unlock(&vstats->stats->sw_lock);

	for (idx = 0; idx < vstats->num_indexes; idx++) {
		for (cntr = 0; cntr < vstats->num_cnts; cntr++) {
			seq_printf(m, "%s_%d_%-*s %llu\n", vstats->name, idx,
				   30, vstats->layout[cntr].name,
				   snap[vstats->num_cnts * idx + cntr]);
		}
	}

	kfree(snap);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(lan9645x_stats_debugfs);

static void lan9645x_stats_debugfs(struct lan9645x *lan9645x,
				   struct dentry *parent)
{
	struct lan9645x_stats *stats = lan9645x->stats;
	struct dentry *dir;
	int i;

	dir = debugfs_create_dir("stats", parent);
	if (PTR_ERR_OR_ZERO(dir))
		return;

	for (i = 0; i < ARRAY_SIZE(stats->view); i++)
		debugfs_create_file(stats->view[i].name, 0444, dir,
				    &stats->view[i],
				    &lan9645x_stats_debugfs_fops);
}

static bool lan9645x_stats_in_set(const struct lan9645x_stat_layout *layout,
				  bool full)
{
	return full || layout->fast;
}

static bool
lan9645x_stats_region_start(const struct lan9645x_stat_layout *layout,
			    int prev, int i)
{
	return prev < 0 || prev != i - 1 ||
	       layout[i].offset != layout[prev].offset + 1;
}

static int lan9645x_stats_prepare_regions(struct lan9645x *lan9645x,
					  struct lan9645x_view_stats *vstat,
					  bool full,
					  struct lan9645x_stat_region **out,
					  size_t *num_out)
{
	const struct lan9645x_stat_layout *layout = vstat->layout;
	struct lan9645x_stat_region *regions;
	size_t num_regions = 0;
	int i, prev = -1;

	for (i = 0; i < vstat->num_cnts; i++) {
		if (!lan9645x_stats_in_set(&layout[i], full))
			continue;
		if (lan9645x_stats_region_start(layout, prev, i))
			num_regions++;
		prev = i;
	}

	*out = NULL;
	*num_out = 0;

	if (!num_regions)
		return 0;

	regions = devm_kcalloc(lan9645x->dev, num_regions, sizeof(*regions),
			       GFP_KERNEL);
	if (!regions)
		return -ENOMEM;

	num_regions = 0;
	prev = -1;
	for (i = 0; i < vstat->num_cnts; i++) {
		if (!lan9645x_stats_in_set(&layout[i], full))
			continue;
		if (lan9645x_stats_region_start(layout, prev, i)) {
			regions[num_regions].base_offset = layout[i].offset;
			regions[num_regions].cnts_base_idx = i;
			regions[num_regions].cnt = 0;
			num_regions++;
		}
		regions[num_regions - 1].cnt++;
		prev = i;
	}

	*out = regions;
	*num_out = num_regions;

	return 0;
}

static int lan9645x_view_stat_init(struct lan9645x *lan9645x,
				   struct lan9645x_view_stats *vstat,
				   const struct lan9645x_view_stats *cfg)
{
	size_t total = cfg->num_cnts * cfg->num_indexes;
	int err;

	memcpy(vstat, cfg, sizeof(*cfg));

	vstat->cnts =
		devm_kcalloc(lan9645x->dev, total, sizeof(u64), GFP_KERNEL);
	if (!vstat->cnts)
		return -ENOMEM;

	vstat->buf = devm_kcalloc(lan9645x->dev, cfg->num_cnts, sizeof(u32),
				  GFP_KERNEL);
	if (!vstat->buf)
		return -ENOMEM;

	vstat->updated = devm_kcalloc(lan9645x->dev, cfg->num_indexes,
				      sizeof(*vstat->updated), GFP_KERNEL);
	if (!vstat->updated)
		return -ENOMEM;

	vstat->stats = lan9645x->stats;

	err = lan9645x_stats_prepare_regions(lan9645x, vstat, true,
					     &vstat->regions,
					     &vstat->num_regions);
	if (err)
		return err;

	return lan9645x_stats_prepare_regions(lan9645x, vstat, false,
					      &vstat->fast_regions,
					      &vstat->num_fast_regions);
}

int lan9645x_stats_alloc(struct lan9645x *lan9645x)
{
	struct lan9645x_stats *stats;
	int err, i;

	lan9645x->stats =
		devm_kzalloc(lan9645x->dev, sizeof(*stats), GFP_KERNEL);
	if (!lan9645x->stats)
		return -ENOMEM;

	stats = lan9645x->stats;
	stats->lan9645x = lan9645x;

	for (i = 0; i < LAN9645X_STAT_NUM; i++) {
		err = lan9645x_view_stat_init(lan9645x, &stats->view[i],
					      &lan9645x_view_stat_cfgs[i]);
		if (err)
			return err;
	}

	stats->queue = alloc_ordered_workqueue("lan9645x-%s-stats", 0,
					       dev_name(lan9645x->dev->parent));
	if (!stats->queue)
		return -ENOMEM;

	mutex_init(&stats->hw_lock);
	spin_lock_init(&stats->sw_lock);
	INIT_DELAYED_WORK(&stats->work, lan9645x_check_stats_work);
	INIT_DELAYED_WORK(&stats->vcap_work, lan9645x_check_vcap_stats_work);
	INIT_WORK(&stats->refresh_work, lan9645x_stats_refresh_work);
	disable_work(&stats->refresh_work);

	return 0;
}

void lan9645x_stats_free(struct lan9645x *lan9645x)
{
	cancel_delayed_work_sync(&lan9645x->stats->work);
	cancel_delayed_work_sync(&lan9645x->stats->vcap_work);
	cancel_work_sync(&lan9645x->stats->refresh_work);
	destroy_workqueue(lan9645x->stats->queue);
	mutex_destroy(&lan9645x->stats->hw_lock);
}

void lan9645x_stats_init(struct lan9645x *lan9645x)
{
	struct lan9645x_stats *stats = lan9645x->stats;
	struct lan9645x_view_stats *vstat;
	u32 num_indexes = 0;
	u32 groups;

	for (int t = 0; t < LAN9645X_STAT_NUM; t++)
		num_indexes = max(num_indexes, stats->view[t].num_indexes);

	mutex_lock(&stats->hw_lock);

	for (u32 idx = 0; idx < num_indexes; idx++) {
		groups = 0;
		for (int t = 0; t < LAN9645X_STAT_NUM; t++) {
			if (idx < stats->view[t].num_indexes)
				groups |= lan9645x_stats_view_groups(t);
		}

		if (lan9645x_stats_clear_view(lan9645x, idx, groups))
			dev_err(lan9645x->dev,
				"Timeout clearing counters of index %u\n", idx);
	}

	spin_lock(&stats->sw_lock);
	for (int t = 0; t < LAN9645X_STAT_NUM; t++) {
		vstat = &stats->view[t];
		memset(vstat->cnts, 0,
		       array3_size(vstat->num_indexes, vstat->num_cnts,
				   sizeof(*vstat->cnts)));
		for (u32 idx = 0; idx < vstat->num_indexes; idx++)
			vstat->updated[idx] = get_jiffies_64();
	}
	spin_unlock(&stats->sw_lock);

	mutex_unlock(&stats->hw_lock);

	enable_work(&stats->refresh_work);
	queue_delayed_work(stats->queue, &stats->work,
			   LAN9645X_STATS_CHECK_DELAY);
	queue_delayed_work(stats->queue, &stats->vcap_work,
			   LAN9645X_VCAP_STATS_CHECK_DELAY);

	lan9645x_stats_debugfs(lan9645x, lan9645x->debugfs_root);
}

void lan9645x_stats_deinit(struct lan9645x *lan9645x)
{
	disable_work_sync(&lan9645x->stats->refresh_work);
	cancel_delayed_work_sync(&lan9645x->stats->work);
	cancel_delayed_work_sync(&lan9645x->stats->vcap_work);
}
