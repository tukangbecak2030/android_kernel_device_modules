// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2021 MediaTek Inc.
 */

#include <linux/init.h>
#include <linux/sched.h>
#include <linux/sched/isolation.h>
#include <linux/sched/clock.h>
#include <uapi/linux/sched/types.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/slab.h>
#include <linux/cpumask.h>
#include <linux/seq_file.h>
#include <linux/energy_model.h>
#include <linux/topology.h>
#include <linux/sched/topology.h>
#include <trace/events/sched.h>
#include <trace/hooks/sched.h>
#include <linux/cpu.h>
#include <linux/kthread.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/sched/cputime.h>
#include <sched/sched.h>
#include "sched_sys_common.h"
#include <linux/types.h>
#include "eas_plus.h"
#include "common.h"
#include "eas_trace.h"

#ifdef CONFIG_HOTPLUG_CPU

static DEFINE_RAW_SPINLOCK(sched_pause_lock);
static DEFINE_RAW_SPINLOCK(drain_pending_lock);

struct pause_thread_data {
	cpumask_t cpus_to_drain;
};

struct pause_thread_data drain_data = {
	.cpus_to_drain = { CPU_BITS_NONE }
};

struct task_struct *pause_drain_thread;

static inline bool mtk_cpu_allowed(struct task_struct *p, int cpu)
{
	bool allowed = true;

	if (!task_allowed_on_cpu(p, cpu))
		return false;

	if (is_migration_disabled(p))
		return cpu_online(cpu);

	trace_android_rvh_is_cpu_allowed(p, cpu, &allowed);

	if (!(p->flags & PF_KTHREAD))
		return cpu_active(cpu) && allowed;

	if (kthread_is_per_cpu(p))
		return cpu_online(cpu);

	if (!allowed)
		return false;

	if (cpu_dying(cpu))
		return false;

	return cpu_online(cpu);
}

static struct task_struct *drain_pick_cfs(struct rq *rq)
{
	struct task_struct *p;

	lockdep_assert_rq_held(rq);

	list_for_each_entry(p, &rq->cfs_tasks, se.group_node) {
		if (task_on_cpu(rq, p))
			continue;
		if (!mtk_task_migratable(p))
			continue;
		if (mtk_cpu_allowed(p, rq->cpu))
			continue;
		return p;
	}

	return NULL;
}

static struct task_struct *drain_pick_rt(struct rq *rq)
{
	struct rt_rq *rt_rq = &rq->rt;
	struct sched_rt_entity *rt_se;
	struct task_struct *p;
	int prio;

	lockdep_assert_rq_held(rq);

	for_each_set_bit(prio, rt_rq->active.bitmap, MAX_RT_PRIO) {
		list_for_each_entry(rt_se, &rt_rq->active.queue[prio], run_list) {
			p = container_of(rt_se, struct task_struct, rt);

			if (task_on_cpu(rq, p) || !mtk_task_migratable(p) ||
			    mtk_cpu_allowed(p, rq->cpu))
				continue;

			return p;
		}
	}

	return NULL;
}

static struct task_struct *drain_pick_dl(struct rq *rq, struct rq_flags *rf)
{
	struct task_struct *p;

	lockdep_assert_rq_held(rq);

	if (!sched_dl_runnable(rq))
		return NULL;

	p = dl_sched_class.pick_task(rq, rf);
	if (!p || p == RETRY_TASK)
		return NULL;

	if (task_on_cpu(rq, p) || !mtk_task_migratable(p) ||
	    mtk_cpu_allowed(p, rq->cpu))
		return NULL;

	return p;
}

static struct task_struct *drain_pick_task(struct rq *rq, struct rq_flags *rf)
{
	struct task_struct *p;

	p = drain_pick_cfs(rq);
	if (p)
		return p;

	p = drain_pick_rt(rq);
	if (p)
		return p;

	return drain_pick_dl(rq, rf);
}

static inline void
rq_relock(struct rq *rq, struct rq_flags *rf)
	__acquires(rq->lock)
{
	raw_spin_rq_lock(rq);
	rq_repin_lock(rq, rf);
}

