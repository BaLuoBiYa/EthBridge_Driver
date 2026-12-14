// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge control-plane transaction engine (seq, pending table, retries).
 */

#include <linux/errno.h>
#include <linux/jiffies.h>
#include <linux/minmax.h>
#include <linux/string.h>

#include "eb_internal.h"

static int eb_xfer_status_to_errno(u8 status)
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

static u32 eb_next_seq_locked(struct eb_node *node)
{
	u32 seq = ++node->next_seq;

	if (!seq)
		seq = ++node->next_seq;

	return seq;
}

void eb_xfer_node_init(struct eb_node *node)
{
	int i;

	spin_lock_init(&node->pending_lock);
	node->next_seq = 0;

	for (i = 0; i < EB_PENDING_SLOTS; i++) {
		node->pending[i].in_use = false;
		node->pending[i].completed = false;
		node->pending[i].aborted = false;
		init_completion(&node->pending[i].done);
	}
}

void eb_xfer_abort_all(struct eb_node *node)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&node->pending_lock, flags);
	for (i = 0; i < EB_PENDING_SLOTS; i++) {
		struct eb_pending *slot = &node->pending[i];

		if (slot->in_use && !slot->completed) {
			slot->aborted = true;
			slot->completed = true;
			complete(&slot->done);
		}
	}
	spin_unlock_irqrestore(&node->pending_lock, flags);
}

void eb_xfer_rx(struct eb_node *node, u8 ch_id, u16 ctrl_word, u8 status,
		u32 seq, const void *body, size_t body_len)
{
	unsigned long flags;
	u16 role = ctrl_word & EB_CTRL_ROLE_MASK;
	int i;

	if (!seq)
		return;
	if (role != EB_CTRL_ROLE_ACK && role != EB_CTRL_ROLE_NACK)
		return;
	if (role == EB_CTRL_ROLE_NACK && status == EB_STATUS_OK)
		status = EB_ERR_BAD_FRAME;

	spin_lock_irqsave(&node->pending_lock, flags);
	for (i = 0; i < EB_PENDING_SLOTS; i++) {
		struct eb_pending *slot = &node->pending[i];

		if (!slot->in_use || slot->completed)
			continue;
		if (slot->seq != seq || slot->ch_id != ch_id)
			continue;
		if ((ctrl_word & 0x1FFF) != (slot->req_ctrl & 0x1FFF))
			continue;

		slot->rsp_status = status;
		if (slot->rsp_buf && slot->rsp_cap > 0) {
			size_t copy_len = min(body_len, slot->rsp_cap);

			if (copy_len > 0)
				memcpy(slot->rsp_buf, body, copy_len);
			slot->rsp_len = copy_len;
		} else {
			slot->rsp_len = 0;
		}

		slot->completed = true;
		complete(&slot->done);
		break;
	}
	spin_unlock_irqrestore(&node->pending_lock, flags);
}

static struct eb_pending *eb_alloc_slot_locked(struct eb_node *node)
{
	int i;

	for (i = 0; i < EB_PENDING_SLOTS; i++) {
		if (!node->pending[i].in_use) {
			struct eb_pending *slot = &node->pending[i];

			slot->in_use = true;
			slot->completed = false;
			slot->aborted = false;
			slot->seq = 0;
			slot->rsp_status = 0;
			slot->rsp_len = 0;
			return slot;
		}
	}
	return NULL;
}

