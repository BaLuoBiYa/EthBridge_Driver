// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge Linux kernel driver — module entry, L2 rx/tx, node lifecycle,
 * heartbeat and automatic reconnect.
 */

#include <linux/etherdevice.h>
#include <linux/if_ether.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <net/net_namespace.h>

#include "eb_internal.h"

LIST_HEAD(eb_nodes);
DEFINE_MUTEX(eb_nodes_lock);
static struct workqueue_struct *eb_wq;

static void eb_node_free_rcu(struct rcu_head *rcu)
{
	struct eb_node *node = container_of(rcu, struct eb_node, rcu);

	if (node->netdev)
		dev_put(node->netdev);
	kfree(node);
}

void eb_node_put(struct eb_node *node)
{
	if (node && refcount_dec_and_test(&node->refcnt))
		call_rcu(&node->rcu, eb_node_free_rcu);
}

struct eb_node *eb_node_get_by_mac(const u8 mac[ETH_ALEN])
{
	struct eb_node *node, *found = NULL;

	rcu_read_lock();
	list_for_each_entry_rcu(node, &eb_nodes, list) {
		if (ether_addr_equal(node->mac, mac) &&
		    refcount_inc_not_zero(&node->refcnt)) {
			found = node;
			break;
		}
	}
	rcu_read_unlock();

	return found;
}

static struct eb_node *eb_node_find_rcu(struct net_device *dev,
					const u8 mac[ETH_ALEN])
{
	struct eb_node *node;

	list_for_each_entry_rcu(node, &eb_nodes, list) {
		if (node->netdev == dev && ether_addr_equal(node->mac, mac))
			return node;
	}
	return NULL;
}

static enum eb_ch_type eb_parse_ch_type(const char *name)
{
	const char *colon = strrchr(name, ':');

	if (!colon)
		return EB_CH_TYPE_UNKNOWN;
	if (!strcmp(colon + 1, "rs485"))
		return EB_CH_TYPE_RS485;
	if (!strcmp(colon + 1, "can"))
		return EB_CH_TYPE_CAN;
	return EB_CH_TYPE_UNKNOWN;
}

static struct sk_buff *eb_alloc_tx_skb(struct eb_node *node, u16 ethertype,
				       u8 ch_id, size_t payload_len, gfp_t gfp)
{
	struct net_device *dev = node->netdev;
	struct sk_buff *skb;
	struct eb_l2_hdr *l2;
	size_t frame_len = sizeof(*l2) + payload_len;

	skb = alloc_skb(
		LL_RESERVED_SPACE(dev) + frame_len + dev->needed_tailroom, gfp);
	if (!skb)
		return NULL;

	skb_reserve(skb, LL_RESERVED_SPACE(dev));
	skb_reset_network_header(skb);

	l2 = skb_put(skb, sizeof(*l2));
	l2->ch_id = ch_id;
	l2->reserved0 = 0;
	l2->payload_len = cpu_to_le16((u16)payload_len);
	l2->reserved1 = 0;

	skb->dev = dev;
	skb->protocol = htons(ethertype);
	return skb;
}

static int eb_xmit_skb(struct eb_node *node, struct sk_buff *skb, u16 ethertype)
{
	struct net_device *dev = node->netdev;
	int ret;

	if (dev_hard_header(skb, dev, ethertype, node->mac, dev->dev_addr,
			    skb->len) < 0) {
		kfree_skb(skb);
		return -EINVAL;
	}

	ret = dev_queue_xmit(skb);
	return net_xmit_eval(ret);
}

int eb_tx_frame(struct eb_node *node, u16 ethertype, u8 ch_id,
		const void *payload, size_t payload_len, gfp_t gfp)
{
	struct sk_buff *skb;

	if (!node || !node->netdev || payload_len > EB_MAX_PAYLOAD_LEN)
		return -EINVAL;
	if (payload_len > 0 && !payload)
		return -EINVAL;
	if (!netif_running(node->netdev))
		return -ENETDOWN;

	skb = eb_alloc_tx_skb(node, ethertype, ch_id, payload_len, gfp);
	if (!skb)
		return -ENOMEM;

	if (payload_len > 0)
		skb_put_data(skb, payload, payload_len);

	return eb_xmit_skb(node, skb, ethertype);
}

