/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __CLKSRC_ARM_ARCH_TIMER_READ_H
#define __CLKSRC_ARM_ARCH_TIMER_READ_H

#include <asm/arch_timer.h>

/* Retry the complete accessor, including its ordering and CPU errata. */
static __always_inline u64 arch_timer_read_virtual(void)
{
	u64 cnt;

	do {
		cnt = __arch_counter_get_cntvct();
	} while (IS_ENABLED(CONFIG_MSM_TIMER_LEAP) && (u32)cnt == ~0U);
	return cnt;
}

static __always_inline u64 arch_timer_read_virtual_stable(void)
{
	u64 cnt;

	do {
		cnt = __arch_counter_get_cntvct_stable();
	} while (IS_ENABLED(CONFIG_MSM_TIMER_LEAP) && (u32)cnt == ~0U);
	return cnt;
}

#endif
