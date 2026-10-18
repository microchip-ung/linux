// SPDX-License-Identifier: GPL-2.0
/* Copyright (C) 2025 Microchip Technology Inc.
 */

#include <net/pkt_sched.h>

#include "lan9645x_main.h"

/*
 * Time-Aware Shaper (TAS) Overview
 * --------------------------------
 * TAS is a time-based scheduling mechanism defined in IEEE 802.1Qbv that
 * controls which traffic classes (queues) are allowed to transmit at specific
 * points in time. It operates using a repeating schedule called a Gate Control
 * List (GCL), where each entry specifies:
 *   - A gate mask: which queues are open (1) or closed (0)
 *   - An interval: how long this gate state remains active
 *
 * The schedule is synchronized to a base_time and repeats with a
 * fixed cycle_time. By carefully aligning open/close times with network
 * synchronization, TAS can guarantee deterministic low-latency transmission
 * for time-sensitive traffic while blocking lower-priority queues.
 *
 * Hardware Model
 * --------------
 * Each port supports:
 *   - Two "lists" (schedules). A port uses one list while a schedule runs,
 *     and both while one schedule hands over to the next
 *   - A global pool of 900 GCL entries shared across all ports
 *   - Base time and cycle time registers per list
 *   - Per-TC QMAXSDU registers controlling guard band size
 *
 * List State Machine
 * ------------------
 * Each list can be in one of several states:
 *
 *   ADMIN       : Unused and safe for programming. New GCLs are always written
 *                 into a list in the ADMIN state.
 *
 *   ADVANCING   : Transition state after the driver has initiated a list
 *                 change. The hardware prepares the list for activation.
 *
 *   PENDING     : List is programmed and armed, waiting for base_time to be
 *                 reached. When base_time arrives, the hardware automatically
 *                 transitions to OPERATING.
 *
 *   OPERATING   : List is active and gating queues according to the programmed
 *                 schedule.
 *
 *   TERMINATING : A running list is being stopped. The hardware completes the
 *                 current cycle_time before transitioning to ADMIN
 *
 *   ADMIN -> ADVANCING -> PENDING -> OPERATING (normal activation)
 *   OPERATING -> TERMINATING -> ADMIN          (obsoleted by another list)
 *   any state -> ADMIN                         (forced by software)
 */

#define TAS_TIMEOUT_MS			1000
#define TAS_MIN_CYCLE_TIME_NS		(1 * NSEC_PER_USEC)
#define TAS_MAX_CYCLE_TIME_NS		((1 * NSEC_PER_SEC) - 1)
#define TAS_ENTRIES_PER_PORT		2
#define TAS_STARTUP_TIME_DEFAULT	8 /* 8 * 256 ns = 2us advance notice */
#define TAS_QMAXSDU_GRANULARITY		64
#define TAS_HANDOVER_MARGIN_NS		(100 * NSEC_PER_MSEC)
#define TAS_CANCEL_MARGIN_NS		(10 * NSEC_PER_MSEC)
#define TAS_SIGNAL_GUARD_NS		NSEC_PER_MSEC
#define TAS_HANDOVER_TRIES		4
#define TAS_VISIT_NS			150
#define TAS_RESYNC_MARGIN_NS		NSEC_PER_MSEC
#define TAS_STARTUP_MAX_NS \
	((u64)FIELD_MAX(TAS_TAS_STARTUP_CFG_STARTUP_TIME) * 256)

/* TAS link speeds for calculation of guard band: */
enum lan9645x_taprio_link_speed {
	TAS_SPEED_NO_GB,
	TAS_SPEED_10,
	TAS_SPEED_100,
	TAS_SPEED_1000,
	TAS_SPEED_2500,
};

enum lan9645x_taprio_state {
	TAS_STATE_ADMIN,
	TAS_STATE_ADVANCING,
	TAS_STATE_PENDING,
	TAS_STATE_OPERATING,
	TAS_STATE_TERMINATING,
	NUM_TAS_STATE,
};

/* SetGateStates: The state of queues are updated according to GATE_STATE.
 *
 * Set-And-Release-MAC: The state of queues are updated according to GATE_STATE.
 * The MAC is signaled to release any hold of preemptable frames set by
 * Set-And-Hold-MAC.
 *
 * Set-And-Hold-MAC: The state of queues are updated according to GATE_STATE.
 * The MAC is signaled to stop allowing the transmission of preemptable
 * frames, and any currently transmitting preemptable frame is preempted if
 * possible.
 */
enum lan9645x_taprio_op_type {
	TAS_OP_SET_GATE_STATES = 0,
	TAS_OP_SET_AND_RELEASE_MAC = 2,
	TAS_OP_SET_AND_HOLD_MAC = 3,
};

/* Return the first cycle boundary org_base_time + N * cycle_time that is at
 * least two cycles after now, or org_base_time when it is that far ahead.
 */
void lan9645x_new_base_time(struct lan9645x *lan9645x, const u32 cycle_time,
			    const ktime_t org_base_time, ktime_t *new_base_time)
{
	ktime_t current_time, threshold_time, new_time;
	struct timespec64 ts;
	u64 nr_of_cycles_p2;
	u64 nr_of_cycles;
	u64 diff_time;

	new_time = org_base_time;

	lan9645x_ptp_gettime64(&lan9645x->phc[LAN9645X_PHC_PORT].info, &ts);
	current_time = timespec64_to_ktime(ts);
	threshold_time = current_time + (2 * cycle_time);
	diff_time = threshold_time - new_time;
	nr_of_cycles = div_u64(diff_time, cycle_time);
	nr_of_cycles_p2 = 1; /* Use 2^0 as start value */

	if (new_time >= threshold_time) {
		*new_base_time = new_time;
		return;
	}

	/* Calculate the smallest power of 2 (nr_of_cycles_p2)
	 * that is larger than nr_of_cycles.
	 */
	while (nr_of_cycles_p2 < nr_of_cycles)
		nr_of_cycles_p2 <<= 1; /* Next (higher) power of 2 */

	/* Add as big chunks (power of 2 * cycle_time)
	 * as possible for each power of 2
	 */
	while (nr_of_cycles_p2) {
		if (new_time < threshold_time) {
			new_time += cycle_time * nr_of_cycles_p2;
			while (new_time < threshold_time)
				new_time += cycle_time * nr_of_cycles_p2;
			new_time -= cycle_time * nr_of_cycles_p2;
		}
		nr_of_cycles_p2 >>= 1; /* Next (lower) power of 2 */
	}

	new_time += cycle_time;
	*new_base_time = new_time;
}

