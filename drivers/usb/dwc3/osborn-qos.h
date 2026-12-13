/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __DWC3_OSBORN_QOS_H
#define __DWC3_OSBORN_QOS_H

#ifdef CONFIG_OSBORN_CPU_QOS
#include <linux/osborn_qos.h>

struct dwc3_osborn_qos {
	struct osborn_qos_request request;
	struct delayed_work sample;
	spinlock_t lock;
	atomic_t gadget_irqs;
	u32 last;
	unsigned long due;
	unsigned int irq;
	s32 latency;
	bool host;
	bool registered;
	bool online;
	bool paused;
	bool boost;
};

static inline void dwc3_osborn_qos_irq(struct dwc3 *dwc)
{
	if (dwc->osborn_qos)
		atomic_inc(&dwc->osborn_qos->gadget_irqs);
}

void dwc3_osborn_qos_init(struct dwc3 *dwc);
void dwc3_osborn_qos_start(struct dwc3 *dwc, int irq, bool host);
void dwc3_osborn_qos_link(struct dwc3 *dwc, bool online);
void dwc3_osborn_qos_pause(struct dwc3 *dwc, bool paused);
void dwc3_osborn_qos_stop(struct dwc3 *dwc);
#else
static inline void dwc3_osborn_qos_irq(struct dwc3 *dwc) { }
static inline void dwc3_osborn_qos_init(struct dwc3 *dwc) { }
static inline void dwc3_osborn_qos_start(struct dwc3 *dwc, int irq, bool host) { }
static inline void dwc3_osborn_qos_link(struct dwc3 *dwc, bool online) { }
static inline void dwc3_osborn_qos_pause(struct dwc3 *dwc, bool paused) { }
static inline void dwc3_osborn_qos_stop(struct dwc3 *dwc) { }
#endif
#endif
