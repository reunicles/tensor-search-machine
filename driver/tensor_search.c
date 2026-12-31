// SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause
/*
 * Linux driver for the tensor search card. The same driver runs every card: the simulated
 * one, the FPGA cards and the chip. What differs is one line in ts_cards and the sizes that
 * the card reports in its registers (card/registers.rdl).
 *
 * How work flows:
 *   1. COPY or SEARCH becomes a job: some commands in the ring, then a SIGNAL that writes
 *      the job's number to *ts->done and raises an interrupt.
 *   2. The card runs commands strictly one after another, so *ts->done only counts up.
 *   3. ts_retire() releases the memory of finished jobs, then wakes the programs waiting.
 *
 * When a command fails the card stops. ts_recover() marks the job's stream as failed, turns
 * the remaining commands of that stream into empty ones, and starts the card again, so other
 * streams go on. ts_watchdog() does the same for a command that never ends. If the card
 * itself no longer answers, ts_kill() ends all work with an error.
 *
 * Locks, outer to inner: ts->alive, file->lock, a dma-buf's reservation lock, ts->lock.
 */
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-buf-mapping.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/genalloc.h>
#include <linux/idr.h>
#include <linux/interrupt.h>
#include <linux/io-64-nonatomic-lo-hi.h>
#include <linux/maple_tree.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/pci-p2pdma.h>
#include <linux/uaccess.h>
#include <linux/version.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include "../card/command.h"
#include "../card/registers.h"
#include "ts_ioctl.h"

#if LINUX_VERSION_CODE < KERNEL_VERSION(7, 0, 0)
#define phys_vec dma_buf_phys_vec
#endif

#define RING_LOG2 12
#define RING_ENTRIES (1u << RING_LOG2)

static unsigned int timeout_ms = 30000;
module_param(timeout_ms, uint, 0644);
MODULE_PARM_DESC(timeout_ms, "Reset the search units when a copy takes longer, or a search makes no progress for so long");

static unsigned int ready_ms = 10000;
module_param(ready_ms, uint, 0644);
MODULE_PARM_DESC(ready_ms, "How long a card may take to set itself up");

/* ---- one entry for each kind of card ---- */

struct ts_card {
	const char *name;
	int registers_bar;
	int window_bar;
};

static const struct ts_card simulated_card = { "simulated card", 0, 2 };

static const struct pci_device_id ts_cards[] = {
	/* A stand-in number, until the project has its own from PCI-SIG. */
	{ PCI_DEVICE(0x1234, 0x5453), .driver_data = (kernel_ulong_t)&simulated_card },
	{ }
};
MODULE_DEVICE_TABLE(pci, ts_cards);

/* ---- data ---- */

struct ts_device {
	struct kref ref;
	struct pci_dev *pdev;
	const struct ts_card *card;
	void __iomem *regs;
	struct miscdevice misc;
	char name[24];
	int number;
	struct ts_ioctl_info info;
	struct gen_pool *memory;

	struct rw_semaphore alive;	/* read: uses the card.  write: takes it away */
	struct mutex exports_lock;
	struct list_head exports;

	struct mutex lock;		/* the fields below */
	ts_command *ring;
	dma_addr_t ring_dma;
	u32 tail;
	u32 oldest;			/* ring entries from here to tail are in use */
	struct list_head jobs;		/* oldest first */
	u64 last_seq;
	bool dead;			/* takes no more work */
	u32 watch_head;			/* the watchdog saw this ring_head ... */
	u32 watch_progress;		/* ... and this progress ... */
	unsigned long watch_since;	/* ... since this time */
	bool watch_reset;

	bool stopped;			/* dead, and the card no longer reaches host memory */
	u64 *done;			/* the card writes: [0] last finished job, [1] unused */
	dma_addr_t done_dma;
	u64 retired;			/* last job whose memory was released */
	wait_queue_head_t wait;
	struct workqueue_struct *queue;
	struct work_struct retire;
	struct delayed_work watchdog;
};

struct ts_stream {
	struct kref ref;
	u32 id;
	u64 last_seq;
	u64 failed_seq;			/* 0 if none; work from here on failed */
	u32 error;
};

/* A piece of card memory. */
struct ts_block {
	struct kref ref;
	struct ts_device *ts;
	u64 address, bytes;
};

struct ts_file {
	struct ts_device *ts;
	struct mutex lock;		/* against freeing what a new job uses */
	struct maple_tree blocks;	/* card address to ts_block */
	struct xarray streams;
	u64 last_seq;
};

/* One side of a copy that lies outside the card. */
struct ts_map {
	enum dma_data_direction dir;
	struct sg_table *sgt;
	u64 offset;
	/* host memory */
	struct sg_table own;
	struct page **pages;
	int page_count;
	/* dma-buf */
	struct dma_buf_attachment *attach;
	struct ts_job *job;
};

struct ts_job {
	struct list_head node;
	struct ts_device *ts;
	struct ts_stream *stream;
	u64 seq;			/* 0 until it is in the ring */
	u32 first, last;		/* ring positions; last is the SIGNAL */
	bool failed;
	bool revoked;			/* a dma-buf went away before the job started */
	struct ts_map map[2];
};

struct ts_export {
	struct list_head node;
	struct ts_block *block;
	struct dma_buf *buf;
	struct p2pdma_provider *provider;
	struct phys_vec where;
	struct kref maps;		/* one for each mapping, one for us */
	struct completion unmapped;
	bool revoked;			/* under the reservation lock */
};

static void ts_device_free(struct kref *ref)
{
	struct ts_device *ts = container_of(ref, struct ts_device, ref);

	if (ts->memory)
		gen_pool_destroy(ts->memory);
	mutex_destroy(&ts->lock);
	mutex_destroy(&ts->exports_lock);
	kfree(ts);
}

static void ts_block_free(struct kref *ref)
{
	struct ts_block *block = container_of(ref, struct ts_block, ref);
	struct ts_device *ts = block->ts;

	gen_pool_free(ts->memory, block->address, block->bytes);
	kfree(block);
	kref_put(&ts->ref, ts_device_free);
}

