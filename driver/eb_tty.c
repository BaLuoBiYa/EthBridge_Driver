// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge RS-485 -> tty_driver / tty_port bridge.
 */

#include <linux/kernel.h>

#include "eb_internal.h"

int eb_tty_init(void)
{
	return 0;
}

void eb_tty_exit(void)
{
}

int eb_tty_attach_ch(struct eb_channel *ch)
{
	return 0;
}

void eb_tty_detach_ch(struct eb_channel *ch)
{
}

void eb_tty_rx(struct eb_channel *ch, struct sk_buff *skb)
{
	consume_skb(skb);
}

void eb_tty_on_offline(struct eb_channel *ch)
{
}

void eb_tty_on_reconnect(struct eb_channel *ch)
{
}
