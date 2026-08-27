// SPDX-License-Identifier: GPL-2.0
/* zsched ABI-v3 queue/ring driver. Rings and payload buffers are driver-owned. */
#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "zsched_abi.h"

#define ZSCHED_DRV_NAME "zsched"

struct zsched_buf {
	void *cpu;
	dma_addr_t dma;
	size_t size;
	size_t alloc_size;
	atomic_t refs;
	atomic_t maps;
	bool in_use;
};

struct zsched_pending {
	u64 cmd_id;
	u32 src;
	u32 dst;
	u32 sq_sequence;
	u16 opcode;
	bool valid;
};

struct zsched_queue {
	struct mutex lock;
	wait_queue_head_t wq;
	struct zsched_hw_descriptor *sq;
	dma_addr_t sq_dma;
	struct zsched_hw_completion *cq;
	dma_addr_t cq_dma;
	struct zsched_pending *pending;
	size_t sq_bytes;
	size_t cq_bytes;
	u32 order;
	u32 entries;
	u32 sq_prod;
	u32 cq_cons;
	u32 last_fault;
	bool allocated;
	bool enabled;
};

struct zsched_dev {
	struct device *dev;
	void __iomem *regs;
	int irq;
	struct miscdevice misc;
	struct mutex owner_lock;
	struct mutex buf_lock;
	atomic_t open_count;
	struct zsched_buf bufs[ZSCHED_MAX_BUFS];
	struct zsched_queue queues[ZSCHED_MAX_HW_QUEUES];
	wait_queue_head_t event_wq;
};

static inline void __iomem *qreg(struct zsched_dev *zd, u32 q, u32 off)
{
	return zd->regs + ZS_REG_Q_BASE(q) + off;
}

static void zsched_put_pending(struct zsched_dev *zd,
				struct zsched_pending *p)
{
	if (!p->valid)
		return;
	if (p->src < ZSCHED_MAX_BUFS)
		atomic_dec_if_positive(&zd->bufs[p->src].refs);
	if (p->dst < ZSCHED_MAX_BUFS)
		atomic_dec_if_positive(&zd->bufs[p->dst].refs);
	memset(p, 0, sizeof(*p));
}

static void zsched_drop_queue_refs(struct zsched_dev *zd,
				   struct zsched_queue *q)
{
	u32 i;

	if (!q->pending)
		return;
	for (i = 0; i < q->entries; i++)
		zsched_put_pending(zd, &q->pending[i]);
}

static irqreturn_t zsched_isr(int irq, void *data)
{
	struct zsched_dev *zd = data;
	u32 status, i;

	(void)irq;
	status = readl(zd->regs + ZS_REG_IRQ_STATUS) & ZS_IRQ_VALID_MASK;
	if (!status)
		return IRQ_NONE;
	writel(status, zd->regs + ZS_REG_IRQ_STATUS); /* W1C */
	for (i = 0; i < ZSCHED_MAX_HW_QUEUES; i++) {
		struct zsched_queue *q = &zd->queues[i];
		if (!READ_ONCE(q->allocated))
			continue;
		if (status & (ZS_IRQ_COMPLETION | ZS_IRQ_QUEUE_ERROR |
			      ZS_IRQ_ACCEL_FAULT | ZS_IRQ_PREEMPTED |
			      ZS_IRQ_RESTORED))
			wake_up_interruptible(&q->wq);
	}
	wake_up_interruptible(&zd->event_wq);
	return IRQ_HANDLED;
}

static int zsched_buf_alloc(struct zsched_dev *zd, struct zsched_buf_req *req)
{
	size_t alloc_size;
	u32 i;
	int ret = -ENOSPC;

	if (!req->size || req->size > SZ_16M || req->flags)
		return -EINVAL;
	alloc_size = PAGE_ALIGN((size_t)req->size);
	mutex_lock(&zd->buf_lock);
	for (i = 0; i < ZSCHED_MAX_BUFS; i++) {
		struct zsched_buf *b = &zd->bufs[i];
		if (b->in_use)
			continue;
		b->cpu = dma_alloc_coherent(zd->dev, alloc_size, &b->dma,
					    GFP_KERNEL);
		if (!b->cpu) { ret = -ENOMEM; break; }
		b->size = req->size;
		b->alloc_size = alloc_size;
		atomic_set(&b->refs, 0);
		atomic_set(&b->maps, 0);
		b->in_use = true;
		req->handle = i;
		req->phys = 0; /* never disclose device addresses to userspace */
		ret = 0;
		break;
	}
	mutex_unlock(&zd->buf_lock);
	return ret;
}

