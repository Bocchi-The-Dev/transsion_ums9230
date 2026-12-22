// SPDX-License-Identifier: GPL-2.0
/*
 * PulseIO - PulseCore-native blk-mq I/O scheduler for mobile eMMC/UFS
 *
 * 4-tier priority FIFO/deadline scheduler designed for half-duplex mobile
 * flash storage (eMMC 5.1 / UFS) without BLK_WBT writeback stalls:
 *   Tier 0: PULSEIO_FG_READ     (foreground / RT / FramePulse / VIP sync read)
 *   Tier 1: PULSEIO_SYNC_READ   (standard synchronous read)
 *   Tier 2: PULSEIO_SYNC_WRITE  (fsync / metadata / FUA / sync write)
 *   Tier 3: PULSEIO_ASYNC_WRITE (buffered writeback / background write)
 */
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/bio.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/init.h>
#include <linux/compiler.h>
#include <linux/rbtree.h>
#include <linux/sbitmap.h>
#include <linux/sched/rt.h>
#include <linux/pulsecore.h>

#include <trace/events/block.h>

#include "elevator.h"
#include "blk.h"
#include "blk-mq.h"
#include "blk-mq-sched.h"

enum pulseio_tier {
	PULSEIO_FG_READ = 0,
	PULSEIO_SYNC_READ = 1,
	PULSEIO_SYNC_WRITE = 2,
	PULSEIO_ASYNC_WRITE = 3,
	PULSEIO_TIER_COUNT = 4,
};

#define PULSEIO_FG_READ_EXPIRE_MS	20
#define PULSEIO_FG_BOOST_EXPIRE_MS	16
#define PULSEIO_SYNC_READ_EXPIRE_MS	40
#define PULSEIO_SYNC_WRITE_EXPIRE_MS	250
#define PULSEIO_ASYNC_WRITE_EXPIRE_MS	1500
#define PULSEIO_WRITES_STARVED		4
#define PULSEIO_FIFO_BATCH		16
#define PULSEIO_ASYNC_WRITE_BATCH	4

struct pulseio_tier_q {
	struct list_head fifo_list;
	enum pulseio_tier tier;
	u32 inserted;
	u32 dispatched;
	atomic_t completed;
};

struct pulseio_data {
	struct list_head dispatch;
	struct pulseio_tier_q tiers[PULSEIO_TIER_COUNT];
	struct rb_root sort_list[2];
	sector_t latest_pos[2];

	enum pulseio_tier last_tier;
	unsigned int batching;
	unsigned int writes_starved_cnt;

	/* Sysfs tunables */
	unsigned long fifo_expire[PULSEIO_TIER_COUNT];
	int writes_starved;
	int fifo_batch;
	int async_write_batch;
	int front_merges;
	int pulsecore_boost;
	u32 async_depth;

	spinlock_t lock;
};

static inline bool pulseio_tier_is_write(enum pulseio_tier tier)
{
	return tier >= PULSEIO_SYNC_WRITE;
}

static inline int pulseio_tier_dir(enum pulseio_tier tier)
{
	return pulseio_tier_is_write(tier) ? WRITE : READ;
}

static inline bool pulseio_fg_boost_active(const struct pulseio_data *pd)
{
#ifdef CONFIG_PULSECORE
	if (!READ_ONCE(pd->pulsecore_boost) || !pulsecore_enabled())
		return false;
	if (!pulsecore_screen_is_on())
		return false;
	if (pulsecore_game_is_active() ||
	    pulsecore_profile() >= PC_PROFILE_GAMING ||
	    pulsecore_framepulse_launch_active() ||
	    pulsecore_framepulse_boost_active())
		return true;
#endif
	return false;
}

static inline bool pulseio_screen_off_idle(const struct pulseio_data *pd)
{
#ifdef CONFIG_PULSECORE
	if (READ_ONCE(pd->pulsecore_boost) && pulsecore_enabled() &&
	    !pulsecore_screen_is_on())
		return true;
#endif
	return false;
}

