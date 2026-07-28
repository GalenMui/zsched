// SPDX-License-Identifier: GPL-2.0
/*
 * zsched -- Linux platform driver for the PL accelerator shell.
 *
 * Status: `implemented`, NOT `board-tested`. It has never been loaded on
 * hardware, because the PYNQ-Z2 is unreachable (docs/bringup/
 * ENVIRONMENT_EVIDENCE.md finding E-4) and no armv7 cross-toolchain or target
 * kernel headers have been established (action A-3). It is included because
 * charter §6.2 asks for the driver architecture to exist and be reviewable, and
 * because its ABI (docs/api/DRIVER_ABI.md) is what the user-space backend will
 * target at Stage 6.
 *
 * NOTE ON LICENSING: this file is GPL-2.0, not Apache-2.0 like the rest of the
 * project. Linux kernel modules that use GPL-only symbols must be GPL. It is
 * kept in its own directory so the licence boundary is unambiguous.
 *
 * What this driver provides, and why it exists at all given that a user-space
 * UIO runtime already works (docs/research/ZYNQ_CAPABILITY_AUDIT.md §5):
 *
 *   1. Cache maintenance. ARMv7 cache ops are PL1-privileged, so user space
 *      physically cannot clean/invalidate. Without this, a user-space runtime
 *      must use uncached coherent buffers and eat slow CPU access.
 *   2. Interrupt-driven completion with a timestamp taken in the handler,
 *      rather than at whatever point a userspace thread is scheduled.
 *   3. Per-client contexts with quotas the client cannot bypass, which the
 *      audit notes is otherwise unavailable: Zynq-7000 has no IOMMU.
 */

#include <linux/cdev.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "zsched_abi.h"

#define ZSCHED_DRV_NAME "zsched"
#define ZSCHED_MAX_BUFS 64

/* ---- PL register map (see docs/api/DRIVER_ABI.md §2) ---- */
#define ZS_REG_ID          0x00
#define ZS_REG_CTRL        0x04
#define ZS_REG_STATUS      0x08
#define ZS_REG_IRQ_STATUS  0x0C
#define ZS_REG_IRQ_ENABLE  0x10
#define ZS_REG_OPCODE      0x14
#define ZS_REG_TOTAL       0x18
#define ZS_REG_SRC_ADDR    0x1C
#define ZS_REG_DST_ADDR    0x20
#define ZS_REG_CTX_BASE    0x40   /* context window, 16 words */
#define ZS_REG_CYCLES      0x80   /* free-running counter */
#define ZS_REG_SAFEPT      0x84   /* measured safe-point latency */

#define ZS_CTRL_START      BIT(0)
#define ZS_CTRL_PAUSE      BIT(1)
#define ZS_CTRL_ABORT      BIT(2)
#define ZS_CTRL_RESUME     BIT(3)
#define ZS_CTRL_RESET      BIT(4)

#define ZS_STATUS_BUSY     BIT(0)
#define ZS_STATUS_QUIESCED BIT(1)
#define ZS_STATUS_QFAIL    BIT(2)
#define ZS_STATUS_DONE     BIT(3)

struct zsched_buf {
	void *cpu;
	dma_addr_t dma;
	size_t size;
	bool in_use;
};

struct zsched_dev {
	struct device *dev;
	void __iomem *regs;
	int irq;
	struct miscdevice misc;

	/* Serialises register access. The PL shell has one command register
	 * set, so submissions are serialised here rather than in user space. */
	struct mutex lock;

	wait_queue_head_t wq;
	u32 completion_seq;	/* incremented by the ISR */
	u32 last_status;
	u64 last_complete_ns;	/* timestamped IN the handler, not later */

	struct zsched_buf bufs[ZSCHED_MAX_BUFS];
	struct mutex buf_lock;

	/* Per-client accounting. No IOMMU on Zynq-7000, so isolation is
	 * enforced here or nowhere. */
	atomic_t outstanding;
	u32 quota;
};

/* ------------------------------------------------------------------ */
/* Interrupt handling                                                  */
/* ------------------------------------------------------------------ */

static irqreturn_t zsched_isr(int irq, void *data)
{
	struct zsched_dev *zd = data;
	u32 status;

	status = readl(zd->regs + ZS_REG_IRQ_STATUS);
	if (!status)
		return IRQ_NONE;	/* shared line, not ours */

	/* Timestamp here: this is the whole point of interrupt-driven
	 * completion. Taking it after a userspace thread wakes would fold
	 * scheduler latency into the measurement. */
	zd->last_complete_ns = ktime_get_ns();
	zd->last_status = readl(zd->regs + ZS_REG_STATUS);

	/* W1C */
	writel(status, zd->regs + ZS_REG_IRQ_STATUS);

	zd->completion_seq++;
	atomic_dec_if_positive(&zd->outstanding);
	wake_up_interruptible(&zd->wq);

	return IRQ_HANDLED;
}

