// SPDX-License-Identifier: GPL-2.0
/*
 * EthBridge RS-485 -> tty_driver / tty_port bridge (/dev/ttyEB*).
 */

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/kfifo.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/refcount.h>
#include <linux/serial.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#include "eb_internal.h"

#define EB_TTY_MAX_MINORS 64
#define EB_TTY_TX_BUF_SIZE 4096
#define EB_TTY_MIN_BAUD 1200
#define EB_TTY_MAX_BAUD 20000000

struct eb_tty_port {
	struct eb_node *node;
	u8 ch_id;
	unsigned int minor;
	bool disconnected;
	char ch_name[EB_MAX_NAME_LEN];

	/* Protected by node->cfg_lock */
	bool cfg_synced;

	/* Logical modem control & serial_struct flags */
	spinlock_t ctrl_lock;
	unsigned int mctrl;
	int serial_flags;

	/* TX ring buffer & bottom-half sender */
	spinlock_t tx_lock;
	struct kfifo tx_fifo;
	unsigned int tx_inflight;
	struct work_struct tx_work;
	u8 tx_chunk[EB_MAX_PAYLOAD_LEN];

	/* Must be last: struct tty_port ends with a flexible array member */
	struct tty_port port;
};

static struct tty_driver *eb_tty_driver;
static DEFINE_MUTEX(eb_tty_lock);
static struct eb_tty_port *eb_tty_ports[EB_TTY_MAX_MINORS];

static ssize_t mac_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct eb_tty_port *ep = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%pM\n", ep->node->mac);
}
static DEVICE_ATTR_RO(mac);

static ssize_t ch_id_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct eb_tty_port *ep = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", ep->ch_id);
}
static DEVICE_ATTR_RO(ch_id);

static ssize_t ch_name_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct eb_tty_port *ep = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", ep->ch_name);
}
static DEVICE_ATTR_RO(ch_name);

static struct attribute *eb_tty_attrs[] = {
	&dev_attr_mac.attr,
	&dev_attr_ch_id.attr,
	&dev_attr_ch_name.attr,
	NULL,
};

static const struct attribute_group eb_tty_attr_group = {
	.attrs = eb_tty_attrs,
};

static const struct attribute_group *eb_tty_attr_groups[] = {
	&eb_tty_attr_group,
	NULL,
};

static int eb_tty_send_termios(struct eb_tty_port *ep, const struct ktermios *t)
{
	u32 baud = tty_termios_baud_rate(t);
	u8 data_bits = ((t->c_cflag & CSIZE) == CS7) ? 7 : 8;
	const char *parity = (t->c_cflag & PARENB) ?
				     ((t->c_cflag & PARODD) ? "odd" : "even") :
				     "none";
	u8 stop_bits = (t->c_cflag & CSTOPB) ? 2 : 1;
	char json[128];
	int n;

	n = snprintf(
		json, sizeof(json),
		"{\"baud_rate\":%u,\"data_bits\":%u,\"parity\":\"%s\",\"stop_bits\":%u}",
		baud, data_bits, parity, stop_bits);
	if (n < 0 || (size_t)n >= sizeof(json))
		return -ENOSPC;

	return eb_xfer(ep->node, ep->ch_id, EB_CTRL_CFG_SETTING_SET, json,
		       (size_t)n, NULL, 0, NULL, EB_DEFAULT_XFER_TIMEOUT_MS,
		       EB_DEFAULT_XFER_RETRIES);
}

static void eb_tty_tx_work_fn(struct work_struct *work)
{
	struct eb_tty_port *ep =
		container_of(work, struct eb_tty_port, tx_work);
	unsigned long flags;
	unsigned int n;
	int ret;

	for (;;) {
		spin_lock_irqsave(&ep->tx_lock, flags);
		if (READ_ONCE(ep->disconnected) ||
		    !READ_ONCE(ep->node->online)) {
			kfifo_reset(&ep->tx_fifo);
			ep->tx_inflight = 0;
			spin_unlock_irqrestore(&ep->tx_lock, flags);
			break;
		}

		n = kfifo_out(&ep->tx_fifo, ep->tx_chunk, sizeof(ep->tx_chunk));
		ep->tx_inflight = n;
		spin_unlock_irqrestore(&ep->tx_lock, flags);

		if (!n)
			break;

		ret = eb_tx_frame(ep->node, ETH_P_EB_NORM, ep->ch_id,
				  ep->tx_chunk, n, GFP_KERNEL);

		spin_lock_irqsave(&ep->tx_lock, flags);
		ep->tx_inflight = 0;
		spin_unlock_irqrestore(&ep->tx_lock, flags);

		if (ret < 0) {
			netdev_dbg(ep->node->netdev,
				   "ethbridge: ttyEB%u tx failed: %d\n",
				   ep->minor, ret);
			break;
		}
	}

	tty_port_tty_wakeup(&ep->port);
}