static void lan9645x_taprio_set_list_num(struct lan9645x *lan9645x, int list)
{
	lan_rmw(TAS_TAS_CFG_CTRL_LIST_NUM_SET(list),
		TAS_TAS_CFG_CTRL_LIST_NUM, lan9645x, TAS_TAS_CFG_CTRL);
}

static u32 lan9645x_taprio_list_state_get(struct lan9645x *lan9645x)
{
	u32 val = lan_rd(lan9645x, TAS_TAS_LIST_STATE);

	return TAS_TAS_LIST_STATE_LIST_STATE_GET(val);
}

static void lan9645x_taprio_gcl_free(struct lan9645x *lan9645x,
				     int base, int count)
{
	if (base >= 0 && count > 0)
		bitmap_clear(lan9645x->tas_gcl_bitmap, base, count);
}

static u32 lan9645x_taprio_list_state(struct lan9645x *lan9645x, int list)
{
	lan9645x_taprio_set_list_num(lan9645x, list);
	return lan9645x_taprio_list_state_get(lan9645x);
}

static int lan9645x_taprio_list_alloc(struct lan9645x_port *p)
{
	struct lan9645x *lan9645x = p->lan9645x;
	int i, list;

	for (i = 0; i < TAS_ENTRIES_PER_PORT; i++) {
		list = p->tas.list_base + i;
		if (lan9645x->tas_lists[list].port < 0) {
			lan9645x->tas_lists[list].port = p->chip_port;
			return list;
		}
	}

	return -ENOSPC;
}

static void lan9645x_taprio_list_free(struct lan9645x *lan9645x, int *list)
{
	struct lan9645x_tas_list *l;

	if (*list < 0)
		return;

	l = &lan9645x->tas_lists[*list];
	lan9645x_taprio_gcl_free(lan9645x, l->gcl_base, l->gcl_count);
	l->gcl_base = -1;
	l->gcl_count = 0;
	l->port = -1;
	*list = -1;
}

/* Force a list to ADMIN at once in any state. */
static int lan9645x_taprio_list_stop(struct lan9645x *lan9645x, int list)
{
	unsigned long end;
	u32 state;

	if (list < 0)
		return 0;

	state = lan9645x_taprio_list_state(lan9645x, list);
	end = jiffies + msecs_to_jiffies(TAS_TIMEOUT_MS);
	while (state != TAS_STATE_ADMIN) {
		if (time_after(jiffies, end))
			return -ETIME;

		lan_rmw(TAS_TAS_LIST_STATE_LIST_STATE_SET(TAS_STATE_ADMIN),
			TAS_TAS_LIST_STATE_LIST_STATE,
			lan9645x, TAS_TAS_LIST_STATE);

		state = lan9645x_taprio_list_state_get(lan9645x);
		cond_resched();
	}

	return 0;
}

static int lan9645x_taprio_list_cancel(struct lan9645x *lan9645x, int *list)
{
	int err = lan9645x_taprio_list_stop(lan9645x, *list);

	if (!err)
		lan9645x_taprio_list_free(lan9645x, list);

	return err;
}

/* lan9645x_taprio_add() arms the pending list, the hardware starts it at its
 * base time on its own. Once it operates, free the list it replaced and make
 * it the operating list.
 */
static void lan9645x_taprio_port_sync_lists(struct lan9645x_port *p)
{
	struct lan9645x *lan9645x = p->lan9645x;

	if (p->tas.pend < 0 ||
	    lan9645x_taprio_list_state(lan9645x, p->tas.pend) !=
	    TAS_STATE_OPERATING)
		return;

	if (lan9645x_taprio_list_cancel(lan9645x, &p->tas.oper))
		return;

	p->tas.oper = p->tas.pend;
	p->tas.pend = -1;
}

static void lan9645x_taprio_sync_lists(struct lan9645x *lan9645x)
{
	struct lan9645x_port *p;
	int i;

	lockdep_assert_held(&lan9645x->qos_lock);

	lan9645x_for_each_port(lan9645x, i, p)
		lan9645x_taprio_port_sync_lists(p);
}

static int lan9645x_taprio_shutdown_all(struct lan9645x_port *p)
{
	struct lan9645x *lan9645x = p->lan9645x;
	int err;

	err = lan9645x_taprio_list_cancel(lan9645x, &p->tas.pend);
	if (!err)
		err = lan9645x_taprio_list_cancel(lan9645x, &p->tas.oper);
	if (err)
		return err;

	/* Restore gate state to "all-queues-open" */
	lan_wr(TAS_TAS_GATE_STATE_CTRL_HSCH_POS_SET(p->chip_port),
	       lan9645x,
	       TAS_TAS_GATE_STATE_CTRL);
	lan_wr(TAS_TAS_GATE_STATE_TAS_GATE_STATE_SET(0xff),
	       lan9645x,
	       TAS_TAS_GATE_STATE);

	lan_rmw(SYS_FPORT_STATE_MAC_HOLD_SET(0),
		SYS_FPORT_STATE_MAC_HOLD,
		lan9645x, SYS_FPORT_STATE(p->chip_port));

	return 0;
}

