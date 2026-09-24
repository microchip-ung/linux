// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2026 Microchip Technology Inc. and its subsidiaries.
 */

#include "sparx5_main_regs.h"
#include "sparx5_main.h"
#include "../mchp_ui_qos.h"

/* Table sizes are those of sparx5, the larger chip; lan969x's are a subset. */
#define SPX5_FRER_CS_CNT 512
#define SPX5_FRER_MS_CNT 1024
#define SPX5_FRER_ISDX_CNT 4096

/* FRER_MAP egress port slots per ISDX. */
#define SPX5_FRER_MS_SLOTS 8

#define SPX5_FRER_HLEN_MIN 2
#define SPX5_FRER_HLEN_MAX 32
#define SPX5_FRER_RESET_TIME_MAX 4095

#define SPX5_FRER_RTAG_RULE_ID_OFFSET 100000
#define SPX5_FRER_RTAG_PUSH_INNER 3

struct sparx5_frer_prev_cnt {
	u32 out_of_order_packets;
	u32 rogue_packets;
	u32 passed_packets;
	u32 discarded_packets;
	u32 lost_packets;
	u32 tagless_packets;
	u32 resets;
};

/* Member streams are allocated in blocks of MCHP_FRER_MAX_PORTS; an empty port
 * mask marks a free block.
 */
struct sparx5_frer_ms_adm {
	DECLARE_BITMAP(port_mask, SPX5_PORTS);
};

static struct mchp_frer_stream_cfg sparx5_frer_cs_cfg[SPX5_FRER_CS_CNT];
static struct mchp_frer_stream_cfg sparx5_frer_ms_cfg[SPX5_FRER_MS_CNT];
/* Serialises the counter state between netlink and the stats work. */
static DEFINE_MUTEX(sparx5_frer_cnt_lock);
static struct mchp_frer_cnt sparx5_frer_cs_cnt[SPX5_FRER_CS_CNT];
static struct mchp_frer_cnt sparx5_frer_ms_cnt[SPX5_FRER_MS_CNT];
static struct sparx5_frer_prev_cnt sparx5_frer_cs_prev_cnt[SPX5_FRER_CS_CNT];
static struct sparx5_frer_prev_cnt sparx5_frer_ms_prev_cnt[SPX5_FRER_MS_CNT];
static struct sparx5_frer_ms_adm
	sparx5_frer_ms_adm[SPX5_FRER_MS_CNT / MCHP_FRER_MAX_PORTS];
static struct mchp_iflow_cfg sparx5_frer_iflow_cfg[SPX5_FRER_ISDX_CNT];

/* Egress ports per stream; the u16 uAPI split_mask cannot hold ports >= 16. */
static DECLARE_BITMAP(sparx5_frer_iflow_ports[SPX5_FRER_ISDX_CNT], SPX5_PORTS);

/* ISDXs owned by FRER. The pool is shared with PSFP and tc-flower and only
 * records a refcount, so it cannot tell whose an index is.
 */
static DECLARE_BITMAP(sparx5_frer_isdx_owned, SPX5_FRER_ISDX_CNT);

/* Reserved, always disabled member block for streams without recovery. */
static u16 sparx5_frer_ms_none(void)
{
	return regs->gcnt[GC_EACL_FRER_CFG_MEMBER] - SPX5_FRER_MS_SLOTS;
}

static int sparx5_frer_stream_cfg_check(const struct mchp_frer_stream_cfg *cfg)
{
	if (cfg->alg != MCHP_FRER_REC_ALG_VECTOR &&
	    cfg->alg != MCHP_FRER_REC_ALG_MATCH)
		return -EINVAL;
	if (cfg->alg == MCHP_FRER_REC_ALG_VECTOR &&
	    (cfg->hlen < SPX5_FRER_HLEN_MIN || cfg->hlen > SPX5_FRER_HLEN_MAX))
		return -ERANGE;
	if (cfg->reset_time > SPX5_FRER_RESET_TIME_MAX)
		return -ERANGE;

	return 0;
}

/* Store what the hardware will hold, so a get reports the real config. */
static void sparx5_frer_stream_cfg_normalise(struct mchp_frer_stream_cfg *cfg)
{
	if (cfg->hlen < SPX5_FRER_HLEN_MIN)
		cfg->hlen = SPX5_FRER_HLEN_MIN;
	if (cfg->hlen > SPX5_FRER_HLEN_MAX)
		cfg->hlen = SPX5_FRER_HLEN_MAX;
	if (!cfg->reset_time)
		cfg->reset_time = 1;
}

/* The config is a parameter so sparx5_frer_init() can write a known entry: the
 * shadow arrays are shared by all instances and belong to the family owner.
 */
static void sparx5_frer_cs_cfg_write(struct sparx5 *sparx5, u16 cs_id,
				     const struct mchp_frer_stream_cfg *c)
{
	bool vector = (c->alg == MCHP_FRER_REC_ALG_VECTOR);
	u8 hlen = (c->hlen < 2) ? 1 : (c->hlen - 1);
	u16 rt = c->reset_time ? c->reset_time : 1;

	spx5_wr(EACL_FRER_CFG_COMPOUND_TAKE_NO_SEQUENCE_SET(c->take_no_seq) |
		EACL_FRER_CFG_COMPOUND_VECTOR_ALGORITHM_SET(vector) |
		EACL_FRER_CFG_COMPOUND_HISTORY_LENGTH_SET(hlen) |
		EACL_FRER_CFG_COMPOUND_RESET_TICKS_SET(rt) |
		EACL_FRER_CFG_COMPOUND_RESET_SET(1) |
		EACL_FRER_CFG_COMPOUND_ENABLE_SET(c->enable),
		sparx5, EACL_FRER_CFG_COMPOUND(cs_id));
}

