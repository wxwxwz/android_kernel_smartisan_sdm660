// SPDX-License-Identifier: GPL-2.0-only
// Copyright (c) 2016, The Linux Foundation. All rights reserved.

#include <linux/errno.h>
#include <linux/export.h>
#include <linux/kernel.h>
#include <sound/adsp_err.h>

struct adsp_err_code {
	int lnx_err_code;
	char *adsp_err_str;
};

/* Status 19 is reserved. All codes past 22 use the final error entry. */
static const struct adsp_err_code adsp_err_code_info[] = {
	{ 0, "ADSP_EOK" },
	{ -ENOTRECOVERABLE, "ADSP_EFAILED" },
	{ -EINVAL, "ADSP_EBADPARAM" },
	{ -ENOSYS, "ADSP_EUNSUPPORTED" },
	{ -ENOPROTOOPT, "ADSP_EVERSION" },
	{ -ENOTRECOVERABLE, "ADSP_EUNEXPECTED" },
	{ -ENOTRECOVERABLE, "ADSP_EPANIC" },
	{ -ENOSPC, "ADSP_ENORESOURCE" },
	{ -EBADR, "ADSP_EHANDLE" },
	{ -EALREADY, "ADSP_EALREADY" },
	{ -EPERM, "ADSP_ENOTREADY" },
	{ -EINPROGRESS, "ADSP_EPENDING" },
	{ -EBUSY, "ADSP_EBUSY" },
	{ -ECANCELED, "ADSP_EABORTED" },
	{ -EAGAIN, "ADSP_EPREEMPTED" },
	{ -EAGAIN, "ADSP_ECONTINUE" },
	{ -EAGAIN, "ADSP_EIMMEDIATE" },
	{ -EAGAIN, "ADSP_ENOTIMPL" },
	{ -ENODATA, "ADSP_ENEEDMORE" },
	{ -EADV, "ADSP_ERR_MAX" },
	{ -ENOMEM, "ADSP_ENOMEMORY" },
	{ -ENODEV, "ADSP_ENOTEXIST" },
	{ -EADV, "ADSP_ERR_MAX" },
};

static const struct adsp_err_code *adsp_err_lookup(u32 adsp_error)
{
	unsigned int last = ARRAY_SIZE(adsp_err_code_info) - 1;

	return &adsp_err_code_info[min(adsp_error, last)];
}

int adsp_err_get_lnx_err_code(u32 adsp_error)
{
	return adsp_err_lookup(adsp_error)->lnx_err_code;
}
EXPORT_SYMBOL_GPL(adsp_err_get_lnx_err_code);

char *adsp_err_get_err_str(u32 adsp_error)
{
	return adsp_err_lookup(adsp_error)->adsp_err_str;
}
EXPORT_SYMBOL_GPL(adsp_err_get_err_str);
