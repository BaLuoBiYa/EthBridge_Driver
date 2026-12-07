// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge Generic Netlink family ("ethbridge").
 */

#include <linux/kernel.h>
#include <uapi/linux/ethbridge.h>

#include "eb_internal.h"

int eb_genl_init(void)
{
	return 0;
}

void eb_genl_exit(void)
{
}