static int zsched_buf_free(struct zsched_dev *zd,
			   const struct zsched_buf_free_req *req)
{
	struct zsched_buf *b;

	if (req->handle >= ZSCHED_MAX_BUFS || req->reserved)
		return -EINVAL;
	mutex_lock(&zd->buf_lock);
	b = &zd->bufs[req->handle];
	if (!b->in_use) { mutex_unlock(&zd->buf_lock); return -EINVAL; }
	if (atomic_read(&b->refs) || atomic_read(&b->maps)) {
		mutex_unlock(&zd->buf_lock);
		return -EBUSY;
	}
	dma_free_coherent(zd->dev, b->alloc_size, b->cpu, b->dma);
	memset(b, 0, sizeof(*b));
	mutex_unlock(&zd->buf_lock);
	return 0;
}

static int zsched_buf_sync(struct zsched_dev *zd,
			   const struct zsched_sync_req *req)
{
	struct zsched_buf *b;
	int ret = 0;

	if (req->handle >= ZSCHED_MAX_BUFS ||
	    req->direction > ZSCHED_SYNC_FROM_DEVICE)
		return -EINVAL;
	mutex_lock(&zd->buf_lock);
	b = &zd->bufs[req->handle];
	if (!b->in_use || req->offset > b->size ||
	    req->length > b->size - req->offset) {
		ret = -EINVAL;
		goto out;
	}
	if (req->direction == ZSCHED_SYNC_TO_DEVICE)
		dma_wmb();
	else
		dma_rmb();
out:
	mutex_unlock(&zd->buf_lock);
	return ret;
}

static void zsched_program_queue(struct zsched_dev *zd, u32 id)
{
	struct zsched_queue *q = &zd->queues[id];

	writel(lower_32_bits(q->sq_dma), qreg(zd, id, ZS_QREG_SQ_BASE_LO));
	writel(upper_32_bits(q->sq_dma), qreg(zd, id, ZS_QREG_SQ_BASE_HI));
	writel(q->order, qreg(zd, id, ZS_QREG_SQ_ORDER));
	writel(q->sq_prod, qreg(zd, id, ZS_QREG_SQ_PROD));
	writel(lower_32_bits(q->cq_dma), qreg(zd, id, ZS_QREG_CQ_BASE_LO));
	writel(upper_32_bits(q->cq_dma), qreg(zd, id, ZS_QREG_CQ_BASE_HI));
	writel(q->order, qreg(zd, id, ZS_QREG_CQ_ORDER));
	writel(q->cq_cons, qreg(zd, id, ZS_QREG_CQ_CONS));
	wmb();
}

static int zsched_queue_create(struct zsched_dev *zd,
			       struct zsched_queue_create *req)
{
	struct zsched_queue *q;
	u32 id, order, entries;

	if (req->flags || req->reserved0 || req->reserved1)
		return -EINVAL;
	order = req->ring_order ? req->ring_order : ZSCHED_DEFAULT_RING_ORDER;
	if (order < ZSCHED_MIN_RING_ORDER || order > ZSCHED_MAX_RING_ORDER)
		return -EINVAL;
	if (req->queue_id == U32_MAX) {
		for (id = 0; id < ZSCHED_MAX_HW_QUEUES; id++)
			if (!READ_ONCE(zd->queues[id].allocated))
				break;
	} else {
		id = req->queue_id;
	}
	if (id >= ZSCHED_MAX_HW_QUEUES)
		return -ENOSPC;
	q = &zd->queues[id];
	mutex_lock(&q->lock);
	if (q->allocated) { mutex_unlock(&q->lock); return -EBUSY; }
	entries = 1u << order;
	q->sq_bytes = entries * sizeof(*q->sq);
	q->cq_bytes = entries * sizeof(*q->cq);
	q->sq = dma_alloc_coherent(zd->dev, q->sq_bytes, &q->sq_dma,
				   GFP_KERNEL);
	if (!q->sq) { mutex_unlock(&q->lock); return -ENOMEM; }
	q->cq = dma_alloc_coherent(zd->dev, q->cq_bytes, &q->cq_dma,
				   GFP_KERNEL);
	if (!q->cq) {
		dma_free_coherent(zd->dev, q->sq_bytes, q->sq, q->sq_dma);
		q->sq = NULL;
		mutex_unlock(&q->lock);
		return -ENOMEM;
	}
	q->pending = kcalloc(entries, sizeof(*q->pending), GFP_KERNEL);
	if (!q->pending) {
		dma_free_coherent(zd->dev, q->cq_bytes, q->cq, q->cq_dma);
		dma_free_coherent(zd->dev, q->sq_bytes, q->sq, q->sq_dma);
		q->cq = NULL; q->sq = NULL;
		mutex_unlock(&q->lock);
		return -ENOMEM;
	}
	q->order = order;
	q->entries = entries;
	q->sq_prod = 0;
	q->cq_cons = 0;
	q->last_fault = 0;
	q->allocated = true;
	q->enabled = false;
	zsched_program_queue(zd, id);
	req->queue_id = id;
	req->ring_entries = entries;
	req->descriptor_bytes = sizeof(*q->sq);
	req->completion_bytes = sizeof(*q->cq);
	mutex_unlock(&q->lock);
	return 0;
}

