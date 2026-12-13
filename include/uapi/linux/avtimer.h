#ifndef _UAPI_AVTIMER_H
#define _UAPI_AVTIMER_H

#include <linux/types.h>

#include <linux/ioctl.h>

#define OSBORN_AVTIMER_MAJOR_NUM 100

#define IOCTL_GET_AVTIMER_TICK _IOR(OSBORN_AVTIMER_MAJOR_NUM, 0, __u64)

#endif
