// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2026 Microchip Technology Inc.
 */
#include <net/devlink.h>

#include "lan9645x_main.h"

/* The queue system tracks four resource consumptions:
 *
 * Resource 0: Memory tracked per source port
 * Resource 1: Frame references tracked per source port
 * Resource 2: Memory tracked per destination port
 * Resource 3: Frame references tracked per destination port
 */
#define LAN9645X_RESOURCE_SZ		256

#define BUF_xxxx_I			(0 * LAN9645X_RESOURCE_SZ)
#define REF_xxxx_I			(1 * LAN9645X_RESOURCE_SZ)
#define BUF_xxxx_E			(2 * LAN9645X_RESOURCE_SZ)
#define REF_xxxx_E			(3 * LAN9645X_RESOURCE_SZ)

/* For each resource type there are 4 types of watermarks:
 * Q_RSRV:   reservation per QoS class per port
 * PRIO_SHR: sharing watermark per QoS class across all ports
 * P_RSRV:   reservation per port
 * COL_SHR:  sharing watermark per color (drop precedence) across all ports
 */
#define xxx_Q_RSRV_x			0
#define xxx_PRIO_SHR_x			216
#define xxx_P_RSRV_x			224
#define xxx_COL_SHR_x			254

#define BUF_Q_RSRV_E(port, prio) \
	(BUF_xxxx_E + xxx_Q_RSRV_x + LAN9645X_NUM_TC * (port) + (prio))

#define BUF_P_RSRV_E(port) \
	(BUF_xxxx_E + xxx_P_RSRV_x + (port))

#define BUF_Q_RSRV_I(port, prio) \
	(BUF_xxxx_I + xxx_Q_RSRV_x + LAN9645X_NUM_TC * (port) + (prio))

#define BUF_P_RSRV_I(port) \
	(BUF_xxxx_I + xxx_P_RSRV_x + (port))

#define REF_Q_RSRV_E(port, prio) \
	(REF_xxxx_E + xxx_Q_RSRV_x + LAN9645X_NUM_TC * (port) + (prio))

#define REF_P_RSRV_E(port) \
	(REF_xxxx_E + xxx_P_RSRV_x + (port))

#define REF_Q_RSRV_I(port, prio) \
	(REF_xxxx_I + xxx_Q_RSRV_x + LAN9645X_NUM_TC * (port) + (prio))

#define REF_P_RSRV_I(port) \
	(REF_xxxx_I + xxx_P_RSRV_x + (port))

#define BUF_PRIO_SHR_E(prio) \
	(BUF_xxxx_E + xxx_PRIO_SHR_x + (prio))

#define BUF_COL_SHR_E(dp) \
	(BUF_xxxx_E + xxx_COL_SHR_x + (1 - (dp)))

#define BUF_PRIO_SHR_I(prio) \
	(BUF_xxxx_I + xxx_PRIO_SHR_x + (prio))

#define BUF_COL_SHR_I(dp) \
	(BUF_xxxx_I + xxx_COL_SHR_x + (1 - (dp)))

#define REF_PRIO_SHR_E(prio) \
	(REF_xxxx_E + xxx_PRIO_SHR_x + (prio))

#define REF_COL_SHR_E(dp) \
	(REF_xxxx_E + xxx_COL_SHR_x + (1 - (dp)))

#define REF_PRIO_SHR_I(prio) \
	(REF_xxxx_I + xxx_PRIO_SHR_x + (prio))

#define REF_COL_SHR_I(dp) \
	(REF_xxxx_I + xxx_COL_SHR_x + (1 - (dp)))

/* The reservation the driver starts every (port, class) at, in cells */
#define BUF_Q_RSRV_DEFAULT_CELLS	(1700 / LAN9645X_BUFFER_CELL_SZ)

#define BUF_PRIO_SHR_DEFAULT_CELLS(prio)	(256 + 16 * (prio))

/* The largest watermark the encoding below can represent */
#define LAN9645X_WM_MAX (16 * (BIT(8) - 1))

/* Expose watermark index space as devlink regions.
 *
 * Reading RES_STAT clears MAXUSE, in hardware, for the entries read. That is
 * the same property "devlink sb occupancy".
 */
#define LAN9645X_RES_ENTRIES		(4 * LAN9645X_RESOURCE_SZ)
#define LAN9645X_RES_CFG_STRIDE		sizeof(u16)
#define LAN9645X_RES_STAT_STRIDE	sizeof(u32)

