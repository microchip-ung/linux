// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2024 Microchip Technology Inc. and its subsidiaries.
 */

#include "sparx5_main_regs.h"
#include "sparx5_main.h"

#include "afi_api.h"
#include "afi_netlink.h"

#define SPARX5_AFI_SLOW_INJ_CNT			64
#define SPARX5_AFI_FRM_CNT			64
#define SPARX5_AFI_DTI_CNT			32
#define LAN969X_AFI_DTI_CNT			16
#define SPARX5_PRIO_SUPER			8

/* Requested DTI rate bounds (layer 1). The maximum is a sanity clamp at the
 * port line rate; the achievable rate is lower for small frames because the
 * engine spends a fixed number of clock cycles per frame/delay entry.
 */
#define SPARX5_AFI_FAST_INJ_BPS_MIN		1000ULL
#define SPARX5_AFI_FAST_INJ_BPS_MAX		25000000000ULL
#define LAN969X_AFI_FAST_INJ_BPS_MAX		10000000000ULL

#define SPARX5_AFI_FRM_PART0_FP_POS		0
#define SPARX5_AFI_FRM_PART0_DSTP_POS		15
#define SPARX5_AFI_FRM_PART1_FSHORT_POS		0
#define SPARX5_AFI_FRM_PART1_EPRIO_POS		1

#define SPARX5_AFI_FRM_INFO_FP_MASK		GENMASK(14, 0)
#define SPARX5_AFI_FRM_INFO_DSTP_MASK		GENMASK(21, 15)
#define SPARX5_AFI_FRM_INFO_EPRIO_MASK		GENMASK(24, 22)
#define SPARX5_AFI_FRM_INFO_FSHORT_MASK		GENMASK(25, 25)

#define LAN969X_AFI_FRM_PART0_FP_POS		0
#define LAN969X_AFI_FRM_PART0_DSTP_POS		14
#define LAN969X_AFI_FRM_PART1_FSHORT_POS	0
#define LAN969X_AFI_FRM_PART1_EPRIO_POS		1

#define LAN969X_AFI_FRM_INFO_FP_MASK		GENMASK(13, 0)
#define LAN969X_AFI_FRM_INFO_DSTP_MASK		GENMASK(19, 14)
#define LAN969X_AFI_FRM_INFO_EPRIO_MASK		GENMASK(22, 20)
#define LAN969X_AFI_FRM_INFO_FSHORT_MASK	GENMASK(23, 23)

#define SPARX5_AFI_FRM_TBL_PART1_RM_POS		4

#define SPARX5_AFI_FRM_TBL_PART1_RM_MASK	GENMASK(4, 4)
#define SPARX5_AFI_FRM_TBL_PART1_GONE_MASK	GENMASK(5, 5)

/* Frame-entry sub-fields multiplexed into FRM_ENTRY_PART0. INJ_CNT sits above
 * the frame pointer and destination port, which are wider on sparx5. A delay
 * entry uses the whole 30-bit field on both chips.
 */
#define SPARX5_AFI_FRM_PART0_INJ_CNT		GENMASK(29, 22)
#define LAN969X_AFI_FRM_PART0_INJ_CNT		GENMASK(27, 20)
#define SPARX5_AFI_FRM_PART0_DELAY		GENMASK(29, 0)

#define SPARX5_AFI_TTI_TBL_TIMER_LEN_WID	9

#define SPARX5_WAIT_AFI_SLEEP_US		10
#define SPARX5_WAIT_AFI_TIMEOUT_US		1000000

#define SPARX5_RT_CHIP_PORTS			65
#define LAN969X_RT_CHIP_PORTS			30

struct sparx5_afi_qu_ref {
	u32 chip_port;
	u32 qu_num;
};

static void sparx5_afi_port_prio_2_qu_ref(struct sparx5 *sparx5,
					  u32 port_no, u32 prio,
					  struct sparx5_afi_qu_ref *qu_ref)
{
	qu_ref->chip_port = port_no;

	if (is_sparx5(sparx5))
		qu_ref->qu_num = port_no * 64 + prio * 8 + SPARX5_RT_CHIP_PORTS - 64 + 35840;
	else
		qu_ref->qu_num = port_no * 256 + prio * 32 + LAN969X_RT_CHIP_PORTS;
}