static enum pulseio_tier pulseio_classify_rq(const struct pulseio_data *pd,
					     struct request *rq)
{
	const blk_opf_t opf = rq->cmd_flags;
	const u8 ioclass = IOPRIO_PRIO_CLASS(req_get_ioprio(rq));

	if (rq_data_dir(rq) == READ) {
		if (ioclass == IOPRIO_CLASS_IDLE)
			return PULSEIO_SYNC_READ;

		if (ioclass == IOPRIO_CLASS_RT || rt_task(current))
			return PULSEIO_FG_READ;

		if ((opf & (REQ_META | REQ_PRIO)) && !(opf & REQ_RAHEAD))
			return PULSEIO_FG_READ;

#ifdef CONFIG_PULSECORE
		if (READ_ONCE(pd->pulsecore_boost) && pulsecore_enabled() &&
		    pulsecore_screen_is_on() &&
		    op_is_sync(opf) && !(opf & REQ_RAHEAD)) {
			if (pulsecore_is_render_thread(current) ||
			    pulsecore_is_audio_thread(current) ||
			    pulsecore_binderpulse_is_vip(current) ||
			    pulsecore_framepulse_launch_active() ||
			    pulsecore_framepulse_boost_active() ||
			    pulsecore_game_is_active())
				return PULSEIO_FG_READ;
		}
#endif
		return PULSEIO_SYNC_READ;
	}

	if (op_is_sync(opf) ||
	    (opf & (REQ_META | REQ_PRIO | REQ_FUA | REQ_PREFLUSH)) ||
	    ioclass == IOPRIO_CLASS_RT)
		return PULSEIO_SYNC_WRITE;

	return PULSEIO_ASYNC_WRITE;
}

static inline struct request *pulseio_from_pos(struct pulseio_data *pd,
					       int dir, sector_t pos)
{
	struct rb_node *node = pd->sort_list[dir].rb_node;
	struct request *rq, *res = NULL;

	while (node) {
		rq = rb_entry_rq(node);
		if (blk_rq_pos(rq) >= pos) {
			res = rq;
			node = node->rb_left;
		} else {
			node = node->rb_right;
		}
	}
	return res;
}

static void pulseio_remove_request(struct request_queue *q,
				   struct pulseio_data *pd,
				   struct request *rq)
{
	list_del_init(&rq->queuelist);

	if (!RB_EMPTY_NODE(&rq->rb_node))
		elv_rb_del(&pd->sort_list[rq_data_dir(rq)], rq);

	elv_rqhash_del(q, rq);
	if (q->last_merge == rq)
		q->last_merge = NULL;
}

static void pulseio_request_merged(struct request_queue *q, struct request *req,
				   enum elv_merge type)
{
	struct pulseio_data *pd;
	int dir;

	if (unlikely(!q || !q->elevator || !req))
		return;
	pd = q->elevator->elevator_data;
	if (unlikely(!pd))
		return;

	if (type == ELEVATOR_FRONT_MERGE && !RB_EMPTY_NODE(&req->rb_node)) {
		dir = rq_data_dir(req);
		elv_rb_del(&pd->sort_list[dir], req);
		elv_rb_add(&pd->sort_list[dir], req);
	}
}

static void pulseio_merged_requests(struct request_queue *q,
				    struct request *req,
				    struct request *next)
{
	struct pulseio_data *pd;
	struct pulseio_tier_q *req_tq, *next_tq;

	if (unlikely(!q || !q->elevator || !req || !next))
		return;
	pd = q->elevator->elevator_data;
	if (unlikely(!pd))
		return;

	lockdep_assert_held(&pd->lock);

	req_tq = req->elv.priv[0];
	next_tq = next->elv.priv[0];