enum drain_act {
	DRAIN_MOVED,
	DRAIN_GONE,
	DRAIN_BLOCKED,
};

static enum drain_act drain_push(struct rq **rqp, struct rq_flags *rf,
				 const struct rq_flags *orf, struct task_struct *p)
{
	struct rq *dead_rq = *rqp;
	struct rq *next_rq;
	int dest_cpu;
	enum drain_act act = DRAIN_MOVED;

	rq_unlock(dead_rq, rf);
	raw_spin_lock(&p->pi_lock);
	rq_relock(dead_rq, rf);

	if (task_rq(p) != dead_rq || !mtk_task_migratable(p) ||
	    task_on_cpu(dead_rq, p)) {
		act = DRAIN_GONE;
		goto out_unlock;
	}

	dest_cpu = select_fallback_rq(cpu_of(dead_rq), p);
	if (dest_cpu == cpu_of(dead_rq)) {
		act = DRAIN_BLOCKED;
		goto out_unlock;
	}

	update_rq_clock(dead_rq);

	next_rq = __migrate_task(dead_rq, rf, p, dest_cpu);
	if (next_rq == dead_rq) {
		act = DRAIN_BLOCKED;
		goto out_unlock;
	}

	rq_unlock(next_rq, rf);
	*rf = *orf;
	*rqp = dead_rq;
	rq_relock(dead_rq, rf);

out_unlock:
	raw_spin_unlock(&p->pi_lock);
	return act;
}

static void drain_rq(struct rq *rq, struct rq_flags *rf)
{
	struct rq_flags orf = *rf;
	struct task_struct *p;

	update_rq_clock(rq);

#ifdef CONFIG_SCHED_DEBUG
	/* note the clock update in orf */
	orf.clock_update_flags |= RQCF_UPDATED;
#endif

	for (;;) {
		p = drain_pick_task(rq, rf);
		if (!p)
			break;

		if (drain_push(&rq, rf, &orf, p) == DRAIN_BLOCKED)
			break;
	}
}

int drain_rq_cpu_stop(void *data)
{
	struct rq *rq = this_rq();
	struct rq_flags rf;

	rq_lock_irqsave(rq, &rf);
	drain_rq(rq, &rf);
	rq_unlock_irqrestore(rq, &rf);

	return 0;
}

int cpu_drain_rq(unsigned int cpu)
{
	if (!cpu_online(cpu) || !cpu_active(cpu))
		return 0;

	if (available_idle_cpu(cpu))
		return 0;

	return stop_one_cpu(cpu, drain_rq_cpu_stop, NULL);
}

int __ref try_drain_rqs(void *data)
{
	cpumask_t *cpus_ptr = &((struct pause_thread_data *)data)->cpus_to_drain;
	int cpu;
	unsigned long flags;

	while (!kthread_should_stop()) {
		bool pending;

		raw_spin_lock_irqsave(&drain_pending_lock, flags);
		pending = cpumask_weight(cpus_ptr) != 0;
		if (pending) {
			cpumask_t local_cpus;

			cpumask_copy(&local_cpus, cpus_ptr);
			raw_spin_unlock_irqrestore(&drain_pending_lock, flags);

			for_each_cpu(cpu, &local_cpus)
				cpu_drain_rq(cpu);

			raw_spin_lock_irqsave(&drain_pending_lock, flags);
			cpumask_andnot(cpus_ptr, cpus_ptr, &local_cpus);
		}
		raw_spin_unlock_irqrestore(&drain_pending_lock, flags);

		if (pending)
			continue;

		set_current_state(TASK_INTERRUPTIBLE);
		raw_spin_lock_irqsave(&drain_pending_lock, flags);
		pending = cpumask_weight(cpus_ptr) != 0;
		raw_spin_unlock_irqrestore(&drain_pending_lock, flags);
		if (!pending && !kthread_should_stop())
			schedule();
		set_current_state(TASK_RUNNING);
	}

	return 0;
}