static int zsched_queue_destroy(struct zsched_dev *zd,
				const struct zsched_queue_destroy *req)
{
	struct zsched_queue *q;
	u32 cons;

	if (req->queue_id >= ZSCHED_MAX_HW_QUEUES || req->flags)
		return -EINVAL;
	q = &zd->queues[req->queue_id];
	mutex_lock(&q->lock);
	if (!q->allocated) { mutex_unlock(&q->lock); return -EINVAL; }
	cons = readl(qreg(zd, req->queue_id, ZS_QREG_SQ_CONS));
	if (cons != q->sq_prod ||
	    (readl(qreg(zd, req->queue_id, ZS_QREG_STATE)) & ZS_QSTATE_RUNNING)) {
		mutex_unlock(&q->lock);
		return -EBUSY;
	}
	writel(0, qreg(zd, req->queue_id, ZS_QREG_CONTROL));
	zsched_drop_queue_refs(zd, q);
	dma_free_coherent(zd->dev, q->cq_bytes, q->cq, q->cq_dma);
	dma_free_coherent(zd->dev, q->sq_bytes, q->sq, q->sq_dma);
	kfree(q->pending);
	q->sq = NULL; q->cq = NULL; q->pending = NULL;
	q->allocated = false; q->enabled = false; q->entries = 0;
	mutex_unlock(&q->lock);
	return 0;
}

static int zsched_submit(struct zsched_dev *zd, const struct zsched_submit *job)
{
	struct zsched_queue *q;
	struct zsched_buf *src, *dst;
	struct zsched_hw_descriptor *d;
	struct zsched_pending *p;
	u32 cons, slot;
	u64 needed;

	if (job->queue_id >= ZSCHED_MAX_HW_QUEUES ||
	    (job->flags & ~ZS_DESC_F_PREEMPTIBLE) || job->reserved[0] ||
	    job->reserved[1] || job->src_handle >= ZSCHED_MAX_BUFS ||
	    job->dst_handle >= ZSCHED_MAX_BUFS || !job->work_count ||
	    job->work_count > ZSCHED_MAX_INPUT_WORDS ||
	    (job->opcode != 2 && job->opcode != 3))
		return -EINVAL;
	needed = (u64)job->work_count * sizeof(u32);
	if (needed > job->src_bytes)
		return -EINVAL;
	q = &zd->queues[job->queue_id];
	mutex_lock(&q->lock);
	if (!q->allocated || !q->enabled) {
		mutex_unlock(&q->lock);
		return -EBUSY;
	}
	cons = readl(qreg(zd, job->queue_id, ZS_QREG_SQ_CONS));
	if ((u32)(q->sq_prod - cons) >= q->entries) {
		mutex_unlock(&q->lock);
		return -EAGAIN;
	}
	mutex_lock(&zd->buf_lock);
	src = &zd->bufs[job->src_handle];
	dst = &zd->bufs[job->dst_handle];
	if (!src->in_use || !dst->in_use || needed > src->size ||
	    job->src_bytes > src->size || job->dst_bytes > dst->size ||
	    (job->opcode == 2 && job->dst_bytes < sizeof(u64)) ||
	    (job->opcode == 3 && job->dst_bytes < sizeof(u32))) {
		mutex_unlock(&zd->buf_lock);
		mutex_unlock(&q->lock);
		return -EINVAL;
	}
	atomic_inc(&src->refs);
	atomic_inc(&dst->refs);
	mutex_unlock(&zd->buf_lock);
	slot = q->sq_prod & (q->entries - 1u);
	d = &q->sq[slot];
	p = &q->pending[slot];
	if (p->valid) {
		atomic_dec_if_positive(&src->refs);
		atomic_dec_if_positive(&dst->refs);
		mutex_unlock(&q->lock);
		return -EIO;
	}
	memset(d, 0, sizeof(*d));
	d->version = ZSCHED_DESCRIPTOR_VERSION;
	d->opcode = job->opcode;
	d->flags = job->flags;
	d->cmd_id = job->cmd_id;
	d->src_addr = src->dma;
	d->dst_addr = dst->dma;
	d->work_count = job->work_count;
	d->src_bytes = job->src_bytes;
	d->dst_bytes = job->dst_bytes;
	memcpy(d->params, job->params, sizeof(d->params));
	p->cmd_id = job->cmd_id;
	p->src = job->src_handle;
	p->dst = job->dst_handle;
	p->sq_sequence = q->sq_prod;
	p->opcode = job->opcode;
	p->valid = true;
	dma_wmb();
	q->sq_prod++;
	writel(q->sq_prod, qreg(zd, job->queue_id, ZS_QREG_SQ_PROD));
	mutex_unlock(&q->lock);
	return 0;
}