	if (req_tq && next_tq &&
	    !list_empty(&req->queuelist) && !list_empty(&next->queuelist)) {
		if (next_tq->tier < req_tq->tier) {
			/* Promote merged request to the higher-priority tier. */
			list_move(&req->queuelist, &next->queuelist);
			req->fifo_time = next->fifo_time;
			req->elv.priv[0] = next_tq;
		} else if (next_tq->tier == req_tq->tier &&
			   time_before((unsigned long)next->fifo_time,
				       (unsigned long)req->fifo_time)) {
			list_move(&req->queuelist, &next->queuelist);
			req->fifo_time = next->fifo_time;
		}
	}

	pulseio_remove_request(q, pd, next);
}

static inline bool pulseio_tier_expired(const struct pulseio_data *pd,
					enum pulseio_tier tier)
{
	const struct list_head *head = &pd->tiers[tier].fifo_list;
	struct request *rq;

	if (list_empty(head))
		return false;

	rq = rq_entry_fifo(head->next);
	return time_is_before_eq_jiffies((unsigned long)rq->fifo_time);
}

/* True if both heads are queued, @a has expired and is due before @b. */
static bool pulseio_tier_overdue(const struct pulseio_data *pd,
				 enum pulseio_tier a, enum pulseio_tier b)
{
	const struct list_head *ha = &pd->tiers[a].fifo_list;
	const struct list_head *hb = &pd->tiers[b].fifo_list;

	if (!pulseio_tier_expired(pd, a) || list_empty(hb))
		return false;

	return time_before((unsigned long)rq_entry_fifo(ha->next)->fifo_time,
			   (unsigned long)rq_entry_fifo(hb->next)->fifo_time);
}

static struct request *pulseio_pick_from_tier(struct pulseio_data *pd,
					      enum pulseio_tier tier,
					      bool prefer_seq)
{
	struct pulseio_tier_q *tq = &pd->tiers[tier];
	struct request *rq = NULL;
	int dir = pulseio_tier_dir(tier);

	if (list_empty(&tq->fifo_list))
		return NULL;

	if (prefer_seq && !pulseio_tier_expired(pd, tier)) {
		struct request *cand = pulseio_from_pos(pd, dir, pd->latest_pos[dir]);

		if (cand && cand->elv.priv[0] == tq)
			rq = cand;
	}

	if (!rq)
		rq = rq_entry_fifo(tq->fifo_list.next);

	return rq;
}

static struct request *pulseio_dispatch_request(struct blk_mq_hw_ctx *hctx)
{
	struct request_queue *q;
	struct pulseio_data *pd;
	struct request *rq = NULL;
	enum pulseio_tier tier = PULSEIO_FG_READ;
	unsigned long flags;
	bool fg_boost, screen_off;
	bool reads_pending, writes_pending;
	int eff_writes_starved, batch_cap;

	if (unlikely(!hctx || !hctx->queue || !hctx->queue->elevator))
		return NULL;

	q = hctx->queue;
	pd = q->elevator->elevator_data;
	if (unlikely(!pd))
		return NULL;

	fg_boost = pulseio_fg_boost_active(pd);
	screen_off = pulseio_screen_off_idle(pd);

	spin_lock_irqsave(&pd->lock, flags);

	if (!list_empty(&pd->dispatch)) {
		rq = list_first_entry(&pd->dispatch, struct request, queuelist);
		list_del_init(&rq->queuelist);
		rq->rq_flags |= RQF_STARTED;
		goto unlock;
	}

	reads_pending = !list_empty(&pd->tiers[PULSEIO_FG_READ].fifo_list) ||
			!list_empty(&pd->tiers[PULSEIO_SYNC_READ].fifo_list);
	writes_pending = !list_empty(&pd->tiers[PULSEIO_SYNC_WRITE].fifo_list) ||
			 !list_empty(&pd->tiers[PULSEIO_ASYNC_WRITE].fifo_list);

	if (!reads_pending && !writes_pending)
		goto unlock;

	eff_writes_starved = READ_ONCE(pd->writes_starved);
	if (fg_boost)
		eff_writes_starved = clamp(eff_writes_starved * 2, 2, 12);
	else if (screen_off)
		eff_writes_starved = max(eff_writes_starved / 2, 2);