static int lan9645x_taprio_gcl_alloc(struct lan9645x *lan9645x, int count)
{
	int base, i;

	base = bitmap_find_next_zero_area(lan9645x->tas_gcl_bitmap,
					  LAN9645X_TAS_NUM_GCL, 0, count, 0);
	if (base >= LAN9645X_TAS_NUM_GCL)
		return -ENOSPC;

	bitmap_set(lan9645x->tas_gcl_bitmap, base, count);

	/* Initialize each allocated entry as a self-loop (empty list). */
	for (i = 0; i < count; i++) {
		lan_rmw(TAS_TAS_CFG_CTRL_GCL_ENTRY_NUM_SET(base + i),
			TAS_TAS_CFG_CTRL_GCL_ENTRY_NUM, lan9645x,
			TAS_TAS_CFG_CTRL);
		lan_wr(TAS_TAS_GCL_CTRL_CFG2_NEXT_GCL_SET(base + i),
		       lan9645x, TAS_TAS_GCL_CTRL_CFG2);
	}

	return base;
}

static int lan9645x_taprio_list_bind(struct lan9645x_port *port, int list,
				     int gcl_base)
{
	struct lan9645x *lan9645x = port->lan9645x;
	int state;

	/* Select the target list and verify it is in ADMIN state.
	 * The datasheet requires all list registers to be in ADMIN
	 * state before modification.
	 */
	lan9645x_taprio_set_list_num(lan9645x, list);

	state = lan9645x_taprio_list_state_get(lan9645x);
	if (state != TAS_STATE_ADMIN) {
		dev_err(lan9645x->dev,
			"TAS list %d not in ADMIN state (%d)\n", list, state);
		return -EBUSY;
	}

	lan_wr(TAS_TAS_LIST_BASE_ADDR_LIST_BASE_ADDR_SET(gcl_base),
	       lan9645x, TAS_TAS_LIST_BASE_ADDR);

	/* Associate TAS list with port, scheduler element, and TOD domain.
	 * Full write to clear any stale state from recycled lists.
	 */
	lan_wr(TAS_TAS_LIST_CFG_LIST_PORT_NUM_SET(port->chip_port) |
	       TAS_TAS_LIST_CFG_LIST_HSCH_POS_SET(port->chip_port) |
	       TAS_TAS_LIST_CFG_LIST_TOD_DOM_SET(LAN9645X_PHC_PORT),
	       lan9645x, TAS_TAS_LIST_CFG);

	return 0;
}

static void lan9645x_taprio_gcl_setup(struct lan9645x_port *port, int gcl_base,
				      const struct tc_taprio_sched_entry *e,
				      size_t num)
{
	struct lan9645x *lan9645x = port->lan9645x;
	u8 preemptible_tcs;
	u32 gcl_next;
	int i;

	preemptible_tcs = port->fp.admin_status;

	/* Program each GCL entry as a circular linked list */
	gcl_next = gcl_base;
	for (i = 0; i < num; i++) {
		u8 gate_mask = e[i].gate_mask;
		u32 op_type;

		if (!preemptible_tcs)
			op_type = TAS_OP_SET_GATE_STATES;
		else if (gate_mask & preemptible_tcs)
			op_type = TAS_OP_SET_AND_RELEASE_MAC;
		else
			op_type = TAS_OP_SET_AND_HOLD_MAC;

		lan_rmw(TAS_TAS_CFG_CTRL_GCL_ENTRY_NUM_SET(gcl_next),
			TAS_TAS_CFG_CTRL_GCL_ENTRY_NUM, lan9645x,
			TAS_TAS_CFG_CTRL);

		gcl_next = (i >= num - 1) ? gcl_base : gcl_base + i + 1;

		lan_wr(TAS_TAS_GCL_CTRL_CFG_GATE_STATE_SET(gate_mask) |
		       TAS_TAS_GCL_CTRL_CFG_OP_TYPE_SET(op_type),
		       lan9645x, TAS_TAS_GCL_CTRL_CFG);

		lan_wr(TAS_TAS_GCL_CTRL_CFG2_NEXT_GCL_SET(gcl_next), lan9645x,
		       TAS_TAS_GCL_CTRL_CFG2);

		lan_wr(e[i].interval, lan9645x, TAS_TAS_GCL_TIME_CFG);
	}
}

/* Configure QMAXSDU per-TC to set the guard band size.
 *
 * Guard band time = (QMAXSDU_GRANULARITY * 8) * QMAXSDU_VAL / LINK_SPEED.
 *
 * Use max_sdu[tc] when provided by the user.  Otherwise fall back to the port
 * MTU + L2 overhead for express TCs, and to zero for the active preemptible TCs.
 *
 * Preemptible TCs must not be guard banded: the Set-And-Hold-MAC gate operation
 * preempts the in-flight frame at the boundary instead.  QMAXSDU applies to a
 * preemptible TC regardless of SCH_TRAFFIC_QUEUES, so it has to be left at zero
 * explicitly.  An MTU sized QMAXSDU there stops the scheduler selecting the
 * queue a full max frame time before the gate closes, leaving nothing in flight
 * for MAC HOLD to preempt.
 */
static void lan9645x_taprio_guard_bands_update(struct lan9645x_port *p,
					       struct tc_taprio_qopt_offload *qopt)
{
	struct dsa_port *dp = dsa_to_port(p->lan9645x->ds, p->chip_port);
	struct lan9645x *lan9645x = p->lan9645x;
	u8 preemptible_tcs = p->fp_active_tcs;
	struct net_device *dev = dp->user;
	u32 max_guard_band = 0;
	u8 holdadv;
	int tc, i;