int pause_cpus(struct cpumask *cpus)
{
	int err = 0;
	int cpu;
	cpumask_t requested_cpus;
	u64 start_time = sched_clock();
	unsigned long flags;
#if IS_ENABLED(CONFIG_MTK_THERMAL_INTERFACE)
	cpumask_t unpaused;
#endif

	raw_spin_lock_irqsave(&sched_pause_lock, flags);
	cpumask_copy(&requested_cpus, cpus);

	cpumask_andnot(cpus, cpus, cpu_pause_mask);

	/* No cpu need to pause */
	if (cpumask_empty(cpus)) {
		err = 1;
		goto unlock;
	}

	for_each_cpu(cpu, cpus) {
		/* Update cpu pause mask */
		cpumask_set_cpu(cpu, cpu_pause_mask);
	}

	raw_spin_lock_irqsave(&drain_pending_lock, flags);
	cpumask_or(&drain_data.cpus_to_drain, &drain_data.cpus_to_drain, cpus);
	raw_spin_unlock_irqrestore(&drain_pending_lock, flags);

	if (!IS_ERR(pause_drain_thread))
		wake_up_process(pause_drain_thread);

#if IS_ENABLED(CONFIG_MTK_THERMAL_INTERFACE)
	cpumask_andnot(&unpaused, cpu_possible_mask, cpu_pause_mask);
	set_cpu_active_bitmask(cpumask_bits(&unpaused)[0]);
#endif

unlock:
	raw_spin_unlock_irqrestore(&sched_pause_lock, flags);
	if (trace_sched_pause_cpus_enabled())
		trace_sched_pause_cpus(&requested_cpus, cpus, start_time, 1, err, cpu_pause_mask);

	return err;
}

int resume_cpus(struct cpumask *cpus)
{
	int err = 0;
	int cpu;
	cpumask_t requested_cpus;
	unsigned long flags;
	u64 start_time = sched_clock();
#if IS_ENABLED(CONFIG_MTK_THERMAL_INTERFACE)
	cpumask_t unpaused;
#endif

	raw_spin_lock_irqsave(&sched_pause_lock, flags);
	cpumask_copy(&requested_cpus, cpus);

	cpumask_and(cpus, cpus, cpu_pause_mask);

	/* No cpu need to resume */
	if (cpumask_empty(cpus)) {
		err = 1;
		goto unlock;
	}

	for_each_cpu(cpu, cpus) {
		/* Update cpu pause mask */
		cpumask_clear_cpu(cpu, cpu_pause_mask);
	}

#if IS_ENABLED(CONFIG_MTK_THERMAL_INTERFACE)
	cpumask_andnot(&unpaused, cpu_possible_mask, cpu_pause_mask);
	set_cpu_active_bitmask(cpumask_bits(&unpaused)[0]);
#endif

unlock:
	raw_spin_unlock_irqrestore(&sched_pause_lock, flags);
	if (trace_sched_pause_cpus_enabled())
		trace_sched_pause_cpus(&requested_cpus, cpus, start_time, 0, err, cpu_pause_mask);

	return err;
}
EXPORT_SYMBOL(resume_cpus);

int sched_pause_cpu(int cpu)
{
	int err = 0;
	struct cpumask cpu_pause_req;
	struct device *cpu_dev;
	cpumask_t avail_cpus;

	if ((cpu >= nr_cpu_ids) || (cpu < 0)) {
		err = -EINVAL;
		return err;
	}

	if (!cpu_online(cpu) || !cpu_active(cpu)) {
		err = -EBUSY;
		return err;
	}

	cpu_dev = get_cpu_device(cpu);
	if (!cpu_dev) {
		err = -ENODEV;
		return err;
	}

	/* Prevent to pause the last 32 bit CPU */
	if (dev_offline_disabled(cpu_dev)) {
		err = -EBUSY;
		return err;
	}

	cpumask_andnot(&avail_cpus, cpu_active_mask, cpu_pause_mask);

	/* We cannot pause ALL cpus in the system */
	if (cpumask_weight(&avail_cpus) == 1) {
		err = -EBUSY;
		return err;
	}

	cpumask_clear(&cpu_pause_req);
	cpumask_set_cpu(cpu, &cpu_pause_req);

	err = pause_cpus(&cpu_pause_req);

	return err;
}
EXPORT_SYMBOL(sched_pause_cpu);

