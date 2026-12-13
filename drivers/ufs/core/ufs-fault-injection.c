// SPDX-License-Identifier: GPL-2.0-or-later

#include <linux/kconfig.h>
#include <linux/types.h>
#include <linux/fault-inject.h>
#include <linux/debugfs.h>
#include <linux/module.h>
#include <linux/random.h>
#include <linux/seq_file.h>
#include <ufs/ufshcd.h>
#include "ufshcd-priv.h"

static int ufs_fault_get(char *buffer, const struct kernel_param *kp);
static int ufs_fault_set(const char *val, const struct kernel_param *kp);

static const struct kernel_param_ops ufs_fault_ops = {
	.get = ufs_fault_get,
	.set = ufs_fault_set,
};

enum { FAULT_INJ_STR_SIZE = 80 };

/*
 * For more details about fault injection, please refer to
 * Documentation/fault-injection/fault-injection.rst.
 */
static char g_trigger_eh_str[FAULT_INJ_STR_SIZE];
module_param_cb(trigger_eh, &ufs_fault_ops, g_trigger_eh_str, 0644);
MODULE_PARM_DESC(trigger_eh,
	"Fault injection. trigger_eh=<interval>,<probability>,<space>,<times>");
static DECLARE_FAULT_ATTR(ufs_trigger_eh_attr);

static char g_timeout_str[FAULT_INJ_STR_SIZE];
module_param_cb(timeout, &ufs_fault_ops, g_timeout_str, 0644);
MODULE_PARM_DESC(timeout,
	"Fault injection. timeout=<interval>,<probability>,<space>,<times>");
static DECLARE_FAULT_ATTR(ufs_timeout_attr);

static int ufs_fault_get(char *buffer, const struct kernel_param *kp)
{
	const char *fault_str = kp->arg;

	return sysfs_emit(buffer, "%s\n", fault_str);
}

static int ufs_fault_set(const char *val, const struct kernel_param *kp)
{
	struct fault_attr *attr = NULL;

	if (kp->arg == g_trigger_eh_str)
		attr = &ufs_trigger_eh_attr;
	else if (kp->arg == g_timeout_str)
		attr = &ufs_timeout_attr;

	if (WARN_ON_ONCE(!attr))
		return -EINVAL;

	if (!setup_fault_attr(attr, (char *)val))
		return -EINVAL;

	strscpy(kp->arg, val, FAULT_INJ_STR_SIZE);

	return 0;
}

#ifdef CONFIG_FAULT_INJECTION_DEBUG_FS
static const char * const osborn_fault_names[OSB_INJECT_MAX] = {
	[OSB_INJECT_PWR_CHANGE] = "ERR_INJECT_PWR_CHANGE",
	[OSB_INJECT_UIC] = "ERR_INJECT_UIC",
	[OSB_INJECT_DME_ATTR] = "ERR_INJECT_DME_ATTR",
	[OSB_INJECT_QUERY] = "ERR_INJECT_QUERY",
};

static int osborn_scenario_show(struct seq_file *s, void *unused)
{
	struct ufs_hba_priv *priv = s->private;
	u32 mask = READ_ONCE(priv->osborn_fault_mask);
	unsigned int i;

	seq_printf(s, "%-40s %-17s %-15s\n", "Error Scenario:", "Bit[#]", "STATUS");
	for (i = OSB_INJECT_PWR_CHANGE; i < OSB_INJECT_MAX; i++)
		seq_printf(s, "%-40s 0x%-15lx %-15s\n", osborn_fault_names[i],
			   BIT(i), mask & BIT(i) ? "ENABLE" : "DISABLE");
	seq_printf(s, "bitwise of error scenario is 0x%x\n", mask);
	return 0;
}

