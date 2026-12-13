// SPDX-License-Identifier: GPL-2.0-only
/* Osborn factory GLINK packet ABI on native Qualcomm RPMsg channels. */
#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/rpmsg.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/tty.h>
#include "qcom_glink_native.h"
#include <linux/delay.h>
#include <linux/random.h>
#include "glink_loopback_commands.h"

#define QUEUE_RX_INTENT _IOW(0xc3, 0, unsigned int)
#define PKT_LIMIT SZ_64K

struct pkt_port {
	const char *name;
	const char *channel;
	struct mutex tx;
	struct sk_buff_head rx;
	wait_queue_head_t wait;
	struct rpmsg_device *peer;
	struct wakeup_source *ws;
	unsigned int generation, users;
	u32 local, remote;
	bool changed;
	int timeout;
	enum { REMOTE_PKT, LOOP_CTRL, LOOP_DATA } kind;
	u32 intent_count, intents[32];
};

struct pkt_file {
	struct pkt_port *port;
	unsigned int generation;
};

static struct pkt_port ports[] = {
	{ .name = "at_mdm0", .channel = "DS" },
	{ .name = "apr_apps2", .channel = "apr_apps2" },
	{ .name = "smdcntl8", .channel = "DATA40_CNTL" },
	{ .name = "smd7", .channel = "DATA1" },
	{ .name = "smd8", .channel = "DATA4" },
	{ .name = "smd11", .channel = "DATA11" },
	{ .name = "glink_pkt_loopback_ctrl", .channel = "LOCAL_LOOPBACK_CLNT", .kind = LOOP_CTRL },
	{ .name = "glink_pkt_loopback", .channel = "glink_pkt_lloop_CLNT", .kind = LOOP_DATA },
};
static dev_t first;
static struct cdev pkt_cdev;
static const struct class pkt_class = { .name = "glinkpkt" };

static ssize_t open_timeout_show(struct device *dev, struct device_attribute *attr,
				 char *buf)
{
	struct pkt_port *p = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(p->timeout));
}

static ssize_t open_timeout_store(struct device *dev, struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct pkt_port *p = dev_get_drvdata(dev);
	int val;

	if (kstrtoint(buf, 0, &val) || val > INT_MAX / 1000)
		return -EINVAL;
	WRITE_ONCE(p->timeout, val);
	return count;
}
static DEVICE_ATTR(open_timeout, 0664, open_timeout_show, open_timeout_store);
static struct attribute *pkt_attrs[] = { &dev_attr_open_timeout.attr, NULL };
ATTRIBUTE_GROUPS(pkt);

/* The local test server never passes packets to a remote processor. */
static struct pkt_port *loop_data = &ports[ARRAY_SIZE(ports) - 1];
static struct tx_config_req loop_tx = { .echo_count = 1 };
static struct rx_done_config_req loop_done;
static u32 credits[32], nr_credits;
static bool loop_active;

static bool port_ready(struct pkt_port *p)
{
	return p->kind == LOOP_CTRL || (p->kind == LOOP_DATA ?
		READ_ONCE(loop_active) : !!READ_ONCE(p->peer));
}

static void loop_delay(u32 random, u32 delay)
{
	if (random)
		delay = get_random_u32_below(delay ?: 100);
	if (delay)
		msleep(delay);
}