static int sparx5_afi_tti_cal_init(struct sparx5 *sparx5)
{
	u32  max_poll_cnt = 5;
	bool tti_init = true;
	u32  val;

	spx5_rmw(AFI_TTI_CTRL_TTI_INIT_SET(1),
		 AFI_TTI_CTRL_TTI_INIT,
		 sparx5, AFI_TTI_CTRL);

	/* Wait for device to clear TTI_INIT */
	/* Replace with a readx_poll_timeout */
	while (max_poll_cnt-- > 0) {
		val = spx5_rd(sparx5, AFI_TTI_CTRL);
		tti_init = AFI_TTI_CTRL_TTI_INIT_GET(val);
		if (tti_init == 0)
			break;
	}

	if (tti_init == 1)
		return -ETIMEDOUT;

	return 0;
}

static int sparx5_afi_frm_set_rm(struct sparx5 *sparx5, s32 frm_idx)
{
	u32 frm_tbl_part1;
	u32 val;

	if (!afi_frm_idx_chk(sparx5->afi_ctrl, frm_idx))
		return -EINVAL;

	frm_tbl_part1 = spx5_rd(sparx5, AFI_FRM_ENTRY_PART1(frm_idx));

	val = FIELD_GET(SPARX5_AFI_FRM_TBL_PART1_RM_MASK, frm_tbl_part1);
	if (val) {
		pr_info("frm_rm already set\n");
		return -EINVAL;
	}

	val = FIELD_GET(SPARX5_AFI_FRM_TBL_PART1_GONE_MASK, frm_tbl_part1);
	if (val) {
		pr_info("frm_gone already set\n");
		return -EINVAL;
	}

	frm_tbl_part1 |= BIT(SPARX5_AFI_FRM_TBL_PART1_RM_POS);
	spx5_wr(frm_tbl_part1, sparx5, AFI_FRM_ENTRY_PART1(frm_idx));

	return 0;
}

static void sparx5_afi_frm_gone_get(struct sparx5 *sparx5,
				    u8 *const frm_gone, s32 frm_idx)
{
	u32 frm_tbl_part1;

	frm_tbl_part1 = spx5_rd(sparx5, AFI_FRM_ENTRY_PART1(frm_idx));
	*frm_gone = FIELD_GET(SPARX5_AFI_FRM_TBL_PART1_GONE_MASK,
			      frm_tbl_part1);
}

static bool sparx5_afi_frm_gone_wait(struct sparx5 *sparx5, u32 idx,
				     u32 port_no, s32 frm_idx, bool is_dti)
{
	u32 poll_cnt, poll_cnt_max;
	u8 frm_gone = 0;

	poll_cnt_max = (sparx5->afi_ctrl->consts->slow_inj_cnt * 4) / 50;

	/* Poll for FRM_GONE == 1 for last frame */
	/* Replace with a readx_poll_timeout */
	poll_cnt = 0;
	while (!frm_gone && poll_cnt++ < poll_cnt_max)
		sparx5_afi_frm_gone_get(sparx5, &frm_gone, frm_idx);

	return frm_gone != 0;
}

static void sparx5_afi_tti_pause_resume(struct sparx5 *sparx5,
					u32 tti_idx, bool pause)
{
	struct afi_tti *tti = &sparx5->afi_ctrl->tti_tbl[tti_idx];

	spx5_rmw(AFI_TTI_TIMER_TIMER_ENA_SET(pause ? 0 : 1),
		 AFI_TTI_TIMER_TIMER_ENA,
		 sparx5, AFI_TTI_TIMER(tti_idx));

	tti->paused = pause;
}

static void sparx5_afi_tti_qu_ref_update(struct sparx5 *sparx5, u32 tti_idx)
{
	struct afi_tti *tti = &sparx5->afi_ctrl->tti_tbl[tti_idx];
	struct sparx5_afi_qu_ref qu_ref;

	sparx5_afi_port_prio_2_qu_ref(sparx5, tti->port_no, tti->prio, &qu_ref);

	spx5_wr(AFI_TTI_PORT_QU_PORT_NUM_SET(qu_ref.chip_port) |
		AFI_TTI_PORT_QU_QU_NUM_SET(qu_ref.qu_num),
		sparx5, AFI_TTI_PORT_QU(tti_idx));
}