static void sparx5_frer_cs_cfg_update(struct sparx5 *sparx5, u16 cs_id)
{
	sparx5_frer_cs_cfg_write(sparx5, cs_id, &sparx5_frer_cs_cfg[cs_id]);
}

static void sparx5_frer_ms_cfg_write(struct sparx5 *sparx5, u16 ms_id,
				     const struct mchp_frer_stream_cfg *c)
{
	bool vector = (c->alg == MCHP_FRER_REC_ALG_VECTOR);
	u8 hlen = (c->hlen < 2) ? 1 : (c->hlen - 1);
	u16 rt = c->reset_time ? c->reset_time : 1;

	spx5_wr(EACL_FRER_CFG_MEMBER_TAKE_NO_SEQUENCE_SET(c->take_no_seq) |
		EACL_FRER_CFG_MEMBER_VECTOR_ALGORITHM_SET(vector) |
		EACL_FRER_CFG_MEMBER_HISTORY_LENGTH_SET(hlen) |
		EACL_FRER_CFG_MEMBER_RESET_TICKS_SET(rt) |
		EACL_FRER_CFG_MEMBER_RESET_SET(1) |
		EACL_FRER_CFG_MEMBER_ENABLE_SET(c->enable) |
		EACL_FRER_CFG_MEMBER_COMPOUND_HANDLE_SET(c->cs_id),
		sparx5, EACL_FRER_CFG_MEMBER(ms_id));
}

static void sparx5_frer_ms_cfg_update(struct sparx5 *sparx5, u16 ms_id)
{
	sparx5_frer_ms_cfg_write(sparx5, ms_id, &sparx5_frer_ms_cfg[ms_id]);
}

int sparx5_frer_cs_cfg_get(struct sparx5 *sparx5, u16 cs_id,
			   struct mchp_frer_stream_cfg *cfg)
{
	if (cs_id >= regs->gcnt[GC_EACL_FRER_CFG_COMPOUND])
		return -EINVAL;

	*cfg = sparx5_frer_cs_cfg[cs_id];

	return 0;
}

int sparx5_frer_cs_cfg_set(struct sparx5 *sparx5, u16 cs_id,
			   const struct mchp_frer_stream_cfg *cfg)
{
	int err;

	if (cs_id >= regs->gcnt[GC_EACL_FRER_CFG_COMPOUND])
		return -EINVAL;

	err = sparx5_frer_stream_cfg_check(cfg);
	if (err)
		return err;

	sparx5_frer_cs_cfg[cs_id] = *cfg;
	sparx5_frer_stream_cfg_normalise(&sparx5_frer_cs_cfg[cs_id]);
	sparx5_frer_cs_cfg_update(sparx5, cs_id);

	return 0;
}

int sparx5_frer_ms_cfg_get(struct sparx5 *sparx5, u16 ms_id,
			   struct mchp_frer_stream_cfg *cfg)
{
	if (ms_id >= sparx5_frer_ms_none())
		return -EINVAL;

	*cfg = sparx5_frer_ms_cfg[ms_id];

	return 0;
}

int sparx5_frer_ms_cfg_set(struct sparx5 *sparx5, u16 ms_id,
			   const struct mchp_frer_stream_cfg *cfg)
{
	int err;

	if (ms_id >= sparx5_frer_ms_none())
		return -EINVAL;
	if (cfg->cs_id >= regs->gcnt[GC_EACL_FRER_CFG_COMPOUND])
		return -EINVAL;

	err = sparx5_frer_stream_cfg_check(cfg);
	if (err)
		return err;

	sparx5_frer_ms_cfg[ms_id] = *cfg;
	sparx5_frer_stream_cfg_normalise(&sparx5_frer_ms_cfg[ms_id]);
	sparx5_frer_ms_cfg_update(sparx5, ms_id);

	return 0;
}

/* Accumulate a free-running 32-bit counter. u32 subtraction absorbs one wrap,
 * so the counters are also polled by sparx5_frer_update_stats().
 */
static inline void sparx5_frer_upd_cnt(u64 *cnt, u32 *prev, u32 val)
{
	*cnt += val - *prev;
	*prev = val;
}

