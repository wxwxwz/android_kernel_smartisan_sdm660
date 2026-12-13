#ifndef __LINUX_MSMB_CAMERA_H
#define __LINUX_MSMB_CAMERA_H

#include <uapi/media/msmb_camera.h>

#ifdef CONFIG_COMPAT
#include <linux/compat.h>
#include <linux/time32.h>

/* Camera private notifications retain the original 32-bit time ABI. */
struct msm_camera_event32 {
	__u32 type;
	union {
		compat_s64 value64;
		__u8 data[64];
	} u;
	__u32 pending;
	__u32 sequence;
	struct old_timespec32 timestamp;
	__u32 id;
	__u32 reserved[8];
};

#define MSM_CAM_V4L2_IOCTL_NOTIFY32 \
	_IOW('V', BASE_VIDIOC_PRIVATE + 30, struct msm_camera_event32)

#define MSM_CAM_V4L2_IOCTL_NOTIFY_META32 \
	_IOW('V', BASE_VIDIOC_PRIVATE + 31, struct msm_camera_event32)

#define MSM_CAM_V4L2_IOCTL_CMD_ACK32 \
	_IOW('V', BASE_VIDIOC_PRIVATE + 32, struct msm_camera_event32)

#define MSM_CAM_V4L2_IOCTL_NOTIFY_ERROR32 \
	_IOW('V', BASE_VIDIOC_PRIVATE + 33, struct msm_camera_event32)

#define MSM_CAM_V4L2_IOCTL_NOTIFY_DEBUG32 \
	_IOW('V', BASE_VIDIOC_PRIVATE + 34, struct msm_camera_event32)

#endif

#endif