static void ts_stream_free(struct kref *ref)
{
	kfree(container_of(ref, struct ts_stream, ref));
}

/* ---- the ring ---- */

static u32 ts_read(struct ts_device *ts, u32 reg)
{
	return readl(ts->regs + reg);
}

/* True once the card no longer touches the memory of this job. Needs no lock. */
static bool ts_finished(struct ts_device *ts, u64 seq)
{
	return smp_load_acquire(&ts->stopped) || READ_ONCE(ts->done[0]) >= seq;
}

static void ts_fail_stream(struct ts_job *job, u32 error)
{
	if (!job->stream->failed_seq) {
		job->stream->failed_seq = job->seq;
		job->stream->error = error;
	}
}

/* Ends all work: the card is gone, broken or being removed. */
static void ts_kill(struct ts_device *ts)
{
	struct ts_job *job;

	lockdep_assert_held(&ts->lock);
	if (ts->dead)
		return;
	WRITE_ONCE(ts->dead, true);
	list_for_each_entry(job, &ts->jobs, node)
		if (READ_ONCE(ts->done[0]) < job->seq)
			ts_fail_stream(job, TS_WORK_CARD_GONE);
	writel(TS_CONTROL_RESET_UNITS_MASK, ts->regs + TS_REG_CONTROL);
	/* From here the card cannot start a transfer. Wait for the last answers. */
	pci_clear_master(ts->pdev);
	pci_wait_for_pending_transaction(ts->pdev);
	smp_store_release(&ts->stopped, true);
	queue_work(ts->queue, &ts->retire);
	wake_up_all(&ts->wait);
}

/* Handles a failed command, if there is one. */
static void ts_recover(struct ts_device *ts)
{
	struct ts_job *job, *bad = NULL;
	u32 status, error, head, i;

	lockdep_assert_held(&ts->lock);
	if (ts->dead)
		return;
	status = ts_read(ts, TS_REG_STATUS);
	if (status == ~0u) {
		dev_err(&ts->pdev->dev, "the card does not answer any more\n");
		ts_kill(ts);
		return;
	}
	if (!(status & TS_STATUS_ERROR_MASK))
		return;
	error = (status & TS_STATUS_ERROR_CODE_MASK) >> TS_STATUS_ERROR_CODE_SHIFT;
	head = ts_read(ts, TS_REG_RING_HEAD);
	list_for_each_entry(job, &ts->jobs, node)
		if ((s32)(head - job->first) >= 0 && (s32)(job->last - head) >= 0) {
			bad = job;
			break;
		}
	/* An empty command cannot fail, unless the card does not reach host memory. */
	if (!bad || bad->failed || head == bad->last) {
		dev_err(&ts->pdev->dev, "error %u at command %u, giving up on the card\n",
			error, head);
		ts_kill(ts);
		return;
	}
	dev_warn(&ts->pdev->dev, "job %llu failed with error %u in a %s\n", bad->seq, error,
		 ts->ring[head % RING_ENTRIES].op == TS_CMD_SEARCH ? "search" : "copy");
	ts_fail_stream(bad, error);
	job = bad;
	list_for_each_entry_from(job, &ts->jobs, node) {
		if (job->stream != bad->stream)
			continue;
		job->failed = true;
		for (i = job == bad ? head : job->first; i != job->last; i++)
			ts->ring[i % RING_ENTRIES] = (ts_command){
				.op = TS_CMD_SIGNAL, .target = ts->done_dma + 8 };
	}
	ts->watch_reset = false;
	ts->watch_since = jiffies;
	/* writel() makes the new commands visible to the card first. */
	writel(TS_STATUS_ERROR_MASK, ts->regs + TS_REG_STATUS);
}

static void ts_watchdog(struct work_struct *work)
{
	struct ts_device *ts = container_of(work, struct ts_device, watchdog.work);
	u32 head, progress;

	mutex_lock(&ts->lock);
	if (ts->dead || list_empty(&ts->jobs))
		goto out;
	ts_recover(ts);
	if (ts->dead)
		goto out;
	head = ts_read(ts, TS_REG_RING_HEAD);
	progress = ts_read(ts, TS_REG_PROGRESS);	/* a long search moves this, not the head */
	if (head != ts->watch_head || head == ts->tail ||
	    (progress != ts->watch_progress && !ts->watch_reset)) {
		ts->watch_head = head;
		ts->watch_progress = progress;
		ts->watch_since = jiffies;
		ts->watch_reset = false;
	} else if (ts->watch_reset && time_after(jiffies, ts->watch_since + HZ)) {
		dev_err(&ts->pdev->dev, "resetting the search units did not help\n");
		ts_kill(ts);
		goto out;
	} else if (!ts->watch_reset &&
		   time_after(jiffies, ts->watch_since + msecs_to_jiffies(timeout_ms))) {
		dev_warn(&ts->pdev->dev, "command %u does not end, resetting the search units\n",
			 head);
		writel(TS_CONTROL_ENABLE_MASK | TS_CONTROL_RESET_UNITS_MASK,
		       ts->regs + TS_REG_CONTROL);
		ts->watch_reset = true;
		ts->watch_since = jiffies;
	}
	queue_work(ts->queue, &ts->retire);	/* in case an interrupt got lost */
	schedule_delayed_work(&ts->watchdog, HZ / 4);
out:
	mutex_unlock(&ts->lock);
}

