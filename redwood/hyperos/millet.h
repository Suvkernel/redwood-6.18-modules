/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2026 Vinicius Sebold <vinisebold@gmail.com>
 *
 * Xiaomi Millet Netlink Interface Module for Linux 6.18 (Redwood)
 * Implements Netlink families 30 & 31 for HyperOS 4 millet_monitor.
 */

#ifndef _LINUX_MILLET_H_
#define _LINUX_MILLET_H_

#include <linux/types.h>

#define NETLINK_MILLET_30 30
#define NETLINK_MILLET_31 31

enum millet_msg_type {
	MILLET_MSG_TYPE_HANDSHAKE = 0,
	MILLET_MSG_TYPE_BINDER    = 1,
	MILLET_MSG_TYPE_PKG       = 2,
	MILLET_MSG_TYPE_SIG       = 3,
	MILLET_MSG_TYPE_LOOPBACK  = 4,
	MILLET_MSG_TYPE_MAX       = 7,
};

struct millet_hdr {
	__u32 msg_type;
	__u32 mod_type;
	__u32 len;
	__u32 seq;
};

#endif /* _LINUX_MILLET_H_ */
