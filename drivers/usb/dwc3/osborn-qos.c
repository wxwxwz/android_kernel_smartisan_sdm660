// SPDX-License-Identifier: GPL-2.0-only
/* Smartisan Osborn DWC3 per-controller IRQ latency policy. */
#include <linux/kernel_stat.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include "core.h"

#define OSBORN_USB_SAMPLE_MS	2000
#define OSBORN_USB_IRQ_THRESHOLD	400

/* In host mode xHCI owns the controller IRQ. It never enters dwc3_interrupt.
 * Host samples run only in the worker or a process-context lifecycle method.
 */
static u32 osborn_usb_irq_count(struct dwc3_osborn_qos *q)
{
	return q->host ? kstat_irqs_usr(q->irq) : atomic_read(&q->gadget_irqs);
}

static void osborn_usb_vote(struct dwc3_osborn_qos *q, bool boost)
{
	if (q->boost == boost)
		return;

	q->boost = boost;
	osborn_qos_update(&q->request, boost ? q->latency : PM_QOS_DEFAULT_VALUE);
}

/* Called under q->lock, also from the threaded gadget interrupt. */
static void osborn_usb_window(struct dwc3_osborn_qos *q, bool initial)
{
	unsigned long delay = msecs_to_jiffies(OSBORN_USB_SAMPLE_MS);

	q->last = osborn_usb_irq_count(q);
	q->due = jiffies + delay;
	osborn_usb_vote(q, initial);
	schedule_delayed_work(&q->sample, delay);
}

static void osborn_usb_idle(struct dwc3_osborn_qos *q)
{
	cancel_delayed_work(&q->sample);
	osborn_usb_vote(q, false);
}

static void osborn_usb_sample(struct work_struct *work)
{
	struct dwc3_osborn_qos *q = container_of(to_delayed_work(work),
						struct dwc3_osborn_qos, sample);
	unsigned long flags, now, delay;
	u32 count;

	spin_lock_irqsave(&q->lock, flags);
	if (!q->registered || !q->online || q->paused)
		goto out;

	/* A callback already running during unplug may acquire the lock after
	 * a new connection. Never consume the new window prematurely.
	 */
	now = jiffies;
	if (time_before(now, q->due)) {
		delay = q->due - now;
	} else {
		count = osborn_usb_irq_count(q);
		osborn_usb_vote(q, count - q->last >= OSBORN_USB_IRQ_THRESHOLD);
		q->last = count;
		delay = msecs_to_jiffies(OSBORN_USB_SAMPLE_MS);
		q->due = now + delay;
	}
	schedule_delayed_work(&q->sample, delay);
out:
	spin_unlock_irqrestore(&q->lock, flags);
}

void dwc3_osborn_qos_init(struct dwc3 *dwc)
{
	struct dwc3_osborn_qos *q;
	struct device *glue = dwc->dev->parent;
	u32 latency;

	if (!glue || !of_machine_is_compatible("smartisan,osborn") ||
	    device_property_read_u32(glue, "qcom,pm-qos-latency", &latency) ||
	    !latency || latency > S32_MAX)
		return;

	q = devm_kzalloc(dwc->dev, sizeof(*q), GFP_KERNEL);
	if (!q)
		return;

	spin_lock_init(&q->lock);
	INIT_DELAYED_WORK(&q->sample, osborn_usb_sample);
	atomic_set(&q->gadget_irqs, 0);
	q->latency = latency;
	dwc->osborn_qos = q;
}

/* Role transitions and UDC bind/unbind serialize registration and removal.
 * Never add or remove the affinity request under the controller lock.
 */
void dwc3_osborn_qos_start(struct dwc3 *dwc, int irq, bool host)
{
	struct dwc3_osborn_qos *q = dwc->osborn_qos;
	unsigned long flags;

	if (!q || irq <= 0)
		return;

	osborn_qos_add_irq(&q->request, irq, PM_QOS_DEFAULT_VALUE);
	spin_lock_irqsave(&q->lock, flags);
	q->irq = irq;
	q->host = host;
	q->registered = true;
	q->online = host;
	if (host && !q->paused)
		osborn_usb_window(q, true);
	spin_unlock_irqrestore(&q->lock, flags);
}

void dwc3_osborn_qos_link(struct dwc3 *dwc, bool online)
{
	struct dwc3_osborn_qos *q = dwc->osborn_qos;
	unsigned long flags;

	if (!q)
		return;

	spin_lock_irqsave(&q->lock, flags);
	/* A RESET that was already being processed when pullup was removed
	 * must not rearm a vote after the software disconnect.
	 */
	if (online && !dwc->softconnect)
		online = false;
	if (q->registered && !q->host && q->online != online) {
		q->online = online;
		if (!online)
			osborn_usb_idle(q);
		else if (!q->paused)
			osborn_usb_window(q, true);
	}
	spin_unlock_irqrestore(&q->lock, flags);
}

void dwc3_osborn_qos_pause(struct dwc3 *dwc, bool paused)
{
	struct dwc3_osborn_qos *q = dwc->osborn_qos;
	unsigned long flags;

	if (!q)
		return;

	spin_lock_irqsave(&q->lock, flags);
	if (q->paused != paused) {
		q->paused = paused;
		if (paused)
			osborn_usb_idle(q);
		else if (q->registered && q->online)
			osborn_usb_window(q, false);
	}
	spin_unlock_irqrestore(&q->lock, flags);
}

void dwc3_osborn_qos_stop(struct dwc3 *dwc)
{
	struct dwc3_osborn_qos *q = dwc->osborn_qos;
	unsigned long flags;

	if (!q)
		return;

	spin_lock_irqsave(&q->lock, flags);
	q->registered = false;
	q->online = false;
	osborn_usb_vote(q, false);
	spin_unlock_irqrestore(&q->lock, flags);

	cancel_delayed_work_sync(&q->sample);
	osborn_qos_remove(&q->request);
}