static irqreturn_t ts_interrupt(int irq, void *data)
{
	struct ts_device *ts = data;

	wake_up_all(&ts->wait);
	queue_work(ts->queue, &ts->retire);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t ts_interrupt_thread(int irq, void *data)
{
	struct ts_device *ts = data;

	mutex_lock(&ts->lock);
	ts_recover(ts);
	mutex_unlock(&ts->lock);
	return IRQ_HANDLED;
}

/* ---- memory outside the card ---- */

/*
 * A program may use the same memory in many copies at once, and look at it meanwhile. So
 * each mapping has to be of the memory itself, not of a copy, as for RDMA.
 */
#ifdef DMA_ATTR_REQUIRE_COHERENT	/* Linux 7.0 */
#define TS_DMA_ATTRS DMA_ATTR_REQUIRE_COHERENT
#else
#define TS_DMA_ATTRS 0
#endif

static int ts_map_host(struct ts_device *ts, struct ts_map *map, u64 address, u64 bytes)
{
	unsigned int flags = FOLL_LONGTERM | (map->dir == DMA_FROM_DEVICE ? FOLL_WRITE : 0);
	unsigned long first = address & PAGE_MASK;
	int count = (PAGE_ALIGN(address + bytes) - first) >> PAGE_SHIFT;
	int ret;

	map->pages = kvmalloc_array(count, sizeof(*map->pages), GFP_KERNEL);
	if (!map->pages)
		return -ENOMEM;
	while (map->page_count < count) {
		ret = pin_user_pages_fast(first + ((u64)map->page_count << PAGE_SHIFT),
					  count - map->page_count, flags,
					  map->pages + map->page_count);
		if (ret <= 0)
			return ret ?: -EFAULT;
		map->page_count += ret;
	}
	ret = sg_alloc_table_from_pages(&map->own, map->pages, count, offset_in_page(address),
					bytes, GFP_KERNEL);
	if (ret)
		return ret;
	ret = dma_map_sgtable(&ts->pdev->dev, &map->own, map->dir, TS_DMA_ATTRS);
	if (ret) {
		sg_free_table(&map->own);
		return ret;
	}
	map->sgt = &map->own;
	return 0;
}

/*
 * The owner of a dma-buf takes it away, for example because a GPU driver unloads. The card
 * may still be using it, so wait. The watchdog makes sure that this ends.
 */
static void ts_invalidate(struct dma_buf_attachment *attach)
{
	struct ts_map *map = attach->importer_priv;
	struct ts_device *ts = map->job->ts;
	u64 seq;

	mutex_lock(&ts->lock);
	map->job->revoked = true;
	seq = map->job->seq;
	mutex_unlock(&ts->lock);
	if (seq)
		wait_event(ts->wait, ts_finished(ts, seq));
}

static const struct dma_buf_attach_ops ts_attach_ops = {
	.allow_peer2peer = true,
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
	.invalidate_mappings = ts_invalidate,
#else
	.move_notify = ts_invalidate,
#endif
};

static int ts_map_dmabuf(struct ts_device *ts, struct ts_map *map, int fd, u64 offset, u64 bytes)
{
	struct dma_buf_attachment *attach;
	struct dma_buf *buf;
	struct sg_table *sgt;
	long ret;

	if (!ts->info.direct_copy)
		return -EOPNOTSUPP;
	buf = dma_buf_get(fd);
	if (IS_ERR(buf))
		return PTR_ERR(buf);
	if (offset > buf->size || bytes > buf->size - offset) {
		dma_buf_put(buf);
		return -EINVAL;
	}
	attach = dma_buf_dynamic_attach(buf, &ts->pdev->dev, &ts_attach_ops, map);
	if (IS_ERR(attach)) {
		dma_buf_put(buf);
		return PTR_ERR(attach);
	}
	map->attach = attach;
	map->offset = offset;

	dma_resv_lock(buf->resv, NULL);
	ret = dma_buf_pin(attach);
	if (ret)
		goto unlock;
	sgt = dma_buf_map_attachment(attach, map->dir);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		goto unpin;
	}
	/* The owner may still be moving the data to where it is now pinned. */
	ret = dma_resv_wait_timeout(buf->resv, DMA_RESV_USAGE_KERNEL, true, MAX_SCHEDULE_TIMEOUT);
	if (ret < 0) {
		dma_buf_unmap_attachment(attach, sgt, map->dir);
		goto unpin;
	}
	map->sgt = sgt;
	ret = 0;
	goto unlock;
unpin:
	dma_buf_unpin(attach);
unlock:
	dma_resv_unlock(buf->resv);
	return ret;
}

static void ts_unmap(struct ts_device *ts, struct ts_map *map)
{
	if (map->attach) {
		struct dma_buf *buf = map->attach->dmabuf;

		if (map->sgt) {
			dma_resv_lock(buf->resv, NULL);
			dma_buf_unmap_attachment(map->attach, map->sgt, map->dir);
			dma_buf_unpin(map->attach);
			dma_resv_unlock(buf->resv);
		}
		dma_buf_detach(buf, map->attach);
		dma_buf_put(buf);
	} else if (map->pages) {
		if (map->sgt) {
			dma_unmap_sgtable(&ts->pdev->dev, map->sgt, map->dir, TS_DMA_ATTRS);
			sg_free_table(map->sgt);
		}
		unpin_user_pages_dirty_lock(map->pages, map->page_count,
					    map->dir == DMA_FROM_DEVICE);
		kvfree(map->pages);
	}
}

/* ---- jobs ---- */

static struct ts_job *ts_job_new(struct ts_device *ts, struct ts_stream *stream)
{
	struct ts_job *job = kzalloc(sizeof(*job), GFP_KERNEL);

	if (!job)
		return NULL;
	kref_get(&stream->ref);
	job->ts = ts;
	job->stream = stream;
	job->map[0].job = job->map[1].job = job;
	job->map[0].dir = DMA_FROM_DEVICE;	/* target: the card writes */
	job->map[1].dir = DMA_TO_DEVICE;
	return job;
}

static void ts_job_free(struct ts_job *job)
{
	ts_unmap(job->ts, &job->map[0]);
	ts_unmap(job->ts, &job->map[1]);
	kref_put(&job->stream->ref, ts_stream_free);
	kfree(job);
}

static void ts_retire(struct work_struct *work)
{
	struct ts_device *ts = container_of(work, struct ts_device, retire);
	struct ts_job *job, *next;
	LIST_HEAD(over);
	u64 seq = 0;

	mutex_lock(&ts->lock);
	list_for_each_entry_safe(job, next, &ts->jobs, node) {
		if (!ts_finished(ts, job->seq))
			break;
		seq = job->seq;
		WRITE_ONCE(ts->oldest, job->last + 1);
		list_move_tail(&job->node, &over);
	}
	mutex_unlock(&ts->lock);
	if (!seq)
		return;
	dma_rmb();
	list_for_each_entry_safe(job, next, &over, node)
		ts_job_free(job);
	smp_store_release(&ts->retired, seq);	/* only this work writes it */
	wake_up_all(&ts->wait);
}