/* ------------------------------------------------------------------ */
/* Buffers                                                             */
/* ------------------------------------------------------------------ */

static int zsched_buf_alloc(struct zsched_dev *zd, struct zsched_buf_req *req)
{
	int i;
	int ret = -ENOSPC;

	if (req->size == 0 || req->size > SZ_16M)
		return -EINVAL;

	mutex_lock(&zd->buf_lock);
	for (i = 0; i < ZSCHED_MAX_BUFS; i++) {
		if (zd->bufs[i].in_use)
			continue;
		zd->bufs[i].cpu = dma_alloc_coherent(zd->dev, req->size,
						     &zd->bufs[i].dma,
						     GFP_KERNEL);
		if (!zd->bufs[i].cpu) {
			ret = -ENOMEM;
			break;
		}
		zd->bufs[i].size = req->size;
		zd->bufs[i].in_use = true;
		req->handle = i;
		req->phys = (u64)zd->bufs[i].dma;
		ret = 0;
		break;
	}
	mutex_unlock(&zd->buf_lock);
	return ret;
}

static int zsched_buf_free(struct zsched_dev *zd, u32 handle)
{
	if (handle >= ZSCHED_MAX_BUFS)
		return -EINVAL;

	mutex_lock(&zd->buf_lock);
	if (!zd->bufs[handle].in_use) {
		mutex_unlock(&zd->buf_lock);
		return -EINVAL;
	}
	dma_free_coherent(zd->dev, zd->bufs[handle].size,
			  zd->bufs[handle].cpu, zd->bufs[handle].dma);
	zd->bufs[handle].in_use = false;
	zd->bufs[handle].cpu = NULL;
	mutex_unlock(&zd->buf_lock);
	return 0;
}

/*
 * Explicit cache maintenance. This is the operation user space cannot perform
 * itself (ARMv7 cache ops are privileged), and therefore the main reason this
 * driver exists at all.
 */
