// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge minimal write-only snprintf JSON generator for CFG_SETTING.
 */

#include <linux/errno.h>
#include <linux/kernel.h>

#include "eb_internal.h"

int eb_json_fmt_rs485(char *buf, size_t len, u32 baud_rate, u8 data_bits,
		      const char *parity, u8 stop_bits)
{
	int n;

	if (!buf || !len || !parity)
		return -EINVAL;

	n = snprintf(buf, len,
		     "{\"baud_rate\":%u,\"data_bits\":%u,\"parity\":\"%s\",\"stop_bits\":%u}",
		     baud_rate, data_bits, parity, stop_bits);
	if (n < 0 || (size_t)n >= len)
		return -ENOSPC;

	return n;
}