static bool ts_retired(struct ts_device *ts, u64 seq)
{
	return smp_load_acquire(&ts->retired) >= seq;
}

static bool ts_has_room(struct ts_device *ts, u32 count)
{
	return READ_ONCE(ts->dead) ||
	       RING_ENTRIES - (READ_ONCE(ts->tail) - READ_ONCE(ts->oldest)) >= count;
}

/* Puts a job in the ring. On success the job belongs to ts_retire(). */
static int ts_submit(struct ts_file *file, struct ts_job *job, const ts_command *commands,
		     u32 count, u64 *seq)
{
	struct ts_device *ts = file->ts;
	struct ts_stream *stream = job->stream;
	int ret;
	u32 i;

	if (count >= RING_ENTRIES)
		return -E2BIG;
	for (;;) {
		mutex_lock(&ts->lock);
		if (ts->dead) {
			ret = -ENODEV;
			goto unlock;
		}
		if (stream->failed_seq) {
			ret = -EIO;
			goto unlock;
		}
		if (job->revoked) {
			ret = -ENXIO;
			goto unlock;
		}
		if (ts_has_room(ts, count + 1))
			break;
		mutex_unlock(&ts->lock);
		ret = wait_event_interruptible(ts->wait, ts_has_room(ts, count + 1));
		if (ret)
			return ret;
	}
	job->seq = ++ts->last_seq;
	job->first = ts->tail;
	job->last = job->first + count;
	for (i = 0; i < count; i++)
		ts->ring[(job->first + i) % RING_ENTRIES] = commands[i];
	ts->ring[job->last % RING_ENTRIES] = (ts_command){
		.op = TS_CMD_SIGNAL, .target = ts->done_dma, .source = job->seq };
	WRITE_ONCE(ts->tail, job->last + 1);
	if (list_empty(&ts->jobs)) {
		ts->watch_head = job->first;
		ts->watch_since = jiffies;
		ts->watch_reset = false;
		schedule_delayed_work(&ts->watchdog, HZ / 4);
	}
	list_add_tail(&job->node, &ts->jobs);
	stream->last_seq = file->last_seq = *seq = job->seq;
	writel(ts->tail, ts->regs + TS_REG_RING_TAIL);
	ret = 0;
unlock:
	mutex_unlock(&ts->lock);
	return ret;
}

/* ---- what programs can ask for ---- */

static bool ts_owns(struct ts_file *file, u64 address, u64 bytes)
{
	struct ts_block *block = mtree_load(&file->blocks, address);

	return block && bytes <= block->address + block->bytes - address;
}

static int ts_alloc(struct ts_file *file, struct ts_ioctl_memory *arg)
{
	struct ts_device *ts = file->ts;
	struct ts_block *block;
	int ret;

	if (!arg->bytes || arg->bytes > ts->info.memory_bytes)
		return -EINVAL;
	block = kzalloc(sizeof(*block), GFP_KERNEL);
	if (!block)
		return -ENOMEM;
	kref_init(&block->ref);
	block->ts = ts;
	block->bytes = PAGE_ALIGN(arg->bytes);
	block->address = gen_pool_alloc(ts->memory, block->bytes);
	if (!block->address) {
		kfree(block);
		return -ENOSPC;
	}
	kref_get(&ts->ref);
	ret = mtree_insert_range(&file->blocks, block->address,
				 block->address + block->bytes - 1, block, GFP_KERNEL);
	if (ret) {
		kref_put(&block->ref, ts_block_free);
		return ret;
	}
	arg->address = block->address;
	return 0;
}

static int ts_free(struct ts_file *file, struct ts_ioctl_memory *arg)
{
	struct ts_device *ts = file->ts;
	struct ts_block *block;
	u64 seq;

	mutex_lock(&file->lock);
	block = mtree_load(&file->blocks, arg->address);
	if (!block || block->address != arg->address) {
		mutex_unlock(&file->lock);
		return -EINVAL;
	}
	mtree_erase(&file->blocks, arg->address);
	seq = file->last_seq;
	mutex_unlock(&file->lock);
	/* No new job can use it. The watchdog makes sure that the old ones end. */
	wait_event(ts->wait, ts_finished(ts, seq));
	kref_put(&block->ref, ts_block_free);
	return 0;
}

static int ts_stream_create(struct ts_file *file, struct ts_ioctl_stream *arg)
{
	struct ts_stream *stream = kzalloc(sizeof(*stream), GFP_KERNEL);
	int ret;

	if (!stream)
		return -ENOMEM;
	kref_init(&stream->ref);
	ret = xa_alloc(&file->streams, &stream->id, stream, xa_limit_31b, GFP_KERNEL);
	if (ret) {
		kfree(stream);
		return ret;
	}
	arg->stream = stream->id;
	return 0;
}

/* Jobs still in the ring keep the stream until they are over. */
static int ts_stream_destroy(struct ts_file *file, struct ts_ioctl_stream *arg)
{
	struct ts_stream *stream;

	mutex_lock(&file->lock);
	stream = xa_erase(&file->streams, arg->stream);
	mutex_unlock(&file->lock);
	if (!stream)
		return -EINVAL;
	kref_put(&stream->ref, ts_stream_free);
	return 0;
}

/* Steps through the pieces of one side of a copy, as the card sees them. */
struct ts_pieces {
	struct scatterlist *sg;		/* NULL for card memory */
	u64 address, left;
};

static void ts_pieces_start(struct ts_pieces *p, const struct ts_side *side, struct ts_map *map)
{
	u64 skip = map->offset;

	if (side->space == TS_SIDE_CARD) {
		*p = (struct ts_pieces){ NULL, side->address, U64_MAX };
		return;
	}
	p->sg = map->sgt->sgl;
	while (skip >= sg_dma_len(p->sg)) {
		skip -= sg_dma_len(p->sg);
		p->sg = sg_next(p->sg);
	}
	p->address = sg_dma_address(p->sg) + skip;
	p->left = sg_dma_len(p->sg) - skip;
}