static struct zsched_pending *zsched_find_pending(struct zsched_queue *q,
						   u64 cmd_id)
{
	u32 i;
	for (i = 0; i < q->entries; i++)
		if (q->pending[i].valid && q->pending[i].cmd_id == cmd_id)
			return &q->pending[i];
	return NULL;
}

static int zsched_wait(struct zsched_dev *zd, struct zsched_wait_req *req)
{
	struct zsched_queue *q;
	struct zsched_hw_completion c;
	struct zsched_pending *p;
	u32 prod, slot;
	long ret;

	if (req->queue_id >= ZSCHED_MAX_HW_QUEUES)
		return -EINVAL;
	q = &zd->queues[req->queue_id];
	if (!READ_ONCE(q->allocated))
		return -EINVAL;
	ret = wait_event_interruptible_timeout(
		q->wq,
		readl(qreg(zd, req->queue_id, ZS_QREG_CQ_PROD)) !=
			READ_ONCE(q->cq_cons) ||
		(readl(qreg(zd, req->queue_id, ZS_QREG_STATE)) & ZS_QSTATE_FAULT),
		msecs_to_jiffies(req->timeout_ms ? req->timeout_ms : 1));
	if (ret < 0)
		return ret;
	if (!ret)
		return -ETIMEDOUT;
	mutex_lock(&q->lock);
	prod = readl(qreg(zd, req->queue_id, ZS_QREG_CQ_PROD));
	if (prod == q->cq_cons) {
		q->last_fault = readl(qreg(zd, req->queue_id, ZS_QREG_FAULT));
		mutex_unlock(&q->lock);
		return -EIO;
	}
	dma_rmb();
	slot = q->cq_cons & (q->entries - 1u);
	c = q->cq[slot];
	q->cq_cons++;
	dma_wmb();
	writel(q->cq_cons, qreg(zd, req->queue_id, ZS_QREG_CQ_CONS));
	if (c.version != ZSCHED_COMPLETION_VERSION ||
	    c.queue_id != req->queue_id || c.sequence != q->cq_cons - 1u) {
		q->last_fault = ZSCHED_HWERR_BAD_VERSION;
		mutex_unlock(&q->lock);
		return -EPROTO;
	}
	p = zsched_find_pending(q, c.cmd_id);
	if (!p) {
		q->last_fault = ZSCHED_HWERR_BAD_DESCRIPTOR;
		mutex_unlock(&q->lock);
		return -EPROTO;
	}
	/* scan0 returns its scalar through completion metadata.  The vendor
	 * DataMover is intentionally MM2S-only; materialize the ABI result in the
	 * driver-owned coherent destination buffer before releasing its pin. */
	if (c.status == ZSCHED_CPL_SUCCESS && p->dst < ZSCHED_MAX_BUFS) {
		struct zsched_buf *dst = &zd->bufs[p->dst];
		size_t result_bytes = p->opcode == 2 ? sizeof(u64) : sizeof(u32);

		mutex_lock(&zd->buf_lock);
		if (dst->in_use && dst->size >= result_bytes)
			memcpy(dst->cpu, &c.result_metadata, result_bytes);
		mutex_unlock(&zd->buf_lock);
	}
	zsched_put_pending(zd, p);
	req->status = c.status;
	req->error_code = c.error_code;
	req->cmd_id = c.cmd_id;
	req->result_metadata = c.result_metadata;
	req->exec_cycles = c.exec_cycles;
	req->work_done = c.work_done;
	req->safe_point_cycles = c.safe_point_cycles;
	req->preemptions = c.preemptions;
	req->restores = c.restores;
	req->sequence = c.sequence;
	mutex_unlock(&q->lock);
	return 0;
}