	/*
	 * Try continuing a sequential batch in the current tier, unless:
	 *  - FG reads arrived while batching writes, or
	 *  - writes are starved / expired while batching reads, or
	 *  - async write burst cap reached while reads are waiting.
	 */
	if (pd->last_tier == PULSEIO_ASYNC_WRITE) {
		batch_cap = READ_ONCE(pd->async_write_batch);
		if (reads_pending && fg_boost)
			batch_cap = max(1, batch_cap / 2);
		else if (!reads_pending && screen_off)
			batch_cap = READ_ONCE(pd->fifo_batch);
	} else {
		batch_cap = READ_ONCE(pd->fifo_batch);
	}

	if (pd->batching > 0 && pd->batching < batch_cap &&
	    !list_empty(&pd->tiers[pd->last_tier].fifo_list)) {
		bool allow_batch = true;

		if (pulseio_tier_is_write(pd->last_tier) &&
		    !list_empty(&pd->tiers[PULSEIO_FG_READ].fifo_list))
			allow_batch = false;

		if (!pulseio_tier_is_write(pd->last_tier) && writes_pending &&
		    (pd->writes_starved_cnt >= eff_writes_starved ||
		     pulseio_tier_expired(pd, PULSEIO_SYNC_WRITE) ||
		     pulseio_tier_expired(pd, PULSEIO_ASYNC_WRITE)))
			allow_batch = false;

		if (allow_batch) {
			struct request *seq = pulseio_from_pos(pd,
					pulseio_tier_dir(pd->last_tier),
					pd->latest_pos[pulseio_tier_dir(pd->last_tier)]);

			if (seq && seq->elv.priv[0] == &pd->tiers[pd->last_tier]) {
				tier = pd->last_tier;
				rq = seq;
				goto dispatch;
			}
		}
	}

	/* Anti-starvation: guarantee writes progress when starved or expired. */
	if (writes_pending &&
	    (!reads_pending ||
	     pd->writes_starved_cnt >= eff_writes_starved ||
	     pulseio_tier_expired(pd, PULSEIO_SYNC_WRITE) ||
	     pulseio_tier_expired(pd, PULSEIO_ASYNC_WRITE))) {
		if (!list_empty(&pd->tiers[PULSEIO_SYNC_WRITE].fifo_list) &&
		    (!pulseio_tier_expired(pd, PULSEIO_ASYNC_WRITE) ||
		     pulseio_tier_overdue(pd, PULSEIO_SYNC_WRITE,
					  PULSEIO_ASYNC_WRITE)))
			tier = PULSEIO_SYNC_WRITE;
		else if (!list_empty(&pd->tiers[PULSEIO_ASYNC_WRITE].fifo_list))
			tier = PULSEIO_ASYNC_WRITE;
		else
			tier = PULSEIO_SYNC_WRITE;

		rq = pulseio_pick_from_tier(pd, tier, true);
		pd->batching = 0;
		goto dispatch;
	}

	/* Priority order: FG_READ > SYNC_READ > SYNC_WRITE > ASYNC_WRITE. */
	/* An overdue SYNC_READ goes first so FG_READ cannot starve it. */
	tier = pulseio_tier_overdue(pd, PULSEIO_SYNC_READ, PULSEIO_FG_READ) ?
	       PULSEIO_SYNC_READ : PULSEIO_FG_READ;
	for (; tier < PULSEIO_TIER_COUNT; tier++) {
		rq = pulseio_pick_from_tier(pd, tier, true);
		if (rq) {
			pd->batching = 0;
			break;
		}
	}

dispatch:
	if (rq) {
		int dir = rq_data_dir(rq);

		pulseio_remove_request(q, pd, rq);
		pd->latest_pos[dir] = blk_rq_pos(rq) + blk_rq_sectors(rq);
		pd->last_tier = tier;
		pd->batching++;
		pd->tiers[tier].dispatched++;

		if (pulseio_tier_is_write(tier))
			pd->writes_starved_cnt = 0;
		else if (writes_pending)
			pd->writes_starved_cnt++;

		rq->rq_flags |= RQF_STARTED;
	}

unlock:
	spin_unlock_irqrestore(&pd->lock, flags);
	return rq;
}