static void ts_pieces_step(struct ts_pieces *p, u64 bytes)
{
	p->address += bytes;
	p->left -= bytes;
	if (!p->left && p->sg) {
		p->sg = sg_next(p->sg);
		if (p->sg) {
			p->address = sg_dma_address(p->sg);
			p->left = sg_dma_len(p->sg);
		}
	}
}

static int ts_map_side(struct ts_file *file, struct ts_map *map, const struct ts_side *side,
		       u64 bytes)
{
	switch (side->space) {
	case TS_SIDE_HOST:
		return ts_map_host(file->ts, map, side->address, bytes);
	case TS_SIDE_CARD:
		return ts_owns(file, side->address, bytes) ? 0 : -EINVAL;
	case TS_SIDE_DMABUF:
		return ts_map_dmabuf(file->ts, map, side->fd, side->address, bytes);
	}
	return -EINVAL;
}

static int ts_copy(struct ts_file *file, struct ts_ioctl_copy *arg)
{
	struct ts_pieces to, from;
	struct ts_stream *stream;
	ts_command *commands;
	struct ts_job *job;
	u32 count = 0, most;
	u64 left, n;
	int ret;

	if (!arg->bytes || arg->bytes > TS_COPY_MAX_BYTES)
		return -EINVAL;
	/* Each step below ends a piece of one side, and pieces are pages at least. */
	most = 2 * (arg->bytes / PAGE_SIZE + 2);
	commands = kvmalloc_array(most, sizeof(*commands), GFP_KERNEL);
	if (!commands)
		return -ENOMEM;

	mutex_lock(&file->lock);
	stream = xa_load(&file->streams, arg->stream);
	job = stream ? ts_job_new(file->ts, stream) : NULL;
	if (!job) {
		ret = stream ? -ENOMEM : -EINVAL;
		goto unlock;
	}
	ret = ts_map_side(file, &job->map[0], &arg->to, arg->bytes);
	if (!ret)
		ret = ts_map_side(file, &job->map[1], &arg->from, arg->bytes);
	if (ret)
		goto free_job;

	ts_pieces_start(&to, &arg->to, &job->map[0]);
	ts_pieces_start(&from, &arg->from, &job->map[1]);
	for (left = arg->bytes; left; left -= n) {
		n = min3(left, to.left, from.left);
		if (WARN_ON_ONCE(count == most || !n)) {
			ret = -EIO;
			goto free_job;
		}
		commands[count++] = (ts_command){
			.op = TS_CMD_COPY,
			.flags = (to.sg ? TS_TARGET_IS_PCIE : 0) |
				 (from.sg ? TS_SOURCE_IS_PCIE : 0),
			.target = to.address, .source = from.address, .bytes = n };
		ts_pieces_step(&to, n);
		ts_pieces_step(&from, n);
	}
	ret = ts_submit(file, job, commands, count, &arg->seq);
free_job:
	if (ret)
		ts_job_free(job);
unlock:
	mutex_unlock(&file->lock);
	kvfree(commands);
	return ret;
}

/*
 * The addresses in the command must belong to this program. The item tables that the
 * segments point to are not checked, so programs that share a card trust one another.
 */
static int ts_search(struct ts_file *file, struct ts_ioctl_search *arg)
{
	struct ts_stream *stream;
	struct ts_job *job;
	ts_command command = {
		.op = TS_CMD_SEARCH, .k = arg->k, .target = arg->target, .source = arg->source,
		.bytes = arg->row_bytes, .segments = arg->segments,
		.segment_count = arg->segment_count, .query_count = arg->query_count,
		.query_rows = arg->query_rows, .allowed = arg->allowed };
	int ret = -EINVAL;

	if (!arg->k || arg->k > file->ts->info.max_k || !arg->segment_count || !arg->query_count ||
	    arg->row_bytes > file->ts->info.max_row_bytes)
		return -EINVAL;
	mutex_lock(&file->lock);
	stream = xa_load(&file->streams, arg->stream);
	if (!stream || !ts_owns(file, arg->target, 12ull * arg->k * arg->query_count) ||
	    !ts_owns(file, arg->source, arg->row_bytes) ||
	    !ts_owns(file, arg->segments, (u64)sizeof(ts_segment) * arg->segment_count) ||
	    !ts_owns(file, arg->query_rows, 4ull * arg->query_count) ||
	    (arg->allowed && !ts_owns(file, arg->allowed, 4)))
		goto unlock;
	job = ts_job_new(file->ts, stream);
	ret = job ? ts_submit(file, job, &command, 1, &arg->seq) : -ENOMEM;
	if (job && ret)
		ts_job_free(job);
unlock:
	mutex_unlock(&file->lock);
	return ret;
}

static int ts_wait(struct ts_file *file, struct ts_ioctl_wait *arg)
{
	struct ts_device *ts = file->ts;
	struct ts_stream *stream;
	long left = MAX_SCHEDULE_TIMEOUT;
	int ret = 0;

	mutex_lock(&file->lock);
	stream = xa_load(&file->streams, arg->stream);
	if (stream)
		kref_get(&stream->ref);
	mutex_unlock(&file->lock);
	if (!stream)
		return -EINVAL;
	if (arg->seq > READ_ONCE(stream->last_seq)) {
		ret = -EINVAL;
		goto put;
	}
	if (arg->timeout_ms >= 0)
		left = msecs_to_jiffies(min_t(s64, arg->timeout_ms, INT_MAX));
	left = wait_event_interruptible_timeout(ts->wait, ts_retired(ts, arg->seq), left);
	if (left < 0)
		ret = arg->timeout_ms < 0 ? left : -EINTR;
	else if (!left)
		ret = -ETIME;
	mutex_lock(&ts->lock);
	arg->error = stream->failed_seq && stream->failed_seq <= arg->seq ? stream->error : 0;
	mutex_unlock(&ts->lock);
put:
	kref_put(&stream->ref, ts_stream_free);
	return ret;
}