int eb_tx_ctrl(struct eb_node *node, u8 ch_id, u16 ctrl_word, u32 seq,
	       const void *body, size_t body_len, gfp_t gfp)
{
	struct eb_ctrl_hdr *chdr;
	struct sk_buff *skb;

	if (!node || !node->netdev || body_len > EB_MAX_CTRL_BODY_LEN)
		return -EINVAL;
	if (body_len > 0 && !body)
		return -EINVAL;
	if (!netif_running(node->netdev))
		return -ENETDOWN;

	skb = eb_alloc_tx_skb(node, ETH_P_EB_CFG, ch_id,
			      sizeof(*chdr) + body_len, gfp);
	if (!skb)
		return -ENOMEM;

	chdr = skb_put(skb, sizeof(*chdr));
	chdr->ctrl_word = cpu_to_le16(ctrl_word);
	chdr->status = 0;
	chdr->flags = 0;
	chdr->seq = cpu_to_le32(seq);

	if (body_len > 0)
		skb_put_data(skb, body, body_len);

	return eb_xmit_skb(node, skb, ETH_P_EB_CFG);
}

static void eb_handle_evt(struct eb_node *node, u8 ch_id, u16 ctrl_word,
			  u8 severity, u32 seq, const u8 *body, size_t body_len)
{
	switch (ctrl_word) {
	case EB_EVT_NODE_BOOT:
		netdev_info(node->netdev,
			    "ethbridge: node %pM boot event (seq=%u)\n",
			    node->mac, seq);
		if (!READ_ONCE(node->detaching))
			mod_delayed_work(eb_wq, &node->hb_work, 0);
		break;
	case EB_EVT_NODE_STATE:
		if (body_len >= 3)
			netdev_info(
				node->netdev,
				"ethbridge: node %pM state %u -> %u (reason=%u, sev=%u)\n",
				node->mac, body[1], body[0], body[2], severity);
		break;
	case EB_EVT_CH_STATE:
		if (body_len >= 2)
			netdev_info(node->netdev,
				    "ethbridge: node %pM ch%u state %u -> %u\n",
				    node->mac, ch_id, body[1], body[0]);
		break;
	case EB_EVT_CH_ALERT:
		netdev_warn(
			node->netdev,
			"ethbridge: node %pM ch%u alert (sev=%u, len=%zu)\n",
			node->mac, ch_id, severity, body_len);
		break;
	default:
		netdev_dbg(node->netdev,
			   "ethbridge: node %pM evt 0x%04x ch%u (sev=%u)\n",
			   node->mac, ctrl_word, ch_id, severity);
		break;
	}
}

static int eb_rx_handler(struct sk_buff *skb, struct net_device *dev,
			 struct packet_type *pt, struct net_device *orig_dev)
{
	u16 ethertype = ntohs(pt->type);
	const struct ethhdr *eth;
	struct eb_l2_hdr l2;
	struct eb_node *node;
	u16 payload_len;

	if (ethertype == ETH_P_EB_CFG) {
		if (skb->pkt_type != PACKET_HOST &&
		    skb->pkt_type != PACKET_BROADCAST)
			goto drop;
	} else {
		if (skb->pkt_type != PACKET_HOST)
			goto drop;
	}

	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb)
		return NET_RX_DROP;

	if (!pskb_may_pull(skb, sizeof(l2)))
		goto drop;

	memcpy(&l2, skb->data, sizeof(l2));
	payload_len = le16_to_cpu(l2.payload_len);
	if (payload_len > EB_MAX_PAYLOAD_LEN ||
	    skb->len < sizeof(l2) + payload_len)
		goto drop;

	/* Strip Ethernet 60-byte hardware zero padding */
	if (pskb_trim(skb, sizeof(l2) + payload_len))
		goto drop;

	eth = eth_hdr(skb);

	rcu_read_lock();
	node = eb_node_find_rcu(dev, eth->h_source);
	if (!node || READ_ONCE(node->detaching)) {
		rcu_read_unlock();
		goto drop;
	}

	skb_pull(skb, sizeof(l2));

	if (ethertype == ETH_P_EB_CFG) {
		const struct eb_ctrl_hdr *chdr;
		u16 ctrl_word, role;
		u32 seq;
		const u8 *body;
		size_t body_len;

		if (skb->len < sizeof(*chdr) || skb_linearize(skb)) {
			rcu_read_unlock();
			goto drop;
		}

		chdr = (const struct eb_ctrl_hdr *)skb->data;
		ctrl_word = le16_to_cpu(chdr->ctrl_word);
		role = ctrl_word & EB_CTRL_ROLE_MASK;
		seq = le32_to_cpu(chdr->seq);
		body = skb->data + sizeof(*chdr);
		body_len = skb->len - sizeof(*chdr);

		if (role == EB_CTRL_ROLE_ACK || role == EB_CTRL_ROLE_NACK)
			eb_xfer_rx(node, l2.ch_id, ctrl_word, chdr->status, seq,
				   body, body_len);
		else if (role == EB_CTRL_ROLE_EVT)
			eb_handle_evt(node, l2.ch_id, ctrl_word, chdr->status,
				      seq, body, body_len);

		rcu_read_unlock();
		consume_skb(skb);
		return NET_RX_SUCCESS;
	}

	/* Data planes: 0x88B5 (HighPrio) and 0x88B6 (Normal) */
	if (l2.ch_id < node->num_channels) {
		struct eb_channel *ch = &node->channels[l2.ch_id];

		if (ch->type == EB_CH_TYPE_RS485) {
			eb_tty_rx(ch, skb);
			rcu_read_unlock();
			return NET_RX_SUCCESS;
		}
		if (ch->type == EB_CH_TYPE_CAN) {
			eb_can_rx(ch, skb);
			rcu_read_unlock();
			return NET_RX_SUCCESS;
		}
	}

	rcu_read_unlock();
	consume_skb(skb);
	return NET_RX_SUCCESS;

