/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_OSBORN_QOS_H
#define _LINUX_OSBORN_QOS_H

#include <linux/cpumask.h>
#include <linux/pm_qos.h>

/* Zero-initialize before registration. Remove before releasing the IRQ. */
struct osborn_qos_request {
#ifdef CONFIG_OSBORN_CPU_QOS
	struct list_head node;
	cpumask_t cpus;
	unsigned int irq;
	s32 value;
	bool active;
#endif
};

#ifdef CONFIG_OSBORN_CPU_QOS
/* Legacy class one is CPU DMA latency. Other classes must not alias it. */
#define PM_QOS_CPU_DMA_LATENCY	1
int pm_qos_request_for_cpu(int pm_qos_class, int cpu);
int pm_qos_request_for_cpumask(int pm_qos_class, struct cpumask *mask);
void osborn_qos_add_mask(struct osborn_qos_request *req,
			 const struct cpumask *mask, s32 value);
void osborn_qos_add_irq(struct osborn_qos_request *req, unsigned int irq, s32 value);
void osborn_qos_update(struct osborn_qos_request *req, s32 value);
void osborn_qos_remove(struct osborn_qos_request *req);
void osborn_qos_irq_changed(unsigned int irq, const struct cpumask *mask);
s32 osborn_qos_cpu_limit(unsigned int cpu);
s32 osborn_qos_mask_limit(const struct cpumask *mask);
s32 osborn_qos_min_limit(void);
#else
static inline void osborn_qos_add_mask(struct osborn_qos_request *req,
				      const struct cpumask *mask, s32 value) {}
static inline void osborn_qos_add_irq(struct osborn_qos_request *req,
				     unsigned int irq, s32 value) {}
static inline void osborn_qos_update(struct osborn_qos_request *req, s32 value) {}
static inline void osborn_qos_remove(struct osborn_qos_request *req) {}
static inline void osborn_qos_irq_changed(unsigned int irq,
					 const struct cpumask *mask) {}
static inline s32 osborn_qos_cpu_limit(unsigned int cpu) { return S32_MAX; }
static inline s32 osborn_qos_mask_limit(const struct cpumask *mask) { return S32_MAX; }
static inline s32 osborn_qos_min_limit(void) { return S32_MAX; }
#endif
#endif
