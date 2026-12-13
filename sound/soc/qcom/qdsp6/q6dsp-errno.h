/* SPDX-License-Identifier: GPL-2.0 */

#ifndef __Q6DSP_ERR_NO_H__
#define __Q6DSP_ERR_NO_H__
#include <linux/kernel.h>
#include <linux/of.h>

/* Success. The operation completed with no errors. */
#define ADSP_EOK          0x00000000
/* General failure. */
#define ADSP_EFAILED      0x00000001
/* Bad operation parameter. */
#define ADSP_EBADPARAM    0x00000002
/* Unsupported routine or operation. */
#define ADSP_EUNSUPPORTED 0x00000003
/* Unsupported version. */
#define ADSP_EVERSION     0x00000004
/* Unexpected problem encountered. */
#define ADSP_EUNEXPECTED  0x00000005
/* Unhandled problem occurred. */
#define ADSP_EPANIC       0x00000006
/* Unable to allocate resource. */
#define ADSP_ENORESOURCE  0x00000007
/* Invalid handle. */
#define ADSP_EHANDLE      0x00000008
/* Operation is already processed. */
#define ADSP_EALREADY     0x00000009
/* Operation is not ready to be processed. */
#define ADSP_ENOTREADY    0x0000000A
/* Operation is pending completion. */
#define ADSP_EPENDING     0x0000000B
/* Operation could not be accepted or processed. */
#define ADSP_EBUSY        0x0000000C
/* Operation aborted due to an error. */
#define ADSP_EABORTED     0x0000000D
/* Operation preempted by a higher priority. */
#define ADSP_EPREEMPTED   0x0000000E
/* Operation requests intervention to complete. */
#define ADSP_ECONTINUE    0x0000000F
/* Operation requests immediate intervention to complete. */
#define ADSP_EIMMEDIATE   0x00000010
/* Operation is not implemented. */
#define ADSP_ENOTIMPL     0x00000011
/* Operation needs more data or resources. */
#define ADSP_ENEEDMORE    0x00000012
/* Operation does not have memory. */
#define ADSP_ENOMEMORY    0x00000014
/* Item does not exist. */
#define ADSP_ENOTEXIST    0x00000015
/* Osborn firmware reserves status 19 and uses 22 for unknown errors. */
static inline int q6dsp_status_error(struct device *dev, u32 status)
{
	static const struct {
		int error;
		const char *name;
	} osborn_errors[] = {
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
	unsigned int i;

	if (!status)
		return 0;
	if (!IS_ENABLED(CONFIG_SND_SOC_OSBORN) ||
	    !of_machine_is_compatible("smartisan,osborn")) {
		dev_err(dev, "DSP returned error[%x]\n", status);
		return -EINVAL;
	}
	i = min_t(u32, status, ARRAY_SIZE(osborn_errors) - 1);
	dev_err(dev, "DSP returned %s [%x]\n", osborn_errors[i].name, status);
	return osborn_errors[i].error;
}


#endif /*__Q6DSP_ERR_NO_H__ */