static void sparx5_frer_update_cs_stats(struct sparx5 *sparx5, u16 cs_id)
{
	struct sparx5_frer_prev_cnt *prev = &sparx5_frer_cs_prev_cnt[cs_id];
	struct mchp_frer_cnt *cnt = &sparx5_frer_cs_cnt[cs_id];

	sparx5_frer_upd_cnt(&cnt->out_of_order_packets,
			    &prev->out_of_order_packets,
			    spx5_rd(sparx5,
				    EACL_CNT_COMPOUND_OUTOFORDER(cs_id)));
	sparx5_frer_upd_cnt(&cnt->rogue_packets, &prev->rogue_packets,
			    spx5_rd(sparx5, EACL_CNT_COMPOUND_ROGUE(cs_id)));
	sparx5_frer_upd_cnt(&cnt->passed_packets, &prev->passed_packets,
			    spx5_rd(sparx5, EACL_CNT_COMPOUND_PASSED(cs_id)));
	sparx5_frer_upd_cnt(&cnt->discarded_packets, &prev->discarded_packets,
			    spx5_rd(sparx5,
				    EACL_CNT_COMPOUND_DISCARDED(cs_id)));
	sparx5_frer_upd_cnt(&cnt->lost_packets, &prev->lost_packets,
			    spx5_rd(sparx5, EACL_CNT_COMPOUND_LOST(cs_id)));
	sparx5_frer_upd_cnt(&cnt->tagless_packets, &prev->tagless_packets,
			    spx5_rd(sparx5, EACL_CNT_COMPOUND_TAGLESS(cs_id)));
	sparx5_frer_upd_cnt(&cnt->resets, &prev->resets,
			    spx5_rd(sparx5, EACL_CNT_COMPOUND_RESETS(cs_id)));
}

static void sparx5_frer_update_ms_stats(struct sparx5 *sparx5, u16 ms_id)
{
	struct sparx5_frer_prev_cnt *prev = &sparx5_frer_ms_prev_cnt[ms_id];
	struct mchp_frer_cnt *cnt = &sparx5_frer_ms_cnt[ms_id];

	sparx5_frer_upd_cnt(&cnt->out_of_order_packets,
			    &prev->out_of_order_packets,
			    spx5_rd(sparx5, EACL_CNT_MEMBER_OUTOFORDER(ms_id)));
	sparx5_frer_upd_cnt(&cnt->rogue_packets, &prev->rogue_packets,
			    spx5_rd(sparx5, EACL_CNT_MEMBER_ROGUE(ms_id)));
	sparx5_frer_upd_cnt(&cnt->passed_packets, &prev->passed_packets,
			    spx5_rd(sparx5, EACL_CNT_MEMBER_PASSED(ms_id)));
	sparx5_frer_upd_cnt(&cnt->discarded_packets, &prev->discarded_packets,
			    spx5_rd(sparx5, EACL_CNT_MEMBER_DISCARDED(ms_id)));
	sparx5_frer_upd_cnt(&cnt->lost_packets, &prev->lost_packets,
			    spx5_rd(sparx5, EACL_CNT_MEMBER_LOST(ms_id)));
	sparx5_frer_upd_cnt(&cnt->tagless_packets, &prev->tagless_packets,
			    spx5_rd(sparx5, EACL_CNT_MEMBER_TAGLESS(ms_id)));
	sparx5_frer_upd_cnt(&cnt->resets, &prev->resets,
			    spx5_rd(sparx5, EACL_CNT_MEMBER_RESETS(ms_id)));
}

/* Called from the stats work, often enough that no counter wraps twice
 * between reads. Only configured recovery functions are read.
 */
void sparx5_frer_update_stats(struct sparx5 *sparx5)
{
	u32 i;

	mutex_lock(&sparx5_frer_cnt_lock);

	for (i = 0; i < regs->gcnt[GC_EACL_FRER_CFG_COMPOUND]; i++)
		if (sparx5_frer_cs_cfg[i].enable)
			sparx5_frer_update_cs_stats(sparx5, i);

	for (i = 0; i < regs->gcnt[GC_EACL_FRER_CFG_MEMBER]; i++)
		if (sparx5_frer_ms_cfg[i].enable)
			sparx5_frer_update_ms_stats(sparx5, i);

	mutex_unlock(&sparx5_frer_cnt_lock);
}

/* True if a flow other than @except_isdx (U32_MAX: none) uses the block. */
static bool sparx5_frer_ms_block_in_use(u16 ms_id, u32 except_isdx)
{
	u32 isdx;

	for (isdx = 0; isdx < SPX5_FRER_ISDX_CNT; isdx++) {
		const struct mchp_frer_iflow_cfg *c =
			&sparx5_frer_iflow_cfg[isdx].frer;

		if (isdx == except_isdx)
			continue;
		if (c->ms_enable && c->ms_id == ms_id)
			return true;
	}

	return false;
}

int sparx5_frer_ms_alloc(struct sparx5 *sparx5, const unsigned long *port_mask,
			 u16 *ms_id)
{
	u32 n, weight, i;

	n = sparx5_frer_ms_none() / MCHP_FRER_MAX_PORTS;
	weight = bitmap_weight(port_mask, SPX5_PORTS);
	if (!weight || weight > MCHP_FRER_MAX_PORTS)
		return -EINVAL;

	for (i = 0; i < n; i++) {
		if (bitmap_empty(sparx5_frer_ms_adm[i].port_mask, SPX5_PORTS))
			break;
	}

	if (i >= n)
		return -ENOSPC;

	bitmap_copy(sparx5_frer_ms_adm[i].port_mask, port_mask, SPX5_PORTS);
	*ms_id = i * MCHP_FRER_MAX_PORTS;

	return 0;
}