static void pulseio_limit_depth(blk_opf_t opf, struct blk_mq_alloc_data *data)
{
	struct pulseio_data *pd;
	u32 depth;

	if (unlikely(!data || !data->q || !data->q->elevator))
		return;

	/* Never throttle synchronous reads. */
	if (blk_mq_is_sync_read(opf))
		return;

	pd = data->q->elevator->elevator_data;
	if (unlikely(!pd))
		return;

	/* Only throttle asynchronous writes so sync reads keep tag headroom. */
	if (op_is_sync(opf) || !op_is_write(opf))
		return;

	depth = READ_ONCE(pd->async_depth);
	if (pulseio_fg_boost_active(pd))
		depth = max_t(u32, 2U, depth / 2);

	data->shallow_depth = depth;
}

static void pulseio_depth_updated(struct request_queue *q)
{
	struct pulseio_data *pd;
	u32 async_depth;

	if (unlikely(!q || !q->elevator))
		return;
	pd = q->elevator->elevator_data;
	if (unlikely(!pd))
		return;

	async_depth = max_t(u32, 4U, q->nr_requests / 2);
	WRITE_ONCE(pd->async_depth, async_depth);
	blk_mq_set_min_shallow_depth(q, 1);
}

static int pulseio_request_merge(struct request_queue *q, struct request **rq,
				 struct bio *bio)
{
	struct pulseio_data *pd;
	struct request *__rq;
	sector_t sector;

	if (unlikely(!q || !q->elevator || !rq || !bio))
		return ELEVATOR_NO_MERGE;

	pd = q->elevator->elevator_data;
	if (unlikely(!pd || !READ_ONCE(pd->front_merges)))
		return ELEVATOR_NO_MERGE;

	sector = bio_end_sector(bio);
	__rq = elv_rb_find(&pd->sort_list[bio_data_dir(bio)], sector);
	if (__rq && elv_bio_merge_ok(__rq, bio)) {
		*rq = __rq;
		if (blk_discard_mergable(__rq))
			return ELEVATOR_DISCARD_MERGE;
		return ELEVATOR_FRONT_MERGE;
	}

	return ELEVATOR_NO_MERGE;
}

static bool pulseio_bio_merge(struct request_queue *q, struct bio *bio,
			      unsigned int nr_segs)
{
	struct pulseio_data *pd;
	struct request *free = NULL;
	unsigned long flags;
	bool ret;

	if (unlikely(!q || !q->elevator || !bio))
		return false;
	pd = q->elevator->elevator_data;
	if (unlikely(!pd))
		return false;

	spin_lock_irqsave(&pd->lock, flags);
	ret = blk_mq_sched_try_merge(q, bio, nr_segs, &free);
	spin_unlock_irqrestore(&pd->lock, flags);

	if (free)
		blk_mq_free_request(free);

	return ret;
}