/* Watermark encode
 * Bit 8:   Unit; 0:1, 1:16
 * Bit 7-0: Value to be multiplied with unit
 *
 * Unlike lan9645x_wm_enc(), the value is in allocation units (64 bytes for
 * memory, 1 frame reference for references) and is rounded down, so that a
 * reservation never grows beyond what was asked for.
 */
static u32 lan9645x_wm_cells_enc(u32 cells)
{
	cells = min_t(u32, cells, LAN9645X_WM_MAX);

	if (cells >= BIT(8))
		return BIT(8) | (cells / 16);

	return cells;
}

static u32 lan9645x_wm_cells_dec(u32 wm)
{
	if (wm & BIT(8))
		return (wm & GENMASK(7, 0)) * 16;

	return wm;
}

static u32 lan9645x_wm_read(struct lan9645x *lan9645x, int index)
{
	u32 wm = lan_rd(lan9645x, QSYS_RES_CFG(index));

	return lan9645x_wm_cells_dec(QSYS_RES_CFG_WM_HIGH_GET(wm));
}

static void lan9645x_wm_write(struct lan9645x *lan9645x, int index, u32 val)
{
	u32 wm = lan9645x_wm_cells_enc(val);

	lan_wr(QSYS_RES_CFG_WM_HIGH_SET(wm), lan9645x, QSYS_RES_CFG(index));
}

static void lan9645x_wm_status(struct lan9645x *lan9645x, int index, u32 *inuse,
			       u32 *maxuse)
{
	u32 res_stat = lan_rd(lan9645x, QSYS_RES_STAT(index));

	*inuse = QSYS_RES_STAT_INUSE_GET(res_stat);
	*maxuse = QSYS_RES_STAT_MAXUSE_GET(res_stat);
}

static int lan9645x_region_range(struct netlink_ext_ack *extack, u64 offset,
				 u32 size, unsigned int stride,
				 unsigned int *first, unsigned int *count)
{
	if ((offset | size) & (stride - 1)) {
		NL_SET_ERR_MSG_FMT_MOD(
			extack, "Offset and size must be %u aligned", stride);
		return -EINVAL;
	}
	if (offset + size > (u64)LAN9645X_RES_ENTRIES * stride) {
		NL_SET_ERR_MSG_MOD(extack, "Read past the end of the table");
		return -EINVAL;
	}

	*first = (u32)offset / stride;
	*count = size / stride;

	return 0;
}

static int lan9645x_region_res_cfg_read(struct devlink *dl,
					const struct devlink_region_ops *ops,
					struct netlink_ext_ack *extack,
					u64 offset, u32 size, u8 *data)
{
	struct lan9645x *lan9645x = dsa_devlink_to_ds(dl)->priv;
	unsigned int i, first, count;
	int err;

	err = lan9645x_region_range(extack, offset, size,
				    LAN9645X_RES_CFG_STRIDE, &first, &count);
	if (err)
		return err;

	for (i = 0; i < count; i++) {
		u32 wm = lan_rd(lan9645x, QSYS_RES_CFG(first + i));

		put_unaligned_le16(QSYS_RES_CFG_WM_HIGH_GET(wm),
				   data + i * LAN9645X_RES_CFG_STRIDE);
	}

	return 0;
}

static int lan9645x_region_res_stat_read(struct devlink *dl,
					 const struct devlink_region_ops *ops,
					 struct netlink_ext_ack *extack,
					 u64 offset, u32 size, u8 *data)
{
	struct lan9645x *lan9645x = dsa_devlink_to_ds(dl)->priv;
	unsigned int i, first, count;
	int err;

	err = lan9645x_region_range(extack, offset, size,
				    LAN9645X_RES_STAT_STRIDE, &first, &count);
	if (err)
		return err;

	for (i = 0; i < count; i++) {
		u32 stat = lan_rd(lan9645x, QSYS_RES_STAT(first + i));

		put_unaligned_le32(stat, data + i * LAN9645X_RES_STAT_STRIDE);
	}

	return 0;
}

static const struct devlink_region_ops lan9645x_region_res_cfg_ops = {
	.name = "qsys_res_cfg",
	.read = lan9645x_region_res_cfg_read,
	.destructor = kfree,
};