static int loop_validate(const struct req *r, size_t n)
{
	const union req_payload *v = &r->payload;
	const char *name;
	u32 delay;
	size_t min_len;

	if (n < sizeof(r->hdr) || n > sizeof(*r))
		return -EINVAL;
	switch (r->hdr.req_type) {
	case OPEN:
	case CLOSE:
		name = v->open.ch_name;
		min_len = offsetof(struct req, payload.open.ch_name);
		break;
	case QUEUE_RX_INTENT_CONFIG:
		name = v->q_rx_int_conf.ch_name;
		min_len = offsetof(struct req, payload.q_rx_int_conf.ch_name);
		break;
	case TX_CONFIG:
		name = v->tx_conf.ch_name;
		min_len = offsetof(struct req, payload.tx_conf.ch_name);
		break;
	case RX_DONE_CONFIG:
		name = v->rx_done_conf.ch_name;
		min_len = offsetof(struct req, payload.rx_done_conf.ch_name);
		break;
	default:
		return -EINVAL;
	}
	if (n <= min_len || !memchr(name, 0, MAX_NAME_LEN))
		return -EINVAL;
	if (strcmp(name, "glink_pkt_lloop_CLNT") && strcmp(name, "glink_pkt_lloop"))
		return -EINVAL;
	switch (r->hdr.req_type) {
	case QUEUE_RX_INTENT_CONFIG:
		if (!v->q_rx_int_conf.num_intents || v->q_rx_int_conf.num_intents > 32 ||
		    !v->q_rx_int_conf.intent_size || v->q_rx_int_conf.intent_size > PKT_LIMIT)
			return -EINVAL;
		delay = v->q_rx_int_conf.delay_ms;
		break;
	case TX_CONFIG:
		if (!v->tx_conf.echo_count || v->tx_conf.echo_count > 32 ||
		    v->tx_conf.delay_ms > 5000 / v->tx_conf.echo_count)
			return -EINVAL;
		delay = v->tx_conf.delay_ms;
		break;
	case RX_DONE_CONFIG:
		delay = v->rx_done_conf.delay_ms;
		break;
	default:
		delay = v->open.delay_ms;
	}
	return delay > 5000 ? -ERANGE : 0;
}

static void loop_reset(struct pkt_port *p)
{
	unsigned long flags;

	spin_lock_irqsave(&p->rx.lock, flags);
	WRITE_ONCE(loop_active, false);
	WRITE_ONCE(p->generation, p->generation + 1);
	p->users = 0;
	p->local = p->remote = 0;
	p->changed = false;
	p->intent_count = 0;
	__skb_queue_purge(&p->rx);
	spin_unlock_irqrestore(&p->rx.lock, flags);
	nr_credits = 0;
	loop_tx = (struct tx_config_req){ .echo_count = 1 };
	loop_done = (struct rx_done_config_req){};
	wake_up_interruptible(&p->wait);
}

/* Reserve explicitly posted buffers first. Like the factory server,
 * accept on-demand intents when no explicit buffers remain.
 */
static int loop_reserve(struct pkt_port *p, size_t size, unsigned int count)
{
	unsigned int i, found = 0, keep = 0;
	u32 tmp[ARRAY_SIZE(p->intents)];

	for (i = 0; i < p->intent_count; i++) {
		if (found < count && p->intents[i] >= size)
			found++;
		else
			tmp[keep++] = p->intents[i];
	}
	if (found < count && keep)
		return -EMSGSIZE;
	memcpy(p->intents, tmp, keep * sizeof(*tmp));
	p->intent_count = keep;
	return 0;
}