/* ---- card memory for other devices ---- */

static void ts_export_unmapped(struct kref *ref)
{
	complete(&container_of(ref, struct ts_export, maps)->unmapped);
}

static int ts_export_attach(struct dma_buf *buf, struct dma_buf_attachment *attach)
{
	/* The memory has no struct page. The other device must be able to let go of it. */
	if (!attach->peer2peer || !attach->importer_ops)
		return -EOPNOTSUPP;
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
	if (!dma_buf_attach_revocable(attach))
		return -EOPNOTSUPP;
#else
	if (!attach->importer_ops->move_notify)
		return -EOPNOTSUPP;
#endif
	return 0;
}

static struct sg_table *ts_export_map(struct dma_buf_attachment *attach,
				      enum dma_data_direction dir)
{
	struct ts_export *export = attach->dmabuf->priv;
	struct sg_table *sgt;

	if (export->revoked)
		return ERR_PTR(-ENODEV);
	sgt = dma_buf_phys_vec_to_sgt(attach, export->provider, &export->where, 1,
				      export->where.len, dir);
	if (!IS_ERR(sgt))
		kref_get(&export->maps);
	return sgt;
}

static void ts_export_unmap(struct dma_buf_attachment *attach, struct sg_table *sgt,
			    enum dma_data_direction dir)
{
	struct ts_export *export = attach->dmabuf->priv;

	dma_buf_free_sgt(attach, sgt, dir);
	kref_put(&export->maps, ts_export_unmapped);
}

static void ts_export_release(struct dma_buf *buf)
{
	struct ts_export *export = buf->priv;
	struct ts_device *ts = export->block->ts;

	mutex_lock(&ts->exports_lock);
	list_del(&export->node);
	mutex_unlock(&ts->exports_lock);
	kref_put(&export->block->ref, ts_block_free);
	kfree(export);
}

static const struct dma_buf_ops ts_export_ops = {
	.attach = ts_export_attach,
	.map_dma_buf = ts_export_map,
	.unmap_dma_buf = ts_export_unmap,
	.release = ts_export_release,
};

static int ts_export(struct ts_file *file, struct ts_ioctl_export *arg)
{
	DEFINE_DMA_BUF_EXPORT_INFO(info);
	struct ts_device *ts = file->ts;
	struct ts_export *export;
	struct ts_block *block;
	struct dma_buf *buf;
	int ret = -EINVAL;

	export = kzalloc(sizeof(*export), GFP_KERNEL);
	if (!export)
		return -ENOMEM;
	mutex_lock(&file->lock);
	block = mtree_load(&file->blocks, arg->address);
	if (!block || !arg->bytes || !PAGE_ALIGNED(arg->address) ||
	    arg->bytes > block->address + block->bytes - arg->address)
		goto fail;
	ret = -EOPNOTSUPP;
	if (arg->address + PAGE_ALIGN(arg->bytes) > ts->info.window_bytes)
		goto fail;
	export->provider = pcim_p2pdma_provider(ts->pdev, ts->card->window_bar);
	if (!export->provider)
		goto fail;
	export->where.paddr = pci_resource_start(ts->pdev, ts->card->window_bar) + arg->address;
	export->where.len = PAGE_ALIGN(arg->bytes);
	kref_init(&export->maps);
	init_completion(&export->unmapped);
	export->block = block;

	info.ops = &ts_export_ops;
	info.size = export->where.len;
	info.flags = O_RDWR | O_CLOEXEC;
	info.priv = export;
	buf = dma_buf_export(&info);
	if (IS_ERR(buf)) {
		ret = PTR_ERR(buf);
		goto fail;
	}
	export->buf = buf;
	kref_get(&block->ref);
	mutex_lock(&ts->exports_lock);
	list_add(&export->node, &ts->exports);
	mutex_unlock(&ts->exports_lock);
	mutex_unlock(&file->lock);

	arg->fd = dma_buf_fd(buf, O_CLOEXEC);
	if (arg->fd < 0) {
		dma_buf_put(buf);
		return arg->fd;
	}
	return 0;
fail:
	mutex_unlock(&file->lock);
	kfree(export);
	return ret;
}

/* Takes card memory back from all other devices. ts->alive is held for writing. */
static void ts_revoke_exports(struct ts_device *ts)
{
	struct ts_export *export;
	struct dma_buf *buf;

	for (;;) {
		buf = NULL;
		mutex_lock(&ts->exports_lock);
		list_for_each_entry(export, &ts->exports, node)
			if (!READ_ONCE(export->revoked) && get_file_active(&export->buf->file)) {
				buf = export->buf;
				break;
			}
		mutex_unlock(&ts->exports_lock);
		if (!buf)
			return;
		dma_resv_lock(buf->resv, NULL);
		WRITE_ONCE(export->revoked, true);
#if LINUX_VERSION_CODE >= KERNEL_VERSION(7, 1, 0)
		dma_buf_invalidate_mappings(buf);
#else
		dma_buf_move_notify(buf);
#endif
		dma_resv_wait_timeout(buf->resv, DMA_RESV_USAGE_BOOKKEEP, false,
				      MAX_SCHEDULE_TIMEOUT);
		dma_resv_unlock(buf->resv);
		kref_put(&export->maps, ts_export_unmapped);
		wait_for_completion(&export->unmapped);
		dma_buf_put(buf);
	}
}

/* ---- the device file ---- */

static int ts_open(struct inode *inode, struct file *filp)
{
	struct ts_device *ts = container_of(filp->private_data, struct ts_device, misc);
	struct ts_file *file = kzalloc(sizeof(*file), GFP_KERNEL);

	if (!file)
		return -ENOMEM;
	kref_get(&ts->ref);
	file->ts = ts;
	mutex_init(&file->lock);
	mt_init(&file->blocks);
	xa_init_flags(&file->streams, XA_FLAGS_ALLOC1);
	filp->private_data = file;
	return 0;
}

