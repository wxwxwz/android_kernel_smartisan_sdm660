// SPDX-License-Identifier: GPL-2.0-only
/*
 * Smartisan OS105 memshare service.
 *
 * The 4.4 vendor driver registers QMI service 0x34 and gives the modem
 * physically contiguous DMA buffers.  6.18 already provides the QRTR/QMI
 * server primitives, so this driver keeps the wire ABI while using the
 * upstream qmi_elem_info and qcom_scm_assign_mem interfaces.
 */

#include <linux/dma-mapping.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/soc/qcom/qmi.h>
#include <linux/firmware/qcom/qcom_scm.h>
#include <dt-bindings/firmware/qcom,scm.h>

#define OSBORN_MEMSHARE_SERVICE 0x34
#define OSBORN_MEMSHARE_VERSION 1
#define OSBORN_MEMSHARE_INSTANCE 1

#define MEM_ALLOC_GENERIC_REQ 0x22
#define MEM_ALLOC_GENERIC_RESP 0x22
#define MEM_FREE_GENERIC_REQ 0x23
#define MEM_FREE_GENERIC_RESP 0x23
#define MEM_QUERY_SIZE_REQ 0x24
#define MEM_QUERY_SIZE_RESP 0x24

#define MEMSHARE_MAX_CLIENTS 10
#define MEMSHARE_MAX_BLOCKS 64
#define MEMSHARE_GUARD_BYTES SZ_4K

/* The legacy GPS client remains part of the vendor ABI. */
#define MEM_ALLOC_REQ 0x20
#define MEM_FREE_REQ 0x21

enum osborn_mem_proc {
	MEM_PROC_MPSS = 0,
	MEM_PROC_ADSP = 1,
	MEM_PROC_WCNSS = 2,
};

struct osborn_mem_addr {
	__u64 phy_addr;
	__u32 num_bytes;
};

struct osborn_alloc_req {
	__u32 num_bytes;
	__u32 client_id;
	__u32 proc_id;
	__u32 sequence_id;
	__u8 alloc_contiguous_valid;
	__u8 alloc_contiguous;
	__u8 block_alignment_valid;
	__u32 block_alignment;
};

struct osborn_legacy_alloc_req {
	__u32 num_bytes;
	__u8 block_alignment_valid;
	__u32 block_alignment;
};

struct osborn_legacy_alloc_resp {
	__u16 result;
	__u8 handle_valid;
	__u64 handle;
	__u8 num_bytes_valid;
	__u32 num_bytes;
};

struct osborn_legacy_free_req {
	__u64 handle;
};

struct osborn_legacy_free_resp {
	__u16 result;
};

struct osborn_alloc_resp {
	struct qmi_response_type_v01 resp;
	__u8 sequence_id_valid;
	__u32 sequence_id;
	__u8 addr_valid;
	__u32 addr_len;
	struct osborn_mem_addr addr[MEMSHARE_MAX_BLOCKS];
};

struct osborn_free_req {
	__u32 addr_len;
	struct osborn_mem_addr addr[MEMSHARE_MAX_BLOCKS];
	__u8 client_id_valid;
	__u32 client_id;
	__u8 proc_id_valid;
	__u32 proc_id;
};

struct osborn_free_resp {
	struct qmi_response_type_v01 resp;
};

struct osborn_query_req {
	__u32 client_id;
	__u8 proc_id_valid;
	__u32 proc_id;
};

struct osborn_query_resp {
	struct qmi_response_type_v01 resp;
	__u8 size_valid;
	__u32 size;
};

struct osborn_mem_block {
	struct device *dev;
	void *virt;
	dma_addr_t dma;
	__u32 client_id;
	__u32 proc_id;
	__u32 size;
	__u32 alloc_size;
	__u32 sequence_id;
	bool guaranteed;
	bool client_request;
	bool allocated;
};