static void pulseio_insert_request(struct blk_mq_hw_ctx *hctx,
				   struct request *rq,
				   blk_insert_t flags,
				   struct list_head *free,
				   bool fg_boost)
{
	struct request_queue *q = hctx->queue;
	struct pulseio_data *pd = q->elevator->elevator_data;
	enum pulseio_tier tier;
	struct pulseio_tier_q *tq;
	unsigned long expire;

	lockdep_assert_held(&pd->lock);

	tier = pulseio_classify_rq(pd, rq);
	tq = &pd->tiers[tier];
	if (!rq->elv.priv[0])
		tq->inserted++;
	rq->elv.priv[0] = tq;

	if (blk_mq_sched_try_insert_merge(q, rq, free))
		return;

	trace_block_rq_insert(rq);

	if (flags & BLK_MQ_INSERT_AT_HEAD) {
		list_add(&rq->queuelist, &pd->dispatch);
		rq->fifo_time = jiffies;
		return;
	}

	elv_rb_add(&pd->sort_list[rq_data_dir(rq)], rq);
	if (rq_mergeable(rq)) {
		elv_rqhash_add(q, rq);
		if (!q->last_merge)
			q->last_merge = rq;
	}

	expire = READ_ONCE(pd->fifo_expire[tier]);
	if (tier == PULSEIO_FG_READ && fg_boost)
		expire = min(expire, msecs_to_jiffies(PULSEIO_FG_BOOST_EXPIRE_MS));
	rq->fifo_time = jiffies + expire;

	if (flags & BLK_MQ_INSERT_ORDERED)
		blk_mq_insert_ordered(rq, &tq->fifo_list);
	else
		list_add_tail(&rq->queuelist, &tq->fifo_list);
}

static void pulseio_insert_requests(struct blk_mq_hw_ctx *hctx,
				    struct list_head *list,
				    blk_insert_t insert_flags)
{
	struct request_queue *q;
	struct pulseio_data *pd;
	unsigned long irq_flags;
	bool fg_boost;
	LIST_HEAD(free);

	if (unlikely(!hctx || !hctx->queue || !hctx->queue->elevator || !list))
		return;
	q = hctx->queue;
	pd = q->elevator->elevator_data;
	if (unlikely(!pd))
		return;

	fg_boost = pulseio_fg_boost_active(pd);

	spin_lock_irqsave(&pd->lock, irq_flags);
	while (!list_empty(list)) {
		struct request *rq;

		rq = list_first_entry(list, struct request, queuelist);
		list_del_init(&rq->queuelist);
		pulseio_insert_request(hctx, rq, insert_flags, &free, fg_boost);
	}
	spin_unlock_irqrestore(&pd->lock, irq_flags);

	blk_mq_free_requests(&free);
}

static void pulseio_prepare_request(struct request *rq)
{
	if (likely(rq))
		rq->elv.priv[0] = NULL;
}

static void pulseio_finish_request(struct request *rq)
{
	struct pulseio_tier_q *tq;

	if (unlikely(!rq))
		return;

	tq = rq->elv.priv[0];
	if (tq) {
		atomic_inc(&tq->completed);
		rq->elv.priv[0] = NULL;
	}
}

static bool pulseio_has_work(struct blk_mq_hw_ctx *hctx)
{
	struct pulseio_data *pd;
	int i;

	if (unlikely(!hctx || !hctx->queue || !hctx->queue->elevator))
		return false;
	pd = hctx->queue->elevator->elevator_data;
	if (unlikely(!pd))
		return false;

	if (!list_empty_careful(&pd->dispatch))
		return true;

	for (i = 0; i < PULSEIO_TIER_COUNT; i++) {
		if (!list_empty_careful(&pd->tiers[i].fifo_list))
			return true;
	}
	return false;
}

static int pulseio_init_sched(struct request_queue *q,
			      struct elevator_queue *eq)
{
	struct pulseio_data *pd;
	int i;

	pd = kzalloc_node(sizeof(*pd), GFP_KERNEL, q->node);
	if (!pd)
		return -ENOMEM;

	eq->elevator_data = pd;
	INIT_LIST_HEAD(&pd->dispatch);
	for (i = 0; i < PULSEIO_TIER_COUNT; i++) {
		INIT_LIST_HEAD(&pd->tiers[i].fifo_list);
		pd->tiers[i].tier = i;
	}
	pd->sort_list[READ] = RB_ROOT;
	pd->sort_list[WRITE] = RB_ROOT;

	pd->fifo_expire[PULSEIO_FG_READ] =
		msecs_to_jiffies(PULSEIO_FG_READ_EXPIRE_MS);
	pd->fifo_expire[PULSEIO_SYNC_READ] =
		msecs_to_jiffies(PULSEIO_SYNC_READ_EXPIRE_MS);
	pd->fifo_expire[PULSEIO_SYNC_WRITE] =
		msecs_to_jiffies(PULSEIO_SYNC_WRITE_EXPIRE_MS);
	pd->fifo_expire[PULSEIO_ASYNC_WRITE] =
		msecs_to_jiffies(PULSEIO_ASYNC_WRITE_EXPIRE_MS);

