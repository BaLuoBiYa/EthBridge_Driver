// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge CAN/FDCAN -> SocketCAN candev bridge (ebcan*).
 */

#include <linux/can.h>
#include <linux/can/dev.h>
#include <linux/can/length.h>
#include <linux/can/skb.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/etherdevice.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/skbuff.h>
#include <linux/string.h>
#include <linux/version.h>

#include "eb_internal.h"

#define EB_CAN_JSON_BUF_SIZE		192
#define EB_CAN_RTNL_XFER_TIMEOUT_MS	100
#define EB_CAN_RTNL_XFER_RETRIES	1
#define EB_CAN_DEFAULT_BITRATE		1000000
#define EB_CAN_MAX_BITRATE		8000000

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 19, 0)
#define eb_can_fd_dbt(cpriv)			(&(cpriv)->fd.data_bittiming)
#define eb_can_fd_bitrate_const(cpriv)		((cpriv)->fd.data_bitrate_const)
#define eb_can_fd_bitrate_const_cnt(cpriv)	((cpriv)->fd.data_bitrate_const_cnt)
#else
#define eb_can_fd_dbt(cpriv)			(&(cpriv)->data_bittiming)
#define eb_can_fd_bitrate_const(cpriv)		((cpriv)->data_bitrate_const)
#define eb_can_fd_bitrate_const_cnt(cpriv)	((cpriv)->data_bitrate_const_cnt)
#endif

static const u32 eb_can_bitrate_const[] = {
	10000, 20000, 50000, 83333, 100000, 125000, 250000, 500000, 800000,
	1000000,
};

static const u32 eb_can_data_bitrate_const[] = {
	500000, 1000000, 2000000, 4000000, 5000000, 8000000,
};

static const char eb_can_bus_recover_json[] = "{\"cmd\":\"bus_recover\"}";

struct eb_can_priv {
	struct can_priv can; /* must be first */

	struct eb_node *node;
	struct net_device *dev;
	u8 mac[ETH_ALEN];
	u8 ch_id;
	bool disconnected;
	char ch_name[EB_MAX_NAME_LEN];

	/* Protected by node->cfg_lock */
	bool is_up;
};

static ssize_t mac_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct eb_can_priv *priv = netdev_priv(to_net_dev(dev));

	return sysfs_emit(buf, "%pM\n", priv->mac);
}
static DEVICE_ATTR_RO(mac);

static ssize_t ch_id_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct eb_can_priv *priv = netdev_priv(to_net_dev(dev));

	return sysfs_emit(buf, "%u\n", priv->ch_id);
}
static DEVICE_ATTR_RO(ch_id);

static ssize_t ch_name_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct eb_can_priv *priv = netdev_priv(to_net_dev(dev));

	return sysfs_emit(buf, "%s\n", priv->ch_name);
}
static DEVICE_ATTR_RO(ch_name);

static struct attribute *eb_can_attrs[] = {
	&dev_attr_mac.attr,
	&dev_attr_ch_id.attr,
	&dev_attr_ch_name.attr,
	NULL,
};

static const struct attribute_group eb_can_attr_group = {
	.attrs = eb_can_attrs,
};

static int eb_can_send_cfg(struct eb_can_priv *priv, u32 timeout_ms, u8 retries)
{
	u32 bitrate = priv->can.bittiming.bitrate;
	bool fd = !!(priv->can.ctrlmode & CAN_CTRLMODE_FD);
	u32 dbr = fd ? eb_can_fd_dbt(&priv->can)->bitrate : 0;
	bool brs = fd && dbr > 0;
	bool listen_only = !!(priv->can.ctrlmode & CAN_CTRLMODE_LISTENONLY);
	bool auto_retransmit = !(priv->can.ctrlmode & CAN_CTRLMODE_ONE_SHOT);
	char dbr_str[32] = "";
	char json[EB_CAN_JSON_BUF_SIZE];
	int n;

	if (brs)
		snprintf(dbr_str, sizeof(dbr_str), ",\"data_bitrate\":%u", dbr);

	n = snprintf(
		json, sizeof(json),
		"{\"bitrate\":%u,\"fd\":%s,\"brs\":%s%s,\"tdc\":true,\"listen_only\":%s,\"auto_retransmit\":%s}",
		bitrate, fd ? "true" : "false", brs ? "true" : "false", dbr_str,
		listen_only ? "true" : "false",
		auto_retransmit ? "true" : "false");
	if (n < 0 || (size_t)n >= sizeof(json))
		return -ENOSPC;

	return eb_xfer(priv->node, priv->ch_id, EB_CTRL_CFG_SETTING_SET, json,
		       (size_t)n, NULL, 0, NULL, timeout_ms, retries);
}