int sparx5_frer_ms_free(struct sparx5 *sparx5, u16 ms_id)
{
	u16 alloc_ix = ms_id / MCHP_FRER_MAX_PORTS;
	int i;

	if ((ms_id % MCHP_FRER_MAX_PORTS) || ms_id >= sparx5_frer_ms_none())
		return -EINVAL;
	if (bitmap_empty(sparx5_frer_ms_adm[alloc_ix].port_mask, SPX5_PORTS))
		return -EINVAL;
	if (sparx5_frer_ms_block_in_use(ms_id, U32_MAX))
		return -EBUSY;

	bitmap_zero(sparx5_frer_ms_adm[alloc_ix].port_mask, SPX5_PORTS);

	for (i = 0; i < MCHP_FRER_MAX_PORTS; i++) {
		memset(&sparx5_frer_ms_cfg[ms_id + i], 0,
		       sizeof(sparx5_frer_ms_cfg[ms_id + i]));
		sparx5_frer_ms_cfg_update(sparx5, ms_id + i);

		/* Rebase and clear the counters for the next owner. */
		mutex_lock(&sparx5_frer_cnt_lock);
		sparx5_frer_update_ms_stats(sparx5, ms_id + i);
		memset(&sparx5_frer_ms_cnt[ms_id + i], 0,
		       sizeof(sparx5_frer_ms_cnt[ms_id + i]));
		mutex_unlock(&sparx5_frer_cnt_lock);
	}

	return 0;
}

/* Return @portno's slot in the member block at @ms_id. */
int sparx5_frer_ms_check(struct sparx5 *sparx5, u8 portno, u16 ms_id)
{
	u16 alloc_ix = ms_id / MCHP_FRER_MAX_PORTS;
	const unsigned long *port_mask;
	int slot = 0;
	u8 chip_port;

	if (alloc_ix >= ARRAY_SIZE(sparx5_frer_ms_adm) ||
	    (ms_id % MCHP_FRER_MAX_PORTS) ||
	    ms_id >= sparx5_frer_ms_none())
		return -EINVAL;

	port_mask = sparx5_frer_ms_adm[alloc_ix].port_mask;
	if (!test_bit(portno, port_mask))
		return -EINVAL;

	for_each_set_bit(chip_port, port_mask, SPX5_PORTS) {
		if (chip_port == portno)
			return slot;
		slot++;
	}

	return -EINVAL;
}

int sparx5_frer_cs_cnt_get(struct sparx5 *sparx5, u16 cs_id,
			   struct mchp_frer_cnt *cnt)
{
	if (cs_id >= regs->gcnt[GC_EACL_FRER_CFG_COMPOUND])
		return -EINVAL;

	mutex_lock(&sparx5_frer_cnt_lock);
	sparx5_frer_update_cs_stats(sparx5, cs_id);
	*cnt = sparx5_frer_cs_cnt[cs_id];
	mutex_unlock(&sparx5_frer_cnt_lock);

	return 0;
}

int sparx5_frer_ms_cnt_get(struct sparx5 *sparx5, u16 ms_id,
			   struct mchp_frer_cnt *cnt)
{
	if (ms_id >= sparx5_frer_ms_none())
		return -EINVAL;

	mutex_lock(&sparx5_frer_cnt_lock);
	sparx5_frer_update_ms_stats(sparx5, ms_id);
	*cnt = sparx5_frer_ms_cnt[ms_id];
	mutex_unlock(&sparx5_frer_cnt_lock);

	return 0;
}

/* The hardware counters cannot be cleared: rebase, then zero the total. */
int sparx5_frer_cs_cnt_clear(struct sparx5 *sparx5, u16 cs_id)
{
	if (cs_id >= regs->gcnt[GC_EACL_FRER_CFG_COMPOUND])
		return -EINVAL;

	mutex_lock(&sparx5_frer_cnt_lock);
	sparx5_frer_update_cs_stats(sparx5, cs_id);
	memset(&sparx5_frer_cs_cnt[cs_id], 0,
	       sizeof(sparx5_frer_cs_cnt[cs_id]));
	mutex_unlock(&sparx5_frer_cnt_lock);

	return 0;
}

int sparx5_frer_ms_cnt_clear(struct sparx5 *sparx5, u16 ms_id)
{
	if (ms_id >= sparx5_frer_ms_none())
		return -EINVAL;

	mutex_lock(&sparx5_frer_cnt_lock);
	sparx5_frer_update_ms_stats(sparx5, ms_id);
	memset(&sparx5_frer_ms_cnt[ms_id], 0,
	       sizeof(sparx5_frer_ms_cnt[ms_id]));
	mutex_unlock(&sparx5_frer_cnt_lock);

	return 0;
}

/* @ms_id must be the base of a block allocated for exactly @ports. */
static bool sparx5_frer_ms_block_matches(u16 ms_id, const unsigned long *ports)
{
	u16 alloc_ix = ms_id / MCHP_FRER_MAX_PORTS;

	if (ms_id % MCHP_FRER_MAX_PORTS ||
	    alloc_ix >= ARRAY_SIZE(sparx5_frer_ms_adm))
		return false;

	if (bitmap_empty(ports, SPX5_PORTS))
		return false;

	return bitmap_equal(sparx5_frer_ms_adm[alloc_ix].port_mask, ports,
			    SPX5_PORTS);
}

