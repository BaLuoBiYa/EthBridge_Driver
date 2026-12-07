/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_ETHBRIDGE_H
#define _UAPI_LINUX_ETHBRIDGE_H

#define EB_GENL_NAME		"ethbridge"
#define EB_GENL_VERSION		1

enum eb_genl_cmd {
	EB_CMD_UNSPEC = 0,
	EB_CMD_ATTACH,
	EB_CMD_DETACH,
	EB_CMD_LIST,
	EB_CMD_XFER,

	__EB_CMD_MAX,
};
#define EB_CMD_MAX		(__EB_CMD_MAX - 1)

enum eb_genl_attr {
	EB_ATTR_UNSPEC = 0,
	EB_ATTR_IFINDEX,	/* u32: host network interface ifindex */
	EB_ATTR_MAC,		/* binary[6]: gateway node MAC address */
	EB_ATTR_HB_INTERVAL_MS,	/* u32: heartbeat interval in ms (optional) */
	EB_ATTR_LINK,		/* u8: link/online state */
	EB_ATTR_FW_VER,		/* string: firmware version */
	EB_ATTR_RTT_US,		/* u32: last measured RTT in microseconds */
	EB_ATTR_CHANNELS,	/* nested array of eb_genl_ch_attr */

	/* EB_CMD_XFER attributes */
	EB_ATTR_CH_ID,		/* u8: target channel ID (0..N-1 or 0xFF) */
	EB_ATTR_CTRL,		/* u16: protocol CtrlWord */
	EB_ATTR_BODY,		/* binary: request body (0..1486 bytes) */
	EB_ATTR_TIMEOUT_MS,	/* u32: per-attempt timeout in ms (optional) */
	EB_ATTR_RETRIES,	/* u8: retry count (optional) */
	EB_ATTR_NO_ACK,		/* flag: fire-and-forget (NoAck) */
	EB_ATTR_STATUS,		/* u8: raw protocol StatusCode from ACK/NACK */
	EB_ATTR_RSP_BODY,	/* binary: raw response body */

	__EB_ATTR_MAX,
};
#define EB_ATTR_MAX		(__EB_ATTR_MAX - 1)

enum eb_genl_ch_attr {
	EB_CH_ATTR_UNSPEC = 0,
	EB_CH_ATTR_ID,		/* u8: channel ID */
	EB_CH_ATTR_NAME,	/* string: firmware channel name e.g. "usart1:rs485" */
	EB_CH_ATTR_DEVNAME,	/* string: Linux device name e.g. "ttyEB0" / "ebcan0" */

	__EB_CH_ATTR_MAX,
};
#define EB_CH_ATTR_MAX		(__EB_CH_ATTR_MAX - 1)

#endif /* _UAPI_LINUX_ETHBRIDGE_H */
