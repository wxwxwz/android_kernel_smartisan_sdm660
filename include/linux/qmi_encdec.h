/* SPDX-License-Identifier: GPL-2.0-only */
/* Osborn source compatibility for rebuilt QMI message descriptors. */
#ifndef _LINUX_QMI_ENCDEC_H
#define _LINUX_QMI_ENCDEC_H

#include <linux/errno.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/unaligned.h>

#define QMI_REQUEST_CONTROL_FLAG QMI_REQUEST
#define QMI_RESPONSE_CONTROL_FLAG QMI_RESPONSE
#define QMI_INDICATION_CONTROL_FLAG QMI_INDICATION
#define QMI_HEADER_SIZE 7

/* Use the ACK enum values, including QMI_EOTI. Rebuild descriptor tables. */
struct elem_info {
	enum qmi_elem_type data_type;
	u32 elem_len;
	u32 elem_size;
	enum qmi_array_type is_array;
	u8 tlv_type;
	u32 offset;
	const struct elem_info *ei_array;
};

struct msg_desc {
	u16 msg_id;
	int max_msg_len;
	const struct elem_info *ei_array;
};

static inline void encode_qmi_header(u8 *buf, u8 type, u16 txn, u16 id, u16 len)
{
	buf[0] = type;
	put_unaligned_le16(txn, buf + 1);
	put_unaligned_le16(id, buf + 3);
	put_unaligned_le16(len, buf + 5);
}

static inline void decode_qmi_header(const u8 *buf, u8 *type, u16 *txn,
				     u16 *id, u16 *len)
{
	*type = buf[0];
	*txn = get_unaligned_le16(buf + 1);
	*id = get_unaligned_le16(buf + 3);
	*len = get_unaligned_le16(buf + 5);
}

#ifdef CONFIG_QMI_ENCDEC
int qmi_kernel_encode(struct msg_desc *desc, void *out, u32 len, void *in);
int qmi_kernel_decode(struct msg_desc *desc, void *out, void *in, u32 len);
bool qmi_verify_max_msg_len(struct msg_desc *desc);
#else
static inline int qmi_kernel_encode(struct msg_desc *desc, void *out, u32 len,
				    void *in)
{
	return -EOPNOTSUPP;
}
static inline int qmi_kernel_decode(struct msg_desc *desc, void *out, void *in,
				    u32 len)
{
	return -EOPNOTSUPP;
}
static inline bool qmi_verify_max_msg_len(struct msg_desc *desc)
{
	return false;
}
#endif

#endif