static int sparx5_afi_afi_enable(struct afi_control *afi)
{
	struct sparx5 *sparx5 = afi->priv;
	int ret;

	/* Enable AFI first */
	spx5_rmw(AFI_MISC_CTRL_AFI_ENA_SET(1),
		 AFI_MISC_CTRL_AFI_ENA,
		 sparx5, AFI_MISC_CTRL);

	ret = sparx5_afi_tti_cal_init(sparx5);
	if (ret)
		return ret;

	return 0;
}

static int sparx5_afi_ttis_enable(struct afi_control *afi)
{
	struct sparx5 *sparx5 = afi->priv;

	spx5_rmw(AFI_TTI_CTRL_TTI_ENA_SET(1),
		 AFI_TTI_CTRL_TTI_ENA,
		 sparx5, AFI_TTI_CTRL);

	return 0;
}

static int sparx5_afi_tick_init(struct afi_control *afi)
{
	struct sparx5 *sparx5 = afi->priv;
	u64 tick_base_len, val0, val1, idx;
	u64 t_ps[8], tick_base_ps;
	u64 tmp;

	afi->clk_period_ps = sparx5_clk_period(sparx5->coreclock);

	tick_base_len = AFI_TTI_TICK_LEN0_US * 1000000LLU;
	do_div(tick_base_len, afi->clk_period_ps);
	spx5_rmw(AFI_TTI_TICK_BASE_BASE_LEN_SET(tick_base_len),
		 AFI_TTI_TICK_BASE_BASE_LEN,
		 sparx5, AFI_TTI_TICK_BASE);

	tick_base_ps = tick_base_len * afi->clk_period_ps;

	/* Configure tick lengths */
	tmp = AFI_TTI_TICK_LEN0_US * 1000000LLU;
	do_div(tmp, tick_base_ps);

	spx5_wr(AFI_TTI_TICK_LEN_0_3_LEN0_SET(tmp) |
		AFI_TTI_TICK_LEN_0_3_LEN1_SET(AFI_TTI_TICK_LEN1_US /
					      AFI_TTI_TICK_LEN0_US) |
		AFI_TTI_TICK_LEN_0_3_LEN2_SET(AFI_TTI_TICK_LEN2_US /
					      AFI_TTI_TICK_LEN1_US) |
		AFI_TTI_TICK_LEN_0_3_LEN3_SET(AFI_TTI_TICK_LEN3_US /
					      AFI_TTI_TICK_LEN2_US),
		sparx5, AFI_TTI_TICK_LEN_0_3);

	spx5_wr(AFI_TTI_TICK_LEN_4_7_LEN4_SET(AFI_TTI_TICK_LEN4_US /
					      AFI_TTI_TICK_LEN3_US) |
		AFI_TTI_TICK_LEN_4_7_LEN5_SET(AFI_TTI_TICK_LEN5_US /
					      AFI_TTI_TICK_LEN4_US) |
		AFI_TTI_TICK_LEN_4_7_LEN6_SET(AFI_TTI_TICK_LEN6_US /
					      AFI_TTI_TICK_LEN5_US) |
		AFI_TTI_TICK_LEN_4_7_LEN7_SET(AFI_TTI_TICK_LEN7_US /
					      AFI_TTI_TICK_LEN6_US),
		sparx5, AFI_TTI_TICK_LEN_4_7);

	/* Now that we have made the rounding errors that will come from using
	 * these constants, update the array that the rest of the code uses.
	 */
	val0 = spx5_rd(sparx5, AFI_TTI_TICK_LEN_0_3);
	val1 = spx5_rd(sparx5, AFI_TTI_TICK_LEN_4_7);

	/* In order to not accumulate rounding errors, first compute the
	 * tick lengths in ps and then found them to microseconds.
	 */
	t_ps[0] = AFI_TTI_TICK_LEN_0_3_LEN0_GET(val0) * tick_base_ps;
	t_ps[1] = AFI_TTI_TICK_LEN_0_3_LEN1_GET(val0) * t_ps[0];
	t_ps[2] = AFI_TTI_TICK_LEN_0_3_LEN2_GET(val0) * t_ps[1];
	t_ps[3] = AFI_TTI_TICK_LEN_0_3_LEN3_GET(val0) * t_ps[2];
	t_ps[4] = AFI_TTI_TICK_LEN_4_7_LEN4_GET(val1) * t_ps[3];
	t_ps[5] = AFI_TTI_TICK_LEN_4_7_LEN5_GET(val1) * t_ps[4];
	t_ps[6] = AFI_TTI_TICK_LEN_4_7_LEN6_GET(val1) * t_ps[5];
	t_ps[7] = AFI_TTI_TICK_LEN_4_7_LEN7_GET(val1) * t_ps[6];

	for (idx = 0; idx < ARRAY_SIZE(afi->tick_len_us); idx++) {
		tmp = t_ps[idx];
		do_div(tmp, 1000000LLU);
		afi->tick_len_us[idx] = tmp;
	}

	for (idx = 0; idx < afi->consts->slow_inj_cnt; idx++)
		spx5_rmw(AFI_TTI_TIMER_TIMER_ENA_SET(0),
			 AFI_TTI_TIMER_TIMER_ENA,
			 sparx5, AFI_TTI_TIMER(idx));

	return 0;
}

