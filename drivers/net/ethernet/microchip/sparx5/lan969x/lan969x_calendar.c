// SPDX-License-Identifier: GPL-2.0+
/* Microchip lan969x Switch driver
 *
 * Copyright (c) 2024 Microchip Technology Inc. and its subsidiaries.
 */

#include "lan969x.h"

#define LAN969X_DSM_CAL_TAXIS 5

enum lan969x_dsm_cal_dev {
	DSM_CAL_DEV_10G,
	DSM_CAL_DEV_5G,
	DSM_CAL_DEV_2G5,
	DSM_CAL_DEV_OTHER, /* 1G or less */
	DSM_CAL_DEV_MAX
};

/* Each entry in the following struct defines properties for a given speed
 * (10G, 5G, 2.5G, or 1G or less).
 */
struct lan969x_dsm_cal_dev_speed {
	/* Number of devices that requires this speed. */
	u32 n_devs;

	/* Array of devices that requires this speed. */
	u32 devs[LAN969X_DSM_CAL_DEVS_PER_TAXI];

	/* Number of slots required for one device running this speed. */
	u32 n_slots;

	/* Gap between two slots for one device running this speed. */
	u32 gap;
};

static u32
lan969x_taxi_ports[LAN969X_DSM_CAL_TAXIS][LAN969X_DSM_CAL_DEVS_PER_TAXI] = {
	{  0,  4,  1,  2,  3,  5,  6,  7, 28, 29 },
	{  8, 12,  9, 13, 10, 11, 14, 15, 99, 99 },
	{ 16, 20, 17, 21, 18, 19, 22, 23, 99, 99 },
	{ 24, 25, 99, 99, 99, 99, 99, 99, 99, 99 },
	{ 26, 27, 99, 99, 99, 99, 99, 99, 99, 99 }
};

u32 *lan969x_get_taxi(int idx)
{
	return lan969x_taxi_ports[idx];
}

static int lan969x_dsm_cal_idx_get(u32 *calendar, u32 cal_len, u32 *cal_idx)
{
	if (*cal_idx >= cal_len)
		return -EINVAL;

	do {
		if (calendar[*cal_idx] == SPX5_DSM_CAL_EMPTY)
			return 0;

		(*cal_idx)++;
	} while (*cal_idx < cal_len);

	return -ENOENT;
}

static enum lan969x_dsm_cal_dev lan969x_dsm_cal_get_dev(int speed)
{
	return (speed == 10000 ? DSM_CAL_DEV_10G :
		speed == 5000  ? DSM_CAL_DEV_5G :
		speed == 2500  ? DSM_CAL_DEV_2G5 :
				 DSM_CAL_DEV_OTHER);
}

static int lan969x_dsm_cal_get_speed(enum lan969x_dsm_cal_dev dev)
{
	return (dev == DSM_CAL_DEV_10G ? 10000 :
		dev == DSM_CAL_DEV_5G  ? 5000 :
		dev == DSM_CAL_DEV_2G5 ? 2500 :
					 1000);
}

static void lan969x_dsm_cal_print(struct lan969x_dsm_cal_dev_speed *speeds)
{
	for (int idx = 0; idx < DSM_CAL_DEV_MAX; idx++) {
		struct lan969x_dsm_cal_dev_speed *speed = &speeds[idx];
		char buf[LAN969X_DSM_CAL_DEVS_PER_TAXI * 4];
		int size = 0;

		buf[0] = '\0';
		for (u32 dev = 0; dev < speed->n_devs; dev++) {
			size += snprintf(buf + size, sizeof(buf) - size, " %u ",
					 speed->devs[dev]);
		}

		pr_info("Speed = %5u, dev_cnt = %u, slots_required = %u, slots_between_repeats = %u, devs = %s",
			 lan969x_dsm_cal_get_speed(idx), speed->n_devs,
			 speed->n_slots, speed->gap,
			 buf);
	}
}

/* Search downwards from max_len for the longest calendar length, no shorter
 * than min_len, that gives every active device enough slots. Return the
 * length, or 0 if there is none.
 */
static u32 lan969x_dsm_cal_find_len(struct lan969x_dsm_cal_dev_speed *speeds,
				    u32 taxi_bw, u32 min_len, u32 max_len)
{
	for (u32 cal_len = max_len; cal_len >= min_len; cal_len--) {
		u32 bw_per_slot = taxi_bw / cal_len;
		bool fits = true;
		u32 n_slots = 0;

		for (int i = 0; i < DSM_CAL_DEV_MAX; i++) {
			struct lan969x_dsm_cal_dev_speed *speed = &speeds[i];
			u32 bw = lan969x_dsm_cal_get_speed(i);

			if (!speed->n_devs)
				continue;

			speed->n_slots = DIV_ROUND_UP(bw, bw_per_slot);
			speed->gap = DIV_ROUND_UP(cal_len, speed->n_slots);

			/* Keep the evenly spaced slots within SPX5_DSM_CAL_LEN.
			 * Without this bound, the placement below wraps and
			 * bunches the slots of the slower devices.
			 */
			if (speed->n_slots * speed->gap > SPX5_DSM_CAL_LEN) {
				fits = false;
				break;
			}

			n_slots += speed->n_slots * speed->n_devs;
		}

		if (fits && n_slots <= cal_len)
			return cal_len;
	}

	return 0;
}

