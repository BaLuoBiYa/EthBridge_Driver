/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _EB_INTERNAL_H
#define _EB_INTERNAL_H

#include <linux/completion.h>
#include <linux/if_ether.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "ethbridge_proto.h"

#define EB_DRV_NAME			"ethbridge"
#define EB_DRV_VERSION			"0.1.0"

#define EB_MAX_CHANNELS			16
#define EB_PENDING_SLOTS		8

#define EB_DEFAULT_HB_MS		200
#define EB_MIN_HB_MS			50
#define EB_MAX_HB_MS			10000
#define EB_HB_MISS_LIMIT		5

#define EB_DEFAULT_XFER_TIMEOUT_MS	200
#define EB_DEFAULT_XFER_RETRIES		3
#define EB_MAX_XFER_TIMEOUT_MS		60000
#define EB_MAX_XFER_RETRIES		10

#define EB_MAX_NAME_LEN			32
#define EB_FW_VER_LEN			32

struct eb_node;

enum eb_ch_type {
	EB_CH_TYPE_UNKNOWN = 0,
	EB_CH_TYPE_RS485,
	EB_CH_TYPE_CAN,
};

struct eb_channel {
	struct eb_node *node;
	u8 ch_id;
	enum eb_ch_type type;
	char name[EB_MAX_NAME_LEN];
	char devname[EB_MAX_NAME_LEN];
	void *priv;
};

struct eb_pending {
	bool in_use;
	bool completed;
	bool aborted;
	u32 seq;
	u8 ch_id;
	u16 req_ctrl;
	u8 rsp_status;
	u8 *rsp_buf;
	size_t rsp_cap;
	size_t rsp_len;
	struct completion done;
};

struct eb_node {
	struct list_head list;
	struct list_head detach_list;
	struct rcu_head rcu;
	refcount_t refcnt;

	u8 mac[ETH_ALEN];
	struct net_device *netdev;
	int ifindex;

	/* Lock order: rtnl_lock -> node->cfg_lock */
	struct mutex cfg_lock;

	/* Heartbeat & link state */
	bool online;
	bool detaching;
	u32 hb_interval_ms;
	u32 hb_miss_cnt;
	u32 rtt_us;
	u64 last_uptime_us;
	struct delayed_work hb_work;

	char fw_ver[EB_FW_VER_LEN];

	/* Discovered channels */
	u8 num_channels;
	struct eb_channel channels[EB_MAX_CHANNELS];

	/* Control-plane transaction engine */
	spinlock_t pending_lock;
	u32 next_seq;
	struct eb_pending pending[EB_PENDING_SLOTS];
};

/* eb_main.c */
extern struct list_head eb_nodes;
extern struct mutex eb_nodes_lock;

struct eb_node *eb_node_get_by_mac(const u8 mac[ETH_ALEN]);
void eb_node_put(struct eb_node *node);
int eb_node_attach(int ifindex, const u8 mac[ETH_ALEN], u32 hb_interval_ms,
		   struct eb_node **out_node);
int eb_node_detach_by_mac(const u8 mac[ETH_ALEN]);

int eb_tx_frame(struct eb_node *node, u16 ethertype, u8 ch_id,
		const void *payload, size_t payload_len, gfp_t gfp);
int eb_tx_ctrl(struct eb_node *node, u8 ch_id, u16 ctrl_word, u32 seq,
	       const void *body, size_t body_len, gfp_t gfp);

/* eb_xfer.c */
void eb_xfer_node_init(struct eb_node *node);
void eb_xfer_abort_all(struct eb_node *node);
void eb_xfer_rx(struct eb_node *node, u8 ch_id, u16 ctrl_word, u8 status,
		u32 seq, const void *body, size_t body_len);
int eb_xfer_status_to_errno(u8 status);
int eb_xfer_raw(struct eb_node *node, u8 ch_id, u16 ctrl_word,
		const void *req_body, size_t req_len,
		void *rsp_buf, size_t rsp_cap, size_t *rsp_len_out,
		u8 *status_out, u32 timeout_ms, u8 retries, bool no_ack);
int eb_xfer(struct eb_node *node, u8 ch_id, u16 ctrl_word,
	    const void *req_body, size_t req_len,
	    void *rsp_buf, size_t rsp_cap, size_t *rsp_len_out,
	    u32 timeout_ms, u8 retries);

/* eb_genl.c */
int eb_genl_init(void);
void eb_genl_exit(void);

/* eb_tty.c */
int eb_tty_init(void);
void eb_tty_exit(void);
int eb_tty_attach_ch(struct eb_channel *ch);
void eb_tty_detach_ch(struct eb_channel *ch);
void eb_tty_rx(struct eb_channel *ch, struct sk_buff *skb);
void eb_tty_on_offline(struct eb_channel *ch);
void eb_tty_on_reconnect(struct eb_channel *ch);

/* eb_can.c */
int eb_can_init(void);
void eb_can_exit(void);
int eb_can_attach_ch(struct eb_channel *ch);
void eb_can_detach_ch(struct eb_channel *ch, bool rtnl_held);
void eb_can_rx(struct eb_channel *ch, struct sk_buff *skb);
void eb_can_on_offline(struct eb_channel *ch);
void eb_can_on_reconnect(struct eb_channel *ch);

/* eb_json.c */
int eb_json_fmt_rs485(char *buf, size_t len, u32 baud_rate, u8 data_bits,
		      const char *parity, u8 stop_bits);

#endif /* _EB_INTERNAL_H */