static inline int sparx5_afi_frm_get_ctrl(struct sparx5 *sparx5)
{
	return spx5_rd(sparx5, AFI_NEW_FRM_CTRL);
}

static int sparx5_afi_frm_hijack(struct sparx5 *sparx5, s32 frm_idx)
{
	struct afi_frm *frm = &sparx5->afi_ctrl->frm_tbl[frm_idx];
	u32 frm_info, val;
	int ret;

	/* Wait for frame to be hijacked. This can take up to an unspecified
	 * amount of time, because it depends on the time between the
	 * application transmits the frame and then calls the hijack function.
	 * In the Microsemi application, the AFI module waits for an
	 * acknowledgment from the packet module that the frame is transmitted
	 * before invoking the hijack function. The problem is that this
	 * acknowledgment may come way before the frame has actually hit the
	 * hardware (under Linux). Let's compensate for that and allow up to
	 * one second to elapse here.
	 */
	ret = readx_poll_timeout(sparx5_afi_frm_get_ctrl, sparx5, val,
				 (AFI_NEW_FRM_CTRL_VLD_GET(val) == 1),
				  SPARX5_WAIT_AFI_SLEEP_US,
				  SPARX5_WAIT_AFI_TIMEOUT_US);
	if (ret)
		return ret;

	/* Get frm_info for hijacked frame */
	frm_info = spx5_rd(sparx5, AFI_NEW_FRM_INFO);
	frm_info = AFI_NEW_FRM_INFO_FRM_INFO_GET(frm_info);

	if (is_sparx5(sparx5)) {
		frm->frm_info.fp = FIELD_GET(SPARX5_AFI_FRM_INFO_FP_MASK, frm_info);
		frm->frm_info.dstp = FIELD_GET(SPARX5_AFI_FRM_INFO_DSTP_MASK,
					       frm_info);
		frm->frm_info.fshort = FIELD_GET(SPARX5_AFI_FRM_INFO_FSHORT_MASK,
						 frm_info);
		frm->frm_info.eprio = FIELD_GET(SPARX5_AFI_FRM_INFO_EPRIO_MASK,
						frm_info);

		/* Setup FRM_TBL entry */
		spx5_rmw(AFI_FRM_NXT_AND_TYPE_ENTRY_TYPE_SET(0),
			 AFI_FRM_NXT_AND_TYPE_ENTRY_TYPE,
			 sparx5, AFI_FRM_NXT_AND_TYPE(frm_idx));

		spx5_wr(frm->frm_info.fp << SPARX5_AFI_FRM_PART0_FP_POS |
			frm->frm_info.dstp << SPARX5_AFI_FRM_PART0_DSTP_POS,
			sparx5, AFI_FRM_ENTRY_PART0(frm_idx));

		spx5_wr(frm->frm_info.fshort << SPARX5_AFI_FRM_PART1_FSHORT_POS |
			frm->frm_info.eprio << SPARX5_AFI_FRM_PART1_EPRIO_POS,
			sparx5, AFI_FRM_ENTRY_PART1(frm_idx));
	} else {
		frm->frm_info.fp = FIELD_GET(LAN969X_AFI_FRM_INFO_FP_MASK, frm_info);
		frm->frm_info.dstp = FIELD_GET(LAN969X_AFI_FRM_INFO_DSTP_MASK,
					       frm_info);
		frm->frm_info.fshort = FIELD_GET(LAN969X_AFI_FRM_INFO_FSHORT_MASK,
						 frm_info);
		frm->frm_info.eprio = FIELD_GET(LAN969X_AFI_FRM_INFO_EPRIO_MASK,
						frm_info);

		/* Setup FRM_TBL entry */
		spx5_rmw(AFI_FRM_NXT_AND_TYPE_ENTRY_TYPE_SET(0),
			 AFI_FRM_NXT_AND_TYPE_ENTRY_TYPE,
			 sparx5, AFI_FRM_NXT_AND_TYPE(frm_idx));

		spx5_wr(frm->frm_info.fp << LAN969X_AFI_FRM_PART0_FP_POS |
			frm->frm_info.dstp << LAN969X_AFI_FRM_PART0_DSTP_POS,
			sparx5, AFI_FRM_ENTRY_PART0(frm_idx));

		spx5_wr(frm->frm_info.fshort << LAN969X_AFI_FRM_PART1_FSHORT_POS |
			frm->frm_info.eprio << LAN969X_AFI_FRM_PART1_EPRIO_POS,
			sparx5, AFI_FRM_ENTRY_PART1(frm_idx));
	}

	spx5_wr(AFI_NEW_FRM_CTRL_VLD_SET(0), sparx5, AFI_NEW_FRM_CTRL);

	return 0;
}