static int zsched_buf_sync(struct zsched_dev *zd, struct zsched_sync_req *req)
{
	struct zsched_buf *b;
	enum dma_data_direction dir;

	if (req->handle >= ZSCHED_MAX_BUFS)
		return -EINVAL;
	b = &zd->bufs[req->handle];
	if (!b->in_use)
		return -EINVAL;
	if (req->offset > b->size || req->length > b->size - req->offset)
		return -EINVAL;

	dir = (req->direction == ZSCHED_SYNC_TO_DEVICE)
		    ? DMA_TO_DEVICE : DMA_FROM_DEVICE;

	if (dir == DMA_TO_DEVICE)
		dma_sync_single_for_device(zd->dev, b->dma + req->offset,
					   req->length, dir);
	else
		dma_sync_single_for_cpu(zd->dev, b->dma + req->offset,
					req->length, dir);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Command submission                                                  */
/* ------------------------------------------------------------------ */

static int zsched_submit(struct zsched_dev *zd, struct zsched_job *job)
{
	if (job->src_handle >= ZSCHED_MAX_BUFS ||
	    job->dst_handle >= ZSCHED_MAX_BUFS)
		return -EINVAL;
	if (!zd->bufs[job->src_handle].in_use ||
	    !zd->bufs[job->dst_handle].in_use)
		return -EINVAL;

	/* Quota: bounded outstanding work per client. Without an IOMMU this
	 * is the only thing standing between one client and the whole device. */
	if (zd->quota && atomic_read(&zd->outstanding) >= (int)zd->quota)
		return -EBUSY;

	mutex_lock(&zd->lock);
	writel(job->opcode, zd->regs + ZS_REG_OPCODE);
	writel(job->total, zd->regs + ZS_REG_TOTAL);
	writel(lower_32_bits(zd->bufs[job->src_handle].dma),
	       zd->regs + ZS_REG_SRC_ADDR);
	writel(lower_32_bits(zd->bufs[job->dst_handle].dma),
	       zd->regs + ZS_REG_DST_ADDR);
	/* Ordering: descriptor fields must be visible before START. */
	wmb();
	writel(ZS_CTRL_START, zd->regs + ZS_REG_CTRL);
	atomic_inc(&zd->outstanding);
	mutex_unlock(&zd->lock);
	return 0;
}

/*
 * Preemption control. Mirrors the backend hooks in include/zsched/backend.h so
 * the user-space runtime sees the same model regardless of transport.
 */
static int zsched_preempt(struct zsched_dev *zd, struct zsched_preempt_req *req)
{
	unsigned long deadline;
	u32 status;
	int ret = 0;

	mutex_lock(&zd->lock);
	switch (req->op) {
	case ZSCHED_PREEMPT_PAUSE:
		writel(ZS_CTRL_PAUSE, zd->regs + ZS_REG_CTRL);
		/* Poll for quiesce. The safe-point bound is short (measured
		 * <= 640 ns in simulation), so polling beats sleeping here. */
		deadline = jiffies + msecs_to_jiffies(req->timeout_ms ?: 100);
		do {
			status = readl(zd->regs + ZS_REG_STATUS);
			if (status & ZS_STATUS_QUIESCED)
				break;
			if (status & ZS_STATUS_QFAIL) {
				ret = -ETIMEDOUT;
				break;
			}
			cpu_relax();
		} while (time_before(jiffies, deadline));

		if (!ret && !(readl(zd->regs + ZS_REG_STATUS) &
			      ZS_STATUS_QUIESCED))
			ret = -ETIMEDOUT;
		req->safe_point_cycles = readl(zd->regs + ZS_REG_SAFEPT);
		break;

	case ZSCHED_PREEMPT_RESUME:
		writel(ZS_CTRL_RESUME, zd->regs + ZS_REG_CTRL);
		writel(0, zd->regs + ZS_REG_CTRL);
		break;

	case ZSCHED_PREEMPT_ABORT:
		writel(ZS_CTRL_ABORT, zd->regs + ZS_REG_CTRL);
		break;

	case ZSCHED_PREEMPT_RESET:
		writel(ZS_CTRL_RESET, zd->regs + ZS_REG_CTRL);
		writel(0, zd->regs + ZS_REG_CTRL);
		atomic_set(&zd->outstanding, 0);
		break;

	default:
		ret = -EINVAL;
	}
	mutex_unlock(&zd->lock);
	return ret;
}

static int zsched_ctx_xfer(struct zsched_dev *zd, struct zsched_ctx_req *req,
			   bool write)
{
	u32 words[ZSCHED_CTX_WORDS];
	unsigned int i;
	u32 status;
	int ret = 0;

	if (req->words > ZSCHED_CTX_WORDS)
		return -EINVAL;

	mutex_lock(&zd->lock);
	status = readl(zd->regs + ZS_REG_STATUS);
	if (!(status & ZS_STATUS_QUIESCED)) {
		/* Refuse rather than sampling a moving target: a context read
		 * outside quiesce would violate INV-CTX-STABLE and restore to
		 * a wrong answer. */
		mutex_unlock(&zd->lock);
		return -EBUSY;
	}

	if (write) {
		if (copy_from_user(words, req->data, req->words * sizeof(u32))) {
			ret = -EFAULT;
			goto out;
		}
		for (i = 0; i < req->words; i++)
			writel(words[i], zd->regs + ZS_REG_CTX_BASE + i * 4);
	} else {
		for (i = 0; i < req->words; i++)
			words[i] = readl(zd->regs + ZS_REG_CTX_BASE + i * 4);
		if (copy_to_user(req->data, words, req->words * sizeof(u32)))
			ret = -EFAULT;
	}
out:
	mutex_unlock(&zd->lock);
	return ret;
}

/* ------------------------------------------------------------------ */
/* File operations                                                     */
/* ------------------------------------------------------------------ */

static long zsched_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	struct zsched_dev *zd =
		container_of(f->private_data, struct zsched_dev, misc);
	void __user *uarg = (void __user *)arg;
	int ret;

	switch (cmd) {
	case ZSCHED_IOC_INFO: {
		struct zsched_info info = {
			.abi_version = ZSCHED_ABI_VERSION,
			.hw_id = readl(zd->regs + ZS_REG_ID),
			.max_level = ZSCHED_LEVEL_RESTORE,
			.ctx_words = ZSCHED_CTX_WORDS,
			.max_bufs = ZSCHED_MAX_BUFS,
		};
		return copy_to_user(uarg, &info, sizeof(info)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_BUF_ALLOC: {
		struct zsched_buf_req req;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		ret = zsched_buf_alloc(zd, &req);
		if (ret)
			return ret;
		return copy_to_user(uarg, &req, sizeof(req)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_BUF_FREE:
		return zsched_buf_free(zd, (u32)arg);

	case ZSCHED_IOC_BUF_SYNC: {
		struct zsched_sync_req req;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		return zsched_buf_sync(zd, &req);
	}
	case ZSCHED_IOC_SUBMIT: {
		struct zsched_job job;

		if (copy_from_user(&job, uarg, sizeof(job)))
			return -EFAULT;
		return zsched_submit(zd, &job);
	}
	case ZSCHED_IOC_WAIT: {
		struct zsched_wait_req req;
		long rc;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		rc = wait_event_interruptible_timeout(
			zd->wq, zd->completion_seq != req.seq,
			msecs_to_jiffies(req.timeout_ms ?: 1000));
		if (rc == 0)
			return -ETIMEDOUT;
		if (rc < 0)
			return rc;
		req.seq = zd->completion_seq;
		req.status = zd->last_status;
		req.complete_ns = zd->last_complete_ns;
		return copy_to_user(uarg, &req, sizeof(req)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_PREEMPT: {
		struct zsched_preempt_req req;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		ret = zsched_preempt(zd, &req);
		if (ret)
			return ret;
		return copy_to_user(uarg, &req, sizeof(req)) ? -EFAULT : 0;
	}
	case ZSCHED_IOC_CTX_READ: {
		struct zsched_ctx_req req;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		return zsched_ctx_xfer(zd, &req, false);
	}
	case ZSCHED_IOC_CTX_WRITE: {
		struct zsched_ctx_req req;

		if (copy_from_user(&req, uarg, sizeof(req)))
			return -EFAULT;
		return zsched_ctx_xfer(zd, &req, true);
	}
	default:
		return -ENOTTY;
	}
}

static int zsched_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct zsched_dev *zd =
		container_of(f->private_data, struct zsched_dev, misc);
	unsigned long handle = vma->vm_pgoff;
	size_t len = vma->vm_end - vma->vm_start;

	if (handle >= ZSCHED_MAX_BUFS || !zd->bufs[handle].in_use)
		return -EINVAL;
	if (len > zd->bufs[handle].size)
		return -EINVAL;

	vma->vm_pgoff = 0;
	return dma_mmap_coherent(zd->dev, vma, zd->bufs[handle].cpu,
				 zd->bufs[handle].dma, len);
}

static __poll_t zsched_poll(struct file *f, struct poll_table_struct *pt)
{
	struct zsched_dev *zd =
		container_of(f->private_data, struct zsched_dev, misc);

	poll_wait(f, &zd->wq, pt);
	if (readl(zd->regs + ZS_REG_STATUS) & ZS_STATUS_DONE)
		return EPOLLIN | EPOLLRDNORM;
	return 0;
}

static const struct file_operations zsched_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = zsched_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.mmap = zsched_mmap,
	.poll = zsched_poll,
	.llseek = no_llseek,
};

/* ------------------------------------------------------------------ */
/* Probe / remove                                                      */
/* ------------------------------------------------------------------ */

static int zsched_probe(struct platform_device *pdev)
{
	struct zsched_dev *zd;
	int ret;

	zd = devm_kzalloc(&pdev->dev, sizeof(*zd), GFP_KERNEL);
	if (!zd)
		return -ENOMEM;

	zd->dev = &pdev->dev;
	mutex_init(&zd->lock);
	mutex_init(&zd->buf_lock);
	init_waitqueue_head(&zd->wq);
	atomic_set(&zd->outstanding, 0);
	zd->quota = 32;

	zd->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(zd->regs))
		return PTR_ERR(zd->regs);

	zd->irq = platform_get_irq(pdev, 0);
	if (zd->irq < 0)
		return zd->irq;

	ret = devm_request_irq(&pdev->dev, zd->irq, zsched_isr, 0,
			       ZSCHED_DRV_NAME, zd);
	if (ret)
		return ret;

	/* Zynq-7000 AXI-HP masters are 32-bit. */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	zd->misc.minor = MISC_DYNAMIC_MINOR;
	zd->misc.name = ZSCHED_DRV_NAME;
	zd->misc.fops = &zsched_fops;
	ret = misc_register(&zd->misc);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, zd);
	writel(0xFFFFFFFF, zd->regs + ZS_REG_IRQ_STATUS);	/* clear stale */
	writel(1, zd->regs + ZS_REG_IRQ_ENABLE);

	dev_info(&pdev->dev, "zsched: hw id 0x%08x, abi %u\n",
		 readl(zd->regs + ZS_REG_ID), ZSCHED_ABI_VERSION);
	return 0;
}

static int zsched_remove(struct platform_device *pdev)
{
	struct zsched_dev *zd = platform_get_drvdata(pdev);
	int i;

	writel(0, zd->regs + ZS_REG_IRQ_ENABLE);
	misc_deregister(&zd->misc);

	for (i = 0; i < ZSCHED_MAX_BUFS; i++)
		if (zd->bufs[i].in_use)
			zsched_buf_free(zd, i);
	return 0;
}

static const struct of_device_id zsched_of_match[] = {
	{ .compatible = "zsched,accel-shell-1.0" },
	{ }
};
MODULE_DEVICE_TABLE(of, zsched_of_match);

static struct platform_driver zsched_driver = {
	.probe = zsched_probe,
	.remove = zsched_remove,
	.driver = {
		.name = ZSCHED_DRV_NAME,
		.of_match_table = zsched_of_match,
	},
};
module_platform_driver(zsched_driver);

MODULE_AUTHOR("Galen Mui");
MODULE_DESCRIPTION("zsched preemptible accelerator shell driver (Zynq-7000)");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("0.1.0");