static int zsched_queue_control(struct zsched_dev *zd,
				struct zsched_queue_control *req)
{
	struct zsched_queue *q;
	u32 ctrl, state, current_lo, current_hi;
	u64 current;
	int ret = 0;

	if (req->queue_id >= ZSCHED_MAX_HW_QUEUES ||
	    req->op > ZSCHED_QUEUE_RESET || req->flags)
		return -EINVAL;
	q = &zd->queues[req->queue_id];
	mutex_lock(&q->lock);
	if (!q->allocated) { ret = -EINVAL; goto out; }
	ctrl = q->enabled ? ZS_QCTRL_ENABLE : 0;
	switch (req->op) {
	case ZSCHED_QUEUE_DISABLE:
		q->enabled = false;
		writel(0, qreg(zd, req->queue_id, ZS_QREG_CONTROL));
		break;
	case ZSCHED_QUEUE_ENABLE:
		q->enabled = true;
		writel(ZS_QCTRL_ENABLE,
		       qreg(zd, req->queue_id, ZS_QREG_CONTROL));
		break;
	case ZSCHED_QUEUE_PREEMPT:
		writel(ctrl | ZS_QCTRL_PREEMPT,
		       qreg(zd, req->queue_id, ZS_QREG_CONTROL));
		ret = readl_poll_timeout(qreg(zd, req->queue_id, ZS_QREG_STATE),
			state, state & (ZS_QSTATE_QUIESCED | ZS_QSTATE_FAULT),
			1, (req->timeout_ms ? req->timeout_ms : 100) * 1000);
		if (!ret && (state & ZS_QSTATE_FAULT))
			ret = -EIO;
		break;
	case ZSCHED_QUEUE_RESUME:
		state = readl(qreg(zd, req->queue_id, ZS_QREG_STATE));
		current_lo = readl(qreg(zd, req->queue_id,
					 ZS_QREG_CURRENT_ID_LO));
		current_hi = readl(qreg(zd, req->queue_id,
					 ZS_QREG_CURRENT_ID_HI));
		current = (u64)current_lo | ((u64)current_hi << 32);
		if (!(state & ZS_QSTATE_CTX_VALID) || current != req->cmd_id) {
			ret = -ESTALE;
			break;
		}
		q->enabled = true;
		writel(ZS_QCTRL_ENABLE | ZS_QCTRL_RESUME,
		       qreg(zd, req->queue_id, ZS_QREG_CONTROL));
		break;
	case ZSCHED_QUEUE_ABORT: {
		struct zsched_pending *p = zsched_find_pending(q, req->cmd_id);
		state = readl(qreg(zd, req->queue_id, ZS_QREG_STATE));
		current_lo = readl(qreg(zd, req->queue_id,
					 ZS_QREG_CURRENT_ID_LO));
		current_hi = readl(qreg(zd, req->queue_id,
					 ZS_QREG_CURRENT_ID_HI));
		current = (u64)current_lo | ((u64)current_hi << 32);
		if (!p) { ret = -ENOENT; break; }
		if ((state & ZS_QSTATE_RUNNING) && current == req->cmd_id) {
			writel(ctrl | ZS_QCTRL_ABORT,
			       qreg(zd, req->queue_id, ZS_QREG_CONTROL));
		} else {
			u32 slot = p->sq_sequence & (q->entries - 1u);
			q->sq[slot].flags |= ZS_DESC_F_CANCELLED;
			dma_wmb();
		}
		break;
	}
	case ZSCHED_QUEUE_RESET:
		writel(ZS_QCTRL_RESET,
		       qreg(zd, req->queue_id, ZS_QREG_CONTROL));
		zsched_drop_queue_refs(zd, q);
		q->sq_prod = 0;
		q->cq_cons = 0;
		q->enabled = true;
		memset(q->sq, 0, q->sq_bytes);
		memset(q->cq, 0, q->cq_bytes);
		zsched_program_queue(zd, req->queue_id);
		writel(ZS_QCTRL_ENABLE,
		       qreg(zd, req->queue_id, ZS_QREG_CONTROL));
		break;
	}
	state = readl(qreg(zd, req->queue_id, ZS_QREG_STATE));
	req->state = state;
	req->safe_point_cycles = readl(qreg(zd, req->queue_id,
					       ZS_QREG_OCC_HWM));
out:
	mutex_unlock(&q->lock);
	return ret;
}

static int zsched_queue_state(struct zsched_dev *zd,
			      struct zsched_queue_state *s)
{
	struct zsched_queue *q;
	u32 lo, hi;

