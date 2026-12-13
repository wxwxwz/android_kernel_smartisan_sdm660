/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ARM64_KERNEL_OSBORN_IPI_H
#define __ARM64_KERNEL_OSBORN_IPI_H

#ifdef CONFIG_OSBORN_CPU_QOS
bool osborn_cluster_ipi_pending(unsigned long state);
#else
static inline bool osborn_cluster_ipi_pending(unsigned long state)
{
	return false;
}
#endif

#endif