static const struct devlink_region_ops lan9645x_region_res_stat_ops = {
	.name = "qsys_res_stat",
	.read = lan9645x_region_res_stat_read,
	.destructor = kfree,
};

static void lan9645x_get_buf_rsrv(struct lan9645x *lan9645x, u32 *buf_rsrv_i,
				  u32 *buf_rsrv_e)
{
	int port, prio;

	*buf_rsrv_i = 0;
	*buf_rsrv_e = 0;

	for (port = 0; port < NUM_QSYS_PORTS; port++) {
		for (prio = 0; prio < LAN9645X_NUM_TC; prio++) {
			*buf_rsrv_i += lan9645x_wm_read(lan9645x,
							BUF_Q_RSRV_I(port, prio));
			*buf_rsrv_e += lan9645x_wm_read(lan9645x,
							BUF_Q_RSRV_E(port, prio));
		}

		*buf_rsrv_i += lan9645x_wm_read(lan9645x, BUF_P_RSRV_I(port));
		*buf_rsrv_e += lan9645x_wm_read(lan9645x, BUF_P_RSRV_E(port));
	}

	*buf_rsrv_i *= LAN9645X_BUFFER_CELL_SZ;
	*buf_rsrv_e *= LAN9645X_BUFFER_CELL_SZ;
}

static void lan9645x_get_ref_rsrv(struct lan9645x *lan9645x, u32 *ref_rsrv_i,
				  u32 *ref_rsrv_e)
{
	int port, prio;

	*ref_rsrv_i = 0;
	*ref_rsrv_e = 0;

	for (port = 0; port < NUM_QSYS_PORTS; port++) {
		for (prio = 0; prio < LAN9645X_NUM_TC; prio++) {
			*ref_rsrv_i += lan9645x_wm_read(lan9645x,
							REF_Q_RSRV_I(port, prio));
			*ref_rsrv_e += lan9645x_wm_read(lan9645x,
							REF_Q_RSRV_E(port, prio));
		}

		*ref_rsrv_i += lan9645x_wm_read(lan9645x, REF_P_RSRV_I(port));
		*ref_rsrv_e += lan9645x_wm_read(lan9645x, REF_P_RSRV_E(port));
	}
}

static void lan9645x_get_prio_shr(struct lan9645x *lan9645x, u32 *buf_i,
				  u32 *buf_e, u32 *ref_i, u32 *ref_e)
{
	int prio;

	*buf_i = 0;
	*buf_e = 0;
	*ref_i = 0;
	*ref_e = 0;

	for (prio = 0; prio < LAN9645X_NUM_TC; prio++) {
		*buf_i += lan9645x_wm_read(lan9645x, BUF_PRIO_SHR_I(prio));
		*buf_e += lan9645x_wm_read(lan9645x, BUF_PRIO_SHR_E(prio));
		*ref_i += lan9645x_wm_read(lan9645x, REF_PRIO_SHR_I(prio));
		*ref_e += lan9645x_wm_read(lan9645x, REF_PRIO_SHR_E(prio));
	}

	*buf_i *= LAN9645X_BUFFER_CELL_SZ;
	*buf_e *= LAN9645X_BUFFER_CELL_SZ;
}

/* Warn when the reservations for one side stop being simultaneously
 * honourable, without refusing the write.
 *
 * The datasheet means "reserved" literally: 4.13.1 calls the reserved areas
 * "guaranteed minimum areas", and each watermark is compared against a specific
 * consumption aggregate, so a per-queue reservation is exclusive to that
 * (port, class) and cannot be taken by anything else. What is not reserved is
 * the sum: nothing is pre-allocated, so an idle port's reservation is usable by
 * a busy one, and reservations totalling more than the pool are guarantees that
 * cannot all be met at once.
 *
 * The per class shares are counted separately and reported once. They are
 * guarantees against the same pool, so they belong in this arithmetic, but the
 * reset values are 58 to 72 kiB each against a 160 kB pool and the driver keeps
 * them, so the condition holds from probe until someone sizes them. Warning on
 * every write would be noise, and warning not at all would hide that a pool size
 * is a promise the buffer cannot keep eight times over.
 */