/* Place the devices in a calendar of cal_len slots, fastest first. */
static int lan969x_dsm_cal_place(struct lan969x_dsm_cal_dev_speed *speeds,
				 u32 cal_len, u32 *schedule)
{
	for (u32 i = 0; i < SPX5_DSM_CAL_LEN; i++)
		schedule[i] = SPX5_DSM_CAL_EMPTY;

	for (u32 i = 0; i < DSM_CAL_DEV_MAX; i++) {
		struct lan969x_dsm_cal_dev_speed *speed = &speeds[i];

		for (u32 dev = 0; dev < speed->n_devs; dev++) {
			u32 idx = 0;

			for (u32 slot = 0; slot < speed->n_slots; slot++) {
				int err;

				err = lan969x_dsm_cal_idx_get(schedule,
							      cal_len,
							      &idx);
				if (err)
					return err;

				schedule[idx] = speed->devs[dev];
				/* The calendar repeats, so only the gap from the
				 * last slot back to the first one is shorter.
				 */
				idx = (idx + speed->gap) % cal_len;
			}
		}
	}

	/* Mark the unused slots idle. */
	for (u32 i = 0; i < cal_len; i++)
		if (schedule[i] == SPX5_DSM_CAL_EMPTY)
			schedule[i] = SPX5_DSM_CAL_MAX_DEVS_PER_TAXI;

	return 0;
}

int lan969x_dsm_calendar_calc(struct sparx5 *sparx5, u32 taxi,
			      struct sparx5_calendar_data *data)
{
	struct lan969x_dsm_cal_dev_speed dev_speeds[DSM_CAL_DEV_MAX] = {};
	u32 cal_len, taxi_bw, freq_mhz, n_devs = 0, required_bw = 0;
	struct lan969x_dsm_cal_dev_speed *speed;

	for (u32 i = 0; i < SPX5_DSM_CAL_LEN; i++)
		data->schedule[i] = SPX5_DSM_CAL_EMPTY;

	/* Maximum bandwidth for this taxi */
	freq_mhz = 1000000 / sparx5_clk_period(sparx5->coreclock);
	taxi_bw = (freq_mhz * 128 * 948) / 1000;

	memcpy(data->taxi_ports, &lan969x_taxi_ports[taxi],
	       LAN969X_DSM_CAL_DEVS_PER_TAXI * sizeof(u32));

	for (int i = 0; i < LAN969X_DSM_CAL_DEVS_PER_TAXI; i++) {
		u32 portno = data->taxi_ports[i];
		enum sparx5_cal_bw bw;

		bw = sparx5_get_port_cal_speed(sparx5, portno);

		if (portno < sparx5->data->consts->n_ports_all)
			data->taxi_speeds[i] = sparx5_cal_speed_to_value(bw);
		else
			data->taxi_speeds[i] = 0;
	}

	/* Determine the different port types (10G, 5G, 2.5G, <= 1G) in the
	 * this taxi map.
	 */
	for (int i = 0; i < LAN969X_DSM_CAL_DEVS_PER_TAXI; i++) {
		u32 taxi_speed = data->taxi_speeds[i];
		enum lan969x_dsm_cal_dev dev;

		if (taxi_speed == 0)
			continue;

		required_bw += taxi_speed;

		dev = lan969x_dsm_cal_get_dev(taxi_speed);
		speed = &dev_speeds[dev];
		speed->devs[speed->n_devs++] = i;
		n_devs++;
	}

	if (required_bw > taxi_bw) {
		pr_err("Required bandwidth: %u is higher than total taxi bandwidth: %u",
		       required_bw, taxi_bw);
		return -EINVAL;
	}

	if (n_devs == 0) {
		data->schedule[0] = SPX5_DSM_CAL_MAX_DEVS_PER_TAXI;
		return 0;
	}

	for (cal_len = SPX5_DSM_CAL_LEN; ; cal_len--) {
		cal_len = lan969x_dsm_cal_find_len(dev_speeds, taxi_bw, n_devs,
						   cal_len);
		if (!cal_len)
			break;

		if (!lan969x_dsm_cal_place(dev_speeds, cal_len,
					   data->schedule)) {
			lan969x_dsm_cal_print(dev_speeds);
			return 0;
		}
	}

	dev_err(sparx5->dev,
		"Could not find a DSM calendar that fits the devices of taxi %u\n",
		taxi);

	return -EINVAL;
}