	pd->writes_starved = PULSEIO_WRITES_STARVED;
	pd->fifo_batch = PULSEIO_FIFO_BATCH;
	pd->async_write_batch = PULSEIO_ASYNC_WRITE_BATCH;
	pd->front_merges = 1;
	pd->pulsecore_boost = 1;
	pd->last_tier = PULSEIO_FG_READ;
	spin_lock_init(&pd->lock);

	blk_queue_flag_set(QUEUE_FLAG_SQ_SCHED, q);
	q->elevator = eq;
	pulseio_depth_updated(q);
	return 0;
}

static void pulseio_exit_sched(struct elevator_queue *e)
{
	struct pulseio_data *pd;
	unsigned long flags;
	int i;

	if (unlikely(!e || !e->elevator_data))
		return;
	pd = e->elevator_data;

	spin_lock_irqsave(&pd->lock, flags);
	WARN_ON_ONCE(!list_empty(&pd->dispatch));
	for (i = 0; i < PULSEIO_TIER_COUNT; i++)
		WARN_ON_ONCE(!list_empty(&pd->tiers[i].fifo_list));
	spin_unlock_irqrestore(&pd->lock, flags);

	kfree(pd);
}

/* Sysfs tunables under /sys/block/<dev>/queue/iosched/ */
#define PULSEIO_SHOW_INT(__func, __var)					\
static ssize_t __func(struct elevator_queue *e, char *page)		\
{									\
	struct pulseio_data *pd = e->elevator_data;			\
	return sysfs_emit(page, "%d\n", READ_ONCE(__var));		\
}

#define PULSEIO_SHOW_MS(__func, __var)					\
static ssize_t __func(struct elevator_queue *e, char *page)		\
{									\
	struct pulseio_data *pd = e->elevator_data;			\
	return sysfs_emit(page, "%u\n",					\
			  jiffies_to_msecs(READ_ONCE(__var)));		\
}

#define PULSEIO_STORE_INT(__func, __ptr, __min, __max)			\
static ssize_t __func(struct elevator_queue *e, const char *page,	\
		      size_t count)					\
{									\
	struct pulseio_data *pd = e->elevator_data;			\
	int val, ret;							\
	ret = kstrtoint(page, 0, &val);					\
	if (ret < 0)							\
		return ret;						\
	val = clamp(val, (__min), (__max));				\
	WRITE_ONCE(*(__ptr), val);					\
	return count;							\
}

#define PULSEIO_STORE_MS(__func, __ptr, __min, __max)			\
static ssize_t __func(struct elevator_queue *e, const char *page,	\
		      size_t count)					\
{									\
	struct pulseio_data *pd = e->elevator_data;			\
	int val, ret;							\
	ret = kstrtoint(page, 0, &val);					\
	if (ret < 0)							\
		return ret;						\
	val = clamp(val, (__min), (__max));				\
	WRITE_ONCE(*(__ptr), msecs_to_jiffies(val));			\
	return count;							\
}

PULSEIO_SHOW_MS(pulseio_fg_read_expire_show, pd->fifo_expire[PULSEIO_FG_READ]);
PULSEIO_SHOW_MS(pulseio_sync_read_expire_show, pd->fifo_expire[PULSEIO_SYNC_READ]);
PULSEIO_SHOW_MS(pulseio_sync_write_expire_show, pd->fifo_expire[PULSEIO_SYNC_WRITE]);
PULSEIO_SHOW_MS(pulseio_async_write_expire_show, pd->fifo_expire[PULSEIO_ASYNC_WRITE]);
PULSEIO_SHOW_INT(pulseio_writes_starved_show, pd->writes_starved);
PULSEIO_SHOW_INT(pulseio_fifo_batch_show, pd->fifo_batch);
PULSEIO_SHOW_INT(pulseio_async_write_batch_show, pd->async_write_batch);
PULSEIO_SHOW_INT(pulseio_async_depth_show, pd->async_depth);
PULSEIO_SHOW_INT(pulseio_front_merges_show, pd->front_merges);
PULSEIO_SHOW_INT(pulseio_pulsecore_boost_show, pd->pulsecore_boost);