/* Enable the FRER sequence number generator for this ISDX. */
static void sparx5_frer_gen_update(struct sparx5 *sparx5, u16 isdx, bool reset)
{
	bool gen = sparx5_frer_iflow_cfg[isdx].frer.generation;

	spx5_wr(ANA_AC_FRER_GEN_RESET_SET(reset) |
		ANA_AC_FRER_GEN_ENABLE_SET(gen),
		sparx5, ANA_AC_FRER_GEN(isdx));
}

/* Map an ISDX to its recovery functions. Slots are filled only in member-stream
 * mode, since filled slots arm the lookup.
 */
static void sparx5_frer_map_update(struct sparx5 *sparx5, u16 isdx)
{
	const struct mchp_frer_iflow_cfg *c = &sparx5_frer_iflow_cfg[isdx].frer;
	u32 disabled = EACL_FRER_EGR_PORT_FRER_EGR_PORT0_GET(~0U);
	u16 first = c->ms_enable ? c->ms_id : sparx5_frer_ms_none();
	u32 port0 = disabled, port1 = disabled;
	u8 chip_port;
	int n = 0;

	/* Always written: 0 would attach member stream 0. */
	spx5_wr(EACL_FRER_FIRST_MEMBER_FRER_FIRST_MEMBER_SET(first),
		sparx5, EACL_FRER_FIRST_MEMBER(isdx));

	if (c->ms_enable) {
		for_each_set_bit(chip_port, sparx5_frer_iflow_ports[isdx],
				 SPX5_PORTS) {
			if (n == 0)
				port0 = chip_port;
			else if (n == 1)
				port1 = chip_port;
			n++;
		}
	}

	spx5_wr(EACL_FRER_EGR_PORT_FRER_EGR_PORT0_SET(port0) |
		EACL_FRER_EGR_PORT_FRER_EGR_PORT1_SET(port1) |
		EACL_FRER_EGR_PORT_FRER_EGR_PORT2_SET(disabled) |
		EACL_FRER_EGR_PORT_FRER_EGR_PORT3_SET(disabled),
		sparx5, EACL_FRER_EGR_PORT(isdx, 0));
	spx5_wr(EACL_FRER_EGR_PORT_FRER_EGR_PORT0_SET(disabled) |
		EACL_FRER_EGR_PORT_FRER_EGR_PORT1_SET(disabled) |
		EACL_FRER_EGR_PORT_FRER_EGR_PORT2_SET(disabled) |
		EACL_FRER_EGR_PORT_FRER_EGR_PORT3_SET(disabled),
		sparx5, EACL_FRER_EGR_PORT(isdx, 1));
}

/* R-TAG push/pop is an ES0 action, so a stream gets one ES0 rule, keyed on its
 * ISDX, per egress port (the default ES0 fields key on the egress port).
 */
static u32 sparx5_frer_rtag_rule_id(struct sparx5 *sparx5, u16 isdx, int portno)
{
	return SPX5_FRER_RTAG_RULE_ID_OFFSET +
	       isdx * sparx5->data->consts->n_ports + portno;
}

static int sparx5_frer_rtag_actions_set(struct vcap_rule *vrule, bool push,
					bool pop)
{
	int err;

	/* Inner position, so the R-TAG never displaces the VLAN tag. */
	err = vcap_rule_mod_action_u32(vrule, VCAP_AF_RTAG_PUSH_SEL,
				       push ? SPX5_FRER_RTAG_PUSH_INNER : 0);
	if (err)
		return err;

	return vcap_rule_mod_action_bit(vrule, VCAP_AF_RTAG_POP_ENA,
					pop ? VCAP_BIT_1 : VCAP_BIT_0);
}

/* Install, update or remove (neither push nor pop) the stream's R-TAG rule
 * on @portno. An existing rule is updated in place, so traffic on it is never
 * left without a rule.
 */
static int sparx5_frer_rtag_rule_update(struct sparx5 *sparx5, u16 isdx,
					int portno, bool push, bool pop)
{
	u32 rule_id = sparx5_frer_rtag_rule_id(sparx5, isdx, portno);
	struct sparx5_port *port = sparx5->ports[portno];
	struct vcap_control *vctrl = sparx5->vcap_ctrl;
	struct vcap_rule *vrule;
	int err;

	if (!port)
		return -ENODEV;

	if (!push && !pop) {
		vcap_del_rule(vctrl, port->ndev, rule_id);
		return 0;
	}

	vrule = vcap_get_rule(vctrl, rule_id);
	if (IS_ERR(vrule) && PTR_ERR(vrule) != -ENOENT)
		return PTR_ERR(vrule);
	if (!IS_ERR(vrule)) {
		err = sparx5_frer_rtag_actions_set(vrule, push, pop);
		if (!err)
			err = vcap_mod_rule(vrule);
		goto out_free;
	}

	vrule = vcap_alloc_rule(vctrl, port->ndev, SPARX5_VCAP_CID_ES0_L0,
				VCAP_USER_FRER, isdx, rule_id);
	if (IS_ERR(vrule))
		return PTR_ERR(vrule);

	err = vcap_rule_add_key_u32(vrule, VCAP_KF_ISDX_CLS, isdx, ~0);
	if (err)
		goto out_free;

	err = vcap_set_rule_set_actionset(vrule, VCAP_AFS_ES0);
	if (err)
		goto out_free;

	err = sparx5_frer_rtag_actions_set(vrule, push, pop);
	if (err)
		goto out_free;

	err = vcap_val_rule(vrule, ETH_P_ALL);
	if (err)
		goto out_free;

	err = vcap_add_rule(vrule);

out_free:
	vcap_free_rule(vrule);
	return err;
}