static void lan9645x_watermark_advise(struct lan9645x *lan9645x)
{
	u32 buf_shr_i, buf_shr_e, ref_shr_i, ref_shr_e;
	u32 buf_rsrv_i, buf_rsrv_e;
	u32 ref_rsrv_i, ref_rsrv_e;

	lan9645x_get_buf_rsrv(lan9645x, &buf_rsrv_i, &buf_rsrv_e);
	lan9645x_get_ref_rsrv(lan9645x, &ref_rsrv_i, &ref_rsrv_e);
	lan9645x_get_prio_shr(lan9645x, &buf_shr_i, &buf_shr_e, &ref_shr_i,
			      &ref_shr_e);

	if (buf_rsrv_i + buf_shr_i > LAN9645X_BUFFER_MEMORY ||
	    buf_rsrv_e + buf_shr_e > LAN9645X_BUFFER_MEMORY)
		dev_warn_once(lan9645x->dev,
			      "buffer reservations plus per class shares exceed the %u B pool: ingress %u + %u B, egress %u + %u B\n",
			      LAN9645X_BUFFER_MEMORY, buf_rsrv_i, buf_shr_i,
			      buf_rsrv_e, buf_shr_e);
	if (ref_rsrv_i + ref_shr_i > LAN9645X_NUM_FRAME_REFS ||
	    ref_rsrv_e + ref_shr_e > LAN9645X_NUM_FRAME_REFS)
		dev_warn_once(lan9645x->dev,
			      "frame reference reservations plus per class shares exceed the %u available: ingress %u + %u, egress %u + %u\n",
			      LAN9645X_NUM_FRAME_REFS, ref_rsrv_i, ref_shr_i,
			      ref_rsrv_e, ref_shr_e);

	if (buf_rsrv_i > LAN9645X_BUFFER_MEMORY)
		dev_warn(lan9645x->dev,
			 "ingress buffer reservations %u B exceed the %u B pool: not all guarantees can be met at once\n",
			 buf_rsrv_i, LAN9645X_BUFFER_MEMORY);
	if (buf_rsrv_e > LAN9645X_BUFFER_MEMORY)
		dev_warn(lan9645x->dev,
			 "egress buffer reservations %u B exceed the %u B pool: not all guarantees can be met at once\n",
			 buf_rsrv_e, LAN9645X_BUFFER_MEMORY);
	if (ref_rsrv_i > LAN9645X_NUM_FRAME_REFS)
		dev_warn(lan9645x->dev,
			 "ingress frame reference reservations %u exceed the %u available\n",
			 ref_rsrv_i, LAN9645X_NUM_FRAME_REFS);
	if (ref_rsrv_e > LAN9645X_NUM_FRAME_REFS)
		dev_warn(lan9645x->dev,
			 "egress frame reference reservations %u exceed the %u available\n",
			 ref_rsrv_e, LAN9645X_NUM_FRAME_REFS);
}

static const u32 lan9645x_sb_size[] = {
	[LAN9645X_SB_BUF] = LAN9645X_BUFFER_MEMORY,
	[LAN9645X_SB_REF] = LAN9645X_NUM_FRAME_REFS,
};

static const struct devlink_sb_pool_info lan9645x_sb_pool[] = {
	[LAN9645X_SB_BUF] = {
		.cell_size = LAN9645X_BUFFER_CELL_SZ,
		.threshold_type = DEVLINK_SB_THRESHOLD_TYPE_STATIC,
	},
	[LAN9645X_SB_REF] = {
		.cell_size = 1,
		.threshold_type = DEVLINK_SB_THRESHOLD_TYPE_STATIC,
	},
};

/* A threshold arrives in the resource's own unit, bytes for the buffer and frame
 * references for the reference table. Refuse one the encoding cannot hold rather
 * than let lan9645x_wm_cells_enc() clamp it, which would accept the write and then
 * report a different value back.
 */
static int lan9645x_sb_th_check(unsigned int sb_index, u32 threshold,
				struct netlink_ext_ack *extack)
{
	u32 max = LAN9645X_WM_MAX * lan9645x_sb_pool[sb_index].cell_size;

	if (threshold <= max)
		return 0;

	NL_SET_ERR_MSG_FMT_MOD(extack, "Threshold above the %u the watermark holds",
			       max);
	return -EINVAL;
}

static bool lan9645x_sb_pool_is_ingress(u16 pool_index)
{
	return pool_index < LAN9645X_SB_POOL_EGR_BASE;
}

