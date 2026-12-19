// SPDX-License-Identifier: GPL-2.0
/*
 * Demand-driven adaptation of Xiaomi shuntian's DMA-BUF smart refill.
 * Only freshly zeroed, never exported pages enter these pools. The normal
 * release, recycle and uncached DMA synchronization paths stay unchanged.
 */
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/shrinker.h>
#include <linux/sizes.h>
#include <linux/swap.h>
#include <linux/topology.h>

#include "pipa_smart_refill.h"

struct refill_pool {
	struct list_head pages;
	unsigned int order;
	unsigned int count;
	unsigned int limit;
	unsigned int demand;
	unsigned long hits;
	unsigned long misses;
	unsigned long filled;
	unsigned long failed;
	unsigned long reclaimed;
	unsigned long skipped;
};

static struct refill_pool pools[] = {
	{ .order = ORDER_1M },
	{ .order = ORDER_64K },
};

static DEFINE_SPINLOCK(pool_lock);
static unsigned long resume_at;
static bool ready;
static bool enabled = true;
static struct kthread_worker *worker;
static void refill_workfn(struct kthread_work *work);
static DEFINE_KTHREAD_DELAYED_WORK(refill_work, refill_workfn);

#define REFILL_DELAY_MS	48
#define SLICE_PAGES	(SZ_1M >> PAGE_SHIFT)

static struct page *pop_page(struct refill_pool *pool)
{
	struct page *page;

	lockdep_assert_held(&pool_lock);
	page = list_first_entry_or_null(&pool->pages, struct page, lru);
	if (page) {
		list_del(&page->lru);
		pool->count--;
		mod_node_page_state(page_pgdat(page), NR_KERNEL_MISC_RECLAIMABLE,
				    -(1L << pool->order));
	}
	return page;
}

static bool refill_ready(void)
{
	/* Pairs with the release after pool setup and shrinker registration. */
	return smp_load_acquire(&ready);
}

struct page *pipa_refill_get(unsigned int order)
{
	struct refill_pool *pool;
	struct page *page = NULL;

	if (!order || !refill_ready() || !READ_ONCE(enabled))
		return NULL;
	if (order == ORDER_1M)
		pool = &pools[0];
	else if (order == ORDER_64K)
		pool = &pools[1];
	else
		return NULL;

	spin_lock(&pool_lock);
	/* Serialize queueing with the runtime disable and drain. */
	if (!enabled)
		goto out;
	page = pop_page(pool);
	if (page)
		pool->hits++;
	else
		pool->misses++;

	/* Both orders share one timer. Queue once per demand snapshot. */
	if (time_before(jiffies, resume_at)) {
		pool->skipped++;
	} else if (pool->demand < pool->limit) {
		if (!pools[0].demand && !pools[1].demand)
			kthread_queue_delayed_work(worker, &refill_work,
						   msecs_to_jiffies(REFILL_DELAY_MS));
		pool->demand++;
	}
out:
	spin_unlock(&pool_lock);
	return page;
}

/*
 * HIGH_ORDER_GFP cannot use free CMA pages. Leave the burst margin intact
 * even after allocating the prospective block.
 */
static bool refill_has_space(unsigned int pages)
{
	unsigned long floor = READ_ONCE(totalreserve_pages) + (SZ_4M >> PAGE_SHIFT);

	floor += global_zone_page_state(NR_FREE_CMA_PAGES);
	return global_zone_page_state(NR_FREE_PAGES) >= floor + pages;
}

/*
 * Only this worker can grow a pool. A failed order must not block the
 * other order, but memory pressure stops the whole batch.
 */