static int eb_can_set_mode(struct net_device *dev, enum can_mode mode)
{
	struct eb_can_priv *priv = netdev_priv(dev);
	int ret;

	switch (mode) {
	case CAN_MODE_START:
		if (READ_ONCE(priv->disconnected))
			return -ENODEV;
		if (!READ_ONCE(priv->node->online))
			return -ENETDOWN;

		ret = eb_xfer(priv->node, priv->ch_id, EB_CTRL_CFG_ACTION,
			      eb_can_bus_recover_json,
			      sizeof(eb_can_bus_recover_json) - 1, NULL, 0,
			      NULL, EB_CAN_RTNL_XFER_TIMEOUT_MS,
			      EB_CAN_RTNL_XFER_RETRIES);
		if (ret)
			return ret;

		priv->can.state = CAN_STATE_ERROR_ACTIVE;
		netif_wake_queue(dev);
		return 0;

	default:
		return -EOPNOTSUPP;
	}
}

static int eb_can_open(struct net_device *dev)
{
	struct eb_can_priv *priv = netdev_priv(dev);
	int ret;

	if (READ_ONCE(priv->disconnected))
		return -ENODEV;

	ret = open_candev(dev);
	if (ret)
		return ret;

	mutex_lock(&priv->node->cfg_lock);
	if (READ_ONCE(priv->node->online)) {
		ret = eb_can_send_cfg(priv, EB_CAN_RTNL_XFER_TIMEOUT_MS,
				      EB_CAN_RTNL_XFER_RETRIES);
		if (ret) {
			mutex_unlock(&priv->node->cfg_lock);
			close_candev(dev);
			return ret;
		}
	}
	priv->is_up = true;
	mutex_unlock(&priv->node->cfg_lock);

	priv->can.state = CAN_STATE_ERROR_ACTIVE;
	if (READ_ONCE(priv->node->online))
		netif_carrier_on(dev);
	else
		netif_carrier_off(dev);
	netif_start_queue(dev);

	return 0;
}

static int eb_can_stop(struct net_device *dev)
{
	struct eb_can_priv *priv = netdev_priv(dev);

	netif_stop_queue(dev);

	mutex_lock(&priv->node->cfg_lock);
	priv->is_up = false;
	mutex_unlock(&priv->node->cfg_lock);

	priv->can.state = CAN_STATE_STOPPED;
	close_candev(dev);

	return 0;
}

static netdev_tx_t eb_can_start_xmit(struct sk_buff *skb,
				     struct net_device *dev)
{
	struct eb_can_priv *priv = netdev_priv(dev);
	u8 buf[sizeof(struct eb_can_hdr) + CANFD_MAX_DLEN];
	struct eb_can_hdr *hdr = (struct eb_can_hdr *)buf;
	const struct canfd_frame *cfd = (const struct canfd_frame *)skb->data;
	bool is_fd = can_is_canfd_skb(skb);
	u8 flags = 0;
	u8 data_len;
	size_t payload_len;
	int ret;

	if (can_dev_dropped_skb(dev, skb))
		return NETDEV_TX_OK;

	if (READ_ONCE(priv->disconnected) || !READ_ONCE(priv->node->online)) {
		dev->stats.tx_dropped++;
		kfree_skb(skb);
		return NETDEV_TX_OK;
	}

	if (cfd->can_id & CAN_EFF_FLAG) {
		hdr->id = cpu_to_le32(cfd->can_id & CAN_EFF_MASK);
		flags |= EB_CAN_FLAG_EXT;
	} else {
		hdr->id = cpu_to_le32(cfd->can_id & CAN_SFF_MASK);
	}

	if (is_fd) {
		flags |= EB_CAN_FLAG_FD;
		if (cfd->flags & CANFD_BRS)
			flags |= EB_CAN_FLAG_BRS;
		data_len = min_t(u8, cfd->len, CANFD_MAX_DLEN);
		hdr->len = data_len;
		if (data_len > 0)
			memcpy(buf + sizeof(*hdr), cfd->data, data_len);
		payload_len = sizeof(*hdr) + data_len;
	} else {
		data_len = min_t(u8, cfd->len, CAN_MAX_DLEN);
		hdr->len = data_len;
		if (cfd->can_id & CAN_RTR_FLAG) {
			flags |= EB_CAN_FLAG_RTR;
			payload_len = sizeof(*hdr);
		} else {
			if (data_len > 0)
				memcpy(buf + sizeof(*hdr), cfd->data, data_len);
			payload_len = sizeof(*hdr) + data_len;
		}
	}

