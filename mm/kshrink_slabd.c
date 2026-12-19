// SPDX-License-Identifier: GPL-2.0-only
/*
 * Adapted from Xiaomi shuntian-x-oss drivers/xiaomi/kshrink_slabd.
 * Copyright (C) 2024 Xiaomi Ltd.
 */
#include <linux/kthread.h>
#include <linux/memcontrol.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/topology.h>
#include <trace/hooks/vmscan.h>

#include "internal.h"

static bool enabled = true;
module_param(enabled, bool, 0644);
static unsigned long completed;
module_param(completed, ulong, 0444);

static struct kthread_worker *worker;
static atomic_t busy = ATOMIC_INIT(0);
static struct {
	struct mem_cgroup *memcg;
	gfp_t gfp;
	int nid;
	int priority;
} scan;

static void run_scan(struct kthread_work *work)
{
	unsigned int flags = memalloc_noreclaim_save();

	shrink_slab(scan.gfp, scan.nid, scan.memcg, scan.priority);
	memalloc_noreclaim_restore(flags);
	css_put(&scan.memcg->css);
	WRITE_ONCE(completed, completed + 1);
	atomic_set_release(&busy, 0);
}

static DEFINE_KTHREAD_WORK(slab_work, run_scan);

static void defer_scan(void *unused, gfp_t gfp, int nid,
		       struct mem_cgroup *memcg, int priority, bool *bypass)
{
	/* Leave kswapd, restricted reclaim and escalation fully synchronous. */
	if (*bypass || !READ_ONCE(enabled) || priority != DEF_PRIORITY ||
	    (current->flags & PF_KTHREAD) || !current->mm ||
	    READ_ONCE(current->signal->oom_score_adj) ||
	    (gfp & GFP_KERNEL) != GFP_KERNEL || !memcg || mem_cgroup_disabled())
		return;

	/* Hold the slot through completion, including the memcg reference. */
	if (atomic_cmpxchg_acquire(&busy, 0, 1))
		return;
	if (!css_tryget_online(&memcg->css))
		goto release;

	scan.memcg = memcg;
	scan.gfp = gfp;
	scan.nid = nid;
	scan.priority = priority;
	if (kthread_queue_work(worker, &slab_work)) {
		*bypass = true;
		return;
	}
	css_put(&memcg->css);
release:
	atomic_set_release(&busy, 0);
}

static int __init kshrink_slabd_init(void)
{
	cpumask_t mask;
	unsigned long peak = 0;
	int cpu, ret;

	if (!of_machine_is_compatible("xiaomi,pipa"))
		return 0;

	worker = kthread_run_worker(KTW_FREEZABLE, "kshrink_slabd");
	if (IS_ERR(worker))
		return PTR_ERR(worker);

	/* Leave the Snapdragon 870 prime core available for foreground tasks. */
	for_each_possible_cpu(cpu)
		peak = max(peak, topology_get_cpu_scale(cpu));
	cpumask_clear(&mask);
	for_each_possible_cpu(cpu)
		if (topology_get_cpu_scale(cpu) < peak)
			cpumask_set_cpu(cpu, &mask);
	if (cpumask_intersects(&mask, cpu_online_mask))
		set_cpus_allowed_ptr(worker->task, &mask);

	ret = register_trace_android_vh_shrink_slab_bypass(defer_scan, NULL);
	if (ret)
		kthread_destroy_worker(worker);
	return ret;
}
late_initcall(kshrink_slabd_init);
