// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge Generic Netlink family ("ethbridge", version 1).
 */

#include <linux/kernel.h>
#include <linux/slab.h>
#include <net/genetlink.h>
#include <uapi/linux/ethbridge.h>

#include "eb_internal.h"

static struct genl_family eb_genl_family;

static const struct nla_policy eb_genl_policy[EB_ATTR_MAX + 1] = {
    [EB_ATTR_IFINDEX] = {.type = NLA_U32},
    [EB_ATTR_MAC] = NLA_POLICY_EXACT_LEN(ETH_ALEN),
    [EB_ATTR_HB_INTERVAL_MS] = {.type = NLA_U32},
    [EB_ATTR_CH_ID] = {.type = NLA_U8},
    [EB_ATTR_CTRL] = {.type = NLA_U16},
    [EB_ATTR_BODY] = {.type = NLA_BINARY, .len = EB_MAX_CTRL_BODY_LEN},
    [EB_ATTR_TIMEOUT_MS] = {.type = NLA_U32},
    [EB_ATTR_RETRIES] = {.type = NLA_U8},
    [EB_ATTR_NO_ACK] = {.type = NLA_FLAG},
};

static int eb_genl_fill_node(struct sk_buff *msg, struct eb_node *node,
                             u32 portid, u32 seq, int flags, u8 cmd) {
  struct nlattr *chs_nest;
  void *hdr;
  u8 i;

  hdr = genlmsg_put(msg, portid, seq, &eb_genl_family, flags, cmd);
  if (!hdr)
    return -EMSGSIZE;

  if (nla_put_u32(msg, EB_ATTR_IFINDEX, node->ifindex) ||
      nla_put(msg, EB_ATTR_MAC, ETH_ALEN, node->mac) ||
      nla_put_u8(msg, EB_ATTR_LINK, READ_ONCE(node->online) ? 1 : 0) ||
      nla_put_u32(msg, EB_ATTR_RTT_US, READ_ONCE(node->rtt_us)))
    goto nla_put_failure;

  mutex_lock(&node->cfg_lock);
  if (nla_put_string(msg, EB_ATTR_FW_VER, node->fw_ver)) {
    mutex_unlock(&node->cfg_lock);
    goto nla_put_failure;
  }
  mutex_unlock(&node->cfg_lock);

  chs_nest = nla_nest_start(msg, EB_ATTR_CHANNELS);
  if (!chs_nest)
    goto nla_put_failure;

  for (i = 0; i < node->num_channels; i++) {
    struct eb_channel *ch = &node->channels[i];
    struct nlattr *ch_nest;

    if (!ch->name[0])
      continue;

    ch_nest = nla_nest_start(msg, i + 1);
    if (!ch_nest)
      goto nla_put_failure;

    if (nla_put_u8(msg, EB_CH_ATTR_ID, ch->ch_id) ||
        nla_put_string(msg, EB_CH_ATTR_NAME, ch->name) ||
        nla_put_string(msg, EB_CH_ATTR_DEVNAME, ch->devname))
      goto nla_put_failure;

    nla_nest_end(msg, ch_nest);
  }
  nla_nest_end(msg, chs_nest);

  genlmsg_end(msg, hdr);
  return 0;

nla_put_failure:
  genlmsg_cancel(msg, hdr);
  return -EMSGSIZE;
}

static int eb_genl_attach(struct sk_buff *skb, struct genl_info *info) {
  struct eb_node *node = NULL;
  struct sk_buff *msg;
  u32 ifindex, hb_ms = 0;
  const u8 *mac;
  int ret;

  if (!info->attrs[EB_ATTR_IFINDEX] || !info->attrs[EB_ATTR_MAC])
    return -EINVAL;

  ifindex = nla_get_u32(info->attrs[EB_ATTR_IFINDEX]);
  mac = nla_data(info->attrs[EB_ATTR_MAC]);
  if (info->attrs[EB_ATTR_HB_INTERVAL_MS])
    hb_ms = nla_get_u32(info->attrs[EB_ATTR_HB_INTERVAL_MS]);

  ret = eb_node_attach(ifindex, mac, hb_ms, &node);
  if (ret)
    return ret;

  msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
  if (!msg) {
    eb_node_put(node);
    return -ENOMEM;
  }

  ret = eb_genl_fill_node(msg, node, info->snd_portid, info->snd_seq, 0,
                          EB_CMD_ATTACH);
  eb_node_put(node);
  if (ret) {
    nlmsg_free(msg);
    return ret;
  }

  return genlmsg_reply(msg, info);
}

static int eb_genl_detach(struct sk_buff *skb, struct genl_info *info) {
  const u8 *mac;

  if (!info->attrs[EB_ATTR_MAC])
    return -EINVAL;

  mac = nla_data(info->attrs[EB_ATTR_MAC]);
  return eb_node_detach_by_mac(mac);
}