static int sparx5_afi_tti_frm_hijack(struct afi_control *afi, u32 tti_idx)
{
	struct sparx5 *sparx5 = afi->priv;

	return sparx5_afi_frm_hijack(sparx5,
				     afi->tti_tbl[tti_idx].frm_idx);
}

static int sparx5_afi_tti_frm_rm_inj(struct afi_control *afi, u32 tti_idx)
{
	struct sparx5 *sparx5 = afi->priv;
	struct afi_tti *tti;

	tti = &afi->tti_tbl[tti_idx];

	if (tti->state != AFI_ENTRY_STATE_STOPPED) {
		pr_info("ID = %u: Injection must be stopped before rm injection",
			tti_idx);
		return -EINVAL;
	}

	/* A TTI that has not been started holds the frame pointer and queue
	 * from reset or from a previous user of the index. Set them before
	 * injecting the frame for removal, otherwise the AFI injects the
	 * wrong frame table entry and this frame is never removed.
	 */
	sparx5_afi_tti_qu_ref_update(sparx5, tti_idx);
	spx5_wr(AFI_TTI_FRM_FRM_PTR_SET(tti->frm_idx),
		sparx5, AFI_TTI_FRM(tti_idx));

	sparx5_afi_frm_set_rm(sparx5, tti->frm_idx);

	/* Start removal injection!
	 * Set TIMER_LEN to max value (=> inject ASAP)
	 */
	spx5_rmw(AFI_TTI_TIMER_TIMER_LEN_SET((1 << SPARX5_AFI_TTI_TBL_TIMER_LEN_WID) - 1),
		 AFI_TTI_TIMER_TIMER_LEN,
		 sparx5, AFI_TTI_TIMER(tti_idx));

	spx5_rmw(AFI_TTI_TIMER_TIMER_ENA_SET(1),
		 AFI_TTI_TIMER_TIMER_ENA,
		 sparx5, AFI_TTI_TIMER(tti_idx));

	/* Wait until the frame is gone. */
	sparx5_afi_frm_gone_wait(sparx5, tti_idx, tti->port_no,
				 tti->frm_idx, false);

	return 0;
}

static int sparx5_afi_tti_start(struct afi_control *afi, u32 tti_idx, bool do_config)
{
	struct sparx5 *sparx5 = afi->priv;
	struct afi_tti *tti;
	u32 rand_tick_cnt;

	tti = &afi->tti_tbl[tti_idx];

	if (tti->state != AFI_ENTRY_STATE_STOPPED) {
		pr_info("TTI already started");
		return -EINVAL;
	}

	if (do_config) {
		sparx5_afi_tti_qu_ref_update(sparx5, tti_idx);

		spx5_rmw(AFI_TTI_TIMER_TICK_IDX_SET(tti->tick_idx),
			 AFI_TTI_TIMER_TICK_IDX,
			 sparx5, AFI_TTI_TIMER(tti_idx));

		spx5_rmw(AFI_TTI_TIMER_TIMER_LEN_SET(tti->timer_len),
			 AFI_TTI_TIMER_TIMER_LEN,
			 sparx5, AFI_TTI_TIMER(tti_idx));

		spx5_wr(AFI_TTI_FRM_FRM_PTR_SET(tti->frm_idx),
			sparx5, AFI_TTI_FRM(tti_idx));
	}

	/* Set TICK_CNT to a random value in range [1-TIMER_LEN] */
	rand_tick_cnt = 1 + (get_random_u32() % tti->timer_len);

	spx5_rmw(AFI_TTI_TICKS_TICK_CNT_SET(rand_tick_cnt),
		 AFI_TTI_TICKS_TICK_CNT,
		 sparx5, AFI_TTI_TICKS(tti_idx));

	sparx5_afi_tti_pause_resume(sparx5, tti_idx, false);

	tti->state = AFI_ENTRY_STATE_STARTED;

	return 0;
}