static int ts_release(struct inode *inode, struct file *filp)
{
	struct ts_file *file = filp->private_data;
	struct ts_device *ts = file->ts;
	struct ts_stream *stream;
	struct ts_block *block;
	unsigned long i = 0;

	wait_event(ts->wait, ts_finished(ts, file->last_seq));
	xa_for_each(&file->streams, i, stream)
		kref_put(&stream->ref, ts_stream_free);
	xa_destroy(&file->streams);
	i = 0;
	mt_for_each(&file->blocks, block, i, ULONG_MAX)
		kref_put(&block->ref, ts_block_free);
	mtree_destroy(&file->blocks);
	mutex_destroy(&file->lock);
	kfree(file);
	kref_put(&ts->ref, ts_device_free);
	return 0;
}

static long ts_ioctl(struct file *filp, unsigned int request, unsigned long address)
{
	struct ts_file *file = filp->private_data;
	struct ts_device *ts = file->ts;
	void __user *user = (void __user *)address;
	union {
		struct ts_ioctl_info info;
		struct ts_ioctl_memory memory;
		struct ts_ioctl_export export;
		struct ts_ioctl_stream stream;
		struct ts_ioctl_copy copy;
		struct ts_ioctl_search search;
		struct ts_ioctl_wait wait;
	} arg = {};
	size_t bytes = _IOC_SIZE(request);
	int ret;

	if (_IOC_TYPE(request) != 'T' || bytes > sizeof(arg))
		return -ENOTTY;
	if ((_IOC_DIR(request) & _IOC_WRITE) && copy_from_user(&arg, user, bytes))
		return -EFAULT;

	/* Waiting does not need the card, and must not hold up its removal. */
	if (request == TS_IOCTL_WAIT) {
		ret = ts_wait(file, &arg.wait);
		goto out;
	}
	down_read(&ts->alive);
	if (READ_ONCE(ts->dead)) {
		up_read(&ts->alive);
		return -ENODEV;
	}
	switch (request) {
	case TS_IOCTL_INFO:
		arg.info = ts->info;
		ret = 0;
		break;
	case TS_IOCTL_ALLOC:
		ret = ts_alloc(file, &arg.memory);
		break;
	case TS_IOCTL_FREE:
		ret = ts_free(file, &arg.memory);
		break;
	case TS_IOCTL_EXPORT:
		ret = ts_export(file, &arg.export);
		break;
	case TS_IOCTL_STREAM_CREATE:
		ret = ts_stream_create(file, &arg.stream);
		break;
	case TS_IOCTL_STREAM_DESTROY:
		ret = ts_stream_destroy(file, &arg.stream);
		break;
	case TS_IOCTL_COPY:
		ret = ts_copy(file, &arg.copy);
		break;
	case TS_IOCTL_SEARCH:
		ret = ts_search(file, &arg.search);
		break;
	default:
		ret = -ENOTTY;
	}
	up_read(&ts->alive);
out:
	if (!ret && (_IOC_DIR(request) & _IOC_READ) && copy_to_user(user, &arg, bytes))
		return -EFAULT;
	return ret;
}