	if (s->queue_id >= ZSCHED_MAX_HW_QUEUES)
		return -EINVAL;
	q = &zd->queues[s->queue_id];
	mutex_lock(&q->lock);
	if (!q->allocated) { mutex_unlock(&q->lock); return -EINVAL; }
	s->state = readl(qreg(zd, s->queue_id, ZS_QREG_STATE));
	s->ring_entries = q->entries;
	s->fault_code = readl(qreg(zd, s->queue_id, ZS_QREG_FAULT));
	s->sq_prod = q->sq_prod;
	s->sq_cons = readl(qreg(zd, s->queue_id, ZS_QREG_SQ_CONS));
	s->cq_prod = readl(qreg(zd, s->queue_id, ZS_QREG_CQ_PROD));
	s->cq_cons = q->cq_cons;
	lo = readl(qreg(zd, s->queue_id, ZS_QREG_CURRENT_ID_LO));
	hi = readl(qreg(zd, s->queue_id, ZS_QREG_CURRENT_ID_HI));
	s->current_cmd_id = (u64)lo | ((u64)hi << 32);
	s->occupancy_hwm = readl(qreg(zd, s->queue_id, ZS_QREG_OCC_HWM));
	if (s->state & ZS_QSTATE_CTX_VALID) {
		s->context_version = ZSCHED_CONTEXT_VERSION;
		s->context_cmd_id = s->current_cmd_id;
		s->context_accel_id = ZSCHED_ACCEL_ID_SCAN;
	}
	mutex_unlock(&q->lock);
	return 0;
}

static u64 zsched_read_counter(struct zsched_dev *zd, u32 lo_off)
{
	u32 hi1, lo, hi2;
	do {
		hi1 = readl(zd->regs + lo_off + 4);
		lo = readl(zd->regs + lo_off);
		hi2 = readl(zd->regs + lo_off + 4);
	} while (hi1 != hi2);
	return (u64)lo | ((u64)hi2 << 32);
}