/* The QoS class a pool belongs to */
static u16 lan9645x_sb_pool_prio(u16 pool_index)
{
	if (lan9645x_sb_pool_is_ingress(pool_index))
		return pool_index - LAN9645X_SB_POOL_ING_BASE;

	return pool_index - LAN9645X_SB_POOL_EGR_BASE;
}

/* The pool a class draws on, which is the inverse of the above */
static u16 lan9645x_sb_prio_pool(u16 tc_index, enum devlink_sb_pool_type type)
{
	if (type == DEVLINK_SB_POOL_TYPE_INGRESS)
		return LAN9645X_SB_POOL_ING_BASE + tc_index;

	return LAN9645X_SB_POOL_EGR_BASE + tc_index;
}

/* The PRIO_SHR watermark a pool maps onto */
static int lan9645x_sb_prio_shr_index(unsigned int sb_index, u16 pool_index)
{
	u16 prio = lan9645x_sb_pool_prio(pool_index);
	int wm_index;

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = BUF_PRIO_SHR_I(prio);
		else
			wm_index = BUF_PRIO_SHR_E(prio);
		break;
	case LAN9645X_SB_REF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = REF_PRIO_SHR_I(prio);
		else
			wm_index = REF_PRIO_SHR_E(prio);
		break;
	default:
		return -ENODEV;
	}

	return wm_index;
}

/* Reports the class share read back from hardware, not a cached intent */
int lan9645x_sb_pool_get(struct dsa_switch *ds, unsigned int sb_index,
			 u16 pool_index, struct devlink_sb_pool_info *pool_info)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;

	if (sb_index >= LAN9645X_SB_NUM)
		return -ENODEV;
	if (pool_index >= LAN9645X_SB_POOL_NUM)
		return -ENODEV;

	wm_index = lan9645x_sb_prio_shr_index(sb_index, pool_index);
	if (wm_index < 0)
		return wm_index;

	*pool_info = lan9645x_sb_pool[sb_index];
	pool_info->size = lan9645x_wm_read(lan9645x, wm_index) *
			  lan9645x_sb_pool[sb_index].cell_size;
	if (lan9645x_sb_pool_is_ingress(pool_index))
		pool_info->pool_type = DEVLINK_SB_POOL_TYPE_INGRESS;
	else
		pool_info->pool_type = DEVLINK_SB_POOL_TYPE_EGRESS;

	return 0;
}

/* Sizing a pool writes PRIO_SHR, the share of the shared area that frames of
 * that class may occupy.
 *
 * PRIO_SHR only means an allowance because lan9645x_watermark_init() sets
 * RES_QOS_MODE, below.
 */
int lan9645x_sb_pool_set(struct dsa_switch *ds, unsigned int sb_index,
			 u16 pool_index, u32 size,
			 enum devlink_sb_threshold_type threshold_type,
			 struct netlink_ext_ack *extack)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;

	if (sb_index >= LAN9645X_SB_NUM) {
		NL_SET_ERR_MSG_MOD(extack,
				   "Invalid shared buffer, use 0 for buffer memory and 1 for frame references");
		return -ENODEV;
	}
	if (pool_index >= LAN9645X_SB_POOL_NUM) {
		NL_SET_ERR_MSG_MOD(extack,
				   "Invalid pool: there is one pool per QoS class per direction, ingress first");
		return -ENODEV;
	}
	if (threshold_type != DEVLINK_SB_THRESHOLD_TYPE_STATIC) {
		NL_SET_ERR_MSG_MOD(extack, "Only static threshold supported");
		return -EOPNOTSUPP;
	}
	if (size > lan9645x_sb_size[sb_index]) {
		NL_SET_ERR_MSG_MOD(extack,
				   "Pool size exceeds the resource the hardware has");
		return -EINVAL;
	}

	wm_index = lan9645x_sb_prio_shr_index(sb_index, pool_index);
	if (wm_index < 0)
		return wm_index;

	size /= lan9645x_sb_pool[sb_index].cell_size;

	lan9645x_wm_write(lan9645x, wm_index, size);
	lan9645x_watermark_advise(lan9645x);

	return 0;
}

int lan9645x_sb_port_pool_get(struct dsa_switch *ds, int port,
			      unsigned int sb_index, u16 pool_index,
			      u32 *p_threshold)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = BUF_P_RSRV_I(port);
		else
			wm_index = BUF_P_RSRV_E(port);
		break;
	case LAN9645X_SB_REF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = REF_P_RSRV_I(port);
		else
			wm_index = REF_P_RSRV_E(port);
		break;
	default:
		return -ENODEV;
	}

	*p_threshold = lan9645x_wm_read(lan9645x, wm_index);
	*p_threshold *= lan9645x_sb_pool[sb_index].cell_size;

	return 0;
}