static int loop_command(struct pkt_port *ctrl, const void *buf, size_t n)
{
	struct req r = {};
	struct resp reply = {};
	struct sk_buff *skb;
	struct queue_rx_intent_config_req *q = &r.payload.q_rx_int_conf;
	int ret;

	if (n < sizeof(r.hdr) || n > sizeof(r))
		return -EINVAL;
	if (skb_queue_len(&ctrl->rx) >= 32)
		return -EAGAIN;
	skb = alloc_skb(sizeof(reply), GFP_KERNEL);
	if (!skb)
		return -ENOMEM;
	ret = loop_reserve(ctrl, sizeof(reply), 1);
	if (ret) {
		kfree_skb(skb);
		return ret;
	}
	memcpy(&r, buf, n);
	reply.req_id = r.hdr.req_id;
	reply.req_type = r.hdr.req_type;
	ret = loop_validate(&r, n);
	mutex_lock(&loop_data->tx);
	if (!ret && r.hdr.req_type != OPEN && !loop_active)
		ret = -ENOTCONN;
	if (!ret) {
		switch (r.hdr.req_type) {
		case OPEN:
			loop_delay(0, r.payload.open.delay_ms);
			WRITE_ONCE(loop_active, true);
			wake_up_interruptible(&loop_data->wait);
			break;
		case CLOSE:
			loop_delay(0, r.payload.close.delay_ms);
			loop_reset(loop_data);
			break;
		case QUEUE_RX_INTENT_CONFIG:
			if (q->num_intents > ARRAY_SIZE(credits) - nr_credits) {
				ret = -ENOSPC;
				break;
			}
			loop_delay(q->random_delay, q->delay_ms);
			while (q->num_intents-- > 0)
				credits[nr_credits++] = q->intent_size;
			break;
		case TX_CONFIG:
			loop_tx = r.payload.tx_conf;
			break;
		case RX_DONE_CONFIG:
			loop_done = r.payload.rx_done_conf;
			break;
		}
	}
	mutex_unlock(&loop_data->tx);
	reply.response = ret;
	skb_put_data(skb, &reply, sizeof(reply));
	skb_queue_tail(&ctrl->rx, skb);
	wake_up_interruptible(&ctrl->wait);
	return 0;
}

static int loop_echo(struct pkt_port *p, const void *buf, size_t n)
{
	struct sk_buff_head batch;
	struct sk_buff *skb;
	unsigned int i, j;

	if (skb_queue_len(&p->rx) + loop_tx.echo_count > 32)
		return -EAGAIN;
	for (i = 0; i < nr_credits && credits[i] < n; i++)
		;
	if (nr_credits && i == nr_credits)
		return -EMSGSIZE;
	skb_queue_head_init(&batch);
	for (j = 0; j < loop_tx.echo_count; j++) {
		skb = alloc_skb(n, GFP_KERNEL);
		if (!skb) {
			skb_queue_purge(&batch);
			return -ENOMEM;
		}
		skb_put_data(skb, buf, n);
		__skb_queue_tail(&batch, skb);
	}
	if (loop_reserve(p, n, loop_tx.echo_count)) {
		skb_queue_purge(&batch);
		return -EMSGSIZE;
	}
	if (nr_credits)
		credits[i] = credits[--nr_credits];
	loop_delay(loop_done.random_delay, loop_done.delay_ms);
	while ((skb = __skb_dequeue(&batch))) {
		loop_delay(loop_tx.random_delay, loop_tx.delay_ms);
		skb_queue_tail(&p->rx, skb);
		wake_up_interruptible(&p->wait);
	}
	return 0;
}

static u32 encode_signals(u32 val)
{
	return (val & 0xfff) | ((val & TIOCM_DTR) ? BIT(31) : 0) |
		((val & TIOCM_RTS) ? BIT(30) : 0) |
		((val & TIOCM_CD) ? BIT(29) : 0) |
		((val & TIOCM_RI) ? BIT(28) : 0);
}

static u32 decode_signals(u32 val)
{
	return (val & 0xfff) | ((val & BIT(31)) ? TIOCM_DTR : 0) |
		((val & BIT(30)) ? TIOCM_RTS : 0) |
		((val & BIT(29)) ? TIOCM_CD : 0) |
		((val & BIT(28)) ? TIOCM_RI : 0);
}

void osborn_pkt_signals(struct rpmsg_device *peer, u32 signals)
{
	struct pkt_port *p;
	unsigned long flags;

	for (p = ports; p < ports + ARRAY_SIZE(ports); p++) {
		if (READ_ONCE(p->peer) != peer)
			continue;
		spin_lock_irqsave(&p->rx.lock, flags);
		if (p->peer == peer) {
			p->remote = decode_signals(signals);
			p->changed = true;
		}
		spin_unlock_irqrestore(&p->rx.lock, flags);
		wake_up_interruptible(&p->wait);
		break;
	}
}

