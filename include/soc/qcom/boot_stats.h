/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2013-2014, The Linux Foundation. All rights reserved. */
#ifndef _SOC_QCOM_BOOT_STATS_H
#define _SOC_QCOM_BOOT_STATS_H

#include <linux/osborn_hwinfo.h>

#ifdef CONFIG_MSM_BOOT_STATS
struct boot_shared_imem_cookie_type {
	u32 shared_imem_magic;
	u32 shared_imem_version;
	u64 etb_buf_addr;
	u64 l2_cache_dump_buff_addr;
	u32 a64_pointer_padding;
	u32 uefi_ram_dump_magic;
	u32 ddr_training_cookie;
	u32 abnormal_reset_occurred;
	u32 reset_status_register;
	u32 rpm_sync_cookie;
	u32 debug_config;
	u64 boot_log_addr;
	u32 boot_log_size;
	u32 boot_fail_count;
	u32 sbl1_error_type;
	u32 offline_dump_flag;
	u64 kernel_log_buf_addr;
	u64 log_first_idx_addr;
	u64 log_next_idx_addr;
	u64 pon_reason;
	u32 is_enable_secure_boot;
	u32 offline_dump_happen;
	u32 limit_ddr;
	u32 offline_dump_mol;
	u32 if_has_ufs;
};

int boot_stats_init(void);
u64 get_boot_reason(void);
u32 get_secure_boot_value(void);
#else
static inline int boot_stats_init(void) { return 0; }
#endif
#endif