static const struct file_operations ts_file_ops = {
	.owner = THIS_MODULE,
	.open = ts_open,
	.release = ts_release,
	.unlocked_ioctl = ts_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

/* ---- finding and losing the card ---- */

static DEFINE_IDA(ts_numbers);

static int ts_read_info(struct ts_device *ts)
{
	struct device *dev = &ts->pdev->dev;
	unsigned long end = jiffies + msecs_to_jiffies(ready_ms);
	u64 id = lo_hi_readq(ts->regs + TS_REG_ID), sizes, units;

	if ((id & TS_ID_MAGIC_MASK) != TS_ID_MAGIC_VALUE ||
	    (id & TS_ID_MAJOR_MASK) >> TS_ID_MAJOR_SHIFT != TS_ID_MAJOR_VALUE)
		return dev_err_probe(dev, -ENODEV, "unknown card or interface version: %llx\n", id);
	while (!(ts_read(ts, TS_REG_STATUS) & TS_STATUS_READY_MASK)) {
		if (time_after(jiffies, end))
			return dev_err_probe(dev, -ETIMEDOUT, "the card did not become ready\n");
		msleep(20);
	}
	sizes = lo_hi_readq(ts->regs + TS_REG_SIZES);
	units = lo_hi_readq(ts->regs + TS_REG_SEARCH_UNITS);
	ts->info = (struct ts_ioctl_info){
		.interface_version = id >> TS_ID_MINOR_SHIFT,
		.search_units = (units & TS_SEARCH_UNITS_UNITS_MASK) >> TS_SEARCH_UNITS_UNITS_SHIFT,
		.multipliers = (units & TS_SEARCH_UNITS_MULTIPLIERS_MASK) >>
			       TS_SEARCH_UNITS_MULTIPLIERS_SHIFT,
		.max_k = (sizes & TS_SIZES_MAX_K_MASK) >> TS_SIZES_MAX_K_SHIFT,
		.memory_bytes = lo_hi_readq(ts->regs + TS_REG_MEMORY_SIZE),
		.window_bytes = min_t(u64, lo_hi_readq(ts->regs + TS_REG_CARD_WINDOW),
				      pci_resource_len(ts->pdev, ts->card->window_bar)),
		.tile_buffer_bytes = (u32)sizes << 10,
		.direct_copy = !!(ts_read(ts, TS_REG_FEATURES) & TS_FEATURES_DIRECT_COPY_MASK),
		.max_row_bytes = ts_read(ts, TS_REG_MAX_ROW),
	};
	return 0;
}

static int ts_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct device *dev = &pdev->dev;
	struct ts_device *ts;
	int ret;

	ts = kzalloc(sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	kref_init(&ts->ref);
	ts->pdev = pdev;
	ts->card = (const struct ts_card *)id->driver_data;
	init_rwsem(&ts->alive);
	mutex_init(&ts->lock);
	mutex_init(&ts->exports_lock);
	INIT_LIST_HEAD(&ts->jobs);
	INIT_LIST_HEAD(&ts->exports);
	init_waitqueue_head(&ts->wait);
	INIT_WORK(&ts->retire, ts_retire);
	INIT_DELAYED_WORK(&ts->watchdog, ts_watchdog);
	pci_set_drvdata(pdev, ts);

	ret = pcim_enable_device(pdev);
	if (ret)
		goto put;
	ts->regs = pcim_iomap_region(pdev, ts->card->registers_bar, "tensor_search");
	if (IS_ERR(ts->regs)) {
		ret = PTR_ERR(ts->regs);
		goto put;
	}
	ret = pcim_request_region(pdev, ts->card->window_bar, "tensor_search");
	if (ret)
		goto put;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		goto put;
	dma_set_max_seg_size(dev, UINT_MAX);
	ret = ts_read_info(ts);
	if (ret)
		goto put;
	/* Without peer-to-peer support in the kernel, all but EXPORT still works. */
	ret = pcim_p2pdma_init(pdev);
	if (ret && ret != -EOPNOTSUPP)
		goto put;
	if (ret)
		ts->info.window_bytes = 0;

	/* The first page stays unused, so that address 0 can mean none. */
	ret = -ENOMEM;
	ts->memory = gen_pool_create(PAGE_SHIFT, dev_to_node(dev));
	if (!ts->memory || gen_pool_add(ts->memory, PAGE_SIZE, ts->info.memory_bytes - PAGE_SIZE,
					dev_to_node(dev)))
		goto put;
	ts->ring = dmam_alloc_coherent(dev, RING_ENTRIES * sizeof(*ts->ring), &ts->ring_dma,
				       GFP_KERNEL);
	ts->done = dmam_alloc_coherent(dev, PAGE_SIZE, &ts->done_dma, GFP_KERNEL);
	if (!ts->ring || !ts->done)
		goto put;
	ts->queue = alloc_ordered_workqueue("tensor_search", WQ_MEM_RECLAIM);
	if (!ts->queue)
		goto put;

	ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_MSIX);
	if (ret < 0)
		goto free_queue;
	ret = request_threaded_irq(pci_irq_vector(pdev, 0), ts_interrupt, ts_interrupt_thread, 0,
				   "tensor_search", ts);
	if (ret)
		goto free_vectors;

	/* An earlier driver may have left the card in any state. */
	writel(TS_CONTROL_RESET_UNITS_MASK, ts->regs + TS_REG_CONTROL);
	writel(TS_STATUS_ERROR_MASK, ts->regs + TS_REG_STATUS);
	ts->tail = ts->oldest = ts_read(ts, TS_REG_RING_HEAD);
	writel(ts->tail, ts->regs + TS_REG_RING_TAIL);
	lo_hi_writeq(ts->ring_dma, ts->regs + TS_REG_RING_BASE);
	writel(RING_LOG2, ts->regs + TS_REG_RING_SIZE);
	writel(TS_INTERRUPT_ENABLE_MASK, ts->regs + TS_REG_INTERRUPT);
	pci_set_master(pdev);
	writel(TS_CONTROL_ENABLE_MASK, ts->regs + TS_REG_CONTROL);

	ts->number = ida_alloc(&ts_numbers, GFP_KERNEL);
	if (ts->number < 0) {
		ret = ts->number;
		goto stop;
	}
	snprintf(ts->name, sizeof(ts->name), "tensor_search%d", ts->number);
	ts->misc = (struct miscdevice){ .minor = MISC_DYNAMIC_MINOR, .name = ts->name,
					.fops = &ts_file_ops, .parent = dev, .mode = 0660 };
	ret = misc_register(&ts->misc);
	if (ret)
		goto free_number;
	dev_info(dev, "%s, %llu MB, /dev/%s\n", ts->card->name, ts->info.memory_bytes >> 20,
		 ts->name);
	return 0;

free_number:
	ida_free(&ts_numbers, ts->number);
stop:
	mutex_lock(&ts->lock);
	ts_kill(ts);
	mutex_unlock(&ts->lock);
	free_irq(pci_irq_vector(pdev, 0), ts);
free_vectors:
	pci_free_irq_vectors(pdev);
free_queue:
	destroy_workqueue(ts->queue);
put:
	kref_put(&ts->ref, ts_device_free);
	return ret;
}

static void ts_stop(struct ts_device *ts)
{
	mutex_lock(&ts->lock);
	ts_kill(ts);
	mutex_unlock(&ts->lock);
}

/* Programs may still have the device file open. They get errors from now on. */
static void ts_remove(struct pci_dev *pdev)
{
	struct ts_device *ts = pci_get_drvdata(pdev);

	misc_deregister(&ts->misc);
	ts_stop(ts);
	down_write(&ts->alive);
	free_irq(pci_irq_vector(pdev, 0), ts);
	pci_free_irq_vectors(pdev);
	cancel_delayed_work_sync(&ts->watchdog);
	flush_work(&ts->retire);
	ts_revoke_exports(ts);
	destroy_workqueue(ts->queue);
	up_write(&ts->alive);
	ida_free(&ts_numbers, ts->number);
	kref_put(&ts->ref, ts_device_free);
}

static void ts_shutdown(struct pci_dev *pdev)
{
	ts_stop(pci_get_drvdata(pdev));
}

static pci_ers_result_t ts_pcie_error(struct pci_dev *pdev, pci_channel_state_t state)
{
	if (state == pci_channel_io_normal)
		return PCI_ERS_RESULT_CAN_RECOVER;
	ts_stop(pci_get_drvdata(pdev));
	return PCI_ERS_RESULT_DISCONNECT;
}

static const struct pci_error_handlers ts_error_handlers = {
	.error_detected = ts_pcie_error,
};

static struct pci_driver ts_driver = {
	.name = "tensor_search",
	.id_table = ts_cards,
	.probe = ts_probe,
	.remove = ts_remove,
	.shutdown = ts_shutdown,
	.err_handler = &ts_error_handlers,
	.driver.probe_type = PROBE_PREFER_ASYNCHRONOUS,
};
module_pci_driver(ts_driver);

MODULE_DESCRIPTION("Tensor search card");
MODULE_LICENSE("Dual BSD/GPL");
MODULE_IMPORT_NS("DMA_BUF");
