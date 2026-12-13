// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2011, 2014-2016 The Linux Foundation. All rights reserved. */
/* Adapted from the Osborn msm_show_resume_irq and GICv3 resume paths. */
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/irq.h>
#include <linux/irqdesc.h>
#include <linux/irqchip/arm-gic-v3.h>
#include <linux/moduleparam.h>
#include <linux/export.h>
#include "osborn-resume.h"
#include "irq-gic-common.h"

static int msm_show_resume_irq_mask = 1;
module_param_named(debug_mask, msm_show_resume_irq_mask, int, 0664);

bool osborn_show_resume_irq(void)
{
	return READ_ONCE(msm_show_resume_irq_mask) != 0;
}
EXPORT_SYMBOL_GPL(osborn_show_resume_irq);

void msm_show_resume_irq(void __iomem *base, struct irq_domain *domain,
			 unsigned int nr)
{
	unsigned int first;

	if (!READ_ONCE(msm_show_resume_irq_mask))
		return;

	/* SGIs and PPIs belong to the redistributor, not the distributor. */
	for (first = 32; first < nr; first += 32) {
		unsigned int off = first / 8;
		u32 active = readl_relaxed(base + GICD_ISENABLER + off) &
			     readl_relaxed(base + GICD_ISPENDR + off);

		while (active) {
			unsigned int hwirq = first + __ffs(active);
			struct irq_desc *desc;
			char name[64] = "stray irq";
			unsigned int irq;

			if (hwirq >= nr)
				break;
			active &= active - 1;
			irq = irq_find_mapping(domain, hwirq);
			desc = irq ? irq_to_desc(irq) : NULL;
			if (desc) {
				raw_spin_lock(&desc->lock);
				strscpy(name, desc->action && desc->action->name ?
					desc->action->name : "null");
				raw_spin_unlock(&desc->lock);
			}
			pr_warn("gic_show_resume_irq: %u triggered %s (SPI %u)\n",
				irq, name, hwirq);
		}
	}
}
