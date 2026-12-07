/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ETHBRIDGE_PROTO_H
#define _ETHBRIDGE_PROTO_H

#include <linux/build_bug.h>
#include <linux/types.h>

/* Ethernet II EtherTypes (host byte order; use htons() on wire) */
#define ETH_P_EB_HIGH		0x88B5
#define ETH_P_EB_NORM		0x88B6
#define ETH_P_EB_CFG		0x88B7

/* Channel & payload limits */
#define EB_CH_SYSTEM		0xFF
#define EB_MAX_PAYLOAD_LEN	1494
#define EB_MAX_CTRL_BODY_LEN	1486
#define EB_MAX_BLOCK_DATA_LEN	1474

/* CtrlWord bitfield helpers */
#define EB_CTRL_ROLE_MASK	0xC000
#define EB_CTRL_ROLE_REQ	0x0000
#define EB_CTRL_ROLE_EVT	0x4000
#define EB_CTRL_ROLE_ACK	0x8000
#define EB_CTRL_ROLE_NACK	0xC000
#define EB_CTRL_NO_ACK		0x2000
#define EB_CTRL_WRITE		0x1000

/* Group 0x0: NODE */
#define EB_CTRL_NODE_DISCOVER	0x0001
#define EB_CTRL_NODE_INFO	0x0002
#define EB_CTRL_NODE_HEARTBEAT	0x1003
#define EB_CTRL_NODE_STATE_GET	0x0004
#define EB_CTRL_NODE_STATE_SET	0x1004
#define EB_CTRL_NODE_WDG_GET	0x0005
#define EB_CTRL_NODE_WDG_SET	0x1005
#define EB_CTRL_NODE_STATS_GET	0x0006
#define EB_CTRL_NODE_STATS_CLR	0x1006
#define EB_CTRL_NODE_SYNC_TRIG	0x1007

/* Group 0x1: CH */
#define EB_CTRL_CH_STATE_GET	0x0101
#define EB_CTRL_CH_STATE_SET	0x1101
#define EB_CTRL_CH_FLUSH	0x1102
#define EB_CTRL_CH_STATS_GET	0x0103
#define EB_CTRL_CH_STATS_CLR	0x1103

/* Group 0x2: CFG */
#define EB_CTRL_CFG_SETTING_GET	0x0201
#define EB_CTRL_CFG_SETTING_SET	0x1201
#define EB_CTRL_CFG_ACTION	0x1202
#define EB_CTRL_CFG_BLOCK_GET	0x0203
#define EB_CTRL_CFG_BLOCK_SET	0x1203

/* Asynchronous events (Role = 01) */
#define EB_EVT_NODE_BOOT	0x4001
#define EB_EVT_NODE_STATE	0x4004
#define EB_EVT_CH_STATE		0x4101
#define EB_EVT_CH_ALERT		0x4201
#define EB_EVT_CH_WATERMARK	0x4202

/* ACK/NACK StatusCode */
enum eb_status_code {
	EB_STATUS_OK		= 0x00,
	EB_ERR_BAD_FRAME	= 0x01,
	EB_ERR_UNKNOWN_CH	= 0x02,
	EB_ERR_UNSUPPORTED	= 0x03,
	EB_ERR_INVALID_ARG	= 0x04,
	EB_ERR_BUSY_STATE	= 0x05,
	EB_ERR_HW_IO		= 0x06,
	EB_ERR_TIMEOUT		= 0x07,
	EB_ERR_VERIFY_FAIL	= 0x08,
};

/* CAN payload flags */
#define EB_CAN_FLAG_EXT		BIT(0)
#define EB_CAN_FLAG_RTR		BIT(1)
#define EB_CAN_FLAG_FD		BIT(2)
#define EB_CAN_FLAG_BRS		BIT(3)

/* Outer L2 header immediately following the 14-byte Ethernet II header */
struct eb_l2_hdr {
	u8 ch_id;
	u8 reserved0;
	__le16 payload_len;
	__le16 reserved1;
} __packed;
static_assert(sizeof(struct eb_l2_hdr) == 6);

/* 0x88B7 control plane sub-header (8 bytes) */
struct eb_ctrl_hdr {
	__le16 ctrl_word;
	u8 status;
	u8 flags;
	__le32 seq;
} __packed;
static_assert(sizeof(struct eb_ctrl_hdr) == 8);

/* 0x88B6 CAN/FDCAN data plane sub-header (8 bytes) */
struct eb_can_hdr {
	__le32 id;
	u8 flags;
	u8 len;
	__le16 reserved;
} __packed;
static_assert(sizeof(struct eb_can_hdr) == 8);

/* CFG_BLOCK (0x0203 / 0x1203) sub-header (12 bytes) */
struct eb_cfg_block_hdr {
	u8 space;
	u8 mode;
	__le16 reserved;
	__le32 addr;
	__le32 len;
} __packed;
static_assert(sizeof(struct eb_cfg_block_hdr) == 12);

/* NODE_HEARTBEAT (0x1003) request / response bodies */
struct eb_hb_req {
	__le64 host_time_us;
} __packed;
static_assert(sizeof(struct eb_hb_req) == 8);

struct eb_hb_rsp {
	__le64 node_uptime_us;
	__le64 host_time_echo_us;
} __packed;
static_assert(sizeof(struct eb_hb_rsp) == 16);

/* NODE_DISCOVER (0x0001) response header & per-channel fixed prefix */
struct eb_discover_hdr {
	u8 ch_count;
	u8 node_state;
	__le16 reserved;
} __packed;
static_assert(sizeof(struct eb_discover_hdr) == 4);

struct eb_discover_ch_hdr {
	u8 ch_id;
	u8 ch_state;
	__le16 default_ethertype;
	__le16 cap_flags;
	u8 name_len;
} __packed;
static_assert(sizeof(struct eb_discover_ch_hdr) == 7);

/* NODE_INFO (0x0002) response fixed prefix (24 bytes) */
struct eb_node_info_hdr {
	u8 proto_major;
	u8 proto_minor;
	u8 fw_major;
	u8 fw_minor;
	__le16 fw_patch;
	u8 max_channels;
	u8 board_name_len;
	u8 uid[12];
	__le32 git_hash;
} __packed;
static_assert(sizeof(struct eb_node_info_hdr) == 24);

#endif /* _ETHBRIDGE_PROTO_H */