/* Install or update the stream's R-TAG rules on @ports. @installed is the set
 * of ports with a rule and is updated as rules change. Rules on other ports
 * are left for sparx5_frer_rtag_rules_prune(). On error every rule is removed.
 */
static int sparx5_frer_rtag_rules_set(struct sparx5 *sparx5, u16 isdx,
				      const unsigned long *ports,
				      unsigned long *installed,
				      bool push, bool pop)
{
	u8 portno;
	int err;

	for_each_set_bit(portno, ports, SPX5_PORTS) {
		/* Set first: a failed vcap_add_rule() may leave a rule
		 * behind.
		 */
		set_bit(portno, installed);

		err = sparx5_frer_rtag_rule_update(sparx5, isdx, portno, push,
						   pop);
		if (err)
			goto err_remove;
	}

	return 0;

err_remove:
	/* FRER rules are live once added, so remove all of them, including the
	 * previous config's; the caller restores that.
	 */
	for_each_set_bit(portno, installed, SPX5_PORTS) {
		sparx5_frer_rtag_rule_update(sparx5, isdx, portno, false,
					     false);
		clear_bit(portno, installed);
	}

	return err;
}

/* Remove the R-TAG rules on the ports in @installed but not in @ports. */
static void sparx5_frer_rtag_rules_prune(struct sparx5 *sparx5, u16 isdx,
					 const unsigned long *ports,
					 unsigned long *installed)
{
	DECLARE_BITMAP(stale, SPX5_PORTS);
	u8 portno;

	bitmap_andnot(stale, installed, ports, SPX5_PORTS);

	for_each_set_bit(portno, stale, SPX5_PORTS) {
		sparx5_frer_rtag_rule_update(sparx5, isdx, portno, false,
					     false);
		clear_bit(portno, installed);
	}
}

static void sparx5_frer_port_mask_write(struct sparx5 *sparx5, u16 isdx,
					const unsigned long *ports)
{
	u32 mask[3] = {0};

	bitmap_to_arr32(mask, ports, SPX5_PORTS);
	spx5_wr(mask[0], sparx5, ANA_L2_PORT_MASK_CFG(isdx));

	if (is_sparx5(sparx5)) {
		spx5_wr(mask[1], sparx5, ANA_L2_PORT_MASK_CFG1(isdx));
		spx5_wr(mask[2], sparx5, ANA_L2_PORT_MASK_CFG2(isdx));
	}
}

/* Replicate a stream through its ISDX port mask. */
static void sparx5_frer_split_update(struct sparx5 *sparx5, u16 isdx,
				     const unsigned long *ports,
				     const unsigned long *old)
{
	DECLARE_BITMAP(mask, SPX5_PORTS);

	if (bitmap_empty(ports, SPX5_PORTS)) {
		spx5_rmw(ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA_SET(0),
			 ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA,
			 sparx5, ANA_L2_SERVICE_CTRL(isdx));

		/* Restore the mask to its reset value, all ports. */
		bitmap_zero(mask, SPX5_PORTS);
		bitmap_set(mask, 0, sparx5->data->consts->n_ports);
		sparx5_frer_port_mask_write(sparx5, isdx, mask);
		return;
	}

	/* sparx5 holds the mask in three registers. Write old | new first, so
	 * no partly written mask drops a port the stream should reach. On
	 * lan969x the mask is one register, and a single write is atomic.
	 */
	if (is_sparx5(sparx5)) {
		bitmap_or(mask, old, ports, SPX5_PORTS);
		sparx5_frer_port_mask_write(sparx5, isdx, mask);
	}

	sparx5_frer_port_mask_write(sparx5, isdx, ports);

	spx5_rmw(ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA_SET(1),
		 ANA_L2_SERVICE_CTRL_PORT_MASK_REPLACE_ENA,
		 sparx5, ANA_L2_SERVICE_CTRL(isdx));
}

int sparx5_frer_iflow_cfg_get(struct sparx5 *sparx5, u16 id,
			      struct mchp_iflow_cfg *cfg,
			      unsigned long *ports)
{
	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN] || id >= SPX5_FRER_ISDX_CNT)
		return -EINVAL;

	*cfg = sparx5_frer_iflow_cfg[id];
	bitmap_copy(ports, sparx5_frer_iflow_ports[id], SPX5_PORTS);

	return 0;
}

