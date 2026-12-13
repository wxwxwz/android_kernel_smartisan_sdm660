/* SPDX-License-Identifier: GPL-2.0-only */
/* Copyright (c) 2013-2014, 2016-2018 The Linux Foundation. All rights reserved.
 */

#ifndef _RMNET_PRIVATE_H_
#define _RMNET_PRIVATE_H_

#define RMNET_MAX_PACKET_SIZE      16384
#define RMNET_DFLT_PACKET_SIZE     1500
#define RMNET_NEEDED_HEADROOM      16
#define RMNET_TX_QUEUE_LEN         1000

#define RMNET_DATA_MAX_VND 32
#define RMNET_DATA_DEV_NAME_STR "rmnet_data"

extern unsigned int rmnet_data_log_level;
extern unsigned int rmnet_data_log_module_mask;

#define RMNET_LOG_LVL_ERR BIT(0)
#define RMNET_LOG_LVL_HI BIT(1)
#define RMNET_LOG_LVL_MED BIT(2)
#define RMNET_LOG_LVL_LOW BIT(3)
#define RMNET_LOG_LVL_DBG BIT(4)

#define RMNET_DATA_LOGMASK_CONFIG BIT(0)
#define RMNET_DATA_LOGMASK_HANDLER BIT(1)
#define RMNET_DATA_LOGMASK_VND BIT(2)
#define RMNET_DATA_LOGMASK_MAPD BIT(3)
#define RMNET_DATA_LOGMASK_MAPC BIT(4)

#define RMNET_LOG_MODULE(mask) static const unsigned int rmnet_mod_mask __maybe_unused = (mask)
#define rmnet_log(level, logger, prefix, fmt, ...) do { \
	if (unlikely(READ_ONCE(rmnet_data_log_level) & (level))) \
		logger("[RMNET:" prefix "] %s(): " fmt "\n", __func__, ##__VA_ARGS__); \
} while (0)
#define LOGE(fmt, ...) rmnet_log(RMNET_LOG_LVL_ERR, pr_err_ratelimited, "ERR", fmt, ##__VA_ARGS__)
#define LOGH(fmt, ...) rmnet_log(RMNET_LOG_LVL_HI, pr_err_ratelimited, "HI", fmt, ##__VA_ARGS__)
#define LOGM(fmt, ...) rmnet_log(RMNET_LOG_LVL_MED, pr_warn_ratelimited, "MED", fmt, ##__VA_ARGS__)
#define LOGL(fmt, ...) \
	rmnet_log(RMNET_LOG_LVL_LOW, pr_notice_ratelimited, "LOW", fmt, ##__VA_ARGS__)
#define LOGD(fmt, ...) do { \
	if (unlikely(READ_ONCE(rmnet_data_log_module_mask) & rmnet_mod_mask)) \
		rmnet_log(RMNET_LOG_LVL_DBG, pr_notice_ratelimited, "DBG", fmt, ##__VA_ARGS__); \
} while (0)

/* Replace skb->dev to a virtual rmnet device and pass up the stack */
#define RMNET_EPMODE_VND (1)
/* Pass the frame directly to another device with dev_queue_xmit() */
#define RMNET_EPMODE_BRIDGE (2)

#endif /* _RMNET_PRIVATE_H_ */