static int sparx5_afi_tti_stop(struct afi_control *afi, u32 tti_idx)
{
	struct sparx5 *sparx5 = afi->priv;
	struct afi_tti *tti;

	tti = &afi->tti_tbl[tti_idx];

	if (tti->state != AFI_ENTRY_STATE_STARTED) {
		pr_info("TTI not started: %d\n", tti_idx);
		return -EINVAL;
	}

	sparx5_afi_tti_pause_resume(sparx5, tti_idx, true);

	tti->state = AFI_ENTRY_STATE_STOPPED;

	return 0;
}

static int sparx5_afi_frm_inject(struct afi_control *afi, u32 port_no,
				 u32 prio, struct sk_buff *skb)
{
	struct sparx5 *sparx5 = afi->priv;
	struct sparx5_port *port;
	u32 ifh[IFH_LEN];
	netdev_tx_t tx;

	if (port_no >= SPX5_PORTS)
		return -EINVAL;

	port = sparx5->ports[port_no];
	if (!port)
		return -EINVAL;

	memset(ifh, 0, IFH_LEN * 4);
	sparx5_set_port_ifh(sparx5, ifh, port->portno);
	sparx5_set_port_ifh_afi(sparx5, ifh, true);

	local_bh_disable();
	tx = sparx5_port_xmit_mrp(port, skb, ifh);
	local_bh_enable();

	if (tx != NETDEV_TX_OK)
		return -EBUSY;

	return 0;
}

static int sparx5_afi_dti_frm_hijack(struct afi_control *afi, u32 frm_idx)
{
	struct sparx5 *sparx5 = afi->priv;

	return sparx5_afi_frm_hijack(sparx5, frm_idx);
}

static void sparx5_afi_dti_frm_entry_write(struct sparx5 *sparx5,
					   struct afi_frm *frm, u32 frm_idx)
{
	if (frm->entry_type)
		spx5_wr(FIELD_PREP(SPARX5_AFI_FRM_PART0_DELAY, frm->delay),
			sparx5, AFI_FRM_ENTRY_PART0(frm_idx));
	else if (is_sparx5(sparx5))
		spx5_rmw(FIELD_PREP(SPARX5_AFI_FRM_PART0_INJ_CNT, frm->inj_cnt),
			 SPARX5_AFI_FRM_PART0_INJ_CNT,
			 sparx5, AFI_FRM_ENTRY_PART0(frm_idx));
	else
		spx5_rmw(FIELD_PREP(LAN969X_AFI_FRM_PART0_INJ_CNT, frm->inj_cnt),
			 LAN969X_AFI_FRM_PART0_INJ_CNT,
			 sparx5, AFI_FRM_ENTRY_PART0(frm_idx));

	spx5_wr(AFI_FRM_NXT_AND_TYPE_NEXT_PTR_SET(frm->next_idx) |
		AFI_FRM_NXT_AND_TYPE_ENTRY_TYPE_SET(frm->entry_type),
		sparx5, AFI_FRM_NXT_AND_TYPE(frm_idx));
}

static void sparx5_afi_dti_qu_ref_update(struct sparx5 *sparx5, u32 dti_idx)
{
	struct afi_dti *dti = &sparx5->afi_ctrl->dti_tbl[dti_idx];
	struct sparx5_afi_qu_ref qu_ref;

	sparx5_afi_port_prio_2_qu_ref(sparx5, dti->port_no, dti->prio, &qu_ref);

	spx5_wr(AFI_DTI_PORT_QU_PORT_NUM_SET(qu_ref.chip_port) |
		AFI_DTI_PORT_QU_QU_NUM_SET(qu_ref.qu_num),
		sparx5, AFI_DTI_PORT_QU(dti_idx));
}

