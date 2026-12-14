// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
 * Smartisan Osborn IPC logging. Keep v3 dump prefixes and TSV messages.
 */
#include <linux/export.h>
#include <linux/of.h>
#include <linux/sched/clock.h>
#include <linux/slab.h>
#include <asm/arch_timer.h>
#include "ipc_logging_private.h"

void msg_encode_start(struct encode_context *msg, u32 type)
{
	if (!msg)
		return;
	msg->hdr.type = type;
	msg->hdr.size = 0;
	msg->offset = sizeof(msg->hdr);
}
EXPORT_SYMBOL(msg_encode_start);

void msg_encode_end(struct encode_context *msg)
{
	if (!msg || msg->offset < (int)sizeof(msg->hdr) || msg->offset > MAX_MSG_SIZE)
		return;
	msg->hdr.size = msg->offset - sizeof(msg->hdr);
	memcpy(msg->buff, &msg->hdr, sizeof(msg->hdr));
}
EXPORT_SYMBOL(msg_encode_end);

/* Reserve a whole field or leave the earlier message intact. */
static int osborn_tsv_put(struct encode_context *msg, u8 type,
			  const void *value, int size)
{
	struct tsv_header hdr;

	if (!msg || size < 0 || (size && !value) ||
	    msg->offset < (int)sizeof(hdr) ||
	    msg->offset > MAX_MSG_SIZE - (int)sizeof(hdr) ||
	    size > MAX_MSG_SIZE - msg->offset - (int)sizeof(hdr))
		return -EINVAL;
	hdr.type = type;
	hdr.size = size;
	memcpy(msg->buff + msg->offset, &hdr, sizeof(hdr));
	msg->offset += sizeof(hdr);
	if (size)
		memcpy(msg->buff + msg->offset, value, size);
	msg->offset += size;
	return 0;
}

int tsv_timestamp_write(struct encode_context *msg)
{
	u64 value = sched_clock();

	return osborn_tsv_put(msg, TSV_TYPE_TIMESTAMP, &value, sizeof(value));
}
EXPORT_SYMBOL(tsv_timestamp_write);

int tsv_qtimer_write(struct encode_context *msg)
{
	u64 value = __arch_counter_get_cntvct_stable();

	return osborn_tsv_put(msg, TSV_TYPE_QTIMER, &value, sizeof(value));
}
EXPORT_SYMBOL(tsv_qtimer_write);

int tsv_pointer_write(struct encode_context *msg, void *pointer)
{
	return osborn_tsv_put(msg, TSV_TYPE_POINTER, &pointer, sizeof(pointer));
}
EXPORT_SYMBOL(tsv_pointer_write);

int tsv_int32_write(struct encode_context *msg, s32 value)
{
	return osborn_tsv_put(msg, TSV_TYPE_INT32, &value, sizeof(value));
}
EXPORT_SYMBOL(tsv_int32_write);

int tsv_byte_array_write(struct encode_context *msg, void *data, int size)
{
	return osborn_tsv_put(msg, TSV_TYPE_BYTE_ARRAY, data, size);
}
EXPORT_SYMBOL(tsv_byte_array_write);

static int osborn_tsv_get(struct encode_context *msg, u8 type,
			  void *dst, int capacity, bool exact)
{
	struct tsv_header hdr;
	int end;

	if (!msg || !dst)
		return -EINVAL;
	end = sizeof(hdr) + msg->hdr.size;
	if (end > MAX_MSG_SIZE || msg->offset < (int)sizeof(hdr) ||
	    msg->offset > end - (int)sizeof(hdr))
		return -EINVAL;
	memcpy(&hdr, msg->buff + msg->offset, sizeof(hdr));
	if (hdr.type != type || hdr.size > capacity ||
	    (exact && hdr.size != capacity) ||
	    hdr.size > end - msg->offset - (int)sizeof(hdr))
		return -EINVAL;
	msg->offset += sizeof(hdr);
	memcpy(dst, msg->buff + msg->offset, hdr.size);
	msg->offset += hdr.size;
	return hdr.size;
}