static int eb_tty_port_activate(struct tty_port *port, struct tty_struct *tty)
{
	return 0;
}

static void eb_tty_port_shutdown(struct tty_port *port)
{
	struct eb_tty_port *ep = container_of(port, struct eb_tty_port, port);
	unsigned long flags;

	spin_lock_irqsave(&ep->tx_lock, flags);
	kfifo_reset(&ep->tx_fifo);
	spin_unlock_irqrestore(&ep->tx_lock, flags);

	cancel_work_sync(&ep->tx_work);
}

static void eb_tty_port_destruct(struct tty_port *port)
{
	struct eb_tty_port *ep = container_of(port, struct eb_tty_port, port);

	kfifo_free(&ep->tx_fifo);
	eb_node_put(ep->node);
	kfree(ep);
}

static const struct tty_port_operations eb_tty_port_ops = {
	.activate = eb_tty_port_activate,
	.shutdown = eb_tty_port_shutdown,
	.destruct = eb_tty_port_destruct,
};

static int eb_tty_install(struct tty_driver *driver, struct tty_struct *tty)
{
	struct eb_tty_port *ep;
	int ret;

	mutex_lock(&eb_tty_lock);
	ep = eb_tty_ports[tty->index];
	if (ep && !READ_ONCE(ep->disconnected))
		tty_port_get(&ep->port);
	else
		ep = NULL;
	mutex_unlock(&eb_tty_lock);

	if (!ep)
		return -ENODEV;

	ret = tty_standard_install(driver, tty);
	if (ret) {
		tty_port_put(&ep->port);
		return ret;
	}

	tty->driver_data = ep;
	tty->port = &ep->port;
	return 0;
}

static void eb_tty_cleanup(struct tty_struct *tty)
{
	struct eb_tty_port *ep = tty->driver_data;

	if (ep) {
		tty->driver_data = NULL;
		tty_port_put(&ep->port);
	}
}

static int eb_tty_open(struct tty_struct *tty, struct file *filp)
{
	struct eb_tty_port *ep = tty->driver_data;

	if (!ep || READ_ONCE(ep->disconnected))
		return -ENODEV;

	return tty_port_open(&ep->port, tty, filp);
}

static void eb_tty_close(struct tty_struct *tty, struct file *filp)
{
	struct eb_tty_port *ep = tty->driver_data;

	if (ep)
		tty_port_close(&ep->port, tty, filp);
}

static void eb_tty_hangup(struct tty_struct *tty)
{
	struct eb_tty_port *ep = tty->driver_data;

	if (ep)
		tty_port_hangup(&ep->port);
}

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
static ssize_t eb_tty_write(struct tty_struct *tty, const u8 *buf, size_t count)
#else
static int eb_tty_write(struct tty_struct *tty, const unsigned char *buf,
			int count)
#endif
{
	struct eb_tty_port *ep = tty->driver_data;
	unsigned long flags;
	unsigned int written;

	if (!ep || READ_ONCE(ep->disconnected) || !READ_ONCE(ep->node->online))
		return -EIO;

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	if (!count)
		return 0;
#else
	if (count <= 0)
		return 0;
#endif

	spin_lock_irqsave(&ep->tx_lock, flags);
	written = kfifo_in(&ep->tx_fifo, buf, count);
	spin_unlock_irqrestore(&ep->tx_lock, flags);

	if (written > 0)
		schedule_work(&ep->tx_work);

#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 6, 0)
	return (ssize_t)written;
#else
	return (int)written;
#endif
}

static unsigned int eb_tty_write_room(struct tty_struct *tty)
{
	struct eb_tty_port *ep = tty->driver_data;
	unsigned long flags;
	unsigned int avail;

	if (!ep || READ_ONCE(ep->disconnected) || !READ_ONCE(ep->node->online))
		return 0;

	spin_lock_irqsave(&ep->tx_lock, flags);
	avail = kfifo_avail(&ep->tx_fifo);
	spin_unlock_irqrestore(&ep->tx_lock, flags);

	return avail;
}

