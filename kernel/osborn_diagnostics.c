// SPDX-License-Identifier: GPL-2.0-only
/* Osborn's read-only PM660 boot status and opt-in storage tracing. */
#include <linux/export.h>
#include <linux/init.h>
#include <linux/of.h>
#include <linux/osborn_boot.h>
#include <linux/osborn_fs.h>
#include <linux/sysctl.h>

unsigned int boot_reason;
EXPORT_SYMBOL(boot_reason);
unsigned int cold_boot;
EXPORT_SYMBOL(cold_boot);
int osborn_fs_dump;
EXPORT_SYMBOL_GPL(osborn_fs_dump);

static const struct ctl_table osborn_kernel_table[] = {
	{
		.procname = "boot_reason",
		.data = &boot_reason,
		.maxlen = sizeof(boot_reason),
		.mode = 0444,
		.proc_handler = proc_dointvec,
	}, {
		.procname = "cold_boot",
		.data = &cold_boot,
		.maxlen = sizeof(cold_boot),
		.mode = 0444,
		.proc_handler = proc_dointvec,
	},
};

static const struct ctl_table osborn_vm_table[] = {
	{
		.procname = "fs_dump",
		.data = &osborn_fs_dump,
		.maxlen = sizeof(osborn_fs_dump),
		.mode = 0644,
		.proc_handler = proc_dointvec,
	},
};

static int __init osborn_diag_init(void)
{
	if (of_machine_is_compatible("smartisan,osborn")) {
		register_sysctl_init("kernel", osborn_kernel_table);
		register_sysctl_init("vm", osborn_vm_table);
	}
	return 0;
}
subsys_initcall(osborn_diag_init);