static bool refill_slice(struct refill_pool *pool, unsigned int *left)
{
	unsigned int pages = 1U << pool->order;
	unsigned int blocks = min(*left, SLICE_PAGES / pages);

	while (blocks--) {
		struct page *page;

		if (!READ_ONCE(enabled) || time_before(jiffies, READ_ONCE(resume_at)) ||
		    !refill_has_space(pages))
			return false;

		/* No reclaim, compaction or emergency reserves. */
		page = alloc_pages(HIGH_ORDER_GFP | __GFP_NOMEMALLOC, pool->order);
		spin_lock(&pool_lock);
		if (!page) {
			pool->failed++;
			spin_unlock(&pool_lock);
			*left = 0;
			break;
		}
		if (!enabled || time_before(jiffies, resume_at)) {
			spin_unlock(&pool_lock);
			__free_pages(page, pool->order);
			return false;
		}
		list_add_tail(&page->lru, &pool->pages);
		pool->count++;
		pool->filled++;
		mod_node_page_state(page_pgdat(page), NR_KERNEL_MISC_RECLAIMABLE,
				    pages);
		spin_unlock(&pool_lock);
		(*left)--;
	}
	return true;
}

static void refill_workfn(struct kthread_work *work)
{
	unsigned int left[ARRAY_SIZE(pools)];
	bool first = true;
	unsigned int i;

	/* Never chase a moving target. New requests form the next batch. */
	spin_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pools); i++) {
		struct refill_pool *pool = &pools[i];

		left[i] = min(pool->demand, pool->limit - pool->count);
		pool->demand = 0;
	}
	spin_unlock(&pool_lock);

	/* Alternate orders, yielding between slices of at most 1 MiB. */
	while (left[0] || left[1]) {
		for (i = 0; i < ARRAY_SIZE(pools); i++) {
			if (!left[i])
				continue;
			if (!first)
				usleep_range(2000, 4000);
			first = false;
			if (si_mem_available() < (long)(totalram_pages() / 8) ||
			    !refill_slice(&pools[i], &left[i]))
				goto stopped;
		}
	}
	return;

stopped:
	spin_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pools); i++)
		pools[i].skipped += left[i];
	spin_unlock(&pool_lock);
}

static unsigned long count_pages(struct shrinker *shrinker, struct shrink_control *sc)
{
	unsigned long count = 0;
	unsigned int i;

	spin_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pools); i++)
		count += pools[i].count << pools[i].order;
	spin_unlock(&pool_lock);
	return count ?: SHRINK_EMPTY;
}

static unsigned long drain_pages(unsigned long target)
{
	static unsigned long last_scan;
	static unsigned long pause;
	unsigned long freed = 0;
	unsigned int i;

	spin_lock(&pool_lock);
	if (enabled) {
		unsigned long now = jiffies;

		/*
		 * Back off longer if the pool is reclaimed again soon after
		 * restarting. Multiple scans in a single drain share a pause.
		 */
		if (time_after_eq(now, resume_at))
			pause = pause && time_before(now, last_scan + 10 * HZ) ?
				5 * HZ : HZ;
		last_scan = now;
		WRITE_ONCE(resume_at, now + pause);
	}
	/*
	 * The shrinker requests 64 KiB batches. Avoid discarding a whole
	 * 1 MiB block when the small pool alone can satisfy the scan.
	 */
	for (i = ARRAY_SIZE(pools); i > 0; i--) {
		struct refill_pool *pool = &pools[i - 1];
		struct page *page;

		pool->demand = 0;
		while (freed < target && (page = pop_page(pool))) {
			pool->reclaimed++;
			spin_unlock(&pool_lock);
			__free_pages(page, pool->order);
			freed += 1UL << pool->order;
			spin_lock(&pool_lock);
		}
	}
	spin_unlock(&pool_lock);
	return freed;
}

static unsigned long scan_pages(struct shrinker *shrinker, struct shrink_control *sc)
{
	unsigned long freed = drain_pages(sc->nr_to_scan);

	/* A single compound page may exceed the requested base-page batch. */
	if (!freed)
		return SHRINK_STOP;
	sc->nr_scanned = freed;
	return freed;
}

static int set_enabled(const char *val, const struct kernel_param *kp)
{
	bool on;
	int ret = kstrtobool(val, &on);

	if (ret)
		return ret;
	spin_lock(&pool_lock);
	WRITE_ONCE(enabled, on);
	spin_unlock(&pool_lock);
	if (!on && refill_ready()) {
		kthread_cancel_delayed_work_sync(&refill_work);
		drain_pages(ULONG_MAX);
	}
	return 0;
}

