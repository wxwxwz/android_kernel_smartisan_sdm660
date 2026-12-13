#ifndef __UAPI_MSM_MERCURY_H
#define __UAPI_MSM_MERCURY_H


#include <linux/types.h>
#include <linux/ioctl.h>

#define MSM_MERCURY_HW_VERSION_REG  0x0004/* this offset does not exist in HW*/

#define OUTPUT_H2V1  0
#define OUTPUT_H2V2  1
#define OUTPUT_BYTE  6

#define MSM_MERCURY_MODE_REALTIME_ENCODE 0
#define MSM_MERCURY_MODE_OFFLINE_ENCODE 1
#define MSM_MERCURY_MODE_REALTIME_ROTATION 2
#define MSM_MERCURY_MODE_OFFLINE_ROTATION 3

#define MSM_MERCURY_EVT_RESET       1
#define MSM_MERCURY_EVT_FRAMEDONE	2
#define MSM_MERCURY_EVT_ERR         3
#define MSM_MERCURY_EVT_UNBLOCK     4

#define MSM_MERCURY_HW_CMD_TYPE_READ      0
#define MSM_MERCURY_HW_CMD_TYPE_WRITE     1
#define MSM_MERCURY_HW_CMD_TYPE_WRITE_OR  2
#define MSM_MERCURY_HW_CMD_TYPE_UWAIT     3
#define MSM_MERCURY_HW_CMD_TYPE_MWAIT     4
#define MSM_MERCURY_HW_CMD_TYPE_MDELAY    5
#define MSM_MERCURY_HW_CMD_TYPE_UDELAY    6

#define MSM_MCR_IOCTL_MAGIC 'g'

#define MSM_MCR_IOCTL_GET_HW_VERSION \
	_IOW(MSM_MCR_IOCTL_MAGIC, 1, struct msm_mercury_hw_cmd *)

#define MSM_MCR_IOCTL_RESET \
	_IOW(MSM_MCR_IOCTL_MAGIC, 2, struct msm_mercury_ctrl_cmd *)

#define MSM_MCR_IOCTL_STOP \
	_IOW(MSM_MCR_IOCTL_MAGIC, 3, struct msm_mercury_hw_cmds *)

#define MSM_MCR_IOCTL_START \
	_IOW(MSM_MCR_IOCTL_MAGIC, 4, struct msm_mercury_hw_cmds *)

#define MSM_MCR_IOCTL_INPUT_BUF_CFG \
	_IOW(MSM_MCR_IOCTL_MAGIC, 5, struct msm_mercury_buf *)

#define MSM_MCR_IOCTL_INPUT_GET \
	_IOW(MSM_MCR_IOCTL_MAGIC, 6, struct msm_mercury_buf *)

#define MSM_MCR_IOCTL_INPUT_GET_UNBLOCK \
	_IOW(MSM_MCR_IOCTL_MAGIC, 7, int)

#define MSM_MCR_IOCTL_OUTPUT_BUF_CFG \
	_IOW(MSM_MCR_IOCTL_MAGIC, 8, struct msm_mercury_buf *)

#define MSM_MCR_IOCTL_OUTPUT_GET \
	_IOW(MSM_MCR_IOCTL_MAGIC, 9, struct msm_mercury_buf *)

#define MSM_MCR_IOCTL_OUTPUT_GET_UNBLOCK \
	_IOW(MSM_MCR_IOCTL_MAGIC, 10, int)

#define MSM_MCR_IOCTL_EVT_GET \
	_IOW(MSM_MCR_IOCTL_MAGIC, 11, struct msm_mercury_ctrl_cmd *)

#define MSM_MCR_IOCTL_EVT_GET_UNBLOCK \
	_IOW(MSM_MCR_IOCTL_MAGIC, 12, int)

#define MSM_MCR_IOCTL_HW_CMD \
	_IOW(MSM_MCR_IOCTL_MAGIC, 13, struct msm_mercury_hw_cmd *)

#define MSM_MCR_IOCTL_HW_CMDS \
	_IOW(MSM_MCR_IOCTL_MAGIC, 14, struct msm_mercury_hw_cmds *)

#define MSM_MCR_IOCTL_TEST_DUMP_REGION \
	_IOW(MSM_MCR_IOCTL_MAGIC, 15, unsigned long)

struct msm_mercury_ctrl_cmd {
	__u32 type;
	__u32 len;
	void     *value;
};

struct msm_mercury_buf {
	__u32 type;
	int      fd;
	void     *vaddr;
	__u32 y_off;
	__u32 y_len;
	__u32 framedone_len;
	__u32 cbcr_off;
	__u32 cbcr_len;
	__u32 num_of_mcu_rows;
	__u32 offset;
};

struct msm_mercury_hw_cmd {

	__u32 type:4;
	/* n microseconds of timeout for WAIT */
	/* n microseconds of time for DELAY */
	/* repeat n times for READ/WRITE */
	/* max is 0xFFF, 4095 */
	__u32 n:12;
	__u32 offset:16;
	__u32 mask;
	union {
		/* for single READ/WRITE/WAIT, n = 1 */
		__u32 data;
		__u32 *pdata;/* for multiple READ/WRITE/WAIT, n > 1 */
	};
};

struct msm_mercury_hw_cmds {
	__u32 m;	/* number of elements in the hw_cmd array */
	struct msm_mercury_hw_cmd hw_cmd[1];
};

#endif /* __UAPI_MSM_MERCURY_H */