	for (tc = 0; tc < LAN9645X_NUM_TC; tc++) {
		u32 max_sdu_bytes, maxsdu_val, maxsdu_lsb;

		if (preemptible_tcs & BIT(tc))
			max_sdu_bytes = 0;
		else
			max_sdu_bytes = dev->mtu + ETH_HLEN + 2 * VLAN_HLEN +
					ETH_FCS_LEN;

		if (qopt && qopt->max_sdu[tc])
			max_sdu_bytes = qopt->max_sdu[tc] + ETH_HLEN +
					2 * VLAN_HLEN + ETH_FCS_LEN;

		maxsdu_val = max_sdu_bytes / TAS_QMAXSDU_GRANULARITY;
		maxsdu_lsb = max_sdu_bytes % TAS_QMAXSDU_GRANULARITY;

		/* Track the largest guard band across all TCs for validation */
		if (maxsdu_val > max_guard_band)
			max_guard_band = maxsdu_val;

		lan_rmw(TAS_TAS_QMAXSDU_CFG_QMAXSDU_VAL_SET(maxsdu_val),
			TAS_TAS_QMAXSDU_CFG_QMAXSDU_VAL,
			lan9645x,
			TAS_TAS_QMAXSDU_CFG(p->chip_port, tc));

		lan_rmw(TAS_QMAXSDU_DISC_CFG_QMAXSDU_LSB_SET(maxsdu_lsb) |
			TAS_QMAXSDU_DISC_CFG_QMAXSDU_DISC_ENA_SET(!!maxsdu_val),
			TAS_QMAXSDU_DISC_CFG_QMAXSDU_LSB |
			TAS_QMAXSDU_DISC_CFG_QMAXSDU_DISC_ENA,
			lan9645x,
			TAS_QMAXSDU_DISC_CFG(p->chip_port, tc));
	}

	/* Configure frame preemption TAS registers unconditionally.
	 * SCH_TRAFFIC_QUEUES marks the queues carrying scheduled traffic.
	 * HOLDADVANCE is one minimum fragment (add_frag_size + 1 units of 64
	 * bytes): the time a Set-And-Hold-MAC operation takes effect ahead of
	 * the nominal gate time, so an in-flight fragment can complete.
	 */
	holdadv = preemptible_tcs ? p->fp.add_frag_size + 1 : 0;

	lan_rmw(TAS_TAS_PROFILE_CONFIG_SCH_TRAFFIC_QUEUES_SET(preemptible_tcs),
		TAS_TAS_PROFILE_CONFIG_SCH_TRAFFIC_QUEUES,
		lan9645x,
		TAS_TAS_PROFILE_CONFIG(p->chip_port));

	lan_rmw(TAS_TAS_PROFILE_CONFIG_HOLDADVANCE_SET(holdadv),
		TAS_TAS_PROFILE_CONFIG_HOLDADVANCE,
		lan9645x,
		TAS_TAS_PROFILE_CONFIG(p->chip_port));

	/* Warn if any GCL entry interval is shorter than the largest guard
	 * band across all TCs.  This is a conservative check: the actual
	 * guard band for a given entry depends on which TCs are gated, so
	 * the effective guard band may be smaller than max_guard_band.
	 *
	 * Convert max_guard_band from QMAXSDU_VAL units to nanoseconds:
	 * gb_time_ns = 512000 * QMAXSDU_VAL / speed_mbps
	 * Skip when the port speed is unknown (port down).
	 */
	if (!qopt)
		return;

	switch (p->speed) {
	case LAN9645X_SPEED_10:
		max_guard_band *= 51200;
		break;
	case LAN9645X_SPEED_100:
		max_guard_band *= 5120;
		break;
	case LAN9645X_SPEED_1000:
		max_guard_band *= 512;
		break;
	case LAN9645X_SPEED_2500:
		/* 512000 / 2500 = 204.8, round up */
		max_guard_band *= 205;
		break;
	default:
		return;
	}

	for (i = 0; i < qopt->num_entries; i++) {
		if (qopt->entries[i].interval < max_guard_band)
			dev_warn(lan9645x->dev,
				 "port %d: GCL entry %d interval %u ns shorter than worst-case guard band %u ns (max across all TCs)\n",
				 p->chip_port, i,
				 qopt->entries[i].interval,
				 max_guard_band);
	}
}

static void lan9645x_taprio_guard_bands_reset(struct lan9645x_port *p)
{
	struct lan9645x *lan9645x = p->lan9645x;
	int tc;

	for (tc = 0; tc < LAN9645X_NUM_TC; tc++) {
		lan_rmw(TAS_TAS_QMAXSDU_CFG_QMAXSDU_VAL_SET(0),
			TAS_TAS_QMAXSDU_CFG_QMAXSDU_VAL,
			lan9645x,
			TAS_TAS_QMAXSDU_CFG(p->chip_port, tc));

		lan_rmw(TAS_QMAXSDU_DISC_CFG_QMAXSDU_LSB_SET(0) |
			TAS_QMAXSDU_DISC_CFG_QMAXSDU_DISC_ENA_SET(0),
			TAS_QMAXSDU_DISC_CFG_QMAXSDU_LSB |
			TAS_QMAXSDU_DISC_CFG_QMAXSDU_DISC_ENA,
			lan9645x,
			TAS_QMAXSDU_DISC_CFG(p->chip_port, tc));
	}

	/* Clear frame preemption TAS configuration */
	lan_rmw(TAS_TAS_PROFILE_CONFIG_SCH_TRAFFIC_QUEUES_SET(0),
		TAS_TAS_PROFILE_CONFIG_SCH_TRAFFIC_QUEUES,
		lan9645x,
		TAS_TAS_PROFILE_CONFIG(p->chip_port));

	lan_rmw(TAS_TAS_PROFILE_CONFIG_HOLDADVANCE_SET(0),
		TAS_TAS_PROFILE_CONFIG_HOLDADVANCE,
		lan9645x,
		TAS_TAS_PROFILE_CONFIG(p->chip_port));
}

static ktime_t lan9645x_taprio_cycle_start(ktime_t base, u64 cycle, ktime_t t)
{
	if (t <= base)
		return base;

	return base + div64_u64(t - base, cycle) * cycle;
}

