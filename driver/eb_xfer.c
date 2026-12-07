// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge control-plane transaction engine (seq, pending table, retries).
 */

#include <linux/errno.h>

#include "eb_internal.h"

int eb_xfer_status_to_errno(u8 status)
{
	switch (status) {
	case EB_STATUS_OK:
		return 0;
	case EB_ERR_BAD_FRAME:
		return -EBADMSG;
	case EB_ERR_UNKNOWN_CH:
		return -ENODEV;
	case EB_ERR_UNSUPPORTED:
		return -EOPNOTSUPP;
	case EB_ERR_INVALID_ARG:
		return -EINVAL;
	case EB_ERR_BUSY_STATE:
		return -EBUSY;
	case EB_ERR_HW_IO:
		return -EIO;
	case EB_ERR_TIMEOUT:
		return -ETIMEDOUT;
	case EB_ERR_VERIFY_FAIL:
		return -EBADMSG;
	default:
		return -EPROTO;
	}
}