static int pkt_rx(struct rpmsg_device *peer, void *data, int len, void *priv, u32 src)
{
	struct pkt_port *p = dev_get_drvdata(&peer->dev);
	struct sk_buff *skb;
	unsigned long flags;

	if (!p || len <= 0 || len > PKT_LIMIT)
		return -EINVAL;
	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;
	skb_put_data(skb, data, len);
	spin_lock_irqsave(&p->rx.lock, flags);
	if (peer != p->peer || !p->users || p->rx.qlen >= 32) {
		spin_unlock_irqrestore(&p->rx.lock, flags);
		kfree_skb(skb);
		return -ENOBUFS;
	}
	__skb_queue_tail(&p->rx, skb);
	spin_unlock_irqrestore(&p->rx.lock, flags);
	__pm_wakeup_event(p->ws, 2000);
	wake_up_interruptible(&p->wait);
	return 0;
}

static bool stale(struct pkt_file *f)
{
	return f->generation != READ_ONCE(f->port->generation);
}

static int pkt_open(struct inode *inode, struct file *file)
{
	struct pkt_port *p = &ports[iminor(inode) - MINOR(first)];
	struct pkt_file *f;
	unsigned long flags;
	int seconds = READ_ONCE(p->timeout);
	long ret;

	if (!port_ready(p) && (file->f_flags & O_NONBLOCK))
		return -EAGAIN;
	ret = wait_event_interruptible_timeout(p->wait, port_ready(p),
			seconds < 0 ? MAX_SCHEDULE_TIMEOUT : msecs_to_jiffies(seconds * 1000));
	if (ret <= 0)
		return ret ?: -ETIMEDOUT;
	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f)
		return -ENOMEM;
	spin_lock_irqsave(&p->rx.lock, flags);
	if (!port_ready(p)) {
		spin_unlock_irqrestore(&p->rx.lock, flags);
		kfree(f);
		return -ENETRESET;
	}
	f->generation = p->generation;
	p->users++;
	spin_unlock_irqrestore(&p->rx.lock, flags);
	f->port = p;
	file->private_data = f;
	return stream_open(inode, file);
}

static int pkt_release(struct inode *inode, struct file *file)
{
	struct pkt_file *f = file->private_data;
	struct pkt_port *p = f->port;
	unsigned long flags;

	mutex_lock(&p->tx);
	spin_lock_irqsave(&p->rx.lock, flags);
	if (!stale(f) && !--p->users) {
		p->intent_count = 0;
		__skb_queue_purge(&p->rx);
	}
	spin_unlock_irqrestore(&p->rx.lock, flags);
	mutex_unlock(&p->tx);
	kfree(f);
	return 0;
}

static ssize_t pkt_read(struct file *file, char __user *buf, size_t n, loff_t *pos)
{
	struct pkt_file *f = file->private_data;
	struct pkt_port *p = f->port;
	struct sk_buff *skb;
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&p->rx.lock, flags);
		if (stale(f)) {
			spin_unlock_irqrestore(&p->rx.lock, flags);
			return -ENETRESET;
		}
		skb = skb_peek(&p->rx);
		if (skb && skb->len > n) {
			spin_unlock_irqrestore(&p->rx.lock, flags);
			return -ETOOSMALL;
		}
		if (skb)
			__skb_unlink(skb, &p->rx);
		spin_unlock_irqrestore(&p->rx.lock, flags);
		if (skb)
			break;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(p->wait, stale(f) || !skb_queue_empty_lockless(&p->rx));
		if (ret)
			return ret;
	}
	ret = skb->len;
	if (copy_to_user(buf, skb->data, skb->len)) {
		spin_lock_irqsave(&p->rx.lock, flags);
		if (!stale(f) && p->rx.qlen < 32) {
			__skb_queue_head(&p->rx, skb);
			skb = NULL;
		}
		spin_unlock_irqrestore(&p->rx.lock, flags);
		wake_up_interruptible(&p->wait);
		ret = -EFAULT;
	}
	kfree_skb(skb);
	return ret;
}