static int sparx5_afi_dti_start(struct afi_control *afi, u32 dti_idx,
				bool do_frm_cfg, bool do_dti_cfg, bool start)
{
	struct afi_dti *dti = &afi->dti_tbl[dti_idx];
	struct sparx5 *sparx5 = afi->priv;
	u32 frm_idx;

	if (do_frm_cfg) {
		frm_idx = dti->first_frm_idx;
		while (frm_idx) {
			struct afi_frm *frm = &afi->frm_tbl[frm_idx];

			sparx5_afi_dti_frm_entry_write(sparx5, frm, frm_idx);
			frm_idx = frm->next_idx;
		}
	}

	if (do_dti_cfg) {
		spx5_wr(AFI_DTI_MODE_MODE_SET(dti->mode) |
			AFI_DTI_MODE_TRAILING_DELAY_SEQ_CNT_SET(dti->trailing_delay_seq_cnt) |
			AFI_DTI_MODE_FRM_INJ_CNT_SET(0) |
			AFI_DTI_MODE_DTI_NEXT_SET(dti->dti_next),
			sparx5, AFI_DTI_MODE(dti_idx));

		sparx5_afi_dti_qu_ref_update(sparx5, dti_idx);
	}

	spx5_wr(AFI_DTI_FRM_FIRST_FRM_PTR_SET(dti->first_frm_idx) |
		AFI_DTI_FRM_NEXT_FRM_PTR_SET(dti->first_frm_idx),
		sparx5, AFI_DTI_FRM(dti_idx));

	spx5_wr(AFI_DTI_CNT_CNT_SET(dti->mode == 1 ? 0 : dti->frm_inj_cnt),
		sparx5, AFI_DTI_CNT(dti_idx));

	spx5_wr(0, sparx5, AFI_DTI_CNT_DOWN(dti_idx));
	spx5_wr(0, sparx5, AFI_DTI_DURATION(dti_idx));

	spx5_wr(AFI_DTI_CTRL_ENA_SET(start ? 1 : 0) |
		AFI_DTI_CTRL_BW_SET(dti->bw),
		sparx5, AFI_DTI_CTRL(dti_idx));

	return 0;
}

static int sparx5_afi_dti_stop(struct afi_control *afi, u32 dti_idx)
{
	struct sparx5 *sparx5 = afi->priv;

	spx5_rmw(AFI_DTI_CTRL_ENA_SET(0), AFI_DTI_CTRL_ENA,
		 sparx5, AFI_DTI_CTRL(dti_idx));

	return 0;
}

static int sparx5_afi_dti_frm_rm_inj(struct afi_control *afi, u32 dti_idx)
{
	struct afi_dti *dti = &afi->dti_tbl[dti_idx];
	struct sparx5 *sparx5 = afi->priv;
	s32 frm_idx, last_frm_idx = 0;
	int ret;

	if (dti->state != AFI_ENTRY_STATE_STOPPED) {
		pr_info("ID = %u: Injection must be stopped before rm injection\n",
			dti_idx);
		return -EINVAL;
	}

	for (frm_idx = dti->first_frm_idx; frm_idx > 0;
	     frm_idx = afi->frm_tbl[frm_idx].next_idx) {
		if (afi->frm_tbl[frm_idx].entry_type == 0) {
			ret = sparx5_afi_frm_set_rm(sparx5, frm_idx);
			if (ret)
				return ret;
			last_frm_idx = frm_idx;
		}
	}

	spx5_rmw(AFI_DTI_FRM_NEXT_FRM_PTR_SET(dti->first_frm_idx),
		 AFI_DTI_FRM_NEXT_FRM_PTR, sparx5, AFI_DTI_FRM(dti_idx));

	if (dti->mode != 0)
		spx5_rmw(AFI_DTI_MODE_MODE_SET(0) | AFI_DTI_MODE_FRM_INJ_CNT_SET(0),
			 AFI_DTI_MODE_MODE | AFI_DTI_MODE_FRM_INJ_CNT,
			 sparx5, AFI_DTI_MODE(dti_idx));

	spx5_rmw(AFI_DTI_CNT_CNT_SET(1), AFI_DTI_CNT_CNT,
		 sparx5, AFI_DTI_CNT(dti_idx));

	for (frm_idx = dti->first_frm_idx; frm_idx > 0;
	     frm_idx = afi->frm_tbl[frm_idx].next_idx) {
		if (afi->frm_tbl[frm_idx].entry_type == 1)
			spx5_wr(0, sparx5, AFI_FRM_ENTRY_PART0(frm_idx));
	}

	spx5_wr(0, sparx5, AFI_DTI_CNT_DOWN(dti_idx));

	spx5_wr(AFI_DTI_CTRL_ENA_SET(1) | AFI_DTI_CTRL_BW_SET(0),
		sparx5, AFI_DTI_CTRL(dti_idx));

	if (last_frm_idx)
		sparx5_afi_frm_gone_wait(sparx5, dti_idx, dti->port_no,
					 last_frm_idx, true);

	return 0;
}