static ktime_t lan9645x_taprio_cycle_next(ktime_t base, u64 cycle, ktime_t t)
{
	if (t <= base)
		return base;

	return base + div64_u64(t - base + cycle - 1, cycle) * cycle;
}

static ktime_t lan9645x_taprio_now(struct lan9645x *lan9645x)
{
	struct timespec64 ts;

	lan9645x_ptp_gettime64(&lan9645x->phc[LAN9645X_PHC_PORT].info, &ts);
	return timespec64_to_ktime(ts);
}

static u64 lan9645x_taprio_last_op(const struct tc_taprio_sched_entry *entries,
				   size_t num)
{
	u64 off = 0;
	size_t i;

	for (i = 0; i + 1 < num; i++)
		off += entries[i].interval;

	return off;
}

/* A list stops just after the first last gate operation following its obsolete
 * signal. Return a signal time just before the last gate operation of the
 * cycle at start.
 */
static ktime_t lan9645x_taprio_signal_time(struct lan9645x_tas_list *l,
					   ktime_t start)
{
	if (!l->last_op)
		return start - min_t(u64, l->cycle_time / 2,
				     TAS_SIGNAL_GUARD_NS);

	return start + l->last_op - min_t(u64, l->last_op / 2,
					  TAS_SIGNAL_GUARD_NS);
}

static int lan9645x_taprio_gcl_write(struct lan9645x_port *p,
				     struct tc_taprio_qopt_offload *qopt)
{
	int gcl_base;

	gcl_base = lan9645x_taprio_gcl_alloc(p->lan9645x, qopt->num_entries);
	if (gcl_base < 0)
		return gcl_base;

	lan9645x_taprio_gcl_setup(p, gcl_base, qopt->entries,
				  qopt->num_entries);
	return gcl_base;
}

static int lan9645x_taprio_list_attach(struct lan9645x_port *p, int list,
				       struct tc_taprio_qopt_offload *qopt,
				       int gcl_base)
{
	struct lan9645x_tas_list *l = &p->lan9645x->tas_lists[list];
	int err;

	err = lan9645x_taprio_list_bind(p, list, gcl_base);
	if (err)
		return err;

	l->gcl_base = gcl_base;
	l->gcl_count = qopt->num_entries;
	l->last_op = lan9645x_taprio_last_op(qopt->entries,
					     qopt->num_entries);
	return 0;
}

static int lan9645x_taprio_list_arm(struct lan9645x_port *p, int list,
				    ktime_t base_time, u64 cycle_time,
				    int obsolete, u64 startup_ns)
{
	u64 startup = DIV_ROUND_UP_ULL(startup_ns, 256);
	struct lan9645x *lan9645x = p->lan9645x;
	struct lan9645x_tas_list *l;
	struct timespec64 ts;

	l = &lan9645x->tas_lists[list];

	if (!startup || startup > FIELD_MAX(TAS_TAS_STARTUP_CFG_STARTUP_TIME))
		return -ERANGE;

	lan9645x_taprio_set_list_num(lan9645x, list);
	l->base_time = base_time;
	l->cycle_time = cycle_time;

	ts = ktime_to_timespec64(base_time);
	lan_wr(TAS_TAS_BASE_TIME_NSEC_BASE_TIME_NSEC_SET(ts.tv_nsec), lan9645x,
	       TAS_TAS_BASE_TIME_NSEC);

	lan_wr((ts.tv_sec & GENMASK(31, 0)), lan9645x,
	       TAS_TAS_BASE_TIME_SEC_LSB);

	lan_wr(TAS_TAS_BASE_TIME_SEC_MSB_BASE_TIME_SEC_MSB_SET(ts.tv_sec >> 32),
	       lan9645x, TAS_TAS_BASE_TIME_SEC_MSB);

	lan_wr(cycle_time, lan9645x, TAS_TAS_CYCLE_TIME_CFG);

	/* Write STARTUP_CFG as a full register write to clear the sticky
	 * STARTUP_ERROR flag and explicitly set STARTUP_TIME.  A zero
	 * STARTUP_TIME prevents the list from starting.
	 */
	lan_wr(TAS_TAS_STARTUP_CFG_OBSOLETE_IDX_SET(obsolete) |
	       TAS_TAS_STARTUP_CFG_STARTUP_TIME_SET(startup),
	       lan9645x, TAS_TAS_STARTUP_CFG);

	lan_rmw(TAS_TAS_LIST_STATE_LIST_STATE_SET(TAS_STATE_ADVANCING),
		TAS_TAS_LIST_STATE_LIST_STATE, lan9645x, TAS_TAS_LIST_STATE);

	return 0;
}

static int lan9645x_taprio_plan(struct lan9645x_tas_list *a,
				struct tc_taprio_qopt_offload *qopt,
				ktime_t now, ktime_t *base, ktime_t *a_sig)
{
	ktime_t b = *base, a_k;
	bool beyond_max = false;
	int i;

	for (i = 0; i < TAS_HANDOVER_TRIES; i++) {
		a_k = lan9645x_taprio_cycle_start(a->base_time, a->cycle_time,
						  b);
		*a_sig = lan9645x_taprio_signal_time(a, a_k - a->cycle_time);
		beyond_max = b - *a_sig > TAS_STARTUP_MAX_NS;
		if (*a_sig >= now + TAS_HANDOVER_MARGIN_NS && !beyond_max)
			break;

		if (qopt->base_time >= now)
			break;

		b = lan9645x_taprio_cycle_next(qopt->base_time,
					       qopt->cycle_time,
					       a_k + a->cycle_time);
	}

	if (i == TAS_HANDOVER_TRIES || *a_sig < now + TAS_HANDOVER_MARGIN_NS ||
	    beyond_max) {
		if (beyond_max)
			NL_SET_ERR_MSG_MOD(qopt->extack,
					   "Base time too far from a cycle boundary of the running schedule");
		else
			NL_SET_ERR_MSG_MOD(qopt->extack,
					   "Base time too close to the running schedule");
		return -ERANGE;
	}

	*base = b;
	return 0;
}