int lan9645x_sb_port_pool_set(struct dsa_switch *ds, int port,
			      unsigned int sb_index, u16 pool_index,
			      u32 threshold, struct netlink_ext_ack *extack)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;
	int err;

	if (pool_index != LAN9645X_SB_POOL_ING_BASE &&
	    pool_index != LAN9645X_SB_POOL_EGR_BASE) {
		NL_SET_ERR_MSG_FMT_MOD(extack,
				       "Covers every class: use pool %u or %u",
				       LAN9645X_SB_POOL_ING_BASE,
				       LAN9645X_SB_POOL_EGR_BASE);
		return -EINVAL;
	}

	if (sb_index >= LAN9645X_SB_NUM) {
		NL_SET_ERR_MSG_MOD(extack, "Invalid shared buffer");
		return -ENODEV;
	}

	err = lan9645x_sb_th_check(sb_index, threshold, extack);
	if (err)
		return err;

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = BUF_P_RSRV_I(port);
		else
			wm_index = BUF_P_RSRV_E(port);
		break;
	case LAN9645X_SB_REF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = REF_P_RSRV_I(port);
		else
			wm_index = REF_P_RSRV_E(port);
		break;
	default:
		NL_SET_ERR_MSG_MOD(extack, "Invalid shared buffer");
		return -ENODEV;
	}

	threshold /= lan9645x_sb_pool[sb_index].cell_size;

	lan9645x_wm_write(lan9645x, wm_index, threshold);
	lan9645x_watermark_advise(lan9645x);

	return 0;
}

int lan9645x_sb_tc_pool_bind_get(struct dsa_switch *ds, int port,
				 unsigned int sb_index, u16 tc_index,
				 enum devlink_sb_pool_type pool_type,
				 u16 *p_pool_index, u32 *p_threshold)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		if (pool_type == DEVLINK_SB_POOL_TYPE_INGRESS)
			wm_index = BUF_Q_RSRV_I(port, tc_index);
		else
			wm_index = BUF_Q_RSRV_E(port, tc_index);
		break;
	case LAN9645X_SB_REF:
		if (pool_type == DEVLINK_SB_POOL_TYPE_INGRESS)
			wm_index = REF_Q_RSRV_I(port, tc_index);
		else
			wm_index = REF_Q_RSRV_E(port, tc_index);
		break;
	default:
		return -ENODEV;
	}

	*p_threshold = lan9645x_wm_read(lan9645x, wm_index);
	*p_threshold *= lan9645x_sb_pool[sb_index].cell_size;

	*p_pool_index = lan9645x_sb_prio_pool(tc_index, pool_type);

	return 0;
}

int lan9645x_sb_tc_pool_bind_set(struct dsa_switch *ds, int port,
				 unsigned int sb_index, u16 tc_index,
				 enum devlink_sb_pool_type pool_type,
				 u16 pool_index, u32 threshold,
				 struct netlink_ext_ack *extack)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;
	int err;

	/* The shared area is divided per class, so a class draws on its own pool
	 * and no other. Say so rather than ignoring the pool index.
	 */
	if (pool_index != lan9645x_sb_prio_pool(tc_index, pool_type)) {
		NL_SET_ERR_MSG_FMT_MOD(extack,
				       "Traffic class %u draws on pool %u in this direction",
				       tc_index,
				       lan9645x_sb_prio_pool(tc_index, pool_type));
		return -EINVAL;
	}

	if (sb_index >= LAN9645X_SB_NUM) {
		NL_SET_ERR_MSG_MOD(extack, "Invalid shared buffer");
		return -ENODEV;
	}

	err = lan9645x_sb_th_check(sb_index, threshold, extack);
	if (err)
		return err;

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		if (pool_type == DEVLINK_SB_POOL_TYPE_INGRESS)
			wm_index = BUF_Q_RSRV_I(port, tc_index);
		else
			wm_index = BUF_Q_RSRV_E(port, tc_index);
		break;
	case LAN9645X_SB_REF:
		if (pool_type == DEVLINK_SB_POOL_TYPE_INGRESS)
			wm_index = REF_Q_RSRV_I(port, tc_index);
		else
			wm_index = REF_Q_RSRV_E(port, tc_index);
		break;
	default:
		NL_SET_ERR_MSG_MOD(extack, "Invalid shared buffer");
		return -ENODEV;
	}

	threshold /= lan9645x_sb_pool[sb_index].cell_size;

	lan9645x_wm_write(lan9645x, wm_index, threshold);
	lan9645x_watermark_advise(lan9645x);

	return 0;
}