void tsv_timestamp_read(struct encode_context *msg,
			struct decode_context *out, const char *fmt)
{
	u64 ns;
	unsigned long rem;

	if (!out || !out->buff || out->size <= 0 ||
	    osborn_tsv_get(msg, TSV_TYPE_TIMESTAMP, &ns, sizeof(ns), true) < 0)
		return;
	rem = do_div(ns, 1000000000U);
	IPC_SPRINTF_DECODE(out, "[%6u.%09lu%s/", (unsigned int)ns, rem, fmt);
}
EXPORT_SYMBOL(tsv_timestamp_read);

void tsv_qtimer_read(struct encode_context *msg,
		     struct decode_context *out, const char *fmt)
{
	u64 val;

	if (out && out->buff && out->size > 0 &&
	    osborn_tsv_get(msg, TSV_TYPE_QTIMER, &val, sizeof(val), true) >= 0)
		IPC_SPRINTF_DECODE(out, "%#18llx]%s", val, fmt);
}
EXPORT_SYMBOL(tsv_qtimer_read);

void tsv_pointer_read(struct encode_context *msg,
		      struct decode_context *out, const char *fmt)
{
	void *val;

	if (out && out->buff && out->size > 0 && fmt &&
	    osborn_tsv_get(msg, TSV_TYPE_POINTER, &val, sizeof(val), true) >= 0)
		IPC_SPRINTF_DECODE(out, fmt, val);
}
EXPORT_SYMBOL(tsv_pointer_read);

s32 tsv_int32_read(struct encode_context *msg,
		    struct decode_context *out, const char *fmt)
{
	s32 val;

	if (!out || !out->buff || out->size <= 0 || !fmt ||
	    osborn_tsv_get(msg, TSV_TYPE_INT32, &val, sizeof(val), true) < 0)
		return 0;
	IPC_SPRINTF_DECODE(out, fmt, val);
	return val;
}
EXPORT_SYMBOL(tsv_int32_read);

void tsv_byte_array_read(struct encode_context *msg,
			 struct decode_context *out, const char *fmt)
{
	int len;

	if (!out || !out->buff || out->size <= 0)
		return;
	len = osborn_tsv_get(msg, TSV_TYPE_BYTE_ARRAY, out->buff, out->size, false);
	if (len > 0) {
		out->buff += len;
		out->size -= len;
	}
}
EXPORT_SYMBOL(tsv_byte_array_read);

#define LOG_PAGE_DATA_SIZE sizeof_field(struct ipc_log_page, data)
#define LOG_PAGE_FLAG BIT(31)

static struct ipc_log_page *ipc_next_page(struct ipc_log_context *ctx,
					 struct ipc_log_page *page)
{
	u32 index = (page->hdr.page_num & ~LOG_PAGE_FLAG) + 1;

	return ctx->pages[index == ctx->nr_pages ? 0 : index];
}

/* Caller holds ctx->lock. The debug reader never destroys dump data.
 * A record can cross a page boundary, including within its two-byte header.
 */
static void ipc_read_bytes(struct ipc_log_context *ctx, bool nd, void *dst, u32 len)
{
	struct ipc_log_page **cursor = nd ? &ctx->nd_read_page : &ctx->read_page;

	while (len) {
		struct ipc_log_page *p = *cursor;
		u16 *off = nd ? &p->hdr.nd_read_offset : &p->hdr.read_offset;
		u32 take = min_t(u32, LOG_PAGE_DATA_SIZE - *off, len);

		if (dst) {
			memcpy(dst, p->data + *off, take);
			dst += take;
		}
		*off += take;
		len -= take;
		if (len) {
			*off = 0;
			*cursor = ipc_next_page(ctx, p);
		}
	}
}

static void ipc_drop_record(struct ipc_log_context *ctx)
{
	struct tsv_header hdr;
	bool unread = ctx->unread == ctx->capacity - ctx->write_avail;

	ipc_read_bytes(ctx, false, &hdr, sizeof(hdr));
	ipc_read_bytes(ctx, false, NULL, hdr.size);
	ctx->write_avail += sizeof(hdr) + hdr.size;
	if (unread) {
		ipc_read_bytes(ctx, true, NULL, sizeof(hdr) + hdr.size);
		WRITE_ONCE(ctx->unread, ctx->unread - sizeof(hdr) - hdr.size);
	}
}