static ssize_t pkt_write(struct file *file, const char __user *buf, size_t n, loff_t *pos)
{
	struct pkt_file *f = file->private_data;
	struct pkt_port *p = f->port;
	void *data;
	int ret;

	if (!n || n > PKT_LIMIT)
		return -EMSGSIZE;
	data = memdup_user(buf, n);
	if (IS_ERR(data))
		return PTR_ERR(data);
	mutex_lock(&p->tx);
	if (stale(f))
		ret = -ENETRESET;
	else if (p->kind == LOOP_CTRL)
		ret = loop_command(p, data, n);
	else if (p->kind == LOOP_DATA)
		ret = loop_echo(p, data, n);
	else if (file->f_flags & O_NONBLOCK)
		ret = rpmsg_trysend(p->peer->ept, data, n);
	else
		ret = rpmsg_send(p->peer->ept, data, n);
	mutex_unlock(&p->tx);
	kfree(data);
	return ret < 0 ? ret : (ssize_t)n;
}

static __poll_t pkt_poll(struct file *file, poll_table *wait)
{
	struct pkt_file *f = file->private_data;
	struct pkt_port *p = f->port;
	unsigned long flags;
	__poll_t mask = 0;

	poll_wait(file, &p->wait, wait);
	spin_lock_irqsave(&p->rx.lock, flags);
	if (!skb_queue_empty(&p->rx))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (p->changed)
		mask |= EPOLLPRI;
	if (stale(f))
		mask = EPOLLHUP;
	spin_unlock_irqrestore(&p->rx.lock, flags);
	return mask;
}

static long pkt_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct pkt_file *f = file->private_data;
	struct pkt_port *p = f->port;
	u32 __user *ptr = (u32 __user *)arg;
	unsigned long flags;
	u32 val;
	int ret;

	switch (cmd) {
	case TIOCMGET:
		spin_lock_irqsave(&p->rx.lock, flags);
		if (stale(f)) {
			spin_unlock_irqrestore(&p->rx.lock, flags);
			return -ENETRESET;
		}
		p->changed = false;
		val = p->remote;
		spin_unlock_irqrestore(&p->rx.lock, flags);
		return put_user(val, ptr);
	case TIOCMSET:
	case TIOCMBIS:
	case TIOCMBIC:
	case QUEUE_RX_INTENT:
		if (get_user(val, ptr))
			return -EFAULT;
		break;
	default:
		return -ENOIOCTLCMD;
	}
	mutex_lock(&p->tx);
	if (stale(f)) {
		ret = -ENETRESET;
	} else if (cmd == QUEUE_RX_INTENT) {
		if (!val || val > PKT_LIMIT)
			ret = -EINVAL;
		else if (p->kind == REMOTE_PKT)
			ret = osborn_glink_intent(p->peer->ept, val);
		else if (p->intent_count >= ARRAY_SIZE(p->intents))
			ret = -ENOSPC;
		else {
			p->intents[p->intent_count++] = val;
			ret = 0;
		}
	} else {
		val = encode_signals(val);
		if (cmd == TIOCMBIS)
			val |= p->local;
		if (cmd == TIOCMBIC)
			val = p->local & ~val;
		if (p->kind != REMOTE_PKT) {
			spin_lock_irqsave(&p->rx.lock, flags);
			p->remote = decode_signals(val);
			p->changed = true;
			spin_unlock_irqrestore(&p->rx.lock, flags);
			wake_up_interruptible(&p->wait);
			ret = 0;
		} else {
			ret = osborn_glink_set(p->peer->ept, val);
		}
		if (!ret)
			p->local = val;
	}
	mutex_unlock(&p->tx);
	return ret;
}