int lan9645x_sb_occ_snapshot(struct dsa_switch *ds, unsigned int sb_index)
{
	return 0;
}

int lan9645x_sb_occ_max_clear(struct dsa_switch *ds, unsigned int sb_index)
{
	struct lan9645x *lan9645x = ds->priv;
	u32 inuse, maxuse;
	int port, prio;

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		for (port = 0; port < NUM_QSYS_PORTS; port++) {
			for (prio = 0; prio < LAN9645X_NUM_TC; prio++) {
				lan9645x_wm_status(lan9645x,
						   BUF_Q_RSRV_I(port, prio),
						   &inuse, &maxuse);
				lan9645x_wm_status(lan9645x,
						   BUF_Q_RSRV_E(port, prio),
						   &inuse, &maxuse);
			}
			lan9645x_wm_status(lan9645x, BUF_P_RSRV_I(port),
					   &inuse, &maxuse);
			lan9645x_wm_status(lan9645x, BUF_P_RSRV_E(port),
					   &inuse, &maxuse);
		}
		break;
	case LAN9645X_SB_REF:
		for (port = 0; port < NUM_QSYS_PORTS; port++) {
			for (prio = 0; prio < LAN9645X_NUM_TC; prio++) {
				lan9645x_wm_status(lan9645x,
						   REF_Q_RSRV_I(port, prio),
						   &inuse, &maxuse);
				lan9645x_wm_status(lan9645x,
						   REF_Q_RSRV_E(port, prio),
						   &inuse, &maxuse);
			}
			lan9645x_wm_status(lan9645x, REF_P_RSRV_I(port),
					   &inuse, &maxuse);
			lan9645x_wm_status(lan9645x, REF_P_RSRV_E(port),
					   &inuse, &maxuse);
		}
		break;
	default:
		return -ENODEV;
	}

	return 0;
}

/* Reading RES_STAT clears MAXUSE, so an index must be read at most once per dump.
 * The per port reservation is one watermark for the whole direction while eight
 * pools point at it, so report it on the pool that owns the write and leave the
 * other seven at zero. Reading it eight times would hand the peak to whichever
 * pool was dumped first and zero to the rest.
 */
int lan9645x_sb_occ_port_pool_get(struct dsa_switch *ds, int port,
				  unsigned int sb_index, u16 pool_index,
				  u32 *p_cur, u32 *p_max)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;

	if (pool_index != LAN9645X_SB_POOL_ING_BASE &&
	    pool_index != LAN9645X_SB_POOL_EGR_BASE) {
		*p_cur = 0;
		*p_max = 0;
		return 0;
	}

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = BUF_P_RSRV_I(port);
		else
			wm_index = BUF_P_RSRV_E(port);
		break;
	case LAN9645X_SB_REF:
		if (lan9645x_sb_pool_is_ingress(pool_index))
			wm_index = REF_P_RSRV_I(port);
		else
			wm_index = REF_P_RSRV_E(port);
		break;
	default:
		return -ENODEV;
	}

	lan9645x_wm_status(lan9645x, wm_index, p_cur, p_max);
	*p_cur *= lan9645x_sb_pool[sb_index].cell_size;
	*p_max *= lan9645x_sb_pool[sb_index].cell_size;

	return 0;
}