int eb_xfer_raw(struct eb_node *node, u8 ch_id, u16 ctrl_word,
		const void *req_body, size_t req_len, void *rsp_buf,
		size_t rsp_cap, size_t *rsp_len_out, u8 *status_out,
		u32 timeout_ms, u8 retries, bool no_ack)
{
	struct eb_pending *slot;
	unsigned long flags;
	u16 wire_ctrl;
	u32 seq;
	u8 attempt;
	int ret = -ETIMEDOUT;

	if (!node || req_len > EB_MAX_CTRL_BODY_LEN)
		return -EINVAL;
	if (req_len > 0 && !req_body)
		return -EINVAL;
	if (READ_ONCE(node->detaching))
		return -ENODEV;

	timeout_ms = timeout_ms ?
			     min_t(u32, timeout_ms, EB_MAX_XFER_TIMEOUT_MS) :
			     EB_DEFAULT_XFER_TIMEOUT_MS;
	retries = retries ? min_t(u8, retries, EB_MAX_XFER_RETRIES) :
			    EB_DEFAULT_XFER_RETRIES;

	if (no_ack || (ctrl_word & EB_CTRL_NO_ACK)) {
		wire_ctrl = (ctrl_word & ~EB_CTRL_ROLE_MASK) | EB_CTRL_NO_ACK;

		spin_lock_irqsave(&node->pending_lock, flags);
		seq = eb_next_seq_locked(node);
		spin_unlock_irqrestore(&node->pending_lock, flags);

		ret = eb_tx_ctrl(node, ch_id, wire_ctrl, seq, req_body, req_len,
				 GFP_KERNEL);
		if (!ret) {
			if (status_out)
				*status_out = EB_STATUS_OK;
			if (rsp_len_out)
				*rsp_len_out = 0;
		}
		return ret;
	}

	wire_ctrl = ctrl_word & ~(EB_CTRL_ROLE_MASK | EB_CTRL_NO_ACK);

	spin_lock_irqsave(&node->pending_lock, flags);
	if (READ_ONCE(node->detaching)) {
		spin_unlock_irqrestore(&node->pending_lock, flags);
		return -ENODEV;
	}
	slot = eb_alloc_slot_locked(node);
	if (!slot) {
		spin_unlock_irqrestore(&node->pending_lock, flags);
		return -EBUSY;
	}
	slot->ch_id = ch_id;
	slot->req_ctrl = wire_ctrl;
	slot->rsp_buf = rsp_buf;
	slot->rsp_cap = rsp_cap;
	spin_unlock_irqrestore(&node->pending_lock, flags);

	for (attempt = 0; attempt < retries; attempt++) {
		long wait_ret;

		spin_lock_irqsave(&node->pending_lock, flags);
		if (slot->completed) {
			spin_unlock_irqrestore(&node->pending_lock, flags);
			break;
		}
		if (READ_ONCE(node->detaching)) {
			ret = -ENODEV;
			spin_unlock_irqrestore(&node->pending_lock, flags);
			break;
		}
		seq = eb_next_seq_locked(node);
		slot->seq = seq;
		reinit_completion(&slot->done);
		spin_unlock_irqrestore(&node->pending_lock, flags);

		ret = eb_tx_ctrl(node, ch_id, wire_ctrl, seq, req_body, req_len,
				 GFP_KERNEL);
		if (ret)
			break;

		wait_ret = wait_for_completion_interruptible_timeout(
			&slot->done, msecs_to_jiffies(timeout_ms));
		if (wait_ret > 0)
			break;
		if (wait_ret < 0) {
			ret = (int)wait_ret;
			break;
		}
		ret = -ETIMEDOUT;
	}

	spin_lock_irqsave(&node->pending_lock, flags);
	if (slot->aborted) {
		ret = -ENODEV;
	} else if (slot->completed) {
		if (status_out)
			*status_out = slot->rsp_status;
		if (rsp_len_out)
			*rsp_len_out = slot->rsp_len;
		ret = 0;
	}
	slot->in_use = false;
	slot->rsp_buf = NULL;
	slot->rsp_cap = 0;
	spin_unlock_irqrestore(&node->pending_lock, flags);

	return ret;
}

int eb_xfer(struct eb_node *node, u8 ch_id, u16 ctrl_word, const void *req_body,
	    size_t req_len, void *rsp_buf, size_t rsp_cap, size_t *rsp_len_out,
	    u32 timeout_ms, u8 retries)
{
	u8 status = EB_STATUS_OK;
	int ret;

	ret = eb_xfer_raw(node, ch_id, ctrl_word, req_body, req_len, rsp_buf,
			  rsp_cap, rsp_len_out, &status, timeout_ms, retries,
			  false);
	if (ret)
		return ret;

	return eb_xfer_status_to_errno(status);
}