static int lan9645x_taprio_check(struct tc_taprio_qopt_offload *qopt)
{
	u64 calculated_cycle_time = 0;
	int i;

	if (qopt->cycle_time_extension) {
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Cycle time extension not supported");
		return -EOPNOTSUPP;
	}

	if (qopt->cycle_time > TAS_MAX_CYCLE_TIME_NS) {
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Cycle time exceeds maximum (999999999 ns)");
		return -EINVAL;
	}

	for (i = 0; i < qopt->num_entries; i++) {
		if (qopt->entries[i].command != TC_TAPRIO_CMD_SET_GATES) {
			NL_SET_ERR_MSG_MOD(qopt->extack,
					   "Only SetGateStates entries supported");
			return -EOPNOTSUPP;
		}
		if (qopt->entries[i].interval < TAS_MIN_CYCLE_TIME_NS) {
			NL_SET_ERR_MSG_MOD(qopt->extack,
					   "Entry interval below minimum (1 us)");
			return -EINVAL;
		}
		if (qopt->entries[i].interval > TAS_MAX_CYCLE_TIME_NS) {
			NL_SET_ERR_MSG_MOD(qopt->extack,
					   "Entry interval exceeds maximum");
			return -EINVAL;
		}
		calculated_cycle_time += qopt->entries[i].interval;
	}
	if (calculated_cycle_time > TAS_MAX_CYCLE_TIME_NS) {
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Total entry time exceeds maximum");
		return -EINVAL;
	}
	if (qopt->cycle_time < calculated_cycle_time) {
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Cycle time less than sum of entry intervals");
		return -EINVAL;
	}

	return 0;
}

static void lan9645x_taprio_gcl_err(struct tc_taprio_qopt_offload *qopt,
				    int err)
{
	if (err == -ENOSPC)
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "No free GCL entries available");
	else
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Failed to set up the gate control list");
}

/* With both lists of the port taken, the new schedule waits for the list of
 * the pending one.
 */
static int lan9645x_taprio_prepare_list(struct lan9645x_port *p,
					struct tc_taprio_qopt_offload *qopt,
					int *new_list, int *gcl_base)
{
	int err;

	*new_list = lan9645x_taprio_list_alloc(p);
	if (*new_list < 0 && p->tas.pend < 0) {
		NL_SET_ERR_MSG_MOD(qopt->extack, "No free TAS list available");
		return *new_list;
	}

	*gcl_base = lan9645x_taprio_gcl_write(p, qopt);
	if (*gcl_base < 0) {
		lan9645x_taprio_gcl_err(qopt, *gcl_base);
		return *gcl_base;
	}

	if (*new_list < 0)
		return 0;

	err = lan9645x_taprio_list_attach(p, *new_list, qopt, *gcl_base);
	if (err) {
		lan9645x_taprio_gcl_err(qopt, err);
		return err;
	}

	*gcl_base = -1;
	return 0;
}

/* Find the base time of the new schedule and the stop signal to the
 * operating list. Only reads state.
 */
static int lan9645x_taprio_plan_change(struct lan9645x_port *p,
				       struct tc_taprio_qopt_offload *qopt,
				       ktime_t *base_time, ktime_t *a_sig,
				       bool *oper_pending)
{
	struct lan9645x *lan9645x = p->lan9645x;
	u64 cycle_time = qopt->cycle_time;
	ktime_t now;

	/* A pending change can be cancelled only until its stop signal fires.
	 * After that A is already terminating and B must be allowed to start.
	 */
	if (p->tas.pend >= 0 &&
	    p->tas.signal_time <
	    lan9645x_taprio_now(lan9645x) + TAS_CANCEL_MARGIN_NS) {
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Schedule change already in progress");
		return -EBUSY;
	}

	if (p->tas.oper < 0)
		return 0;

	if (lan9645x_taprio_list_state(lan9645x, p->tas.oper) !=
	    TAS_STATE_OPERATING) {
		*oper_pending = true;
		return 0;
	}

	*base_time = qopt->base_time;
	now = lan9645x_taprio_now(lan9645x);
	if (*base_time < now) {
		ktime_t first = now + 2 * cycle_time + TAS_HANDOVER_MARGIN_NS;

		*base_time = lan9645x_taprio_cycle_next(*base_time, cycle_time,
							first);
	} else if (*base_time < now + cycle_time + TAS_HANDOVER_MARGIN_NS) {
		/* B must spend a full cycle in PENDING, or the hardware skips
		 * its first cycle and A runs on next to it.
		 */
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Base time must be in the past or at least one cycle time ahead");
		return -ERANGE;
	}

	return lan9645x_taprio_plan(&lan9645x->tas_lists[p->tas.oper], qopt,
				    now, base_time, a_sig);
}

/* Cancel the pending schedule and give its list to a new schedule that waits
 * for it.
 */
static int lan9645x_taprio_replace_pending(struct lan9645x_port *p,
					   struct tc_taprio_qopt_offload *qopt,
					   int *new_list, int *gcl_base)
{
	struct lan9645x *lan9645x = p->lan9645x;
	int err;

	if (p->tas.pend < 0)
		return 0;

	err = lan9645x_taprio_list_cancel(lan9645x, &p->tas.pend);
	if (err) {
		NL_SET_ERR_MSG_MOD(qopt->extack,
				   "Failed to cancel pending schedule");
		return err;
	}

	if (*new_list >= 0)
		return 0;

	*new_list = lan9645x_taprio_list_alloc(p);
	if (*new_list < 0) {
		NL_SET_ERR_MSG_MOD(qopt->extack, "No free TAS list available");
		return *new_list;
	}

	err = lan9645x_taprio_list_attach(p, *new_list, qopt, *gcl_base);
	if (err) {
		lan9645x_taprio_gcl_err(qopt, err);
		return err;
	}

	*gcl_base = -1;
	return 0;
}