static unsigned int eb_tty_chars_in_buffer(struct tty_struct *tty)
{
	struct eb_tty_port *ep = tty->driver_data;
	unsigned long flags;
	unsigned int len;

	if (!ep)
		return 0;

	spin_lock_irqsave(&ep->tx_lock, flags);
	len = kfifo_len(&ep->tx_fifo) + ep->tx_inflight;
	spin_unlock_irqrestore(&ep->tx_lock, flags);

	return len;
}

static void eb_tty_flush_buffer(struct tty_struct *tty)
{
	struct eb_tty_port *ep = tty->driver_data;
	unsigned long flags;

	if (!ep)
		return;

	spin_lock_irqsave(&ep->tx_lock, flags);
	kfifo_reset(&ep->tx_fifo);
	spin_unlock_irqrestore(&ep->tx_lock, flags);
}

static void eb_tty_set_termios(struct tty_struct *tty,
			       const struct ktermios *old)
{
	struct eb_tty_port *ep = tty->driver_data;
	struct ktermios *termios = &tty->termios;
	u32 baud;
	int ret;

	if (!ep || READ_ONCE(ep->disconnected))
		return;

	/* Firmware does not support mark/space parity or RTS/CTS flow control */
	termios->c_cflag &= ~(CMSPAR | CRTSCTS);

	baud = tty_termios_baud_rate(termios);
	if (!baud)
		baud = old ? tty_termios_baud_rate(old) : 115200;
	baud = clamp_t(u32, baud, EB_TTY_MIN_BAUD, EB_TTY_MAX_BAUD);
	tty_termios_encode_baud_rate(termios, baud, baud);

	if ((termios->c_cflag & CSIZE) != CS7 &&
	    (termios->c_cflag & CSIZE) != CS8) {
		termios->c_cflag &= ~CSIZE;
		termios->c_cflag |= CS8;
	}

	mutex_lock(&ep->node->cfg_lock);
	if ((!ep->cfg_synced || !old || tty_termios_hw_change(termios, old)) &&
	    READ_ONCE(ep->node->online)) {
		ret = eb_tty_send_termios(ep, termios);
		if (ret)
			netdev_warn(
				ep->node->netdev,
				"ethbridge: ttyEB%u set_termios failed: %d\n",
				ep->minor, ret);
	}
	ep->cfg_synced = true;
	mutex_unlock(&ep->node->cfg_lock);
}

static int eb_tty_tiocmget(struct tty_struct *tty)
{
	struct eb_tty_port *ep = tty->driver_data;
	unsigned long flags;
	unsigned int mctrl;

	if (!ep || READ_ONCE(ep->disconnected))
		return -ENODEV;

	spin_lock_irqsave(&ep->ctrl_lock, flags);
	mctrl = ep->mctrl;
	spin_unlock_irqrestore(&ep->ctrl_lock, flags);

	return mctrl;
}

static int eb_tty_tiocmset(struct tty_struct *tty, unsigned int set,
			   unsigned int clear)
{
	struct eb_tty_port *ep = tty->driver_data;
	const unsigned int lines = TIOCM_RTS | TIOCM_DTR;
	unsigned long flags;

	if (!ep || READ_ONCE(ep->disconnected))
		return -ENODEV;

	spin_lock_irqsave(&ep->ctrl_lock, flags);
	ep->mctrl = (ep->mctrl | (set & lines)) & ~(clear & lines);
	spin_unlock_irqrestore(&ep->ctrl_lock, flags);

	return 0;
}

static int eb_tty_get_serial(struct tty_struct *tty, struct serial_struct *ss)
{
	struct eb_tty_port *ep = tty->driver_data;
	unsigned long flags;

	if (!ep || READ_ONCE(ep->disconnected))
		return -ENODEV;

	ss->type = PORT_UNKNOWN;
	ss->line = ep->minor;
	ss->baud_base = EB_TTY_MAX_BAUD;
	ss->xmit_fifo_size = EB_TTY_TX_BUF_SIZE;

	spin_lock_irqsave(&ep->ctrl_lock, flags);
	ss->flags = ep->serial_flags;
	spin_unlock_irqrestore(&ep->ctrl_lock, flags);

	return 0;
}

