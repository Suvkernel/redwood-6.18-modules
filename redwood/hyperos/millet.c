// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Vinicius Sebold <vinisebold@gmail.com>
 *
 * Xiaomi Millet Netlink Kernel Module for Linux 6.18 (POCO X5 Pro 5G / redwood)
 *
 * Serves Netlink protocols 30 and 31 (ro.millet.netlink) used by HyperOS 4
 * daemons (millet_monitor, millet_binder, millet_pkg, millet_sig, and libmillet_comm.so).
 *
 * Prevents socket(AF_NETLINK, SOCK_RAW, 30/31) from failing with -EPROTONOSUPPORT,
 * enabling Xiaomi's native background freeze and app monitoring daemon to operate.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/netlink.h>
#include <linux/skbuff.h>
#include <net/sock.h>
#include <net/net_namespace.h>

#include "millet.h"

#define DRIVER_NAME "millet"

/*
 * qcacld's wlan driver opens its "cesium" diag socket on protocol 30 when Wi-Fi
 * starts and only logs an error if that is taken. Set proto30=0 (and
 * ro.millet.netlink=31 in the ROM) to leave 30 to the wlan driver.
 */
static bool proto30 = true;
module_param(proto30, bool, 0444);
MODULE_PARM_DESC(proto30, "Also register netlink protocol 30 (31 is always registered)");

static struct sock *millet_nl_sock_30;
static struct sock *millet_nl_sock_31;

/* Track registered userspace listener PIDs */
static u32 millet_listener_pids[MILLET_MSG_TYPE_MAX];
static DEFINE_MUTEX(millet_lock);

static void millet_nl_recv_msg(struct sk_buff *skb)
{
	struct nlmsghdr *nlh;
	struct millet_hdr *mhdr;
	u32 sender_pid;
	u32 payload_len;

	if (!skb || skb->len < NLMSG_HDRLEN)
		return;

	nlh = nlmsg_hdr(skb);
	if (!nlh || skb->len < nlh->nlmsg_len)
		return;

	sender_pid = nlh->nlmsg_pid;
	payload_len = nlmsg_len(nlh);

	if (payload_len >= sizeof(struct millet_hdr)) {
		mhdr = (struct millet_hdr *)nlmsg_data(nlh);
		pr_debug("millet: received msg type %u, mod %u, len %u from pid %u\n",
			mhdr->msg_type, mhdr->mod_type, mhdr->len, sender_pid);

		if (mhdr->mod_type < MILLET_MSG_TYPE_MAX) {
			mutex_lock(&millet_lock);
			millet_listener_pids[mhdr->mod_type] = sender_pid;
			mutex_unlock(&millet_lock);
		}
	} else {
		pr_debug("millet: received raw netlink packet len %u from pid %u\n",
			payload_len, sender_pid);
	}
}

static int __init millet_init(void)
{
	struct netlink_kernel_cfg cfg = {
		.input = millet_nl_recv_msg,
	};

	if (proto30) {
		millet_nl_sock_30 = netlink_kernel_create(&init_net, NETLINK_MILLET_30, &cfg);
		if (!millet_nl_sock_30)
			pr_warn("millet: netlink protocol %d is taken\n", NETLINK_MILLET_30);
	}

	millet_nl_sock_31 = netlink_kernel_create(&init_net, NETLINK_MILLET_31, &cfg);
	if (!millet_nl_sock_31)
		pr_warn("millet: netlink protocol %d is taken\n", NETLINK_MILLET_31);

	if (!millet_nl_sock_30 && !millet_nl_sock_31) {
		pr_err("millet: no netlink protocol registered\n");
		return -ENODEV;
	}

	return 0;
}

static void __exit millet_exit(void)
{
	if (millet_nl_sock_30) {
		netlink_kernel_release(millet_nl_sock_30);
		millet_nl_sock_30 = NULL;
	}

	if (millet_nl_sock_31) {
		netlink_kernel_release(millet_nl_sock_31);
		millet_nl_sock_31 = NULL;
	}
}

module_init(millet_init);
module_exit(millet_exit);

MODULE_DESCRIPTION("Xiaomi Millet Netlink Protocol Driver for Linux 6.18 (Redwood)");
MODULE_AUTHOR("Vinicius Sebold <vinisebold@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0.0");