int lan9645x_taprio_add(struct lan9645x *lan9645x, int port,
			struct tc_taprio_qopt_offload *qopt)
{
	struct lan9645x_port *p = lan9645x_to_port(lan9645x, port);
	int err, new_list = -1, gcl_base = -1;
	ktime_t base_time = 0, a_sig = 0;
	bool oper_pending = false;

	mutex_lock(&lan9645x->qos_lock);

	lan9645x_taprio_sync_lists(lan9645x);

	err = lan9645x_taprio_check(qopt);
	if (err)
		goto out;

	/* Every check on the new schedule runs before a list is cancelled or
	 * armed, so a rejected schedule leaves the running and the pending
	 * schedule as they were.
	 */
	err = lan9645x_taprio_prepare_list(p, qopt, &new_list, &gcl_base);
	if (err)
		goto err_free;

	err = lan9645x_taprio_plan_change(p, qopt, &base_time, &a_sig,
					  &oper_pending);
	if (err)
		goto err_free;

	err = lan9645x_taprio_replace_pending(p, qopt, &new_list, &gcl_base);
	if (err)
		goto err_free;

	if (oper_pending) {
		err = lan9645x_taprio_list_cancel(lan9645x, &p->tas.oper);
		if (err) {
			NL_SET_ERR_MSG_MOD(qopt->extack,
					   "Failed to stop the running schedule");
			goto err_free;
		}
	}

	if (p->tas.oper < 0) {
		lan9645x_new_base_time(lan9645x, qopt->cycle_time,
				       qopt->base_time, &base_time);
		err = lan9645x_taprio_list_arm(p, new_list, base_time,
					       qopt->cycle_time, new_list,
					       TAS_STARTUP_TIME_DEFAULT * 256);
	} else {
		err = lan9645x_taprio_list_arm(p, new_list, base_time,
					       qopt->cycle_time, p->tas.oper,
					       base_time - a_sig);
	}
	if (err) {
		NL_SET_ERR_MSG_MOD(qopt->extack, "Failed to start TAS list");
		goto err_free;
	}

	lan9645x_taprio_guard_bands_update(p, qopt);

	if (p->tas.oper < 0) {
		p->tas.oper = new_list;
	} else {
		p->tas.pend = new_list;
		p->tas.signal_time = a_sig;
	}

	if (p->tas.taprio)
		taprio_offload_free(p->tas.taprio);
	p->tas.taprio = taprio_offload_get(qopt);
	goto out;

err_free:
	lan9645x_taprio_gcl_free(lan9645x, gcl_base, qopt->num_entries);
	lan9645x_taprio_list_free(lan9645x, &new_list);
out:
	mutex_unlock(&lan9645x->qos_lock);

	return err;
}

int lan9645x_taprio_del(struct lan9645x *lan9645x, int port)
{
	struct lan9645x_port *p = lan9645x_to_port(lan9645x, port);
	int err;

	mutex_lock(&lan9645x->qos_lock);

	lan9645x_taprio_sync_lists(lan9645x);

	err = lan9645x_taprio_shutdown_all(p);
	if (err)
		goto out;

	/* Reset guard bands to hardware defaults */
	lan9645x_taprio_guard_bands_reset(p);
out:
	/* Free stored taprio offload */
	if (p->tas.taprio) {
		taprio_offload_free(p->tas.taprio);
		p->tas.taprio = NULL;
	}
	mutex_unlock(&lan9645x->qos_lock);

	return err;
}

/* A TAS list keeps the time of its next gate operation as an absolute time of
 * day, NEXT_OPER_TIME, and executes the operation once the time of day has
 * reached it. A step of the time of day therefore leaves the list behind:
 *
 * - After a step back, the time of day is before NEXT_OPER_TIME, and the gate
 *   state of the current entry is held until the time of day is back at the
 *   old operation time, i.e. for the length of the step.
 * - After a step forward, NEXT_OPER_TIME is in the past, and the list executes
 *   every skipped operation, about one per state machine visit
 *   (TAS_VISIT_NS), until it has caught up. The gates change at that rate
 *   meanwhile.
 *
 * Return the time the gates are off their schedule for a step of delta ns.
 */
static u64 lan9645x_taprio_step_cost(struct lan9645x_tas_list *l, s64 delta)
{
	if (delta < 0)
		return -delta;

	return div64_u64(delta, l->cycle_time) * l->gcl_count * TAS_VISIT_NS;
}

/* NEXT_OPER_TIME can not be written while a list is operating, so put the
 * operating list back on its cycle boundaries by stopping it and arming it
 * again with its own base time and cycle time. The gates keep their state
 * until the list starts at the next cycle start, so this costs up to one cycle
 * plus TAS_RESYNC_MARGIN_NS. Only do it when the step costs more than that.
 */