	hdr->flags = flags;
	hdr->reserved = 0;

	ret = eb_tx_frame(priv->node, ETH_P_EB_NORM, priv->ch_id, buf,
			  payload_len, GFP_ATOMIC);
	if (ret < 0) {
		dev->stats.tx_dropped++;
		kfree_skb(skb);
		return NETDEV_TX_OK;
	}

	dev->stats.tx_packets++;
	if (!(flags & EB_CAN_FLAG_RTR))
		dev->stats.tx_bytes += data_len;

	consume_skb(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops eb_can_netdev_ops = {
	.ndo_open = eb_can_open,
	.ndo_stop = eb_can_stop,
	.ndo_start_xmit = eb_can_start_xmit,
};

int eb_can_attach_ch(struct eb_channel *ch)
{
	struct net_device *dev;
	struct eb_can_priv *priv;
	int ret;

	/* echo_skb_max = 0: rely on SocketCAN core local loopback (no IFF_ECHO) */
	dev = alloc_candev(sizeof(*priv), 0);
	if (!dev)
		return -ENOMEM;

	strscpy(dev->name, "ebcan%d", sizeof(dev->name));
	dev->flags &= ~IFF_ECHO;
	dev->netdev_ops = &eb_can_netdev_ops;
	SET_NETDEV_DEV(dev, &ch->node->netdev->dev);
	dev->sysfs_groups[0] = &eb_can_attr_group;

	priv = netdev_priv(dev);
	priv->node = ch->node;
	refcount_inc(&priv->node->refcnt);
	priv->dev = dev;
	ether_addr_copy(priv->mac, ch->node->mac);
	priv->ch_id = ch->ch_id;
	strscpy(priv->ch_name, ch->name, sizeof(priv->ch_name));

	priv->can.bitrate_const = eb_can_bitrate_const;
	priv->can.bitrate_const_cnt = ARRAY_SIZE(eb_can_bitrate_const);
	eb_can_fd_bitrate_const(&priv->can) = eb_can_data_bitrate_const;
	eb_can_fd_bitrate_const_cnt(&priv->can) =
		ARRAY_SIZE(eb_can_data_bitrate_const);
	priv->can.bitrate_max = EB_CAN_MAX_BITRATE;
	priv->can.bittiming.bitrate = EB_CAN_DEFAULT_BITRATE;
	priv->can.ctrlmode_supported = CAN_CTRLMODE_FD |
				       CAN_CTRLMODE_LISTENONLY |
				       CAN_CTRLMODE_ONE_SHOT;
	priv->can.do_set_mode = eb_can_set_mode;

	ret = register_candev(dev);
	if (ret) {
		eb_node_put(priv->node);
		free_candev(dev);
		return ret;
	}

	if (READ_ONCE(ch->node->online))
		netif_carrier_on(dev);
	else
		netif_carrier_off(dev);

	strscpy(ch->devname, dev->name, sizeof(ch->devname));
	WRITE_ONCE(ch->priv, priv);

	netdev_info(ch->node->netdev,
		    "ethbridge: node %pM ch%u (%s) -> %s\n", ch->node->mac,
		    ch->ch_id, ch->name, ch->devname);
	return 0;
}

void eb_can_detach_ch(struct eb_channel *ch, bool rtnl_held)
{
	struct eb_can_priv *priv = READ_ONCE(ch->priv);
	struct net_device *dev;
	struct eb_node *node;

	if (!priv)
		return;

	dev = priv->dev;
	node = priv->node;
	WRITE_ONCE(priv->disconnected, true);
	WRITE_ONCE(ch->priv, NULL);
	ch->devname[0] = '\0';

	/* Wait for any in-flight softirq eb_can_rx() to finish using priv */
	synchronize_rcu();

	if (rtnl_held)
		unregister_netdevice(dev);
	else
		unregister_candev(dev);

	/*
	 * Release node ref immediately (before rtnl_unlock/netdev_run_todo) so
	 * NETDEV_UNREGISTER on the parent Ethernet device does not deadlock
	 * waiting for dev_put(node->netdev).
	 */
	priv->node = NULL;
	eb_node_put(node);
	free_candev(dev);
}

void eb_can_rx(struct eb_channel *ch, struct sk_buff *skb)
{
	struct eb_can_priv *priv = READ_ONCE(ch->priv);
	struct net_device *dev;
	const struct eb_can_hdr *hdr;
	const u8 *data;
	size_t avail;
	u32 raw_id;
	u8 flags, len;
	canid_t can_id;
	struct sk_buff *can_skb;

	if (!priv || READ_ONCE(priv->disconnected))
		goto out;

	dev = priv->dev;
	if (!netif_running(dev))
		goto out;

	if (skb->len < sizeof(*hdr)) {
		dev->stats.rx_length_errors++;
		dev->stats.rx_errors++;
		goto out;
	}

	if (skb_linearize(skb)) {
		dev->stats.rx_dropped++;
		kfree_skb(skb);
		return;
	}

	hdr = (const struct eb_can_hdr *)skb->data;
	data = skb->data + sizeof(*hdr);
	avail = skb->len - sizeof(*hdr);
	raw_id = le32_to_cpu(hdr->id);
	flags = hdr->flags;
	len = hdr->len;

	if (flags & EB_CAN_FLAG_EXT)
		can_id = (raw_id & CAN_EFF_MASK) | CAN_EFF_FLAG;
	else
		can_id = raw_id & CAN_SFF_MASK;

	if (flags & EB_CAN_FLAG_FD) {
		struct canfd_frame *cfd;

		if (!(priv->can.ctrlmode & CAN_CTRLMODE_FD)) {
			dev->stats.rx_dropped++;
			goto out;
		}
		if (len > CANFD_MAX_DLEN || avail < len) {
			dev->stats.rx_length_errors++;
			dev->stats.rx_errors++;
			goto out;
		}

		can_skb = alloc_canfd_skb(dev, &cfd);
		if (!can_skb) {
			dev->stats.rx_dropped++;
			goto out;
		}

		cfd->can_id = can_id;
		cfd->len = canfd_sanitize_len(len);
		if (flags & EB_CAN_FLAG_BRS)
			cfd->flags |= CANFD_BRS;
		if (len > 0)
			memcpy(cfd->data, data, len);

		dev->stats.rx_packets++;
		dev->stats.rx_bytes += cfd->len;
		netif_rx(can_skb);
	} else {
		struct can_frame *cf;

		if (len > CAN_MAX_DLEN ||
		    (!(flags & EB_CAN_FLAG_RTR) && avail < len)) {
			dev->stats.rx_length_errors++;
			dev->stats.rx_errors++;
			goto out;
		}

		can_skb = alloc_can_skb(dev, &cf);
		if (!can_skb) {
			dev->stats.rx_dropped++;
			goto out;
		}

		if (flags & EB_CAN_FLAG_RTR) {
			cf->can_id = can_id | CAN_RTR_FLAG;
			cf->len = len;
		} else {
			cf->can_id = can_id;
			cf->len = len;
			if (len > 0)
				memcpy(cf->data, data, len);
		}

		dev->stats.rx_packets++;
		if (!(flags & EB_CAN_FLAG_RTR))
			dev->stats.rx_bytes += cf->len;
		netif_rx(can_skb);
	}

out:
	consume_skb(skb);
}

void eb_can_on_offline(struct eb_channel *ch)
{
	struct eb_can_priv *priv = READ_ONCE(ch->priv);

	if (!priv || READ_ONCE(priv->disconnected))
		return;

	netif_carrier_off(priv->dev);
}

void eb_can_on_reconnect(struct eb_channel *ch)
{
	struct eb_can_priv *priv = READ_ONCE(ch->priv);
	int ret;

	if (!priv || READ_ONCE(priv->disconnected))
		return;

	mutex_lock(&priv->node->cfg_lock);
	if (priv->is_up) {
		ret = eb_can_send_cfg(priv, EB_DEFAULT_XFER_TIMEOUT_MS,
				      EB_DEFAULT_XFER_RETRIES);
		if (ret)
			netdev_warn(
				priv->node->netdev,
				"ethbridge: %s reconnect config replay failed: %d\n",
				priv->dev->name, ret);
	}
	mutex_unlock(&priv->node->cfg_lock);

	netif_carrier_on(priv->dev);
}