PULSEIO_STORE_MS(pulseio_fg_read_expire_store, &pd->fifo_expire[PULSEIO_FG_READ], 1, 5000);
PULSEIO_STORE_MS(pulseio_sync_read_expire_store, &pd->fifo_expire[PULSEIO_SYNC_READ], 1, 10000);
PULSEIO_STORE_MS(pulseio_sync_write_expire_store, &pd->fifo_expire[PULSEIO_SYNC_WRITE], 1, 30000);
PULSEIO_STORE_MS(pulseio_async_write_expire_store, &pd->fifo_expire[PULSEIO_ASYNC_WRITE], 1, 60000);
PULSEIO_STORE_INT(pulseio_writes_starved_store, &pd->writes_starved, 1, 64);
PULSEIO_STORE_INT(pulseio_fifo_batch_store, &pd->fifo_batch, 1, 128);
PULSEIO_STORE_INT(pulseio_async_write_batch_store, &pd->async_write_batch, 1, 64);
PULSEIO_STORE_INT(pulseio_async_depth_store, &pd->async_depth, 1, 1024);
PULSEIO_STORE_INT(pulseio_front_merges_store, &pd->front_merges, 0, 1);
PULSEIO_STORE_INT(pulseio_pulsecore_boost_store, &pd->pulsecore_boost, 0, 1);

#define PULSEIO_ATTR(name) \
	__ATTR(name, 0644, pulseio_##name##_show, pulseio_##name##_store)

static const struct elv_fs_entry pulseio_attrs[] = {
	PULSEIO_ATTR(fg_read_expire),
	PULSEIO_ATTR(sync_read_expire),
	PULSEIO_ATTR(sync_write_expire),
	PULSEIO_ATTR(async_write_expire),
	PULSEIO_ATTR(writes_starved),
	PULSEIO_ATTR(fifo_batch),
	PULSEIO_ATTR(async_write_batch),
	PULSEIO_ATTR(async_depth),
	PULSEIO_ATTR(front_merges),
	PULSEIO_ATTR(pulsecore_boost),
	__ATTR_NULL
};

static struct elevator_type pulseio_sched = {
	.ops = {
		.depth_updated		= pulseio_depth_updated,
		.limit_depth		= pulseio_limit_depth,
		.insert_requests	= pulseio_insert_requests,
		.dispatch_request	= pulseio_dispatch_request,
		.prepare_request	= pulseio_prepare_request,
		.finish_request		= pulseio_finish_request,
		.next_request		= elv_rb_latter_request,
		.former_request		= elv_rb_former_request,
		.bio_merge		= pulseio_bio_merge,
		.request_merge		= pulseio_request_merge,
		.requests_merged	= pulseio_merged_requests,
		.request_merged		= pulseio_request_merged,
		.has_work		= pulseio_has_work,
		.init_sched		= pulseio_init_sched,
		.exit_sched		= pulseio_exit_sched,
	},
	.elevator_attrs	= pulseio_attrs,
	.elevator_name	= "pulseio",
	.elevator_owner	= THIS_MODULE,
};
MODULE_ALIAS("pulseio-iosched");

static int __init pulseio_init(void)
{
	return elv_register(&pulseio_sched);
}

static void __exit pulseio_exit(void)
{
	elv_unregister(&pulseio_sched);
}

module_init(pulseio_init);
module_exit(pulseio_exit);

MODULE_AUTHOR("Project PulseCore");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("PulseIO PulseCore-native blk-mq I/O scheduler");
