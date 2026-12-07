// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge CAN/FDCAN -> SocketCAN candev bridge.
 */

#include <linux/kernel.h>

#include "eb_internal.h"

int eb_can_init(void)
{
	return 0;
}

void eb_can_exit(void)
{
}

int eb_can_attach_ch(struct eb_channel *ch)
{
	return 0;
}

void eb_can_detach_ch(struct eb_channel *ch, bool rtnl_held)
{
}

void eb_can_rx(struct eb_channel *ch, struct sk_buff *skb)
{
	consume_skb(skb);
}

void eb_can_on_offline(struct eb_channel *ch)
{
}

void eb_can_on_reconnect(struct eb_channel *ch)
{
}
