/* SPDX-License-Identifier: GPL-2.0 */
/* Copyright (C) 2026 Microchip Technology Inc.
 */

#ifndef _LAN9645X_MAC_DEBUGFS_H_
#define _LAN9645X_MAC_DEBUGFS_H_

#include "mact_debugfs.h"

struct lan9645x;

#if IS_ENABLED(CONFIG_DEBUG_FS)
void lan9645x_mac_debugfs_init(struct lan9645x *lan9645x);
#else
static inline void lan9645x_mac_debugfs_init(struct lan9645x *lan9645x) { }
#endif

#endif /* _LAN9645X_MAC_DEBUGFS_H_ */
