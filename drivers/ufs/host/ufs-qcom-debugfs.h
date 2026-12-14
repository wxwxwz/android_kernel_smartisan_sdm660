/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef QCOM_DEBUGFS_H_
#define QCOM_DEBUGFS_H_

struct dentry;
struct ufs_hba;

#ifdef CONFIG_DEBUG_FS
void ufs_qcom_dbg_add_debugfs(struct ufs_hba *hba, struct dentry *root);
#endif

#endif /* QCOM_DEBUGFS_H_ */
