/* SPDX-License-Identifier: GPL-2.0-only */
/* IOMMU trace points, Copyright (C) 2013 Shuah Khan <shuah.kh@samsung.com> */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM iommu
#undef TRACE_SYSTEM_VAR
#define TRACE_SYSTEM_VAR osborn_iommu

#if !defined(_OSBORN_IOMMU_TRACE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _OSBORN_IOMMU_TRACE_H

#include <linux/tracepoint.h>

DECLARE_EVENT_CLASS(iommu_map_unmap,

	TP_PROTO(unsigned long iova, phys_addr_t paddr, size_t size),

	TP_ARGS(iova, paddr, size),

	TP_STRUCT__entry(
		__field(u64, iova)
		__field(u64, paddr)
		__field(size_t, size)
	),

	TP_fast_assign(
		__entry->iova = iova;
		__entry->paddr = paddr;
		__entry->size = size;
	),

	TP_printk("IOMMU: iova=0x%016llx paddr=0x%016llx size=0x%zx",
			__entry->iova, __entry->paddr, __entry->size
	)
);

DEFINE_EVENT(iommu_map_unmap, map_start,

	TP_PROTO(unsigned long iova, phys_addr_t paddr, size_t size),

	TP_ARGS(iova, paddr, size)
);

DEFINE_EVENT(iommu_map_unmap, map_end,

	TP_PROTO(unsigned long iova, phys_addr_t paddr, size_t size),

	TP_ARGS(iova, paddr, size)
);

DEFINE_EVENT_PRINT(iommu_map_unmap, unmap_start,

	TP_PROTO(unsigned long iova, phys_addr_t paddr, size_t size),

	TP_ARGS(iova, paddr, size),

	TP_printk("IOMMU: iova=0x%016llx size=0x%zx",
			__entry->iova, __entry->size
	)
);

DEFINE_EVENT_PRINT(iommu_map_unmap, unmap_end,

	TP_PROTO(unsigned long iova, phys_addr_t paddr, size_t size),

	TP_ARGS(iova, paddr, size),

	TP_printk("IOMMU: iova=0x%016llx size=0x%zx",
			__entry->iova, __entry->size
	)
);

DECLARE_EVENT_CLASS(iommu_map_sg,

	TP_PROTO(unsigned long iova, unsigned int nents),

	TP_ARGS(iova, nents),

	TP_STRUCT__entry(
		__field(u64, iova)
		__field(int, nents)
	),

	TP_fast_assign(
		__entry->iova = iova;
		__entry->nents = nents;
	),

	TP_printk("IOMMU: iova=0x%016llx nents=%u",
			__entry->iova, __entry->nents
	)
);

DEFINE_EVENT(iommu_map_sg, map_sg_start,

	TP_PROTO(unsigned long iova, unsigned int nents),

	TP_ARGS(iova, nents)
);

DEFINE_EVENT(iommu_map_sg, map_sg_end,

	TP_PROTO(unsigned long iova, unsigned int nents),

	TP_ARGS(iova, nents)
);

#endif

#undef TRACE_INCLUDE_PATH
#define TRACE_INCLUDE_PATH ../../drivers/iommu
#undef TRACE_INCLUDE_FILE
#define TRACE_INCLUDE_FILE osborn-iommu-trace
#include <trace/define_trace.h>