static const struct file_operations pkt_ops = {
	.owner = THIS_MODULE,
	.open = pkt_open,
	.release = pkt_release,
	.read = pkt_read,
	.write = pkt_write,
	.poll = pkt_poll,
	.unlocked_ioctl = pkt_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int pkt_probe(struct rpmsg_device *peer)
{
	struct pkt_port *p;
	unsigned long flags;
	const char *name;

	if (of_property_read_string(peer->dev.of_node, "qcom,glinkpkt-dev-name", &name))
		return -EINVAL;
	for (p = ports; p < ports + ARRAY_SIZE(ports); p++)
		if (p->kind == REMOTE_PKT && !strcmp(name, p->name) && !strcmp(peer->id.name, p->channel))
			break;
	if (p == ports + ARRAY_SIZE(ports))
		return -ENODEV;
	mutex_lock(&p->tx);
	if (p->peer) {
		mutex_unlock(&p->tx);
		return -EBUSY;
	}
	dev_set_drvdata(&peer->dev, p);
	spin_lock_irqsave(&p->rx.lock, flags);
	WRITE_ONCE(p->peer, peer);
	spin_unlock_irqrestore(&p->rx.lock, flags);
	mutex_unlock(&p->tx);
	wake_up_interruptible(&p->wait);
	return 0;
}

static void pkt_remove(struct rpmsg_device *peer)
{
	struct pkt_port *p = dev_get_drvdata(&peer->dev);
	unsigned long flags;

	mutex_lock(&p->tx);
	spin_lock_irqsave(&p->rx.lock, flags);
	WRITE_ONCE(p->peer, NULL);
	WRITE_ONCE(p->generation, p->generation + 1);
	p->users = 0;
	p->changed = false;
	p->local = p->remote = 0;
	__skb_queue_purge(&p->rx);
	spin_unlock_irqrestore(&p->rx.lock, flags);
	mutex_unlock(&p->tx);
	wake_up_interruptible(&p->wait);
}

static const struct of_device_id pkt_match[] = {
	{ .compatible = "smartisan,osborn-glink-pkt" }, {}
};
static struct rpmsg_driver pkt_driver = {
	.drv = { .name = "osborn-glink-pkt", .of_match_table = pkt_match },
	.probe = pkt_probe,
	.remove = pkt_remove,
	.callback = pkt_rx,
};

static int __init pkt_init(void)
{
	struct device *dev;
	struct pkt_port *p;
	int i, ret;

	if (!of_machine_is_compatible("smartisan,osborn"))
		return 0;
	ret = alloc_chrdev_region(&first, 0, ARRAY_SIZE(ports), "glinkpkt");
	if (ret)
		return ret;
	ret = class_register(&pkt_class);
	if (ret)
		goto free_region;
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		p = &ports[i];
		p->timeout = 120;
		mutex_init(&p->tx);
		skb_queue_head_init(&p->rx);
		init_waitqueue_head(&p->wait);
		dev = device_create_with_groups(&pkt_class, NULL, first + i, p,
						pkt_groups, "%s", p->name);
		if (IS_ERR(dev)) {
			ret = PTR_ERR(dev);
			goto cleanup;
		}
		p->ws = wakeup_source_register(dev, p->name);
		if (!p->ws) {
			device_destroy(&pkt_class, first + i);
			ret = -ENOMEM;
			goto cleanup;
		}
	}
	ret = register_rpmsg_driver(&pkt_driver);
	if (ret)
		goto cleanup;
	cdev_init(&pkt_cdev, &pkt_ops);
	ret = cdev_add(&pkt_cdev, first, ARRAY_SIZE(ports));
	if (!ret)
		return 0;
	unregister_rpmsg_driver(&pkt_driver);
cleanup:
	while (i--) {
		wakeup_source_unregister(ports[i].ws);
		device_destroy(&pkt_class, first + i);
	}
	class_unregister(&pkt_class);
free_region:
	unregister_chrdev_region(first, ARRAY_SIZE(ports));
	return ret;
}
device_initcall(pkt_init);
MODULE_LICENSE("GPL");