struct osborn_memshare {
	struct device *dev;
	struct qmi_handle qmi;
	struct mutex lock;
	struct osborn_mem_block blocks[MEMSHARE_MAX_CLIENTS];
	unsigned int count;
	void *ssr_cookie;
	struct notifier_block ssr_nb;
};

static int osborn_free_block(struct osborn_memshare *ms,
				     struct osborn_mem_block *block);

static const struct qmi_elem_info osborn_legacy_alloc_req_ei[] = {
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1,
	  .elem_size = sizeof(__u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x01,
	  .offset = offsetof(struct osborn_legacy_alloc_req, num_bytes) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1,
	  .elem_size = sizeof(__u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10,
	  .offset = offsetof(struct osborn_legacy_alloc_req,
			     block_alignment_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1,
	  .elem_size = sizeof(__u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x10,
	  .offset = offsetof(struct osborn_legacy_alloc_req, block_alignment) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_legacy_alloc_resp_ei[] = {
	{ .data_type = QMI_SIGNED_2_BYTE_ENUM, .elem_len = 1,
	  .elem_size = sizeof(__u16), .array_type = NO_ARRAY,
	  .tlv_type = 0x01,
	  .offset = offsetof(struct osborn_legacy_alloc_resp, result) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1,
	  .elem_size = sizeof(__u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10,
	  .offset = offsetof(struct osborn_legacy_alloc_resp, handle_valid) },
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1,
	  .elem_size = sizeof(__u64), .array_type = NO_ARRAY,
	  .tlv_type = 0x10,
	  .offset = offsetof(struct osborn_legacy_alloc_resp, handle) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1,
	  .elem_size = sizeof(__u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x11,
	  .offset = offsetof(struct osborn_legacy_alloc_resp,
			     num_bytes_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1,
	  .elem_size = sizeof(__u32), .array_type = NO_ARRAY,
	  .tlv_type = 0x11,
	  .offset = offsetof(struct osborn_legacy_alloc_resp, num_bytes) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_legacy_free_req_ei[] = {
	{ .data_type = QMI_UNSIGNED_8_BYTE, .elem_len = 1,
	  .elem_size = sizeof(__u64), .array_type = NO_ARRAY,
	  .tlv_type = 0x01,
	  .offset = offsetof(struct osborn_legacy_free_req, handle) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_legacy_free_resp_ei[] = {
	{ .data_type = QMI_SIGNED_2_BYTE_ENUM, .elem_len = 1,
	  .elem_size = sizeof(__u16), .array_type = NO_ARRAY,
	  .tlv_type = 0x01,
	  .offset = offsetof(struct osborn_legacy_free_resp, result) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_addr_ei[] = {
	{
		.data_type = QMI_UNSIGNED_8_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(__u64),
		.array_type = NO_ARRAY,
		.tlv_type = 0x01,
		.offset = offsetof(struct osborn_mem_addr, phy_addr),
	},
	{
		.data_type = QMI_UNSIGNED_4_BYTE,
		.elem_len = 1,
		.elem_size = sizeof(__u32),
		.array_type = NO_ARRAY,
		.tlv_type = 0x02,
		.offset = offsetof(struct osborn_mem_addr, num_bytes),
	},
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_alloc_req_ei[] = {
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x01, .offset = offsetof(struct osborn_alloc_req, num_bytes) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x02, .offset = offsetof(struct osborn_alloc_req, client_id) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x03, .offset = offsetof(struct osborn_alloc_req, proc_id) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x04, .offset = offsetof(struct osborn_alloc_req, sequence_id) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_alloc_req, alloc_contiguous_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_alloc_req, alloc_contiguous) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x11, .offset = offsetof(struct osborn_alloc_req, block_alignment_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x11, .offset = offsetof(struct osborn_alloc_req, block_alignment) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_alloc_resp_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01), .array_type = NO_ARRAY, .tlv_type = 0x02, .offset = offsetof(struct osborn_alloc_resp, resp), .ei_array = qmi_response_type_v01_ei },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_alloc_resp, sequence_id_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_alloc_resp, sequence_id) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x11, .offset = offsetof(struct osborn_alloc_resp, addr_valid) },
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x11, .offset = offsetof(struct osborn_alloc_resp, addr_len) },
	{ .data_type = QMI_STRUCT, .elem_len = MEMSHARE_MAX_BLOCKS, .elem_size = sizeof(struct osborn_mem_addr), .array_type = VAR_LEN_ARRAY, .tlv_type = 0x11, .offset = offsetof(struct osborn_alloc_resp, addr), .ei_array = osborn_addr_ei },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_free_req_ei[] = {
	{ .data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x01, .offset = offsetof(struct osborn_free_req, addr_len) },
	{ .data_type = QMI_STRUCT, .elem_len = MEMSHARE_MAX_BLOCKS, .elem_size = sizeof(struct osborn_mem_addr), .array_type = VAR_LEN_ARRAY, .tlv_type = 0x01, .offset = offsetof(struct osborn_free_req, addr), .ei_array = osborn_addr_ei },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_free_req, client_id_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_free_req, client_id) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x11, .offset = offsetof(struct osborn_free_req, proc_id_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x11, .offset = offsetof(struct osborn_free_req, proc_id) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_free_resp_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01), .array_type = NO_ARRAY, .tlv_type = 0x02, .offset = offsetof(struct osborn_free_resp, resp), .ei_array = qmi_response_type_v01_ei },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_query_req_ei[] = {
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x01, .offset = offsetof(struct osborn_query_req, client_id) },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_query_req, proc_id_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_query_req, proc_id) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static const struct qmi_elem_info osborn_query_resp_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1, .elem_size = sizeof(struct qmi_response_type_v01), .array_type = NO_ARRAY, .tlv_type = 0x02, .offset = offsetof(struct osborn_query_resp, resp), .ei_array = qmi_response_type_v01_ei },
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(__u8), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_query_resp, size_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(__u32), .array_type = NO_ARRAY, .tlv_type = 0x10, .offset = offsetof(struct osborn_query_resp, size) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY },
};

static struct osborn_memshare *osborn_memshare_from_qmi(struct qmi_handle *qmi)
{
	return container_of(qmi, struct osborn_memshare, qmi);
}

static struct osborn_mem_block *osborn_find_block(struct osborn_memshare *ms,
						  __u32 client_id, __u32 proc_id)
{
	unsigned int i;

	for (i = 0; i < ms->count; i++)
		if (ms->blocks[i].client_id == client_id &&
		    ms->blocks[i].proc_id == proc_id)
			return &ms->blocks[i];

	return NULL;
}

static int osborn_assign_to_mss(struct osborn_mem_block *block)
{
	u64 source = BIT(QCOM_SCM_VMID_HLOS);
	const struct qcom_scm_vmperm dest[] = {
		{ .vmid = QCOM_SCM_VMID_HLOS, .perm = QCOM_SCM_PERM_RW },
		{ .vmid = QCOM_SCM_VMID_MSS_MSA, .perm = QCOM_SCM_PERM_RW },
	};

	return qcom_scm_assign_mem(block->dma, block->alloc_size, &source, dest,
					ARRAY_SIZE(dest));
}

static int osborn_assign_to_hlos(struct osborn_mem_block *block)
{
	u64 source = BIT(QCOM_SCM_VMID_HLOS) | BIT(QCOM_SCM_VMID_MSS_MSA);
	const struct qcom_scm_vmperm dest = {
		.vmid = QCOM_SCM_VMID_HLOS,
		.perm = QCOM_SCM_PERM_RWX,
	};

	return qcom_scm_assign_mem(block->dma, block->alloc_size, &source, &dest, 1);
}

static int osborn_alloc_block(struct osborn_memshare *ms,
				      struct osborn_mem_block *block, __u32 size)
{
	if (block->allocated)
		return 0;

	block->size = size;
	block->alloc_size = ALIGN(size, SZ_4K);
	block->virt = dma_alloc_attrs(ms->dev, block->alloc_size, &block->dma,
						GFP_KERNEL | __GFP_ZERO,
						DMA_ATTR_NO_KERNEL_MAPPING);
	if (!block->virt)
		return -ENOMEM;

	if (block->proc_id == MEM_PROC_MPSS && osborn_assign_to_mss(block)) {
		dev_err(ms->dev, "memshare: SCM assignment failed for client %u\n",
			block->client_id);
		dma_free_attrs(ms->dev, block->alloc_size, block->virt, block->dma,
				DMA_ATTR_NO_KERNEL_MAPPING);
		block->virt = NULL;
		return -EACCES;
	}

	block->allocated = true;
	return 0;
}

static void osborn_memshare_alloc_legacy(struct qmi_handle *qmi,
					struct sockaddr_qrtr *sq,
					struct qmi_txn *txn, const void *decoded)
{
	struct osborn_memshare *ms = osborn_memshare_from_qmi(qmi);
	const struct osborn_legacy_alloc_req *req = decoded;
	struct osborn_legacy_alloc_resp resp = { .result = QMI_RESULT_FAILURE_V01 };
	struct osborn_mem_block *block;
	int ret;

	mutex_lock(&ms->lock);
	block = osborn_find_block(ms, 0, MEM_PROC_MPSS);
	if (!block) {
		resp.result = QMI_RESULT_FAILURE_V01;
		mutex_unlock(&ms->lock);
		goto reply;
	}
	if (!block->allocated)
		ret = osborn_alloc_block(ms, block, req->num_bytes);
	else if (req->num_bytes > block->size)
		ret = -ENOMEM;
	else
		ret = 0;
	if (!ret) {
		resp.result = QMI_RESULT_SUCCESS_V01;
		resp.handle_valid = 1;
		resp.handle = block->dma;
		resp.num_bytes_valid = 1;
		resp.num_bytes = block->size;
	}
	mutex_unlock(&ms->lock);

reply:
	ret = qmi_send_response(qmi, sq, txn, MEM_ALLOC_REQ,
					sizeof(resp), osborn_legacy_alloc_resp_ei, &resp);
	if (ret)
		dev_err(ms->dev, "memshare: legacy alloc response failed: %d\n", ret);
}

static void osborn_memshare_free_legacy(struct qmi_handle *qmi,
					struct sockaddr_qrtr *sq,
					struct qmi_txn *txn, const void *decoded)
{
	struct osborn_memshare *ms = osborn_memshare_from_qmi(qmi);
	const struct osborn_legacy_free_req *req = decoded;
	struct osborn_legacy_free_resp resp = { .result = QMI_RESULT_FAILURE_V01 };
	unsigned int i;

	mutex_lock(&ms->lock);
	for (i = 0; i < ms->count; i++) {
		struct osborn_mem_block *block = &ms->blocks[i];

		if (block->allocated && block->dma == req->handle) {
			if (!block->guaranteed && osborn_free_block(ms, block))
				resp.result = QMI_RESULT_FAILURE_V01;
			else
				resp.result = QMI_RESULT_SUCCESS_V01;
			break;
		}
	}
	mutex_unlock(&ms->lock);

	if (qmi_send_response(qmi, sq, txn, MEM_FREE_REQ, sizeof(resp),
				      osborn_legacy_free_resp_ei, &resp))
		dev_err(ms->dev, "memshare: legacy free response failed\n");
}

static int osborn_free_block(struct osborn_memshare *ms,
				     struct osborn_mem_block *block)
{
	if (!block->allocated || block->guaranteed)
		return 0;

	if (block->proc_id == MEM_PROC_MPSS && osborn_assign_to_hlos(block)) {
		dev_err(ms->dev, "memshare: SCM reclaim failed for client %u\n",
			block->client_id);
		return -EACCES;
	}
	dma_free_attrs(ms->dev, block->alloc_size, block->virt, block->dma,
			DMA_ATTR_NO_KERNEL_MAPPING);
	block->virt = NULL;
	block->dma = 0;
	block->size = 0;
	block->alloc_size = 0;
	block->allocated = false;
	return 0;
}

static void osborn_release_blocks(struct osborn_memshare *ms)
{
	unsigned int i;

	for (i = 0; i < ms->count; i++) {
		ms->blocks[i].guaranteed = false;
		osborn_free_block(ms, &ms->blocks[i]);
	}
}

static void osborn_memshare_alloc(struct qmi_handle *qmi,
					struct sockaddr_qrtr *sq,
					struct qmi_txn *txn, const void *decoded)
{
	struct osborn_memshare *ms = osborn_memshare_from_qmi(qmi);
	const struct osborn_alloc_req *req = decoded;
	struct osborn_alloc_resp resp = { };
	struct osborn_mem_block *block;
	int ret;

	mutex_lock(&ms->lock);
	block = osborn_find_block(ms, req->client_id, req->proc_id);
	if (!block) {
		mutex_unlock(&ms->lock);
		resp.resp.result = QMI_RESULT_FAILURE_V01;
		resp.resp.error = QMI_ERR_INVALID_ID_V01;
		goto reply;
	}
	if (!block->allocated)
		ret = osborn_alloc_block(ms, block, req->num_bytes +
						(req->client_id == 1 ? MEMSHARE_GUARD_BYTES : 0));
	else if (req->num_bytes > block->size)
		ret = -ENOMEM;
	else
		ret = 0;
	if (!ret) {
		block->size = req->num_bytes;
		block->sequence_id = req->sequence_id;
		resp.resp.result = QMI_RESULT_SUCCESS_V01;
		resp.resp.error = QMI_ERR_NONE_V01;
		resp.sequence_id_valid = 1;
		resp.sequence_id = req->sequence_id;
		resp.addr_valid = 1;
		resp.addr_len = 1;
		resp.addr[0].phy_addr = block->dma;
		resp.addr[0].num_bytes = req->num_bytes;
	} else {
		resp.resp.result = QMI_RESULT_FAILURE_V01;
		resp.resp.error = QMI_ERR_NO_MEMORY_V01;
	}
	mutex_unlock(&ms->lock);

reply:
	ret = qmi_send_response(qmi, sq, txn, MEM_ALLOC_GENERIC_RESP,
				 sizeof(resp), osborn_alloc_resp_ei, &resp);
	if (ret)
		dev_err(ms->dev, "memshare: alloc response failed: %d\n", ret);
}

static void osborn_memshare_free(struct qmi_handle *qmi,
					struct sockaddr_qrtr *sq,
					struct qmi_txn *txn, const void *decoded)
{
	struct osborn_memshare *ms = osborn_memshare_from_qmi(qmi);
	const struct osborn_free_req *req = decoded;
	struct osborn_free_resp resp = {
		.resp = { .result = QMI_RESULT_SUCCESS_V01, .error = QMI_ERR_NONE_V01 },
	};
	struct osborn_mem_block *block = NULL;
	unsigned int i;

	mutex_lock(&ms->lock);
	/* The vendor service identifies a block by client/proc when supplied. */
	if (req->client_id_valid || req->proc_id_valid) {
		for (i = 0; i < ms->count; i++) {
			struct osborn_mem_block *candidate = &ms->blocks[i];

			if (!candidate->allocated)
				continue;
			if (req->client_id_valid &&
			    candidate->client_id != req->client_id)
				continue;
			if (req->proc_id_valid && candidate->proc_id != req->proc_id)
				continue;
			block = candidate;
			break;
		}
		if (!block)
			resp.resp.result = QMI_RESULT_FAILURE_V01;
		else if (!block->client_request || osborn_free_block(ms, block))
			resp.resp.result = QMI_RESULT_FAILURE_V01;
	} else {
		for (i = 0; i < req->addr_len && i < MEMSHARE_MAX_BLOCKS; i++) {
			unsigned int j;

			for (j = 0; j < ms->count; j++)
				if (ms->blocks[j].allocated &&
				    ms->blocks[j].dma == req->addr[i].phy_addr &&
				    (!ms->blocks[j].client_request ||
				     osborn_free_block(ms, &ms->blocks[j])))
					resp.resp.result = QMI_RESULT_FAILURE_V01;
		}
	}
	mutex_unlock(&ms->lock);

	if (qmi_send_response(qmi, sq, txn, MEM_FREE_GENERIC_RESP,
				      sizeof(resp), osborn_free_resp_ei, &resp) < 0)
		dev_err(ms->dev, "memshare: free response failed\n");
}

static void osborn_memshare_query(struct qmi_handle *qmi,
					struct sockaddr_qrtr *sq,
					struct qmi_txn *txn, const void *decoded)
{
	struct osborn_memshare *ms = osborn_memshare_from_qmi(qmi);
	const struct osborn_query_req *req = decoded;
	struct osborn_query_resp resp = {
		.resp = { .result = QMI_RESULT_SUCCESS_V01, .error = QMI_ERR_NONE_V01 },
		.size_valid = 1,
	};
	struct osborn_mem_block *block;

	mutex_lock(&ms->lock);
	block = osborn_find_block(ms, req->client_id,
					 req->proc_id_valid ? req->proc_id : MEM_PROC_MPSS);
	if (!block) {
		resp.resp.result = QMI_RESULT_FAILURE_V01;
		resp.resp.error = QMI_ERR_INVALID_ID_V01;
	} else {
		resp.size = block->size;
	}
	mutex_unlock(&ms->lock);

	qmi_send_response(qmi, sq, txn, MEM_QUERY_SIZE_RESP,
				  sizeof(resp), osborn_query_resp_ei, &resp);
}

static const struct qmi_msg_handler osborn_memshare_handlers[] = {
	{ .type = QMI_REQUEST, .msg_id = MEM_ALLOC_REQ,
	  .ei = osborn_legacy_alloc_req_ei,
	  .decoded_size = sizeof(struct osborn_legacy_alloc_req),
	  .fn = osborn_memshare_alloc_legacy },
	{ .type = QMI_REQUEST, .msg_id = MEM_FREE_REQ,
	  .ei = osborn_legacy_free_req_ei,
	  .decoded_size = sizeof(struct osborn_legacy_free_req),
	  .fn = osborn_memshare_free_legacy },
	{ .type = QMI_REQUEST, .msg_id = MEM_ALLOC_GENERIC_REQ, .ei = osborn_alloc_req_ei, .decoded_size = sizeof(struct osborn_alloc_req), .fn = osborn_memshare_alloc },
	{ .type = QMI_REQUEST, .msg_id = MEM_FREE_GENERIC_REQ, .ei = osborn_free_req_ei, .decoded_size = sizeof(struct osborn_free_req), .fn = osborn_memshare_free },
	{ .type = QMI_REQUEST, .msg_id = MEM_QUERY_SIZE_REQ, .ei = osborn_query_req_ei, .decoded_size = sizeof(struct osborn_query_req), .fn = osborn_memshare_query },
	{ },
};

static int osborn_memshare_ssr_notifier(struct notifier_block *nb,
						unsigned long event, void *data)
{
	struct osborn_memshare *ms = container_of(nb, struct osborn_memshare,
						  ssr_nb);
	unsigned int i;

	if (event != QCOM_SSR_AFTER_SHUTDOWN)
		return NOTIFY_DONE;

	mutex_lock(&ms->lock);
	for (i = 0; i < ms->count; i++) {
		struct osborn_mem_block *block = &ms->blocks[i];

		if (block->proc_id == MEM_PROC_MPSS && !block->guaranteed &&
		    osborn_free_block(ms, block))
			dev_err(ms->dev, "memshare: SSR reclaim deferred for client %u\n",
				block->client_id);
	}
	mutex_unlock(&ms->lock);

	dev_info(ms->dev, "memshare: reclaimed non-guaranteed MSS buffers\n");
	return NOTIFY_OK;
}

static int osborn_memshare_probe(struct platform_device *pdev)
{
	struct osborn_memshare *ms;
	struct device_node *child;
	int ret;

	ms = devm_kzalloc(&pdev->dev, sizeof(*ms), GFP_KERNEL);
	if (!ms)
		return -ENOMEM;
	ms->dev = &pdev->dev;
	mutex_init(&ms->lock);
	for_each_available_child_of_node(pdev->dev.of_node, child) {
		struct osborn_mem_block *block;
		const char *label;
		u32 configured_size;

		if (ms->count == MEMSHARE_MAX_CLIENTS)
			break;
		block = &ms->blocks[ms->count];
		if (of_property_read_u32(child, "qcom,client-id", &block->client_id) ||
		    of_property_read_u32(child, "qcom,peripheral-size", &configured_size) ||
		    of_property_read_string(child, "label", &label))
			continue;
		block->size = 0;
		block->dev = &pdev->dev;
		block->proc_id = !strcmp(label, "adsp") ? MEM_PROC_ADSP :
				 !strcmp(label, "wcnss") ? MEM_PROC_WCNSS : MEM_PROC_MPSS;
		block->guaranteed = of_property_read_bool(child, "qcom,allocate-boot-time");
		block->client_request = of_property_read_bool(child,
						"qcom,allocate-on-request");
		if (block->guaranteed && configured_size) {
			ret = osborn_alloc_block(ms, block, configured_size +
					(block->client_id == 1 ? MEMSHARE_GUARD_BYTES : 0));
			if (ret)
				goto err_blocks;
		}
		ms->count++;
	}

	ret = qmi_handle_init(&ms->qmi, 4096, NULL, osborn_memshare_handlers);
	if (ret)
		goto err_blocks;
	ret = qmi_add_server(&ms->qmi, OSBORN_MEMSHARE_SERVICE,
				     OSBORN_MEMSHARE_VERSION, OSBORN_MEMSHARE_INSTANCE);
	if (ret) {
		qmi_handle_release(&ms->qmi);
		goto err_blocks;
	}
	ms->ssr_nb.notifier_call = osborn_memshare_ssr_notifier;
	ms->ssr_cookie = qcom_register_ssr_notifier("mpss", &ms->ssr_nb);
	if (IS_ERR(ms->ssr_cookie)) {
		ret = PTR_ERR(ms->ssr_cookie);
		qmi_handle_release(&ms->qmi);
		goto err_blocks;
	}
	platform_set_drvdata(pdev, ms);
	dev_info(&pdev->dev, "OS105 memshare service ready with %u clients\n", ms->count);
	return 0;

err_blocks:
	osborn_release_blocks(ms);
	return ret;
}

static void osborn_memshare_remove(struct platform_device *pdev)
{
	struct osborn_memshare *ms = platform_get_drvdata(pdev);

	if (ms->ssr_cookie)
		qcom_unregister_ssr_notifier(ms->ssr_cookie, &ms->ssr_nb);
	qmi_handle_release(&ms->qmi);
	osborn_release_blocks(ms);
}

static const struct of_device_id osborn_memshare_of_match[] = {
	{ .compatible = "qcom,memshare" },
	{ }
};
MODULE_DEVICE_TABLE(of, osborn_memshare_of_match);

static struct platform_driver osborn_memshare_driver = {
	.probe = osborn_memshare_probe,
	.remove = osborn_memshare_remove,
	.driver = {
		.name = "osborn-memshare",
		.of_match_table = osborn_memshare_of_match,
	},
};
module_platform_driver(osborn_memshare_driver);

MODULE_DESCRIPTION("Smartisan OS105 QMI memshare service");
MODULE_LICENSE("GPL");
