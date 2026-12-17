// SPDX-License-Identifier: GPL-2.0-only
/* Legacy def_timer_ms ABI for the pipa vendor IRQ balancer on ACK. */
#include <linux/cpu.h>
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sysfs.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

static struct kobject *rq_kobj;
static struct timer_list rq_timer;
static DEFINE_MUTEX(rq_lock);
static atomic64_t rq_started;

static void rq_notify(struct work_struct *work)
{
	sysfs_notify(rq_kobj, NULL, "def_timer_ms");
}
static DECLARE_WORK(rq_work, rq_notify);

static void rq_expired(struct timer_list *timer)
{
	schedule_work(&rq_work);
}

static ssize_t def_timer_ms_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	u64 elapsed = ktime_get_ns() - atomic64_read(&rq_started);

	return sysfs_emit(buf, "%llu\n", div_u64(elapsed, NSEC_PER_MSEC));
}

static ssize_t def_timer_ms_store(struct kobject *kobj,
				struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	unsigned int ms;
	int ret;

	ret = kstrtouint(buf, 0, &ms);
	if (ret)
		return ret;
	/* Bound overflow and reject zero rather than creating a busy loop. */
	if (!ms || ms > 86400000)
		return -EINVAL;
	mutex_lock(&rq_lock);
	timer_delete_sync(&rq_timer);
	cancel_work_sync(&rq_work);
	atomic64_set(&rq_started, ktime_get_ns());
	mod_timer(&rq_timer, jiffies + max_t(unsigned long, 1, msecs_to_jiffies(ms)));
	mutex_unlock(&rq_lock);
	return count;
}

static struct kobj_attribute rq_attr = __ATTR_RW_MODE(def_timer_ms, 0600);

static int __init pipa_rq_init(void)
{
	struct device *cpu;
	int ret;

	if (!of_machine_is_compatible("xiaomi,pipa"))
		return -ENODEV;
	cpu = get_cpu_device(0);
	if (!cpu)
		return -ENODEV;
	timer_setup(&rq_timer, rq_expired, TIMER_DEFERRABLE);
	atomic64_set(&rq_started, ktime_get_ns());
	rq_kobj = kobject_create_and_add("rq-stats", &cpu->kobj);
	if (!rq_kobj)
		return -ENOMEM;
	ret = sysfs_create_file(rq_kobj, &rq_attr.attr);
	if (ret) {
		kobject_put(rq_kobj);
		return ret;
	}
	return 0;
}

static void __exit pipa_rq_exit(void)
{
	sysfs_remove_file(rq_kobj, &rq_attr.attr);
	timer_delete_sync(&rq_timer);
	cancel_work_sync(&rq_work);
	kobject_put(rq_kobj);
}
module_init(pipa_rq_init);
module_exit(pipa_rq_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Pipa legacy IRQ-balancer deferrable timer interface");