static int eb_tty_set_serial(struct tty_struct *tty, struct serial_struct *ss)
{
	struct eb_tty_port *ep = tty->driver_data;
	unsigned long flags;

	if (!ep || READ_ONCE(ep->disconnected))
		return -ENODEV;

	spin_lock_irqsave(&ep->ctrl_lock, flags);
	ep->serial_flags = ss->flags & ASYNC_LOW_LATENCY;
	spin_unlock_irqrestore(&ep->ctrl_lock, flags);

	return 0;
}

static int eb_tty_ioctl(struct tty_struct *tty, unsigned int cmd,
			unsigned long arg)
{
	struct eb_tty_port *ep = tty->driver_data;
	struct serial_rs485 rs485;

	if (!ep || READ_ONCE(ep->disconnected))
		return -ENODEV;

	switch (cmd) {
	case TIOCGRS485:
	case TIOCSRS485:
		memset(&rs485, 0, sizeof(rs485));
		rs485.flags = SER_RS485_ENABLED;
		if (copy_to_user((void __user *)arg, &rs485, sizeof(rs485)))
			return -EFAULT;
		return 0;

	default:
		return -ENOIOCTLCMD;
	}
}

static const struct tty_operations eb_tty_ops = {
	.install = eb_tty_install,
	.cleanup = eb_tty_cleanup,
	.open = eb_tty_open,
	.close = eb_tty_close,
	.hangup = eb_tty_hangup,
	.write = eb_tty_write,
	.write_room = eb_tty_write_room,
	.chars_in_buffer = eb_tty_chars_in_buffer,
	.flush_buffer = eb_tty_flush_buffer,
	.set_termios = eb_tty_set_termios,
	.tiocmget = eb_tty_tiocmget,
	.tiocmset = eb_tty_tiocmset,
	.get_serial = eb_tty_get_serial,
	.set_serial = eb_tty_set_serial,
	.ioctl = eb_tty_ioctl,
};

int eb_tty_init(void)
{
	int ret;

	eb_tty_driver =
		tty_alloc_driver(EB_TTY_MAX_MINORS,
				 TTY_DRIVER_REAL_RAW | TTY_DRIVER_DYNAMIC_DEV);
	if (IS_ERR(eb_tty_driver)) {
		ret = PTR_ERR(eb_tty_driver);
		eb_tty_driver = NULL;
		return ret;
	}

	eb_tty_driver->driver_name = EB_DRV_NAME;
	eb_tty_driver->name = "ttyEB";
	eb_tty_driver->type = TTY_DRIVER_TYPE_SERIAL;
	eb_tty_driver->subtype = SERIAL_TYPE_NORMAL;
	eb_tty_driver->init_termios = tty_std_termios;
	eb_tty_driver->init_termios.c_cflag = B115200 | CS8 | CREAD | HUPCL |
					      CLOCAL;
	eb_tty_driver->init_termios.c_ispeed = 115200;
	eb_tty_driver->init_termios.c_ospeed = 115200;
	tty_set_operations(eb_tty_driver, &eb_tty_ops);

	ret = tty_register_driver(eb_tty_driver);
	if (ret) {
		tty_driver_kref_put(eb_tty_driver);
		eb_tty_driver = NULL;
		return ret;
	}

	return 0;
}

void eb_tty_exit(void)
{
	if (!eb_tty_driver)
		return;

	tty_unregister_driver(eb_tty_driver);
	tty_driver_kref_put(eb_tty_driver);
	eb_tty_driver = NULL;
}