int sparx5_frer_iflow_cfg_set(struct sparx5 *sparx5, u16 id,
			      const struct mchp_iflow_cfg *cfg,
			      const unsigned long *ports)
{
	DECLARE_BITMAP(old_ports, SPX5_PORTS);
	bool was_gen;
	int err;

	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN])
		return -EINVAL;

	if (id >= SPX5_FRER_ISDX_CNT || !test_bit(id, sparx5_frer_isdx_owned))
		return -EINVAL;

	if (cfg->frer.ms_enable &&
	    (cfg->frer.ms_id >= sparx5_frer_ms_none() ||
	     !sparx5_frer_ms_block_matches(cfg->frer.ms_id, ports)))
		return -EINVAL;

	/* Two streams on one block would share its history window. */
	if (cfg->frer.ms_enable &&
	    sparx5_frer_ms_block_in_use(cfg->frer.ms_id, id))
		return -EBUSY;

	/* A generator gives every frame a new sequence number, so a recovery
	 * function on the same ISDX would never see a duplicate. A stream
	 * either starts a FRER domain here or is recovered here, not both.
	 */
	if (cfg->frer.ms_enable && cfg->frer.generation)
		return -EINVAL;

	if (cfg->frer.generation && cfg->frer.pop)
		return -EINVAL;

	/* No ports is accepted: the uAPI has no disable command. */
	if (bitmap_weight(ports, SPX5_PORTS) > MCHP_FRER_MAX_PORTS)
		return -EINVAL;

	/* On failure only the rules have changed, so restoring them restores
	 * the stream.
	 */
	bitmap_copy(old_ports, sparx5_frer_iflow_ports[id], SPX5_PORTS);
	was_gen = sparx5_frer_iflow_cfg[id].frer.generation;

	err = sparx5_frer_rtag_rules_set(sparx5, id, ports,
					 sparx5_frer_iflow_ports[id],
					 cfg->frer.generation, cfg->frer.pop);
	if (err) {
		const struct mchp_frer_iflow_cfg *old =
			&sparx5_frer_iflow_cfg[id].frer;

		if (!sparx5_frer_rtag_rules_set(sparx5, id, old_ports,
						sparx5_frer_iflow_ports[id],
						old->generation, old->pop))
			return err;

		/* The rollback failed too; tear the stream down. */
		dev_err(sparx5->dev,
			"FRER: ISDX %u torn down; R-TAG rules not restored\n",
			id);

		memset(&sparx5_frer_iflow_cfg[id], 0,
		       sizeof(sparx5_frer_iflow_cfg[id]));

		sparx5_frer_gen_update(sparx5, id, true);
		sparx5_frer_split_update(sparx5, id,
					 sparx5_frer_iflow_ports[id],
					 old_ports);
		sparx5_frer_map_update(sparx5, id);

		return err;
	}

	sparx5_frer_iflow_cfg[id] = *cfg;
	sparx5_frer_gen_update(sparx5, id, was_gen != cfg->frer.generation);

	/* Ports leaving the split keep their rule until the mask drops them. */
	sparx5_frer_split_update(sparx5, id, ports, old_ports);
	sparx5_frer_rtag_rules_prune(sparx5, id, ports,
				     sparx5_frer_iflow_ports[id]);

	sparx5_frer_map_update(sparx5, id);

	return 0;
}

int sparx5_frer_isdx_alloc(struct sparx5 *sparx5, u16 *isdx)
{
	int err;
	u32 id;

	err = sparx5_isdx_get(sparx5, &id);
	if (err < 0)
		return err;

	if (id >= regs->gcnt[GC_ANA_AC_FRER_GEN] ||
	    id >= SPX5_FRER_ISDX_CNT) {
		sparx5_isdx_put(sparx5, id);

		return -ENOSPC;
	}

	set_bit(id, sparx5_frer_isdx_owned);
	*isdx = id;

	return 0;
}

int sparx5_frer_isdx_free(struct sparx5 *sparx5, u16 isdx)
{
	static const struct mchp_iflow_cfg empty = {};
	DECLARE_BITMAP(no_ports, SPX5_PORTS) = {};
	int err;

	/* sparx5_pool_put() does no bounds check. */
	if (isdx >= SPX5_FRER_ISDX_CNT ||
	    !test_bit(isdx, sparx5_frer_isdx_owned))
		return -EINVAL;

	/* Tear the stream down before the index can be reused. */
	err = sparx5_frer_iflow_cfg_set(sparx5, isdx, &empty, no_ports);
	if (err)
		return err;

	clear_bit(isdx, sparx5_frer_isdx_owned);

	return sparx5_isdx_put(sparx5, isdx) < 0 ? -EINVAL : 0;
}

int sparx5_frer_vlan_cfg_set(struct sparx5 *sparx5, u16 vid,
			     const struct mchp_frer_vlan_cfg *cfg)
{
	if (vid >= VLAN_N_VID)
		return -EINVAL;

	spx5_rmw(ANA_L3_VLAN_CFG_VLAN_FLOOD_DIS_SET(cfg->flood_disable) |
		 ANA_L3_VLAN_CFG_VLAN_LRN_DIS_SET(cfg->learn_disable),
		 ANA_L3_VLAN_CFG_VLAN_FLOOD_DIS |
		 ANA_L3_VLAN_CFG_VLAN_LRN_DIS,
		 sparx5, ANA_L3_VLAN_CFG(vid));

	return 0;
}

int sparx5_frer_vlan_cfg_get(struct sparx5 *sparx5, u16 vid,
			     struct mchp_frer_vlan_cfg *cfg)
{
	u32 val;

	if (vid >= VLAN_N_VID)
		return -EINVAL;

	val = spx5_rd(sparx5, ANA_L3_VLAN_CFG(vid));
	cfg->flood_disable = !!ANA_L3_VLAN_CFG_VLAN_FLOOD_DIS_GET(val);
	cfg->learn_disable = !!ANA_L3_VLAN_CFG_VLAN_LRN_DIS_GET(val);