void ipc_log_write(void *context, struct encode_context *msg)
{
	struct ipc_log_context *ctx = context;
	unsigned long flags;
	u32 done = 0;

	if (!ctx || !msg || msg->offset != sizeof(msg->hdr) + msg->hdr.size ||
	    msg->offset > MAX_MSG_SIZE || memcmp(msg->buff, &msg->hdr, sizeof(msg->hdr)))
		return;
	spin_lock_irqsave(&ctx->lock, flags);
	if (!ctx->stopping) {
		/* Reserve one byte so empty and full cannot have equal cursors. */
		while (ctx->write_avail <= msg->offset)
			ipc_drop_record(ctx);
		while (done < msg->offset) {
			struct ipc_log_page *p = ctx->write_page;
			u32 take = min_t(u32, LOG_PAGE_DATA_SIZE - p->hdr.write_offset,
					 msg->offset - done);

			memcpy(p->data + p->hdr.write_offset, msg->buff + done, take);
			done += take;
			p->hdr.write_offset += take;
			if (done < msg->offset) {
				u64 now = sched_clock();

				p->hdr.end_time = now;
				ctx->write_page = ipc_next_page(ctx, p);
				ctx->write_page->hdr.write_offset = 0;
				ctx->write_page->hdr.start_time = now;
			}
		}
		ctx->write_avail -= msg->offset;
		WRITE_ONCE(ctx->unread, ctx->unread + msg->offset);
	}
	spin_unlock_irqrestore(&ctx->lock, flags);
	wake_up_interruptible(&ctx->wait);
}
EXPORT_SYMBOL(ipc_log_write);

int ipc_log_string(void *context, const char *fmt, ...)
{
	struct encode_context msg;
	char text[MAX_MSG_SIZE];
	va_list args;
	int len;

	if (!context || !fmt)
		return -EINVAL;
	msg_encode_start(&msg, TSV_TYPE_STRING);
	tsv_timestamp_write(&msg);
	tsv_qtimer_write(&msg);
	va_start(args, fmt);
	len = vscnprintf(text, MAX_MSG_SIZE - msg.offset - sizeof(msg.hdr), fmt, args);
	va_end(args);
	tsv_byte_array_write(&msg, text, len);
	msg_encode_end(&msg);
	ipc_log_write(context, &msg);
	return 0;
}
EXPORT_SYMBOL(ipc_log_string);

static void osborn_decode_string(struct encode_context *msg, struct decode_context *out)
{
	char *start = out->buff;

	tsv_timestamp_read(msg, out, "");
	tsv_qtimer_read(msg, out, " ");
	tsv_byte_array_read(msg, out, "");
	if (out->buff > start && out->buff[-1] != '\n' && out->size > 0) {
		*out->buff++ = '\n';
		out->size--;
	}
}

int add_deserialization_func(void *context, int type, ipc_decoder fn)
{
	struct ipc_log_context *ctx = context;
	unsigned long flags;
	int ret = 0;

	if (!ctx || !fn || type < 0 || type > U8_MAX)
		return -EINVAL;
	spin_lock_irqsave(&ctx->lock, flags);
	if (ctx->decode[type])
		ret = -EEXIST;
	else
		ctx->decode[type] = fn;
	spin_unlock_irqrestore(&ctx->lock, flags);
	return ret;
}
EXPORT_SYMBOL(add_deserialization_func);