int eb_tty_attach_ch(struct eb_channel *ch)
{
	struct eb_tty_port *ep;
	struct device *tty_dev;
	unsigned int minor;
	int ret;

	ep = kzalloc(sizeof(*ep), GFP_KERNEL);
	if (!ep)
		return -ENOMEM;

	ret = kfifo_alloc(&ep->tx_fifo, EB_TTY_TX_BUF_SIZE, GFP_KERNEL);
	if (ret) {
		kfree(ep);
		return ret;
	}

	tty_port_init(&ep->port);
	ep->port.ops = &eb_tty_port_ops;
	ep->node = ch->node;
	refcount_inc(&ep->node->refcnt);
	ep->ch_id = ch->ch_id;
	strscpy(ep->ch_name, ch->name, sizeof(ep->ch_name));

	spin_lock_init(&ep->ctrl_lock);
	spin_lock_init(&ep->tx_lock);
	INIT_WORK(&ep->tx_work, eb_tty_tx_work_fn);

	mutex_lock(&eb_tty_lock);
	for (minor = 0; minor < EB_TTY_MAX_MINORS; minor++) {
		if (!eb_tty_ports[minor]) {
			eb_tty_ports[minor] = ep;
			ep->minor = minor;
			break;
		}
	}
	mutex_unlock(&eb_tty_lock);

	if (minor == EB_TTY_MAX_MINORS) {
		tty_port_put(&ep->port);
		return -ENOSPC;
	}

	tty_dev = tty_port_register_device_attr(&ep->port, eb_tty_driver, minor,
						&ch->node->netdev->dev, ep,
						eb_tty_attr_groups);
	if (IS_ERR(tty_dev)) {
		ret = PTR_ERR(tty_dev);
		mutex_lock(&eb_tty_lock);
		eb_tty_ports[minor] = NULL;
		mutex_unlock(&eb_tty_lock);
		tty_port_put(&ep->port);
		return ret;
	}

	snprintf(ch->devname, sizeof(ch->devname), "ttyEB%u", minor);
	WRITE_ONCE(ch->priv, ep);

	netdev_info(ch->node->netdev,
		    "ethbridge: node %pM ch%u (%s) -> /dev/%s\n", ch->node->mac,
		    ch->ch_id, ch->name, ch->devname);
	return 0;
}

void eb_tty_detach_ch(struct eb_channel *ch)
{
	struct eb_tty_port *ep = READ_ONCE(ch->priv);
	struct tty_struct *tty;
	unsigned long flags;

	if (!ep)
		return;

	WRITE_ONCE(ep->disconnected, true);
	WRITE_ONCE(ch->priv, NULL);
	ch->devname[0] = '\0';

	/* Wait for any in-flight softirq eb_tty_rx() to finish using ep */
	synchronize_rcu();

	mutex_lock(&eb_tty_lock);
	if (eb_tty_ports[ep->minor] == ep)
		eb_tty_ports[ep->minor] = NULL;
	mutex_unlock(&eb_tty_lock);

	tty_unregister_device(eb_tty_driver, ep->minor);
	tty = tty_port_tty_get(&ep->port);
	if (tty) {
		tty_vhangup(tty);
		tty_kref_put(tty);
	}

	spin_lock_irqsave(&ep->tx_lock, flags);
	kfifo_reset(&ep->tx_fifo);
	spin_unlock_irqrestore(&ep->tx_lock, flags);
	cancel_work_sync(&ep->tx_work);

	tty_port_put(&ep->port);
}

void eb_tty_rx(struct eb_channel *ch, struct sk_buff *skb)
{
	struct eb_tty_port *ep = READ_ONCE(ch->priv);

	if (!ep || READ_ONCE(ep->disconnected) || !skb->len)
		goto out;

	if (!tty_port_initialized(&ep->port))
		goto out;

	if (skb_linearize(skb)) {
		kfree_skb(skb);
		return;
	}

	tty_insert_flip_string(&ep->port, skb->data, skb->len);
	tty_flip_buffer_push(&ep->port);

out:
	consume_skb(skb);
}

void eb_tty_on_offline(struct eb_channel *ch)
{
	struct eb_tty_port *ep = READ_ONCE(ch->priv);
	unsigned long flags;

	if (!ep || READ_ONCE(ep->disconnected))
		return;

	spin_lock_irqsave(&ep->tx_lock, flags);
	kfifo_reset(&ep->tx_fifo);
	spin_unlock_irqrestore(&ep->tx_lock, flags);

	tty_port_tty_wakeup(&ep->port);
}

void eb_tty_on_reconnect(struct eb_channel *ch)
{
	struct eb_tty_port *ep = READ_ONCE(ch->priv);
	struct tty_struct *tty;
	struct ktermios kt;
	int ret;

	if (!ep || READ_ONCE(ep->disconnected))
		return;

	if (!tty_port_initialized(&ep->port))
		return;

	tty = tty_port_tty_get(&ep->port);
	if (!tty)
		return;

	down_read(&tty->termios_rwsem);
	kt = tty->termios;
	up_read(&tty->termios_rwsem);
	tty_kref_put(tty);

	mutex_lock(&ep->node->cfg_lock);
	if (ep->cfg_synced) {
		ret = eb_tty_send_termios(ep, &kt);
		if (ret)
			netdev_warn(
				ep->node->netdev,
				"ethbridge: ttyEB%u reconnect termios replay failed: %d\n",
				ep->minor, ret);
	}
	mutex_unlock(&ep->node->cfg_lock);
}