	return 0;
}

int sparx5_frer_init(struct sparx5 *sparx5)
{
	static const struct mchp_frer_stream_cfg disabled = {};
	u16 none = sparx5_frer_ms_none();
	u64 val;
	u32 i;

	/* The FRER tables survive a rebind, so reset them. */
	for (i = 0; i < regs->gcnt[GC_EACL_FRER_CFG_MEMBER]; i++)
		sparx5_frer_ms_cfg_write(sparx5, i, &disabled);
	for (i = 0; i < regs->gcnt[GC_EACL_FRER_CFG_COMPOUND]; i++)
		sparx5_frer_cs_cfg_write(sparx5, i, &disabled);
	for (i = 0; i < regs->gcnt[GC_EACL_FRER_MAP]; i++)
		spx5_wr(EACL_FRER_FIRST_MEMBER_FRER_FIRST_MEMBER_SET(none),
			sparx5, EACL_FRER_FIRST_MEMBER(i));
	for (i = 0; i < regs->gcnt[GC_ANA_AC_FRER_GEN]; i++)
		spx5_wr(ANA_AC_FRER_GEN_RESET_SET(1) |
			ANA_AC_FRER_GEN_ENABLE_SET(0),
			sparx5, ANA_AC_FRER_GEN(i));

	/* Each recovery function has a watchdog that resets it when no frame
	 * has passed for RESET_TICKS ticks (frerSeqRcvyResetMSec). All the
	 * watchdogs share this prescaler, which sets the tick. Run it at 1 kHz,
	 * so a tick is 1 ms. The prescaler counts sweeps of the member table,
	 * and a sweep takes 8 core clock cycles per entry.
	 */
	val = 1000000000000ULL;
	do_div(val, sparx5_clk_period(sparx5->coreclock));
	do_div(val, 1000 * 8 * regs->gcnt[GC_EACL_FRER_CFG_MEMBER]);
	spx5_wr(EACL_FRER_CFG_WATCHDOG_PRESCALER_SET(val), sparx5,
		EACL_FRER_CFG);

	/* Enable R-Tagging and disable HSR tagging as they are mutually
	 * exclusive.
	 */
	spx5_rmw(ANA_CL_RTAG_CFG_RTAG_TPID_ENA_SET(1) |
		 ANA_CL_RTAG_CFG_HSR_TPID_ENA_SET(0),
		 ANA_CL_RTAG_CFG_RTAG_TPID_ENA |
		 ANA_CL_RTAG_CFG_HSR_TPID_ENA, sparx5, ANA_CL_RTAG_CFG);

	spx5_rmw(EACL_RTAG_CFG_RTAG_TPID_ENA_SET(1) |
		 EACL_RTAG_CFG_HSR_TPID_ENA_SET(0),
		 EACL_RTAG_CFG_RTAG_TPID_ENA |
		 EACL_RTAG_CFG_HSR_TPID_ENA, sparx5, EACL_RTAG_CFG);

	spx5_rmw(REW_COMMON_CTRL_RTAG_TPID_ENA_SET(1) |
		 REW_COMMON_CTRL_ETAG_TPID_ENA_SET(0),
		 REW_COMMON_CTRL_RTAG_TPID_ENA |
		 REW_COMMON_CTRL_ETAG_TPID_ENA, sparx5, REW_COMMON_CTRL);

	return 0;
}

/* Release all FRER state on unbind. Called by the family owner after the
 * family is unregistered; the state is static, so nothing else frees it.
 */
void sparx5_frer_release_all(struct sparx5 *sparx5)
{
	static const struct mchp_iflow_cfg empty = {};
	DECLARE_BITMAP(no_ports, SPX5_PORTS) = {};
	u32 i;

	for (i = 0; i < SPX5_FRER_ISDX_CNT; i++) {
		if (!test_bit(i, sparx5_frer_isdx_owned))
			continue;
		sparx5_frer_iflow_cfg_set(sparx5, i, &empty, no_ports);
		clear_bit(i, sparx5_frer_isdx_owned);
		sparx5_isdx_put(sparx5, i);
	}

	for (i = 0; i < ARRAY_SIZE(sparx5_frer_ms_adm); i++) {
		if (bitmap_empty(sparx5_frer_ms_adm[i].port_mask, SPX5_PORTS))
			continue;
		sparx5_frer_ms_free(sparx5, i * MCHP_FRER_MAX_PORTS);
	}

	/* Disable the compound functions in hardware too, since the tables
	 * survive a rebind, and rebase their counters.
	 */
	mutex_lock(&sparx5_frer_cnt_lock);
	memset(sparx5_frer_cs_cfg, 0, sizeof(sparx5_frer_cs_cfg));
	for (i = 0; i < regs->gcnt[GC_EACL_FRER_CFG_COMPOUND]; i++) {
		sparx5_frer_cs_cfg_update(sparx5, i);
		sparx5_frer_update_cs_stats(sparx5, i);
	}

	/* Keep the snapshots: the hardware counters survive a rebind. */
	memset(sparx5_frer_cs_cnt, 0, sizeof(sparx5_frer_cs_cnt));
	memset(sparx5_frer_ms_cnt, 0, sizeof(sparx5_frer_ms_cnt));
	mutex_unlock(&sparx5_frer_cnt_lock);
}