static int sparx5_afi_dti_seq_cnt_get(struct afi_control *afi, u32 dti_idx,
				      u32 *seq_cnt)
{
	struct sparx5 *sparx5 = afi->priv;

	*seq_cnt = AFI_DTI_CNT_CNT_GET(spx5_rd(sparx5, AFI_DTI_CNT(dti_idx)));

	return 0;
}

struct afi_consts sparx5_afi_consts = {
	.frm_cnt = SPARX5_AFI_FRM_CNT,
	.slow_inj_cnt = SPARX5_AFI_SLOW_INJ_CNT,
	.prio_super = SPARX5_PRIO_SUPER,
	.fast_inj_bps_min = SPARX5_AFI_FAST_INJ_BPS_MIN,
};

struct afi_operations sparx5_afi_operations = {
	.afi_enable = sparx5_afi_afi_enable,
	.ttis_enable = sparx5_afi_ttis_enable,
	.tick_init = sparx5_afi_tick_init,
	.tti_frm_hijack = sparx5_afi_tti_frm_hijack,
	.tti_frm_rm_inj = sparx5_afi_tti_frm_rm_inj,
	.tti_start = sparx5_afi_tti_start,
	.tti_stop = sparx5_afi_tti_stop,
	.frm_inject = sparx5_afi_frm_inject,
	.dti_frm_hijack = sparx5_afi_dti_frm_hijack,
	.dti_frm_rm_inj = sparx5_afi_dti_frm_rm_inj,
	.dti_start = sparx5_afi_dti_start,
	.dti_stop = sparx5_afi_dti_stop,
	.dti_seq_cnt_get = sparx5_afi_dti_seq_cnt_get,
};

static int sparx5_afi_nl_port_of(void *priv, struct net_device *ndev)
{
	struct sparx5 *sparx5 = priv;
	struct sparx5_port *port;

	if (!sparx5_netdevice_check(ndev))
		return -ENODEV;

	port = netdev_priv(ndev);
	if (port->sparx5 != sparx5)
		return -ENODEV;

	return port->portno;
}

static const struct afi_nl_ops sparx5_afi_nl_ops = {
	.port_of = sparx5_afi_nl_port_of,
};

int sparx5_afi_init(struct sparx5 *sparx5)
{
	struct afi_control *afi_ctrl;
	int ret;

	afi_ctrl = kzalloc(sizeof(*afi_ctrl), GFP_KERNEL);
	if (!afi_ctrl)
		return -ENOMEM;

	/* The DTI table size and the maximum port line rate differ between
	 * sparx5 and lan969x, so fill in the chip-specific constants here.
	 */
	sparx5_afi_consts.dti_cnt = is_sparx5(sparx5) ? SPARX5_AFI_DTI_CNT :
							LAN969X_AFI_DTI_CNT;
	sparx5_afi_consts.fast_inj_bps_max = is_sparx5(sparx5) ?
					     SPARX5_AFI_FAST_INJ_BPS_MAX :
					     LAN969X_AFI_FAST_INJ_BPS_MAX;

	afi_ctrl->ops = &sparx5_afi_operations;
	afi_ctrl->consts = &sparx5_afi_consts;
	afi_ctrl->priv = sparx5;
	sparx5->afi_ctrl = afi_ctrl;

	ret = afi_init(afi_ctrl);
	if (ret)
		goto err_free;

	ret = afi_netlink_register(afi_ctrl, sparx5, &sparx5_afi_nl_ops);
	if (ret)
		goto err_deinit;

	return 0;

err_deinit:
	afi_deinit(afi_ctrl);
err_free:
	kfree(afi_ctrl);
	sparx5->afi_ctrl = NULL;
	return ret;
}

void sparx5_afi_deinit(struct sparx5 *sparx5)
{
	afi_netlink_unregister(sparx5->afi_ctrl);

	afi_deinit(sparx5->afi_ctrl);

	kfree(sparx5->afi_ctrl);
}