static long zsched_ioctl(struct file *file, unsigned int cmd,
			 unsigned long arg)
{
	struct zsched_dev *zd = container_of(file->private_data,
					     struct zsched_dev, misc);
	void __user *uarg = (void __user *)arg;

	switch (cmd) {
	case ZSCHED_IOC_INFO: {
		struct zsched_info i = {
			.abi_version = ZSCHED_ABI_VERSION, .struct_bytes = sizeof(i),
			.hw_id = readl(zd->regs + ZS_REG_ID),
			.max_level = ZSCHED_LEVEL_RESTORE,
			.queue_count = ZSCHED_MAX_HW_QUEUES,
			.default_ring_order = ZSCHED_DEFAULT_RING_ORDER,
			.max_ring_order = ZSCHED_MAX_RING_ORDER,
			.max_bufs = ZSCHED_MAX_BUFS,
			.descriptor_bytes = sizeof(struct zsched_hw_descriptor),
			.completion_bytes = sizeof(struct zsched_hw_completion),
			.clock_hz = ZSCHED_CLOCK_HZ,
		};
		return copy_to_user(uarg, &i, sizeof(i)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_BUF_ALLOC: {
		struct zsched_buf_req r; int ret;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		ret = zsched_buf_alloc(zd, &r);
		if (ret) return ret;
		if (copy_to_user(uarg, &r, sizeof(r))) {
			struct zsched_buf_free_req f = { .handle = r.handle };
			(void)zsched_buf_free(zd, &f); return -EFAULT;
		}
		return 0;
	}
	case ZSCHED_IOC_BUF_FREE: {
		struct zsched_buf_free_req r;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		return zsched_buf_free(zd, &r);
	}
	case ZSCHED_IOC_BUF_SYNC: {
		struct zsched_sync_req r;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		return zsched_buf_sync(zd, &r);
	}
	case ZSCHED_IOC_QUEUE_CREATE: {
		struct zsched_queue_create r; int ret;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		ret = zsched_queue_create(zd, &r);
		if (ret) return ret;
		return copy_to_user(uarg, &r, sizeof(r)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_QUEUE_DESTROY: {
		struct zsched_queue_destroy r;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		return zsched_queue_destroy(zd, &r);
	}
	case ZSCHED_IOC_QUEUE_CONTROL: {
		struct zsched_queue_control r; int ret;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		ret = zsched_queue_control(zd, &r);
		if (ret) return ret;
		return copy_to_user(uarg, &r, sizeof(r)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_SUBMIT: {
		struct zsched_submit r;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		return zsched_submit(zd, &r);
	}
	case ZSCHED_IOC_WAIT: {
		struct zsched_wait_req r; int ret;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		ret = zsched_wait(zd, &r);
		if (ret) return ret;
		return copy_to_user(uarg, &r, sizeof(r)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_QUEUE_STATE: {
		struct zsched_queue_state r; int ret;
		if (copy_from_user(&r, uarg, sizeof(r))) return -EFAULT;
		ret = zsched_queue_state(zd, &r);
		if (ret) return ret;
		return copy_to_user(uarg, &r, sizeof(r)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_COUNTERS: {
		struct zsched_counters c = {
			.cycles = zsched_read_counter(zd, ZS_REG_CYCLES_LO),
			.submitted = zsched_read_counter(zd, ZS_REG_CMD_SUBMITTED_LO),
			.completed = zsched_read_counter(zd, ZS_REG_CMD_COMPLETED_LO),
			.queue_stalls = zsched_read_counter(zd, ZS_REG_QUEUE_STALLS_LO),
			.preemptions = zsched_read_counter(zd, ZS_REG_PREEMPTS_LO),
			.restores = zsched_read_counter(zd, ZS_REG_RESTORES_LO),
			.quiesce_failures = zsched_read_counter(zd, ZS_REG_QUIESCE_FAILS_LO),
		};
		return copy_to_user(uarg, &c, sizeof(c)) ? -EFAULT : 0;
	}
	default:
		return -ENOTTY;
	}
}

static void zsched_vma_open(struct vm_area_struct *vma)
{
	struct zsched_buf *b = vma->vm_private_data;
	atomic_inc(&b->maps);
}
static void zsched_vma_close(struct vm_area_struct *vma)
{
	struct zsched_buf *b = vma->vm_private_data;
	atomic_dec_if_positive(&b->maps);
}
static const struct vm_operations_struct zsched_vm_ops = {
	.open = zsched_vma_open, .close = zsched_vma_close,
};

static int zsched_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct zsched_dev *zd = container_of(file->private_data,
					     struct zsched_dev, misc);
	unsigned long handle = vma->vm_pgoff;
	size_t length = vma->vm_end - vma->vm_start;
	struct zsched_buf *b;
	int ret;

	if (handle >= ZSCHED_MAX_BUFS) return -EINVAL;
	mutex_lock(&zd->buf_lock);
	b = &zd->bufs[handle];
	if (!b->in_use || length > b->alloc_size) {
		mutex_unlock(&zd->buf_lock); return -EINVAL;
	}
	vma->vm_pgoff = 0;
	ret = dma_mmap_coherent(zd->dev, vma, b->cpu, b->dma, b->alloc_size);
	if (!ret) {
		vma->vm_ops = &zsched_vm_ops;
		vma->vm_private_data = b;
		zsched_vma_open(vma);
	}
	mutex_unlock(&zd->buf_lock);
	return ret;
}

static __poll_t zsched_poll(struct file *file, poll_table *wait)
{
	struct zsched_dev *zd = container_of(file->private_data,
					     struct zsched_dev, misc);
	u32 i;
	poll_wait(file, &zd->event_wq, wait);
	for (i = 0; i < ZSCHED_MAX_HW_QUEUES; i++) {
		struct zsched_queue *q = &zd->queues[i];
		if (READ_ONCE(q->allocated) &&
		    readl(qreg(zd, i, ZS_QREG_CQ_PROD)) != READ_ONCE(q->cq_cons))
			return EPOLLIN | EPOLLRDNORM;
	}
	return 0;
}

static void zsched_free_buffers(struct zsched_dev *zd)
{
	u32 i;
	mutex_lock(&zd->buf_lock);
	for (i = 0; i < ZSCHED_MAX_BUFS; i++) {
		struct zsched_buf *b = &zd->bufs[i];
		if (!b->in_use) continue;
		dma_free_coherent(zd->dev, b->alloc_size, b->cpu, b->dma);
		memset(b, 0, sizeof(*b));
	}
	mutex_unlock(&zd->buf_lock);
}

static void zsched_free_queues(struct zsched_dev *zd)
{
	u32 i;
	for (i = 0; i < ZSCHED_MAX_HW_QUEUES; i++) {
		struct zsched_queue *q = &zd->queues[i];
		mutex_lock(&q->lock);
		if (q->allocated) {
			writel(ZS_QCTRL_RESET, qreg(zd, i, ZS_QREG_CONTROL));
			zsched_drop_queue_refs(zd, q);
			dma_free_coherent(zd->dev, q->cq_bytes, q->cq, q->cq_dma);
			dma_free_coherent(zd->dev, q->sq_bytes, q->sq, q->sq_dma);
			kfree(q->pending);
			q->allocated = false;
		}
		mutex_unlock(&q->lock);
	}
}

static int zsched_open(struct inode *inode, struct file *file)
{
	struct zsched_dev *zd = container_of(file->private_data,
					     struct zsched_dev, misc);
	(void)inode;
	if (atomic_cmpxchg(&zd->open_count, 0, 1)) return -EBUSY;
	writel(~0u, zd->regs + ZS_REG_IRQ_STATUS);
	return 0;
}
static int zsched_release_file(struct inode *inode, struct file *file)
{
	struct zsched_dev *zd = container_of(file->private_data,
					     struct zsched_dev, misc);
	(void)inode;
	zsched_free_queues(zd);
	zsched_free_buffers(zd);
	atomic_set(&zd->open_count, 0);
	return 0;
}
static const struct file_operations zsched_fops = {
	.owner = THIS_MODULE, .open = zsched_open, .release = zsched_release_file,
	.unlocked_ioctl = zsched_ioctl, .compat_ioctl = compat_ptr_ioctl,
	.mmap = zsched_mmap, .poll = zsched_poll, .llseek = no_llseek,
};

static int zsched_probe(struct platform_device *pdev)
{
	struct zsched_dev *zd;
	struct resource *resource;
	u32 i;
	int ret;

	zd = devm_kzalloc(&pdev->dev, sizeof(*zd), GFP_KERNEL);
	if (!zd) return -ENOMEM;
	zd->dev = &pdev->dev;
	mutex_init(&zd->owner_lock);
	mutex_init(&zd->buf_lock);
	init_waitqueue_head(&zd->event_wq);
	atomic_set(&zd->open_count, 0);
	for (i = 0; i < ZSCHED_MAX_HW_QUEUES; i++) {
		mutex_init(&zd->queues[i].lock);
		init_waitqueue_head(&zd->queues[i].wq);
	}
	resource = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!resource || resource_size(resource) < ZS_REG_APERTURE_BYTES)
		return -EINVAL;
	zd->regs = devm_ioremap_resource(&pdev->dev, resource);
	if (IS_ERR(zd->regs)) return PTR_ERR(zd->regs);
	if (readl(zd->regs + ZS_REG_ID) != ZSCHED_HW_ID)
		return dev_err_probe(&pdev->dev, -ENODEV,
			"unsupported hardware id 0x%08x\n",
			readl(zd->regs + ZS_REG_ID));
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret) return ret;
	zd->irq = platform_get_irq(pdev, 0);
	if (zd->irq < 0) return zd->irq;
	ret = devm_request_irq(&pdev->dev, zd->irq, zsched_isr, 0,
			       ZSCHED_DRV_NAME, zd);
	if (ret) return ret;
	zd->misc.minor = MISC_DYNAMIC_MINOR;
	zd->misc.name = ZSCHED_DRV_NAME;
	zd->misc.fops = &zsched_fops;
	ret = misc_register(&zd->misc);
	if (ret) return ret;
	platform_set_drvdata(pdev, zd);
	writel(~0u, zd->regs + ZS_REG_IRQ_STATUS);
	writel(ZS_IRQ_VALID_MASK, zd->regs + ZS_REG_IRQ_ENABLE);
	dev_info(&pdev->dev, "ABI %u, %u coherent queue pairs ready\n",
		 ZSCHED_ABI_VERSION, ZSCHED_MAX_HW_QUEUES);
	return 0;
}

static int zsched_remove(struct platform_device *pdev)
{
	struct zsched_dev *zd = platform_get_drvdata(pdev);
	writel(0, zd->regs + ZS_REG_IRQ_ENABLE);
	zsched_free_queues(zd);
	zsched_free_buffers(zd);
	misc_deregister(&zd->misc);
	return 0;
}

static const struct of_device_id zsched_of_match[] = {
	{ .compatible = "zsched,queue-shell-3.0" }, { }
};
MODULE_DEVICE_TABLE(of, zsched_of_match);
static struct platform_driver zsched_driver = {
	.probe = zsched_probe, .remove = zsched_remove,
	.driver = { .name = ZSCHED_DRV_NAME, .of_match_table = zsched_of_match },
};
module_platform_driver(zsched_driver);
MODULE_AUTHOR("Galen Mui");
MODULE_DESCRIPTION("zsched ABI-v3 coherent queue accelerator driver");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("0.3.0");
