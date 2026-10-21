/* SPDX-License-Identifier: GPL-2.0+ */
/* Copyright (C) 2025 Microchip Technology Inc.
 */

#ifndef __LAN9645X_NETLINK_QOS_H__
#define __LAN9645X_NETLINK_QOS_H__

#include "lan9645x_main.h"
#include "../../../ethernet/microchip/mchp_ui_qos.h"

int lan9645x_qos_chip_init(struct lan9645x *lan9645x);
void lan9645x_qos_chip_uninit(struct lan9645x *lan9645x);

#endif /* __LAN9645X_NETLINK_QOS_H__ */