int sched_resume_cpu(int cpu)
{
	int err = 0;
	struct cpumask cpu_resume_req;

	if ((cpu >= nr_cpu_ids) || (cpu < 0)) {
		err = -EINVAL;
		return err;
	}

	if (!cpu_online(cpu) || !cpu_active(cpu)) {
		err = -EBUSY;
		return err;
	}

	cpumask_clear(&cpu_resume_req);
	cpumask_set_cpu(cpu, &cpu_resume_req);

	err = resume_cpus(&cpu_resume_req);

	return err;
}
EXPORT_SYMBOL(sched_resume_cpu);

void hook_rvh_is_cpus_allowed(void *unused, struct task_struct *p, int cpu, bool *allowed)
{
	if (cpu_paused(cpu)) {
		if (kthread_is_per_cpu(p))
			*allowed = true;
		else
			*allowed = false;
	}
}

void hook_rvh_set_cpus_allowed_by_task(void __always_unused *data,
			const struct cpumask *cpu_valid_mask, const struct cpumask *new_mask,
			struct task_struct *p, unsigned int *dest_cpu)
{
	cpumask_t avail_cpus, valid_mask, new;
	int best_cpu;

	if (cpu_paused(*dest_cpu)) {
		cpumask_andnot(&avail_cpus, cpu_valid_mask, cpu_pause_mask);
		best_cpu = cpumask_any_and_distribute(&avail_cpus, new_mask);

		if (best_cpu < nr_cpu_ids)
			*dest_cpu = best_cpu;

		if (trace_sched_set_cpus_allowed_enabled()) {
			cpumask_copy(&valid_mask, cpu_valid_mask);
			cpumask_copy(&new, new_mask);
			trace_sched_set_cpus_allowed(p, dest_cpu, &new, &valid_mask,
						cpu_pause_mask);
		}

	}
}

void hook_rvh_rto_next_cpu(void __always_unused *data,
			int rto_cpu, struct cpumask *rto_mask, int *cpu)
{
	cpumask_t avail_cpus;

	if (cpu_paused(*cpu)) {
		cpumask_andnot(&avail_cpus, rto_mask, cpu_pause_mask);
		*cpu = cpumask_next(rto_cpu, &avail_cpus);
	}
}

void hook_rvh_get_nohz_timer_target(void __always_unused *data,
					int *cpu, bool *done)
{
	struct root_domain *rd = cpu_rq(smp_processor_id())->rd;
	struct perf_domain *pd;
	int i, default_cpu = -1;
	const struct cpumask *hk_mask;
	int no_pau_idle = -1, no_pau = -1, on_hk_cpu = -1, on_cpu = -1;

	*done = true;

	/* 1. Choose this cpu & non-pause & hk_mask & non-idle */
	if (housekeeping_cpu(*cpu, HK_TYPE_TIMER) && !cpu_paused(*cpu)) {
		/*
		 * Use available_idle_cpu() instead of idle_cpu().
		 * Need to pay attention to the difference between
		 * available_idle_cpu() and idle_cpu() when migration.
		 */
		if (!available_idle_cpu(*cpu))
			return;

		/* Keep default_cpu = this cpu & non-pause & hk_mask */
		default_cpu = *cpu;
	}

	hk_mask = housekeeping_cpumask(HK_TYPE_TIMER);

	rcu_read_lock();
	pd = rcu_dereference(rd->pd);
	if (!pd)
		goto unlock;

	/* 2. Choose same gear of this cpu & non-pause & hk_mask & non-idle */
	for (; pd; pd = pd->next) {
		if (!cpumask_test_cpu(*cpu, perf_domain_span(pd)))
			continue;

		for_each_cpu_and(i, perf_domain_span(pd), hk_mask) {
			if (*cpu == i)
				continue;

			if (!available_idle_cpu(i) && !cpu_paused(i)) {
				*cpu = i;
				goto unlock;
			}
		}
	}

	/* this cpu is paused, choose other cpu */
	if (default_cpu == -1) {
		for_each_cpu_and(i, cpu_online_mask, hk_mask) {
			if (!cpu_paused(i)) {
				if (no_pau == -1)
					no_pau = i;

				if (!available_idle_cpu(i) && (no_pau_idle == -1))
					no_pau_idle = i;
			}
		}

		/* 4. Choose online & hk_mask & non-pause & non-idle first CPU */
		if (no_pau_idle >= 0) {
			*cpu = no_pau_idle;
			goto unlock;
		}

		/* 5. Choose online & hk_mask & non-pause first CPU */
		if (no_pau >= 0) {
			*cpu = no_pau;
			goto unlock;
		}

		/* 6. Choose online & hk_mask */
		on_hk_cpu = cpumask_any_and(cpu_online_mask, hk_mask);
		if (on_hk_cpu < nr_cpu_ids) {
			*cpu = on_hk_cpu;
			goto unlock;
		}

		/* 7. Choose online */
		on_cpu = cpumask_any(cpu_online_mask);
		if (on_cpu < nr_cpu_ids) {
			*cpu = on_cpu;
			goto unlock;
		}
	}

	/* 3. Choose this_cpu & non-pause & hk_mask */
	*cpu = default_cpu;
unlock:
	rcu_read_unlock();
}

