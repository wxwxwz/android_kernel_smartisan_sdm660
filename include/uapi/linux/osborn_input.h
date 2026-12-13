/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_OSBORN_INPUT_H
#define _UAPI_LINUX_OSBORN_INPUT_H

/*
 * The original switch codes overlap pen, cover and USB on newer devices.
 * They only describe legacy Headset Jack nodes on Osborn sound cards.
 */
#define OSBORN44_SW_HPHL_OVERCURRENT	0x0f
#define OSBORN44_SW_HPHR_OVERCURRENT	0x10
#define OSBORN44_SW_MICROPHONE2_INSERT	0x11
#define OSBORN44_SW_UNSUPPORT_INSERT	0x12
#define OSBORN44_SW_MAX			0x20
#define OSBORN44_SW_CNT			(OSBORN44_SW_MAX + 1)

#endif
