// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge Linux kernel driver — module entry, L2 rx/tx, node lifecycle.
 */

#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>

#include "eb_internal.h"

static int __init eb_init(void)
{
	int ret;

	ret = eb_tty_init();
	if (ret)
		return ret;

	ret = eb_can_init();
	if (ret)
		goto err_tty;

	ret = eb_genl_init();
	if (ret)
		goto err_can;

	pr_info(EB_DRV_NAME ": loaded (version %s)\n", EB_DRV_VERSION);
	return 0;

err_can:
	eb_can_exit();
err_tty:
	eb_tty_exit();
	return ret;
}

static void __exit eb_exit(void)
{
	eb_genl_exit();
	eb_can_exit();
	eb_tty_exit();
	pr_info(EB_DRV_NAME ": unloaded\n");
}

module_init(eb_init);
module_exit(eb_exit);

MODULE_AUTHOR("EthBridge Contributors");
MODULE_DESCRIPTION("EthBridge L2 Ethernet Gateway Driver (0x88B5/B6/B7)");
MODULE_VERSION(EB_DRV_VERSION);
MODULE_LICENSE("GPL");