static int eb_genl_list_dump(struct sk_buff *skb, struct netlink_callback *cb) {
  struct eb_node *node;
  long start_idx = cb->args[0];
  long idx = 0;

  mutex_lock(&eb_nodes_lock);
  list_for_each_entry(node, &eb_nodes, list) {
    if (idx < start_idx) {
      idx++;
      continue;
    }
    if (eb_genl_fill_node(skb, node, NETLINK_CB(cb->skb).portid,
                          cb->nlh->nlmsg_seq, NLM_F_MULTI, EB_CMD_LIST))
      break;
    idx++;
  }
  mutex_unlock(&eb_nodes_lock);

  cb->args[0] = idx;
  return skb->len;
}

static int eb_genl_xfer(struct sk_buff *skb, struct genl_info *info) {
  struct eb_node *node;
  struct sk_buff *msg;
  void *hdr;
  const u8 *mac;
  const void *req_body = NULL;
  size_t req_len = 0;
  u8 *rsp_buf = NULL;
  size_t rsp_len = 0;
  u32 timeout_ms = EB_DEFAULT_XFER_TIMEOUT_MS;
  u8 ch_id, retries = EB_DEFAULT_XFER_RETRIES;
  u8 status = EB_STATUS_OK;
  u16 ctrl;
  bool no_ack;
  int ret;

  if (!info->attrs[EB_ATTR_MAC] || !info->attrs[EB_ATTR_CH_ID] ||
      !info->attrs[EB_ATTR_CTRL])
    return -EINVAL;

  mac = nla_data(info->attrs[EB_ATTR_MAC]);
  ch_id = nla_get_u8(info->attrs[EB_ATTR_CH_ID]);
  ctrl = nla_get_u16(info->attrs[EB_ATTR_CTRL]);

  if (info->attrs[EB_ATTR_BODY]) {
    req_body = nla_data(info->attrs[EB_ATTR_BODY]);
    req_len = nla_len(info->attrs[EB_ATTR_BODY]);
  }
  if (info->attrs[EB_ATTR_TIMEOUT_MS])
    timeout_ms = nla_get_u32(info->attrs[EB_ATTR_TIMEOUT_MS]);
  if (info->attrs[EB_ATTR_RETRIES])
    retries = nla_get_u8(info->attrs[EB_ATTR_RETRIES]);
  no_ack = nla_get_flag(info->attrs[EB_ATTR_NO_ACK]);

  node = eb_node_get_by_mac(mac);
  if (!node)
    return -ENOENT;

  if (!no_ack) {
    rsp_buf = kmalloc(EB_MAX_CTRL_BODY_LEN, GFP_KERNEL);
    if (!rsp_buf) {
      eb_node_put(node);
      return -ENOMEM;
    }
  }

  ret = eb_xfer_raw(node, ch_id, ctrl, req_body, req_len, rsp_buf,
                    rsp_buf ? EB_MAX_CTRL_BODY_LEN : 0, &rsp_len, &status,
                    timeout_ms, retries, no_ack);
  eb_node_put(node);
  if (ret) {
    kfree(rsp_buf);
    return ret;
  }

  msg =
      genlmsg_new(max_t(size_t, NLMSG_DEFAULT_SIZE, rsp_len + 128), GFP_KERNEL);
  if (!msg) {
    kfree(rsp_buf);
    return -ENOMEM;
  }

  hdr = genlmsg_put_reply(msg, info, &eb_genl_family, 0, EB_CMD_XFER);
  if (!hdr) {
    ret = -EMSGSIZE;
    goto err_msg;
  }

  if (nla_put_u8(msg, EB_ATTR_STATUS, status)) {
    ret = -EMSGSIZE;
    goto err_msg;
  }

  if (rsp_len > 0 && nla_put(msg, EB_ATTR_RSP_BODY, rsp_len, rsp_buf)) {
    ret = -EMSGSIZE;
    goto err_msg;
  }

  genlmsg_end(msg, hdr);
  kfree(rsp_buf);
  return genlmsg_reply(msg, info);

err_msg:
  nlmsg_free(msg);
  kfree(rsp_buf);
  return ret;
}

static const struct genl_small_ops eb_genl_ops[] = {
    {
        .cmd = EB_CMD_ATTACH,
        .flags = GENL_ADMIN_PERM,
        .doit = eb_genl_attach,
    },
    {
        .cmd = EB_CMD_DETACH,
        .flags = GENL_ADMIN_PERM,
        .doit = eb_genl_detach,
    },
    {
        .cmd = EB_CMD_LIST,
        .dumpit = eb_genl_list_dump,
    },
    {
        .cmd = EB_CMD_XFER,
        .flags = GENL_ADMIN_PERM,
        .doit = eb_genl_xfer,
    },
};

static struct genl_family eb_genl_family __ro_after_init = {
    .name = EB_GENL_NAME,
    .version = EB_GENL_VERSION,
    .maxattr = EB_ATTR_MAX,
    .policy = eb_genl_policy,
    .module = THIS_MODULE,
    .small_ops = eb_genl_ops,
    .n_small_ops = ARRAY_SIZE(eb_genl_ops),
    .resv_start_op = EB_CMD_MAX + 1,
};

int eb_genl_init(void) { return genl_register_family(&eb_genl_family); }

void eb_genl_exit(void) { genl_unregister_family(&eb_genl_family); }