void hook_rvh_can_migrate_task(void __always_unused *data,
				struct task_struct *p, int dst_cpu,
				int *can_migrate)
{
	if (cpu_paused(dst_cpu))
		*can_migrate = false;

}

void hook_rvh_find_busiest_queue(void *data, int dst_cpu, struct sched_group *group,
			struct cpumask *env_cpus, struct rq **busiest,
			int *done)
{
	if (cpu_paused(dst_cpu))
		*done = 1;
}

void hook_rvh_find_new_ilb(void *data, struct cpumask *nohz_idle_cpus_mask, int *ilb)
{
	int cpu;
	const struct cpumask *hk_mask;

	hk_mask = housekeeping_cpumask(HK_TYPE_MISC);

	for_each_cpu_and(cpu, nohz_idle_cpus_mask, hk_mask) {

		if (cpu == smp_processor_id())
			continue;

		if (cpu_paused(cpu))
			continue;

		if (available_idle_cpu(cpu)) {
			*ilb = cpu;
			return;
		}
	}

	*ilb = nr_cpu_ids;
}

void sched_pause_init(void)
{
	struct sched_param param = { .sched_priority = MAX_RT_PRIO-1 };

	pause_drain_thread = kthread_run(try_drain_rqs, &drain_data, "pause_drain_rqs");
	if (IS_ERR(pause_drain_thread)) {
		printk_deferred("Error creating pause_drain_rqs\n");
		return;
	}

	sched_setscheduler_nocheck(pause_drain_thread, SCHED_FIFO, &param);

	register_trace_android_rvh_is_cpu_allowed(hook_rvh_is_cpus_allowed, NULL);
	register_trace_android_rvh_set_cpus_allowed_by_task(
				hook_rvh_set_cpus_allowed_by_task, NULL);
	register_trace_android_rvh_rto_next_cpu(
				hook_rvh_rto_next_cpu, NULL);
	register_trace_android_rvh_get_nohz_timer_target(
				hook_rvh_get_nohz_timer_target,	NULL);
	register_trace_android_rvh_find_busiest_queue(hook_rvh_find_busiest_queue, NULL);
	register_trace_android_rvh_find_new_ilb(hook_rvh_find_new_ilb, NULL);
}

static ssize_t show_sched_core_pause_info(struct kobject *kobj,
					struct kobj_attribute *attr,
					char *buf)
{
	unsigned int len = 0;
	unsigned int max_len = 4096;

	len += snprintf(buf+len, max_len-len,
			"cpu_pause_mask=0x%lx\n",
			__cpu_pause_mask.bits[0]);

	return len;
}

struct kobj_attribute sched_core_pause_info_attr =
__ATTR(sched_core_pause_info, 0400, show_sched_core_pause_info, NULL);

#endif /* CONFIG_HOTPLUG_CPU */