static void lan9645x_taprio_port_resync(struct lan9645x_port *p, s64 delta)
{
	struct lan9645x *lan9645x = p->lan9645x;
	ktime_t now, anchor, start;
	struct lan9645x_tas_list *l;
	int list = p->tas.oper;
	u32 state;
	u64 cost;
	int err;

	l = &lan9645x->tas_lists[list];
	if (l->port < 0 || !l->cycle_time)
		return;

	cost = lan9645x_taprio_step_cost(l, delta);
	if (cost <= l->cycle_time + TAS_RESYNC_MARGIN_NS)
		return;

	/* A list that is not operating either waits for its start time or
	 * finishes its last cycle after a schedule change. Both are times of
	 * day and need no correction.
	 */
	state = lan9645x_taprio_list_state(lan9645x, list);
	if (state != TAS_STATE_OPERATING)
		return;

	/* After a step back the base time can be ahead of the time of day.
	 * Move it back by whole cycles so the list starts at the next cycle
	 * start rather than waiting for the base time.
	 */
	now = lan9645x_taprio_now(lan9645x);
	anchor = l->base_time;
	if (anchor > now)
		anchor -= roundup_u64(anchor - now, l->cycle_time);
	start = lan9645x_taprio_cycle_next(anchor, l->cycle_time,
					   now + TAS_RESYNC_MARGIN_NS);

	/* A pending schedule change keeps its start time and its stop signal
	 * to this list, both on the old cycle boundaries of this list, which the
	 * re-armed list keeps. If the stop signal fires before this list could
	 * start again, this list would miss it and run on next to the change, so
	 * leave it to the change.
	 */
	if (p->tas.pend >= 0 &&
	    p->tas.signal_time < start + TAS_RESYNC_MARGIN_NS) {
		dev_dbg(lan9645x->dev,
			"port %d: TAS schedule change starts before a re-arm\n",
			p->chip_port);
		return;
	}

	err = lan9645x_taprio_list_stop(lan9645x, list);
	if (!err)
		err = lan9645x_taprio_list_arm(p, list, start, l->cycle_time,
					       list,
					       TAS_STARTUP_TIME_DEFAULT * 256);
	if (err)
		dev_err(lan9645x->dev,
			"port %d: failed to put the TAS list back on its cycle boundaries: %d\n",
			p->chip_port, err);
	else
		dev_dbg(lan9645x->dev,
			"port %d: time step %lld ns, TAS list %d re-armed at %lld\n",
			p->chip_port, delta, list, ktime_to_ns(start));
}

/* Called after the time of day of the TAS time domain was set or stepped by
 * delta ns.
 */
void lan9645x_taprio_time_changed(struct lan9645x *lan9645x, s64 delta)
{
	struct lan9645x_port *p;
	int i;

	if (!lan9645x->tas_ready)
		return;

	mutex_lock(&lan9645x->qos_lock);
	lan9645x_taprio_sync_lists(lan9645x);
	lan9645x_for_each_port(lan9645x, i, p)
		if (p->tas.oper >= 0)
			lan9645x_taprio_port_resync(p, delta);
	mutex_unlock(&lan9645x->qos_lock);
}

void lan9645x_taprio_init(struct lan9645x *lan9645x)
{
	u32 revisit = (256 * 1000) / lan9645x_ptp_get_period_ps();
	int port, i;

	mutex_init(&lan9645x->qos_lock);
	lan_wr(TAS_TAS_STATEMACHINE_CFG_REVISIT_DLY_SET(revisit), lan9645x,
	       TAS_TAS_STATEMACHINE_CFG);

	/* For now we always use guard band on all queues. LIST_NUM_MAX is the
	 * highest list index traversed, not the number of lists.
	 */
	lan_rmw(TAS_TAS_CFG_CTRL_LIST_NUM_MAX_SET(LAN9645X_TAS_NUM_LISTS - 1) |
		TAS_TAS_CFG_CTRL_ALWAYS_GUARD_BAND_SCH_Q_SET(1),
		TAS_TAS_CFG_CTRL_LIST_NUM_MAX |
		TAS_TAS_CFG_CTRL_ALWAYS_GUARD_BAND_SCH_Q,
		lan9645x, TAS_TAS_CFG_CTRL);

	/* Reserve GCL entry 0 so it is never allocated.  Uninitialized
	 * NEXT_GCL fields default to 0, so entry 0 must not belong to any
	 * active schedule, otherwise other lists' stale NEXT_GCL pointers
	 * could accidentally chain into it.
	 */
	bitmap_set(lan9645x->tas_gcl_bitmap, 0, 1);

	for (i = 0; i < LAN9645X_TAS_NUM_LISTS; i++) {
		lan9645x->tas_lists[i].gcl_base = -1;
		lan9645x->tas_lists[i].gcl_count = 0;
		lan9645x->tas_lists[i].port = -1;
	}

	for (port = 0; port < lan9645x->num_phys_ports; port++) {
		struct lan9645x_port *p = lan9645x->ports[port];

		p->tas.list_base = port * TAS_ENTRIES_PER_PORT;
		p->tas.oper = -1;
		p->tas.pend = -1;
		p->tas.taprio = NULL;
	}

	lan9645x->tas_ready = true;
}

void lan9645x_taprio_deinit(struct lan9645x *lan9645x)
{
	int port;

	lan9645x->tas_ready = false;

	for (port = 0; port < lan9645x->num_phys_ports; ++port)
		lan9645x_taprio_del(lan9645x, port);
}

int lan9645x_taprio_speed_set(struct lan9645x_port *p, int speed)
{
	struct lan9645x *lan9645x = p->lan9645x;
	u8 spd;

	/* Update TAS profile speed */
	switch (speed) {
	case SPEED_10:
		spd = TAS_SPEED_10;
		break;
	case SPEED_100:
		spd = TAS_SPEED_100;
		break;
	case SPEED_1000:
		spd = TAS_SPEED_1000;
		break;
	case SPEED_2500:
		spd = TAS_SPEED_2500;
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&lan9645x->qos_lock);

	lan_rmw(TAS_TAS_PROFILE_CONFIG_LINK_SPEED_SET(spd),
		TAS_TAS_PROFILE_CONFIG_LINK_SPEED, lan9645x,
		TAS_TAS_PROFILE_CONFIG(p->chip_port));

	/* Recalculate guard bands for the new link speed */
	if (p->tas.taprio)
		lan9645x_taprio_guard_bands_update(p, p->tas.taprio);

	mutex_unlock(&lan9645x->qos_lock);

	return 0;
}

void lan9645x_taprio_guard_bands_recalc(struct lan9645x_port *p)
{
	struct lan9645x *lan9645x = p->lan9645x;

	mutex_lock(&lan9645x->qos_lock);
	if (p->tas.taprio)
		lan9645x_taprio_guard_bands_update(p, p->tas.taprio);
	mutex_unlock(&lan9645x->qos_lock);
}
