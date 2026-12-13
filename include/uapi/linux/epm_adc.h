#ifndef _UAPI_EPM_ADC_H
#define _UAPI_EPM_ADC_H

#include <linux/types.h>
#include <linux/ioctl.h>

struct epm_chan_request {
	/* EPM ADC device index. 0 - ADC1, 1 - ADC2 */
	__u32 device_idx;
	/* Channel number within the EPM ADC device  */
	__u32 channel_idx;
	/* The data meaningful for each individual channel whether it is
	 * voltage, current etc. */
	__s32 physical;
};

struct epm_psoc_init_resp {
	__u8	cmd;
	__u8	version;
	__u8	compatible_ver;
	__u8	firm_ver[3];
	__u8	num_dev;
	__u8	num_channel;
};

struct epm_psoc_channel_configure {
	__u8		cmd;
	__u8		device_num;
	__u32	channel_num;
};

struct epm_psoc_set_avg {
	__u8	cmd;
	__u8	avg_period;
	__u8	return_code;
};

struct epm_psoc_get_data {
	__u8		cmd;
	__u8		dev_num;
	__u8		chan_num;
	__u32	timestamp_resp_value;
	__s16		reading_raw;
	__s32		reading_value;
};

struct epm_psoc_get_buffered_data {
	__u8		cmd;
	__u8		dev_num;
	__u8		status_mask;
	__u8		chan_idx;
	__u32	chan_mask;
	__u32	timestamp_start;
	__u32	timestamp_end;
	__u8		buff_data[48];
};

struct epm_psoc_system_time_stamp {
	__u8		cmd;
	__u32	timestamp;
};

struct epm_psoc_set_channel {
	__u8		cmd;
	__u8		dev_num;
	__u32	channel_mask;
};

struct result_buffer {
	__u32	channel;
	__u32	avg_buffer_sample;
	__u32	result;
};

struct epm_psoc_get_avg_buffered_switch_data {
	__u8			cmd;
	__u8			status;
	__u32		timestamp_start;
	__u32		channel_mask;
	__u8			avg_data[54];
	struct result_buffer	data[54];
};

struct epm_psoc_set_channel_switch {
	__u8		cmd;
	__u8		dev;
	__u32	delay;
};

struct epm_psoc_set_vadc {
	__u8		cmd;
	__u8		vadc_dev;
	__u32	vadc_voltage;
};

struct epm_chan_properties {
	__u32 resistorvalue;
	__u32 gain;
};

struct epm_marker_level {
	__u8		level;
};

struct epm_gpio_buffer_request {
	__u8		cmd;
	__u8		bitmask_monitor_pin;
	__u8		status;
};

struct epm_get_gpio_buffer_resp {
	__u8		cmd;
	__u8		status;
	__u8		bitmask_monitor_pin;
	__u32	timestamp;
};

struct epm_get_high_res_avg_data {
	__u8		cmd;
	__u8		status;
	__u32	channel_mask;
	__u32	timestamp;
	__u8		buf_data[54];
};

struct epm_generic_request {
	__u8		buf[64];
};


#define EPM_ADC_IOCTL_CODE		0x91

#define EPM_ADC_REQUEST		_IOWR(EPM_ADC_IOCTL_CODE, 1,	\
					struct epm_chan_request)

#define EPM_ADC_INIT		_IOR(EPM_ADC_IOCTL_CODE, 2,	\
					     __u32)

#define EPM_ADC_DEINIT		_IOR(EPM_ADC_IOCTL_CODE, 3,	\
					     __u32)

#define EPM_MARKER1_REQUEST	_IOR(EPM_ADC_IOCTL_CODE, 90,	\
						__u32)


#define EPM_MARKER1_RELEASE	_IOR(EPM_ADC_IOCTL_CODE, 91,	\
						__u32)

#define EPM_MARKER1_SET_LEVEL	_IOWR(EPM_ADC_IOCTL_CODE, 92,	\
						__u32)