static ssize_t osborn_scenario_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *pos)
{
	struct seq_file *s = file->private_data;
	struct ufs_hba_priv *priv = s->private;
	u32 mask;
	int ret;

	ret = kstrtou32_from_user(buf, count, 0, &mask);
	if (ret)
		return ret;
	if (mask & ~GENMASK(OSB_INJECT_MAX - 1, OSB_INJECT_PWR_CHANGE))
		return -EINVAL;

	WRITE_ONCE(priv->osborn_fault_mask, mask);
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(osborn_scenario);

static int osborn_injected_show(struct seq_file *s, void *unused)
{
	struct ufs_hba_priv *priv = s->private;
	unsigned int i;

	seq_printf(s, "%-40s %-20s\n", "Error Scenario:", "Num of Errors Injected");
	for (i = OSB_INJECT_PWR_CHANGE; i < OSB_INJECT_MAX; i++)
		seq_printf(s, "%-40s %-20d\n", osborn_fault_names[i],
			   atomic_read(&priv->osborn_fault_count[i]));
	return 0;
}

static ssize_t osborn_injected_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *pos)
{
	struct seq_file *s = file->private_data;
	struct ufs_hba_priv *priv = s->private;
	unsigned int i;

	for (i = OSB_INJECT_PWR_CHANGE; i < OSB_INJECT_MAX; i++)
		atomic_set(&priv->osborn_fault_count[i], 0);
	return count;
}
DEFINE_SHOW_STORE_ATTRIBUTE(osborn_injected);

/* Zero means no injection. DME and query callers replace their own selectors. */
int ufs_osborn_inject(struct ufs_hba *hba, enum ufs_osborn_fault scenario)
{
	static const int power_errors[] = {
		-EIO, -ETIMEDOUT, -1, PWR_REMOTE, PWR_BUSY, PWR_ERROR_CAP, PWR_FATAL_ERROR,
	};
	struct ufs_hba_priv *priv = to_hba_priv(hba);

	if (!priv->osborn || scenario < OSB_INJECT_PWR_CHANGE ||
	    scenario >= OSB_INJECT_MAX ||
	    !(READ_ONCE(priv->osborn_fault_mask) & BIT(scenario)) ||
	    !should_fail(&priv->osborn_fault, 1))
		return 0;

	atomic_inc(&priv->osborn_fault_count[scenario]);
	if (scenario == OSB_INJECT_PWR_CHANGE)
		return power_errors[get_random_u32_below(ARRAY_SIZE(power_errors))];
	if (scenario == OSB_INJECT_UIC)
		return get_random_u32_below(2) ? -EIO : -ETIMEDOUT;
	return 1;
}

void ufs_osborn_fault_init(struct ufs_hba *hba)
{
	struct ufs_hba_priv *priv = to_hba_priv(hba);
	struct dentry *root = hba->debugfs_root;

	if (!priv->osborn || IS_ERR_OR_NULL(root))
		return;

	priv->osborn_fault = (struct fault_attr)FAULT_ATTR_INITIALIZER;
	priv->osborn_fault.verbose = 0;
	if (IS_ERR_OR_NULL(fault_create_debugfs_attr("inject_fault", root,
						      &priv->osborn_fault)))
		return;

	debugfs_create_file("err_inj_stats", 0600, root, priv, &osborn_injected_fops);
	debugfs_create_file("err_inj_scenario", 0600, root, priv, &osborn_scenario_fops);
}
#endif

void ufs_fault_inject_hba_init(struct ufs_hba *hba)
{
	hba->trigger_eh_attr = ufs_trigger_eh_attr;
	hba->timeout_attr = ufs_timeout_attr;
#ifdef CONFIG_FAULT_INJECTION_DEBUG_FS
	fault_create_debugfs_attr("trigger_eh_inject", hba->debugfs_root, &hba->trigger_eh_attr);
	fault_create_debugfs_attr("timeout_inject", hba->debugfs_root, &hba->timeout_attr);
#endif
}

bool ufs_trigger_eh(struct ufs_hba *hba)
{
	return should_fail(&hba->trigger_eh_attr, 1);
}

bool ufs_fail_completion(struct ufs_hba *hba)
{
	return should_fail(&hba->timeout_attr, 1);
}