drop:
	kfree_skb(skb);
	return NET_RX_DROP;
}

static struct packet_type eb_pt_high __read_mostly = {
	.type = cpu_to_be16(ETH_P_EB_HIGH),
	.func = eb_rx_handler,
};

static struct packet_type eb_pt_norm __read_mostly = {
	.type = cpu_to_be16(ETH_P_EB_NORM),
	.func = eb_rx_handler,
};

static struct packet_type eb_pt_cfg __read_mostly = {
	.type = cpu_to_be16(ETH_P_EB_CFG),
	.func = eb_rx_handler,
};

static int eb_query_node_info(struct eb_node *node)
{
	struct eb_node_info_hdr hdr;
	size_t rsp_len = 0;
	u32 git_hash;
	u16 fw_patch;
	u8 *buf;
	int ret;

	buf = kmalloc(256, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = eb_xfer(node, EB_CH_SYSTEM, EB_CTRL_NODE_INFO, NULL, 0, buf, 256,
		      &rsp_len, 300, 3);
	if (ret)
		goto out;

	if (rsp_len < sizeof(hdr)) {
		ret = -EBADMSG;
		goto out;
	}

	memcpy(&hdr, buf, sizeof(hdr));
	fw_patch = le16_to_cpu(hdr.fw_patch);
	git_hash = le32_to_cpu(hdr.git_hash);

	mutex_lock(&node->cfg_lock);
	if (git_hash)
		snprintf(node->fw_ver, sizeof(node->fw_ver), "%u.%u.%u+%08x",
			 hdr.fw_major, hdr.fw_minor, fw_patch, git_hash);
	else
		snprintf(node->fw_ver, sizeof(node->fw_ver), "%u.%u.%u",
			 hdr.fw_major, hdr.fw_minor, fw_patch);
	mutex_unlock(&node->cfg_lock);

out:
	kfree(buf);
	return ret;
}

static int eb_query_node_discover(struct eb_node *node)
{
	struct eb_discover_hdr hdr;
	size_t rsp_len = 0;
	size_t off;
	u8 *buf;
	u8 i;
	int ret;

	buf = kmalloc(EB_MAX_CTRL_BODY_LEN, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = eb_xfer(node, EB_CH_SYSTEM, EB_CTRL_NODE_DISCOVER, NULL, 0, buf,
		      EB_MAX_CTRL_BODY_LEN, &rsp_len, 300, 3);
	if (ret)
		goto out;

	if (rsp_len < sizeof(hdr)) {
		ret = -EBADMSG;
		goto out;
	}

	memcpy(&hdr, buf, sizeof(hdr));
	node->num_channels = 0;

	off = sizeof(hdr);
	for (i = 0; i < hdr.ch_count; i++) {
		struct eb_discover_ch_hdr chdr;
		struct eb_channel *ch;
		size_t copy_len;

		if (off + sizeof(chdr) > rsp_len) {
			ret = -EBADMSG;
			goto out;
		}
		memcpy(&chdr, buf + off, sizeof(chdr));
		off += sizeof(chdr);

		if (off + chdr.name_len > rsp_len) {
			ret = -EBADMSG;
			goto out;
		}

		if (chdr.ch_id >= EB_MAX_CHANNELS) {
			netdev_warn(
				node->netdev,
				"ethbridge: node %pM ch_id %u >= max %u, skipping\n",
				node->mac, chdr.ch_id, EB_MAX_CHANNELS);
			off += chdr.name_len;
			continue;
		}

		ch = &node->channels[chdr.ch_id];
		ch->node = node;
		ch->ch_id = chdr.ch_id;
		copy_len = min_t(size_t, chdr.name_len, sizeof(ch->name) - 1);
		memcpy(ch->name, buf + off, copy_len);
		ch->name[copy_len] = '\0';
		ch->type = eb_parse_ch_type(ch->name);

		if (chdr.ch_id + 1 > node->num_channels)
			node->num_channels = chdr.ch_id + 1;

		off += chdr.name_len;
	}

out:
	kfree(buf);
	return ret;
}

static void eb_node_notify_channels(struct eb_node *node, bool reconnect)
{
	u8 i;

	for (i = 0; i < node->num_channels; i++) {
		struct eb_channel *ch = &node->channels[i];

		if (ch->type == EB_CH_TYPE_RS485) {
			if (reconnect)
				eb_tty_on_reconnect(ch);
			else
				eb_tty_on_offline(ch);
		} else if (ch->type == EB_CH_TYPE_CAN) {
			if (reconnect)
				eb_can_on_reconnect(ch);
			else
				eb_can_on_offline(ch);
		}
	}
}

static int eb_send_heartbeat_once(struct eb_node *node, u32 timeout_ms,
				  u64 *uptime_out, u32 *rtt_out)
{
	struct eb_hb_req req;
	struct eb_hb_rsp rsp;
	size_t rsp_len = 0;
	u64 now_us, echo_us;
	int ret;

	req.host_time_us = cpu_to_le64(ktime_to_us(ktime_get()));

	ret = eb_xfer(node, EB_CH_SYSTEM, EB_CTRL_NODE_HEARTBEAT, &req,
		      sizeof(req), &rsp, sizeof(rsp), &rsp_len, timeout_ms, 1);
	if (ret)
		return ret;
	if (rsp_len < sizeof(rsp))
		return -EBADMSG;

	now_us = ktime_to_us(ktime_get());
	echo_us = le64_to_cpu(rsp.host_time_echo_us);

	if (uptime_out)
		*uptime_out = le64_to_cpu(rsp.node_uptime_us);
	if (rtt_out)
		*rtt_out = (now_us >= echo_us) ? (u32)(now_us - echo_us) : 0;

	return 0;
}

static void eb_hb_work_fn(struct work_struct *work)
{
	struct eb_node *node =
		container_of(to_delayed_work(work), struct eb_node, hb_work);
	u64 uptime_us = 0;
	u32 rtt_us = 0;
	u32 timeout_ms;
	int ret;

	if (READ_ONCE(node->detaching))
		return;

	if (!netif_running(node->netdev) || !netif_carrier_ok(node->netdev)) {
		if (READ_ONCE(node->online)) {
			WRITE_ONCE(node->online, false);
			node->hb_miss_cnt = EB_HB_MISS_LIMIT;
			netdev_warn(node->netdev,
				    "ethbridge: node %pM offline (link down)\n",
				    node->mac);
			eb_node_notify_channels(node, false);
		}
		goto reschedule;
	}

	timeout_ms = min_t(u32, node->hb_interval_ms, 150);
	ret = eb_send_heartbeat_once(node, timeout_ms, &uptime_us, &rtt_us);
	if (!ret) {
		bool was_offline = !READ_ONCE(node->online);
		bool rebooted = (node->last_uptime_us != 0 &&
				 uptime_us < node->last_uptime_us);

		WRITE_ONCE(node->rtt_us, rtt_us);
		node->last_uptime_us = uptime_us;
		node->hb_miss_cnt = 0;
		WRITE_ONCE(node->online, true);

		if (was_offline || rebooted) {
			eb_query_node_info(node);
			netdev_info(
				node->netdev,
				"ethbridge: node %pM %s (fw %s, rtt %u us)\n",
				node->mac,
				rebooted ? "reconnected after reboot" :
					   "online",
				node->fw_ver, rtt_us);
			eb_node_notify_channels(node, true);
		}
	} else if (ret != -ENODEV) {
		node->hb_miss_cnt++;
		if (READ_ONCE(node->online) &&
		    node->hb_miss_cnt >= EB_HB_MISS_LIMIT) {
			WRITE_ONCE(node->online, false);
			netdev_warn(
				node->netdev,
				"ethbridge: node %pM offline (%u missed heartbeats)\n",
				node->mac, node->hb_miss_cnt);
			eb_node_notify_channels(node, false);
		}
	}

reschedule:
	if (!READ_ONCE(node->detaching))
		queue_delayed_work(eb_wq, &node->hb_work,
				   msecs_to_jiffies(node->hb_interval_ms));
}

static void eb_node_teardown(struct eb_node *node, bool rtnl_held)
{
	u8 i;

	eb_xfer_abort_all(node);
	cancel_delayed_work_sync(&node->hb_work);

	for (i = 0; i < node->num_channels; i++) {
		struct eb_channel *ch = &node->channels[i];

		if (ch->type == EB_CH_TYPE_RS485)
			eb_tty_detach_ch(ch);
		else if (ch->type == EB_CH_TYPE_CAN)
			eb_can_detach_ch(ch, rtnl_held);
	}

	netdev_info(node->netdev, "ethbridge: detached node %pM\n", node->mac);
	eb_node_put(node);
}

int eb_node_attach(int ifindex, const u8 mac[ETH_ALEN], u32 hb_interval_ms,
		   struct eb_node **out_node)
{
	struct net_device *dev;
	struct eb_node *node, *iter;
	u64 uptime_us = 0;
	u32 rtt_us = 0;
	u8 i;
	int ret;

	if (!is_valid_ether_addr(mac))
		return -EINVAL;

	if (!hb_interval_ms)
		hb_interval_ms = EB_DEFAULT_HB_MS;
	else if (hb_interval_ms < EB_MIN_HB_MS || hb_interval_ms > EB_MAX_HB_MS)
		return -EINVAL;

	dev = dev_get_by_index(&init_net, ifindex);
	if (!dev)
		return -ENODEV;

	if (!netif_running(dev)) {
		dev_put(dev);
		return -ENETDOWN;
	}

	node = kzalloc(sizeof(*node), GFP_KERNEL);
	if (!node) {
		dev_put(dev);
		return -ENOMEM;
	}

	refcount_set(&node->refcnt, 1);
	mutex_init(&node->cfg_lock);
	ether_addr_copy(node->mac, mac);
	node->netdev = dev;
	node->ifindex = dev->ifindex;
	node->hb_interval_ms = hb_interval_ms;
	INIT_DELAYED_WORK(&node->hb_work, eb_hb_work_fn);
	eb_xfer_node_init(node);

	mutex_lock(&eb_nodes_lock);
	list_for_each_entry(iter, &eb_nodes, list) {
		if (ether_addr_equal(iter->mac, mac)) {
			mutex_unlock(&eb_nodes_lock);
			eb_node_put(node);
			return -EEXIST;
		}
	}
	refcount_inc(&node->refcnt);
	list_add_tail_rcu(&node->list, &eb_nodes);
	mutex_unlock(&eb_nodes_lock);

	ret = eb_query_node_info(node);
	if (ret)
		goto err_detach;

	ret = eb_query_node_discover(node);
	if (ret)
		goto err_detach;

	/* Initial heartbeat registers our host MAC as firmware peer_mac */
	if (!eb_send_heartbeat_once(node, 300, &uptime_us, &rtt_us)) {
		node->last_uptime_us = uptime_us;
		WRITE_ONCE(node->rtt_us, rtt_us);
		WRITE_ONCE(node->online, true);
	}

	for (i = 0; i < node->num_channels; i++) {
		struct eb_channel *ch = &node->channels[i];

		if (ch->type == EB_CH_TYPE_RS485)
			ret = eb_tty_attach_ch(ch);
		else if (ch->type == EB_CH_TYPE_CAN)
			ret = eb_can_attach_ch(ch);
		else
			ret = 0;

		if (ret)
			goto err_detach;
	}

	queue_delayed_work(eb_wq, &node->hb_work,
			   msecs_to_jiffies(node->hb_interval_ms));

	netdev_info(
		dev,
		"ethbridge: attached node %pM (fw %s, %u channels, rtt %u us)\n",
		node->mac, node->fw_ver, node->num_channels, node->rtt_us);

	if (out_node)
		*out_node = node;
	else
		eb_node_put(node);

	return 0;

err_detach:
	mutex_lock(&eb_nodes_lock);
	if (!READ_ONCE(node->detaching)) {
		WRITE_ONCE(node->detaching, true);
		list_del_rcu(&node->list);
		mutex_unlock(&eb_nodes_lock);
		eb_node_teardown(node, false);
	} else {
		mutex_unlock(&eb_nodes_lock);
	}
	eb_node_put(node);
	return ret;
}

int eb_node_detach_by_mac(const u8 mac[ETH_ALEN])
{
	struct eb_node *node, *found = NULL;

	mutex_lock(&eb_nodes_lock);
	list_for_each_entry(node, &eb_nodes, list) {
		if (ether_addr_equal(node->mac, mac)) {
			WRITE_ONCE(node->detaching, true);
			list_del_rcu(&node->list);
			found = node;
			break;
		}
	}
	mutex_unlock(&eb_nodes_lock);

	if (!found)
		return -ENOENT;

	eb_node_teardown(found, false);
	return 0;
}

static int eb_netdev_event(struct notifier_block *nb, unsigned long event,
			   void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct eb_node *node, *tmp;
	LIST_HEAD(to_detach);

	switch (event) {
	case NETDEV_UP:
	case NETDEV_DOWN:
	case NETDEV_CHANGE:
		rcu_read_lock();
		list_for_each_entry_rcu(node, &eb_nodes, list) {
			if (node->netdev == dev && !READ_ONCE(node->detaching))
				mod_delayed_work(eb_wq, &node->hb_work, 0);
		}
		rcu_read_unlock();
		break;

	case NETDEV_UNREGISTER:
		mutex_lock(&eb_nodes_lock);
		list_for_each_entry_safe(node, tmp, &eb_nodes, list) {
			if (node->netdev == dev) {
				WRITE_ONCE(node->detaching, true);
				list_del_rcu(&node->list);
				list_add_tail(&node->detach_list, &to_detach);
			}
		}
		mutex_unlock(&eb_nodes_lock);

		if (!list_empty(&to_detach)) {
			list_for_each_entry_safe(node, tmp, &to_detach,
						 detach_list) {
				list_del(&node->detach_list);
				eb_node_teardown(node, true);
			}
			rcu_barrier();
		}
		break;

	default:
		break;
	}

	return NOTIFY_DONE;
}

static struct notifier_block eb_netdev_nb = {
	.notifier_call = eb_netdev_event,
};

static int __init eb_init(void)
{
	int ret;

	eb_wq = alloc_workqueue("ethbridge", 0, 0);
	if (!eb_wq)
		return -ENOMEM;

	ret = eb_tty_init();
	if (ret)
		goto err_wq;

	dev_add_pack(&eb_pt_high);
	dev_add_pack(&eb_pt_norm);
	dev_add_pack(&eb_pt_cfg);

	ret = register_netdevice_notifier(&eb_netdev_nb);
	if (ret)
		goto err_pack;

	ret = eb_genl_init();
	if (ret)
		goto err_nb;

	pr_info(EB_DRV_NAME ": loaded (version %s)\n", EB_DRV_VERSION);
	return 0;

err_nb:
	unregister_netdevice_notifier(&eb_netdev_nb);
err_pack:
	dev_remove_pack(&eb_pt_cfg);
	dev_remove_pack(&eb_pt_norm);
	dev_remove_pack(&eb_pt_high);
	synchronize_net();
	eb_tty_exit();
err_wq:
	destroy_workqueue(eb_wq);
	return ret;
}

static void __exit eb_exit(void)
{
	struct eb_node *node, *tmp;
	LIST_HEAD(to_detach);

	eb_genl_exit();
	unregister_netdevice_notifier(&eb_netdev_nb);

	dev_remove_pack(&eb_pt_cfg);
	dev_remove_pack(&eb_pt_norm);
	dev_remove_pack(&eb_pt_high);
	synchronize_net();

	mutex_lock(&eb_nodes_lock);
	list_for_each_entry_safe(node, tmp, &eb_nodes, list) {
		WRITE_ONCE(node->detaching, true);
		list_del_rcu(&node->list);
		list_add_tail(&node->detach_list, &to_detach);
	}
	mutex_unlock(&eb_nodes_lock);

	list_for_each_entry_safe(node, tmp, &to_detach, detach_list) {
		list_del(&node->detach_list);
		eb_node_teardown(node, false);
	}

	rcu_barrier();
	destroy_workqueue(eb_wq);
	eb_tty_exit();

	pr_info(EB_DRV_NAME ": unloaded\n");
}

module_init(eb_init);
module_exit(eb_exit);

MODULE_AUTHOR("EthBridge Contributors");
MODULE_DESCRIPTION("EthBridge L2 Ethernet Gateway Driver (0x88B5/B6/B7)");
MODULE_VERSION(EB_DRV_VERSION);
MODULE_LICENSE("GPL");