int ipc_log_extract(void *context, char *buff, int size)
{
	struct ipc_log_context *ctx = context;
	struct decode_context out = { .buff = buff, .size = size };
	struct encode_context msg;
	unsigned int budget, len;
	unsigned long flags;
	ipc_decoder decode;

	if (!ctx || !buff || size < MAX_MSG_DECODED_SIZE)
		return -EINVAL;

	spin_lock_irqsave(&ctx->lock, flags);
	budget = ctx->unread;
	while (budget && ctx->unread && !ctx->stopping && out.size >= MAX_MSG_DECODED_SIZE) {
		ipc_read_bytes(ctx, true, &msg.hdr, sizeof(msg.hdr));
		len = sizeof(msg.hdr) + msg.hdr.size;
		msg.offset = sizeof(msg.hdr);
		memcpy(msg.buff, &msg.hdr, sizeof(msg.hdr));
		ipc_read_bytes(ctx, true, msg.buff + msg.offset, msg.hdr.size);
		WRITE_ONCE(ctx->unread, ctx->unread - len);
		budget -= min(budget, len);
		decode = ctx->decode[msg.hdr.type];
		spin_unlock_irqrestore(&ctx->lock, flags);
		if (decode)
			decode(&msg, &out);
		spin_lock_irqsave(&ctx->lock, flags);
	}
	spin_unlock_irqrestore(&ctx->lock, flags);
	return size - out.size;
}
EXPORT_SYMBOL(ipc_log_extract);

static void ipc_free_pages(struct ipc_log_context *ctx)
{
	while (ctx->nr_pages)
		kfree(ctx->pages[--ctx->nr_pages]);
	kfree(ctx->pages);
	kfree(ctx);
}

void *ipc_log_context_create(int pages, const char *name, u16 version)
{
	struct ipc_log_context *ctx;
	struct ipc_log_page *page;
	int i;

	if (pages <= 0 || pages > INT_MAX / PAGE_SIZE || !name || !*name ||
	    !of_machine_is_compatible("smartisan,osborn"))
		return NULL;
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return NULL;
	ctx->pages = kcalloc(pages, sizeof(*ctx->pages), GFP_KERNEL);
	if (!ctx->pages)
		goto fail;
	spin_lock_init(&ctx->lock);
	init_waitqueue_head(&ctx->wait);
	ipc_log_ctx_debugfs_init(ctx);
	ctx->log_id = (u64)(uintptr_t)ctx;
	ctx->version = IPC_LOG_VERSION;
	ctx->user_version = version;
	ctx->header_size = sizeof(struct ipc_log_page_header);
	strscpy(ctx->name, name, sizeof(ctx->name));
	for (i = 0; i < pages; i++) {
		page = kzalloc(sizeof(*page), GFP_KERNEL);
		if (!page)
			goto fail;
		ctx->pages[ctx->nr_pages++] = page;
		page->hdr.log_id = ctx->log_id;
		page->hdr.page_num = LOG_PAGE_FLAG | i;
		page->hdr.ctx_offset = (s64)(ctx->log_id - (u64)(uintptr_t)page);
		page->hdr.magic = IPC_LOGGING_MAGIC_NUM;
		page->hdr.nmagic = ~IPC_LOGGING_MAGIC_NUM;
	}
	ctx->write_page = ctx->read_page = ctx->nd_read_page = ctx->pages[0];
	ctx->capacity = pages * LOG_PAGE_DATA_SIZE;
	ctx->write_avail = ctx->capacity;
	ctx->decode[TSV_TYPE_STRING] = osborn_decode_string;
	ctx->magic = IPC_LOG_CONTEXT_MAGIC_NUM;
	ctx->nmagic = ~IPC_LOG_CONTEXT_MAGIC_NUM;
	create_ctx_debugfs(ctx, name);
	return ctx;
fail:
	ipc_free_pages(ctx);
	return NULL;
}
EXPORT_SYMBOL(ipc_log_context_create);

/* The owner must stop producers and direct extractors first. debugfs_remove
 * drains active file operations before freeing the page ring and callbacks.
 */
int ipc_log_context_destroy(void *context)
{
	struct ipc_log_context *ctx = context;
	unsigned long flags;

	if (!ctx)
		return 0;
	spin_lock_irqsave(&ctx->lock, flags);
	WRITE_ONCE(ctx->stopping, true);
	spin_unlock_irqrestore(&ctx->lock, flags);
	wake_up_interruptible_all(&ctx->wait);
	ipc_log_ctx_debugfs_remove(ctx);
	ipc_free_pages(ctx);
	return 0;
}
EXPORT_SYMBOL(ipc_log_context_destroy);