int lan9645x_sb_occ_tc_port_bind_get(struct dsa_switch *ds, int port,
				     unsigned int sb_index, u16 tc_index,
				     enum devlink_sb_pool_type pool_type,
				     u32 *p_cur, u32 *p_max)
{
	struct lan9645x *lan9645x = ds->priv;
	int wm_index;

	switch (sb_index) {
	case LAN9645X_SB_BUF:
		if (pool_type == DEVLINK_SB_POOL_TYPE_INGRESS)
			wm_index = BUF_Q_RSRV_I(port, tc_index);
		else
			wm_index = BUF_Q_RSRV_E(port, tc_index);
		break;
	case LAN9645X_SB_REF:
		if (pool_type == DEVLINK_SB_POOL_TYPE_INGRESS)
			wm_index = REF_Q_RSRV_I(port, tc_index);
		else
			wm_index = REF_Q_RSRV_E(port, tc_index);
		break;
	default:
		return -ENODEV;
	}

	lan9645x_wm_status(lan9645x, wm_index, p_cur, p_max);
	*p_cur *= lan9645x_sb_pool[sb_index].cell_size;
	*p_max *= lan9645x_sb_pool[sb_index].cell_size;

	return 0;
}

void lan9645x_watermark_init(struct lan9645x *lan9645x)
{
	u32 all_tcs = GENMASK(LAN9645X_NUM_TC - 1, 0);
	int port, prio;

	for (port = 0; port < NUM_QSYS_PORTS; port++) {
		for (prio = 0; prio < LAN9645X_NUM_TC; prio++) {
			lan9645x_wm_write(lan9645x, BUF_Q_RSRV_I(port, prio),
					  BUF_Q_RSRV_DEFAULT_CELLS);
			lan9645x_wm_write(lan9645x, BUF_Q_RSRV_E(port, prio),
					  BUF_Q_RSRV_DEFAULT_CELLS);
		}
	}

	for (prio = 0; prio < LAN9645X_NUM_TC; prio++) {
		lan9645x_wm_write(lan9645x, BUF_PRIO_SHR_I(prio),
				  BUF_PRIO_SHR_DEFAULT_CELLS(prio));
		lan9645x_wm_write(lan9645x, BUF_PRIO_SHR_E(prio),
				  BUF_PRIO_SHR_DEFAULT_CELLS(prio));
	}

	lan_wr(QSYS_RES_QOS_MODE_RES_QOS_RSRVD_SET(all_tcs),
	       lan9645x, QSYS_RES_QOS_MODE);
}

int lan9645x_devlink_sb_register(struct lan9645x *lan9645x)
{
	struct devlink *devlink = lan9645x->ds->devlink;
	int err;

	err = devlink_sb_register(devlink, LAN9645X_SB_BUF,
				  lan9645x_sb_size[LAN9645X_SB_BUF],
				  LAN9645X_NUM_TC, LAN9645X_NUM_TC,
				  LAN9645X_NUM_TC, LAN9645X_NUM_TC);
	if (err)
		return err;

	err = devlink_sb_register(devlink, LAN9645X_SB_REF,
				  lan9645x_sb_size[LAN9645X_SB_REF],
				  LAN9645X_NUM_TC, LAN9645X_NUM_TC,
				  LAN9645X_NUM_TC, LAN9645X_NUM_TC);
	if (err) {
		devlink_sb_unregister(devlink, LAN9645X_SB_BUF);
		return err;
	}

	lan9645x->region_res_cfg =
		dsa_devlink_region_create(lan9645x->ds,
					  &lan9645x_region_res_cfg_ops, 0,
					  LAN9645X_RES_ENTRIES *
					  LAN9645X_RES_CFG_STRIDE);
	lan9645x->region_res_stat =
		dsa_devlink_region_create(lan9645x->ds,
					  &lan9645x_region_res_stat_ops, 0,
					  LAN9645X_RES_ENTRIES *
					  LAN9645X_RES_STAT_STRIDE);
	/* The shared buffers are the interface; the regions only make the same
	 * table readable in bulk, so losing them is not worth failing probe over.
	 */
	if (IS_ERR(lan9645x->region_res_cfg) ||
	    IS_ERR(lan9645x->region_res_stat))
		dev_warn(lan9645x->dev,
			 "no devlink regions for the watermark table\n");

	return 0;
}

void lan9645x_devlink_sb_unregister(struct lan9645x *lan9645x)
{
	struct devlink *devlink = lan9645x->ds->devlink;

	if (!IS_ERR_OR_NULL(lan9645x->region_res_stat))
		dsa_devlink_region_destroy(lan9645x->region_res_stat);
	if (!IS_ERR_OR_NULL(lan9645x->region_res_cfg))
		dsa_devlink_region_destroy(lan9645x->region_res_cfg);

	devlink_sb_unregister(devlink, LAN9645X_SB_REF);
	devlink_sb_unregister(devlink, LAN9645X_SB_BUF);
}