#define EPM_MARKER2_REQUEST	_IOR(EPM_ADC_IOCTL_CODE, 93,	\
						__u32)

#define EPM_MARKER2_SET_LEVEL	_IOWR(EPM_ADC_IOCTL_CODE, 94,	\
						__u32)

#define EPM_MARKER2_RELEASE	_IOR(EPM_ADC_IOCTL_CODE, 95,	\
						__u32)

#define EPM_PSOC_ADC_INIT		_IOWR(EPM_ADC_IOCTL_CODE, 4, \
					struct epm_psoc_init_resp)

#define EPM_PSOC_ADC_CHANNEL_ENABLE	_IOWR(EPM_ADC_IOCTL_CODE, 5, \
					struct epm_psoc_channel_configure)

#define EPM_PSOC_ADC_CHANNEL_DISABLE	_IOWR(EPM_ADC_IOCTL_CODE, 6, \
					struct epm_psoc_channel_configure)

#define EPM_PSOC_ADC_SET_AVERAGING	_IOWR(EPM_ADC_IOCTL_CODE, 7, \
					struct epm_psoc_set_avg)

#define EPM_PSOC_ADC_GET_LAST_MEASUREMENT	_IOWR(EPM_ADC_IOCTL_CODE, 8, \
						struct epm_psoc_get_data)

#define EPM_PSOC_ADC_GET_BUFFERED_DATA		_IOWR(EPM_ADC_IOCTL_CODE, 9, \
					struct epm_psoc_get_buffered_data)

#define EPM_PSOC_ADC_GET_SYSTEM_TIMESTAMP	_IOWR(EPM_ADC_IOCTL_CODE, 10, \
					struct epm_psoc_system_time_stamp)

#define EPM_PSOC_ADC_SET_SYSTEM_TIMESTAMP	_IOWR(EPM_ADC_IOCTL_CODE, 11, \
					struct epm_psoc_system_time_stamp)

#define EPM_PSOC_ADC_GET_AVERAGE_DATA		_IOWR(EPM_ADC_IOCTL_CODE, 12, \
				struct epm_psoc_get_avg_buffered_switch_data)

#define EPM_PSOC_SET_CHANNEL_SWITCH		_IOWR(EPM_ADC_IOCTL_CODE, 13, \
					struct epm_psoc_set_channel_switch)

#define EPM_PSOC_CLEAR_BUFFER			_IOWR(EPM_ADC_IOCTL_CODE, 14, \
						__u32)

#define EPM_PSOC_ADC_SET_VADC_REFERENCE		_IOWR(EPM_ADC_IOCTL_CODE, 15, \
						struct epm_psoc_set_vadc)

#define EPM_PSOC_ADC_DEINIT		_IOWR(EPM_ADC_IOCTL_CODE, 16,	\
							     __u32)

#define EPM_PSOC_GPIO_BUFFER_REQUEST	_IOWR(EPM_ADC_IOCTL_CODE, 17,	\
					struct epm_gpio_buffer_request)

#define EPM_PSOC_GET_GPIO_BUFFER_DATA	_IOWR(EPM_ADC_IOCTL_CODE, 18,	\
					struct epm_get_gpio_buffer_resp)

#define EPM_PSOC_PAUSE_CONVERSION_REQUEST _IOWR(EPM_ADC_IOCTL_CODE, 19,	\
								__u32)

#define EPM_PSOC_UNPAUSE_CONVERSION_REQUEST _IOWR(EPM_ADC_IOCTL_CODE, 20, \
								__u32)

#define EPM_PSOC_16_BIT_AVERAGED_REQUEST	_IOWR(EPM_ADC_IOCTL_CODE, 21, \
					struct epm_get_high_res_avg_data)

#define EPM_PSOC_GENERIC_REQUEST		_IOWR(EPM_ADC_IOCTL_CODE, 22, \
					struct epm_generic_request)

#endif /* _UAPI_EPM_ADC_H */