static const struct kernel_param_ops enable_ops = {
	.set = set_enabled,
	.get = param_get_bool,
};
module_param_cb(enabled, &enable_ops, &enabled, 0644);

static int get_stats(char *buf, const struct kernel_param *kp)
{
	unsigned int i;
	int len = 0;

	spin_lock(&pool_lock);
	for (i = 0; i < ARRAY_SIZE(pools); i++) {
		struct refill_pool *pool = &pools[i];

		len += sysfs_emit_at(buf, len, "order=%u count=%u limit=%u hits=%lu misses=%lu\n",
				     pool->order, pool->count, pool->limit,
				     pool->hits, pool->misses);
	}
	spin_unlock(&pool_lock);
	return len;
}

static const struct kernel_param_ops stats_ops = { .get = get_stats };
module_param_cb(stats, &stats_ops, NULL, 0444);

static int get_events(char *buf, const struct kernel_param *kp)
{
	unsigned int i;
	int len = 0;

	for (i = 0; i < ARRAY_SIZE(pools); i++) {
		struct refill_pool *pool = &pools[i];
		unsigned long filled, failed, reclaimed, skipped;

		spin_lock(&pool_lock);
		filled = pool->filled;
		failed = pool->failed;
		reclaimed = pool->reclaimed;
		skipped = pool->skipped;
		spin_unlock(&pool_lock);
		len += sysfs_emit_at(buf, len,
				     "order=%u filled=%lu failed=%lu reclaimed=%lu skipped=%lu\n",
				     pool->order, filled, failed, reclaimed, skipped);
	}
	return len;
}

static const struct kernel_param_ops events_ops = { .get = get_events };
module_param_cb(events, &events_ops, NULL, 0444);

static void __init prefer_efficiency_cores(struct task_struct *task)
{
	unsigned long capacity = ULONG_MAX;
	cpumask_t mask;
	int cpu;

	/*
	 * Snapdragon 870 has four little cores. Use topology rather than
	 * hard-coding CPU numbers or pinning to the allocating task's CPU.
	 */
	for_each_possible_cpu(cpu)
		capacity = min(capacity, topology_get_cpu_scale(cpu));
	cpumask_clear(&mask);
	for_each_possible_cpu(cpu)
		if (topology_get_cpu_scale(cpu) == capacity)
			cpumask_set_cpu(cpu, &mask);
	if (cpumask_intersects(&mask, cpu_online_mask))
		set_cpus_allowed_ptr(task, &mask);
	set_user_nice(task, 10);
}

static int __init pipa_refill_init(void)
{
	struct shrinker *shrinker;
	unsigned int i, scale;

	if (!of_machine_is_compatible("xiaomi,pipa"))
		return 0;

	/* MemTotal excludes reserved regions. Cap 6/8 GB tablets at 6/12 MiB. */
	scale = totalram_pages() >= (7UL << (30 - PAGE_SHIFT)) ? 2 : 1;
	pools[0].limit = 2 * scale;
	pools[1].limit = 64 * scale;
	for (i = 0; i < ARRAY_SIZE(pools); i++)
		INIT_LIST_HEAD(&pools[i].pages);
	resume_at = jiffies;

	worker = kthread_run_worker(KTW_FREEZABLE, "pipa_refill");
	if (IS_ERR(worker))
		return PTR_ERR(worker);
	prefer_efficiency_cores(worker->task);

	shrinker = shrinker_alloc(0, "pipa-smart-refill");
	if (!shrinker) {
		kthread_destroy_worker(worker);
		return -ENOMEM;
	}
	shrinker->count_objects = count_pages;
	shrinker->scan_objects = scan_pages;
	shrinker->seeks = 0;
	shrinker->batch = 1 << ORDER_64K;
	shrinker_register(shrinker);
	/* Publish initialized lists and limits to refill_ready(). */
	smp_store_release(&ready, true);
	return 0;
}
late_initcall(pipa_refill_init);
