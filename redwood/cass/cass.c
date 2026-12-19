// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2023-2025 Sultan Alsawaf <sultan@kerneltoast.com>.
 * Copyright (C) 2026 genie1997 <genie1997.dev@gmail.com>.
 */

/* Capacity Aware Superset Scheduler placement and a busy-window clock floor on the vendor hooks */

#include <linux/cpufreq.h>
#include <linux/cpuidle.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/soc/qcom/panel_event_notifier.h>
#include <linux/workqueue.h>
#include <drm/drm_panel.h>
#include <linux/sched/clock.h>
#include <linux/sysctl.h>
#include <trace/events/sched.h>
#include <trace/hooks/sched.h>

#include "kernel/sched/sched.h"

static bool enable = true;
module_param(enable, bool, 0644);
MODULE_PARM_DESC(enable, "Place CFS tasks with CASS");

static unsigned int eas_gate;
module_param(eas_gate, uint, 0644);
MODULE_PARM_DESC(eas_gate,
		 "Unboosted wakeups below this utilization keep energy aware placement, 0 = CASS places every wakeup");

static int newborn_util_max;
module_param(newborn_util_max, int, 0644);
MODULE_PARM_DESC(newborn_util_max,
		 "Most utilization a new task starts with outside app launches, -1 = the kernel's");

static unsigned int rt_mode = 2;
module_param_named(rt, rt_mode, uint, 0644);
MODULE_PARM_DESC(rt, "RT task placement: 0 kernel, 1 CASS, 2 CASS preferring the smaller idle CPU");

static unsigned int small_idle = 1;
module_param(small_idle, uint, 0644);
MODULE_PARM_DESC(small_idle,
		 "Smaller idle CPU first: 0 never, 1 outside latency sensitive groups, 2 always");

static bool sync_wake = true;
module_param(sync_wake, bool, 0644);
MODULE_PARM_DESC(sync_wake, "A sync wakee takes the waker's CPU when the waker is the only task there");

static unsigned int fg_small_pct = 50;
module_param(fg_small_pct, uint, 0644);
MODULE_PARM_DESC(fg_small_pct,
		 "Foreground tasks lighter than this % of a little CPU take the smaller idle CPU too, 0 off");

static bool shallow_idle = true;
module_param(shallow_idle, bool, 0644);
MODULE_PARM_DESC(shallow_idle,
		 "Between idle CPUs of one size, take the one in the shallower idle state");

static bool rt_preempt_bg = true;
module_param(rt_preempt_bg, bool, 0644);
MODULE_PARM_DESC(rt_preempt_bg,
		 "An RT task may preempt background work on a little CPU instead of waking a big one");

static bool screen_off_little = true;
module_param(screen_off_little, bool, 0644);
MODULE_PARM_DESC(screen_off_little,
		 "With the screen off, light unboosted tasks stay on the little CPUs");

static unsigned int screen_off_fit_pct = 80;
module_param(screen_off_fit_pct, uint, 0644);
MODULE_PARM_DESC(screen_off_fit_pct,
		 "With the screen off, a task lighter than this % of a little CPU counts as light");

static bool active_little = true;
module_param(active_little, bool, 0644);
MODULE_PARM_DESC(active_little,
		 "With the screen on, light unboosted work stays on the little CPUs");

static unsigned int active_fit_pct = 80;
module_param(active_fit_pct, uint, 0644);
MODULE_PARM_DESC(active_fit_pct,
		 "With the screen on, a task outside the foreground app lighter than this % of a little CPU counts as light");

static unsigned int active_fg_pct = 30;
module_param(active_fg_pct, uint, 0644);
MODULE_PARM_DESC(active_fg_pct,
		 "With the screen on, a foreground task lighter than this % of a little CPU stays there too, 0 off");

static unsigned int little_spill_pct = 80;
module_param(little_spill_pct, uint, 0644);
MODULE_PARM_DESC(little_spill_pct,
		 "Light work leaves the little CPUs only once none is idle or below this % busy");

/*
 * High priority workqueue workers run short driver work that something waits
 * on: the camera request manager and sync callbacks, UFS clock gating. Packed
 * onto a busy little CPU, the camera's waited 2-3 ms behind nice 0 threads in
 * back camera preview while big CPUs idled, and the request manager warned of
 * 6-15 ms delays. They take an idle CPU like other unpacked wakeups.
 */
static bool hipri_wq_spread = true;
module_param(hipri_wq_spread, bool, 0644);
MODULE_PARM_DESC(hipri_wq_spread,
		 "High priority workqueue workers take an idle CPU instead of a busy little one");

static bool rt_little = true;
module_param(rt_little, bool, 0644);
MODULE_PARM_DESC(rt_little,
		 "When the RT class pushes a task away, take a little CPU from its targets, else not the prime");

static bool rt_pull_big;
module_param(rt_pull_big, bool, 0644);
MODULE_PARM_DESC(rt_pull_big,
		 "A big or prime CPU may pull a waiting RT task off a little CPU (N = leave it to the little CPUs)");

static bool prime_last = true;
module_param(prime_last, bool, 0644);
MODULE_PARM_DESC(prime_last,
		 "The prime CPU takes only work too heavy or boosted for a big CPU, or when the others are full");

static unsigned int screen_off_big_khz = 1228800;
module_param(screen_off_big_khz, uint, 0644);
MODULE_PARM_DESC(screen_off_big_khz, "Big cluster clock cap with the screen off in kHz, 0 off");

static unsigned int screen_off_prime_khz = 1056000;
module_param(screen_off_prime_khz, uint, 0644);
MODULE_PARM_DESC(screen_off_prime_khz, "Prime cluster clock cap with the screen off in kHz, 0 off");

static bool cass_screen_off;
module_param_named(screen_off, cass_screen_off, bool, 0444);
MODULE_PARM_DESC(screen_off, "The screen is off (read only)");

/* The CPUs of the smallest capacity and the single fastest one, set once the panel is found */
static struct cpumask cass_little_mask;
static int cass_prime = -1;

/* The foreground app runs in a latency sensitive group */
static inline bool cass_foreground(struct task_struct *p)
{
	return READ_ONCE(small_idle) != 2 && task_group(p)->latency_sensitive;
}

static unsigned int busy_window_ms = 16;
module_param(busy_window_ms, uint, 0644);
MODULE_PARM_DESC(busy_window_ms, "Clock floor from a cluster's busy share of a window, 0 off");

static unsigned int fork_busy_pct = 75;
module_param(fork_busy_pct, uint, 0644);
MODULE_PARM_DESC(fork_busy_pct,
		 "Forks while the CPUs stayed this busy (% of one CPU) for two windows start as usual, 0 off");

struct cass_busy {
	u64 win_start;
	u64 busy_since;
	u64 cur;
	u64 prev;
	u64 prev2;
};

static DEFINE_PER_CPU(struct cass_busy, cass_busy);

static inline u64 cass_window_start(u64 now, u64 win)
{
	u64 rem;

	div64_u64_rem(now, win, &rem);
	return now - rem;
}

/* Account busy time up to @now; @prev keeps the busy time of the last complete window */
static void cass_busy_update(struct cass_busy *b, u64 now, u64 win)
{
	u64 start = b->win_start;
	u64 end = start + win;

	if (!start || now - start >= 2 * win) {
		/* A whole window passed with no event, so it was all busy or all idle */
		b->prev = b->busy_since ? win : 0;
		b->prev2 = b->prev;
		b->win_start = cass_window_start(now, win);
		b->cur = b->busy_since ? now - b->win_start : 0;
	} else if (now >= end) {
		if (b->busy_since)
			b->cur += end - max(b->busy_since, start);
		b->prev2 = b->prev;
		b->prev = min(b->cur, win);
		b->win_start = end;
		b->cur = b->busy_since ? now - end : 0;
	} else if (b->busy_since) {
		b->cur += now - max(b->busy_since, start);
	}

	if (b->busy_since)
		b->busy_since = now;
}

static void cass_sched_switch(void *unused, bool preempt, struct task_struct *prev,
			      struct task_struct *next, unsigned int prev_state)
{
	struct cass_busy *b = this_cpu_ptr(&cass_busy);
	u64 win = (u64)READ_ONCE(busy_window_ms) * NSEC_PER_MSEC;
	u64 now;

	if (!win || is_idle_task(prev) == is_idle_task(next))
		return;

	now = sched_clock();
	cass_busy_update(b, now, win);
	b->busy_since = is_idle_task(next) ? 0 : now;
}

/* Busy time of @cpu in the last two complete windows, read from another CPU without a lock */
static void cass_busy_windows(int cpu, u64 now, u64 win, u64 *last, u64 *before)
{
	struct cass_busy *b = per_cpu_ptr(&cass_busy, cpu);
	u64 start = READ_ONCE(b->win_start);
	u64 since = READ_ONCE(b->busy_since);
	u64 cur = READ_ONCE(b->cur);
	u64 prev = min(READ_ONCE(b->prev), win);

	if (!start || (now >= start && now - start >= 2 * win)) {
		*last = since ? win : 0;
		*before = *last;
	} else if (now >= start + win) {
		*last = min(cur + (since ? start + win - max(since, start) : 0), win);
		*before = prev;
	} else {
		*last = prev;
		*before = min(READ_ONCE(b->prev2), win);
	}
}

/* True when the CPUs together stayed busy for two whole windows: a stream of work, not a burst */
static bool cass_sustained(void)
{
	unsigned int pct = READ_ONCE(fork_busy_pct);
	u64 win = (u64)READ_ONCE(busy_window_ms) * NSEC_PER_MSEC;
	u64 now, last = 0, before = 0, l, b4;
	int i;

	if (!pct || !win)
		return false;

	now = sched_clock();
	for_each_online_cpu(i) {
		cass_busy_windows(i, now, win, &l, &b4);
		last += l;
		before += b4;
	}

	return last * 100 >= win * pct && before * 100 >= win * pct;
}

struct cass_cpu_cand {
	int cpu;
	unsigned int exit_lat;
	unsigned long cap;
	unsigned long cap_max;
	unsigned long cap_no_therm;
	unsigned long cap_orig;
	unsigned long eff_util;
	unsigned long hard_util;
	unsigned long util;
};

static inline unsigned long cass_task_util(struct task_struct *p)
{
	return max(READ_ONCE(p->se.avg.util_avg),
		   READ_ONCE(p->se.avg.util_est) & ~UTIL_AVG_UNCHANGED);
}

static inline bool cass_fits(unsigned long util, int cpu)
{
	return util * 1280 < cpu_rq(cpu)->cpu_capacity * 1024;
}

static inline bool cass_idle_cpu(int cpu, struct task_struct *p)
{
	struct rq *rq = cpu_rq(cpu);

	if (available_idle_cpu(cpu))
		return true;

	/* A runqueue with only SCHED_IDLE tasks counts as idle for a normal task */
	return rq->nr_running && rq->nr_running == rq->cfs.h_nr_idle &&
	       !task_has_idle_policy(p);
}

static inline unsigned long cass_min_freq_cap(int cpu, unsigned long cap_orig)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);

	if (!policy || !policy->cpuinfo.max_freq)
		return 0;

	return READ_ONCE(policy->min) * cap_orig / policy->cpuinfo.max_freq;
}

/* The capacity a cpufreq cap (mi_thermald, cpufreq QoS) takes away, like cpufreq_update_pressure() */
static inline unsigned long cass_cpufreq_pressure(int cpu, unsigned long cap_orig)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(cpu);
	unsigned long max;

	if (!policy || !policy->cpuinfo.max_freq)
		return 0;

	max = READ_ONCE(policy->max);
	if (max >= policy->cpuinfo.max_freq)
		return 0;

	return cap_orig - max * cap_orig / policy->cpuinfo.max_freq;
}

static void cass_cpu_util(struct cass_cpu_cand *c, int this_cpu, bool sync)
{
	struct rq *rq = cpu_rq(c->cpu);
	struct cfs_rq *cfs_rq = &rq->cfs;
	unsigned long est;

	c->util = READ_ONCE(cfs_rq->avg.util_avg);
	if (sched_feat(UTIL_EST)) {
		est = READ_ONCE(cfs_rq->avg.util_est);
		if (est > c->util) {
			/* Don't deduct current's util from estimated util */
			sync = false;
			c->util = est;
		}
	}

	/* A sync wake deducts current's util unless current is RT, which has no PELT */
	if (sync && c->cpu == this_cpu && !rt_task(current))
		c->util -= min(c->util, READ_ONCE(current->se.avg.util_avg));

	c->hard_util = cpu_util_rt(rq) + cpu_util_dl(rq) + cpu_util_irq(rq);
	c->cap = c->cap_max - min(c->hard_util, c->cap_max - 1);
	c->cap_no_therm = c->cap_orig - min(c->hard_util, c->cap_orig - 1);
}

/*
 * A little CPU running only background CFS work takes an RT task at once:
 * the RT task preempts it on the spot, sooner than a big CPU leaves a power
 * collapse, and the big cluster stays down. The foreground app's own
 * threads and other RT or deadline work are never displaced.
 */
static bool cass_rt_bg_cpu(int cpu)
{
	struct rq *rq = cpu_rq(cpu);
	struct task_struct *curr;
	bool ret;

	if (!READ_ONCE(rt_preempt_bg) ||
	    arch_scale_cpu_capacity(cpu) != arch_scale_cpu_capacity(0) ||
	    READ_ONCE(rq->rt.rt_nr_running) || READ_ONCE(rq->dl.dl_nr_running))
		return false;

	rcu_read_lock();
	curr = READ_ONCE(rq->curr);
	ret = !is_idle_task(curr) && !rt_task(curr) && !dl_task(curr) &&
	      !task_group(curr)->latency_sensitive;
	rcu_read_unlock();

	return ret;
}

/* The prime CPU is the last one when its capacity differs from the CPU before it */
static inline bool cass_prime_cpu(const struct cass_cpu_cand *c)
{
	return c->cpu == nr_cpu_ids - 1 &&
	       arch_scale_cpu_capacity(nr_cpu_ids - 2) != SCHED_CAPACITY_SCALE;
}

/* Returns true if @a is a better CPU than @b */
static bool cass_cpu_better(const struct cass_cpu_cand *a,
			    const struct cass_cpu_cand *b, unsigned long p_util,
			    int this_cpu, int prev_cpu, bool sync, bool small)
{
#define cass_cmp(a, b) ({ res = (a) - (b); })
#define cass_eq(a, b) ({ res = (a) == (b); })
	long res;

	/* Prefer the CPU that's not overloaded */
	if (cass_cmp(b->eff_util / b->cap_max, a->eff_util / a->cap_max))
		goto done;

	/* Prefer the CPU that's less overloaded if they're both overloaded */
	if (b->eff_util > b->cap_max && a->eff_util > a->cap_max &&
	    cass_cmp(b->eff_util * SCHED_CAPACITY_SCALE / b->cap_max,
		     a->eff_util * SCHED_CAPACITY_SCALE / a->cap_max))
		goto done;

	/* Prefer the CPU that fits the task */
	if (cass_cmp(cass_fits(p_util, a->cpu), cass_fits(p_util, b->cpu)))
		goto done;

	/* Prefer the CPU that isn't the single fastest one in the system */
	if (cass_cmp(cass_prime_cpu(b), cass_prime_cpu(a)))
		goto done;

	/* Prefer the smaller idle CPU for a task that fits it, sync wakes aside */
	if (small && a->exit_lat && b->exit_lat &&
	    cass_fits(p_util, a->cpu) &&
	    !(sync && (a->cpu == this_cpu || b->cpu == this_cpu)) &&
	    cass_cmp(b->cap_orig, a->cap_orig))
		goto done;

	/* Between idle CPUs of one size, the shallower idle state wakes sooner and for less */
	if (READ_ONCE(shallow_idle) && a->exit_lat && b->exit_lat &&
	    a->cap_orig == b->cap_orig && cass_cmp(b->exit_lat, a->exit_lat))
		goto done;

	/* Prefer the CPU with lower relative utilization */
	if (cass_cmp(b->util, a->util))
		goto done;

	/* Prefer the CPU that is idle (only relevant for uclamped tasks) */
	if (cass_cmp(!!a->exit_lat, !!b->exit_lat))
		goto done;

	/* Prefer the current CPU for sync wakes */
	if (sync && (cass_eq(a->cpu, this_cpu) || !cass_cmp(b->cpu, this_cpu)))
		goto done;

	/* Prefer the CPU with higher capacity */
	if (cass_cmp(a->cap, b->cap))
		goto done;

	/* Prefer the CPU with lower idle exit latency */
	if (cass_cmp(b->exit_lat, a->exit_lat))
		goto done;

	/* Prefer the previous CPU; all CPUs here share one LLC, so no cache tiebreak */
	if (cass_eq(a->cpu, prev_cpu) || !cass_cmp(b->cpu, prev_cpu))
		goto done;

done:
	/* @a is a better CPU than @b if @res is positive */
	return res > 0;
#undef cass_cmp
#undef cass_eq
}

/*
 * The PowerHAL lifts the prime CPU's minimum clock to its maximum only for
 * an app launch; nothing else pins it there. A thermal cap lowers both, so
 * compare with the current maximum, not the hardware one.
 */
static inline bool cass_launch_boost(void)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get_raw(nr_cpu_ids - 1);

	return policy && READ_ONCE(policy->min) >= READ_ONCE(policy->max);
}

/*
 * A foreground task that would use less than fg_small_pct of a little CPU,
 * boost included, runs there without being late, so it needn't wake a big
 * or prime CPU. App launches keep the faster CPUs.
 */
static inline bool cass_fg_light(unsigned long p_util, unsigned long uc_min)
{
	unsigned int pct = READ_ONCE(fg_small_pct);

	return pct && max(p_util, uc_min) * 100 < arch_scale_cpu_capacity(0) * pct &&
	       !cass_launch_boost();
}

/*
 * Light unboosted CFS work belongs on the little CPUs: everything with the
 * screen off; with the screen on, work outside the foreground app and the
 * foreground app's own light threads, app launches aside.
 */
static bool cass_light(struct task_struct *p, unsigned long p_util)
{
	unsigned long little;
	unsigned int pct = 0;

	/* cpumask_first() of an empty mask is nr_cpu_ids, which has no capacity to read */
	if (cpumask_empty(&cass_little_mask) || uclamp_eff_value(p, UCLAMP_MIN))
		return false;

	if (READ_ONCE(hipri_wq_spread) && (p->flags & PF_WQ_WORKER) && task_nice(p) < 0)
		return false;
	little = arch_scale_cpu_capacity(cpumask_first(&cass_little_mask));

	if (READ_ONCE(cass_screen_off)) {
		if (READ_ONCE(screen_off_little))
			pct = READ_ONCE(screen_off_fit_pct);
	} else if (READ_ONCE(active_little)) {
		if (!task_group(p)->latency_sensitive)
			pct = READ_ONCE(active_fit_pct);
		else if (!cass_launch_boost())
			pct = READ_ONCE(active_fg_pct);
	}

	return pct && p_util * 100 < little * pct;
}

/* A CPU in @mask is idle or has room for @add more utilization below little_spill_pct */
static bool cass_room(const struct cpumask *mask, struct task_struct *p,
			     unsigned long add)
{
	unsigned int pct = READ_ONCE(little_spill_pct);
	int cpu;

	for_each_cpu_and(cpu, mask, cpu_active_mask) {
		struct rq *rq = cpu_rq(cpu);
		unsigned long util;

		if (cass_idle_cpu(cpu, p))
			return true;

		util = max_t(unsigned long, READ_ONCE(rq->cfs.avg.util_avg),
			     READ_ONCE(rq->cfs.avg.util_est) & ~UTIL_AVG_UNCHANGED);
		util += cpu_util_rt(rq) + cpu_util_dl(rq) + cpu_util_irq(rq) + add;
		if (util * 100 < arch_scale_cpu_capacity(cpu) * pct)
			return true;
	}

	return false;
}

/*
 * The prime CPU is for work a big CPU can't carry: too heavy for one, boosted
 * past one, or the foreground app during a launch. Everything else leaves it
 * in power collapse while another CPU is idle or has room.
 */
static bool cass_skip_prime(struct task_struct *p, unsigned long p_util,
			    const struct cpumask *mask, struct cpumask *rest)
{
	int prime = READ_ONCE(cass_prime);
	unsigned long big;

	if (!READ_ONCE(prime_last) || prime < 0 || !cpumask_test_cpu(prime, mask))
		return false;

	big = arch_scale_cpu_capacity(prime - 1);
	if (big >= arch_scale_cpu_capacity(prime) ||
	    uclamp_eff_value(p, UCLAMP_MIN) > big || !cass_fits(p_util, prime - 1) ||
	    (cass_launch_boost() && task_group(p)->latency_sensitive))
		return false;

	cpumask_copy(rest, mask);
	cpumask_clear_cpu(prime, rest);
	return cass_room(rest, p, p_util);
}

static int cass_best_cpu(struct task_struct *p, int prev_cpu, bool sync,
			 unsigned long p_util, bool rt)
{
	/* Initialize @best such that @best always has a valid CPU at the end */
	struct cass_cpu_cand cands[2], *best = cands;
	int this_cpu = raw_smp_processor_id();
	const struct cpumask *cand_mask = p->cpus_ptr;
	struct cpumask little_only, no_prime;
	unsigned long uc_min;
	bool has_idle = false, small;
	int cidx = 0, cpu;

	uc_min = uclamp_eff_value(p, UCLAMP_MIN);

	/* Light work stays on the little CPUs while one of them has room */
	if (!rt && cass_light(p, p_util) &&
	    cpumask_and(&little_only, p->cpus_ptr, &cass_little_mask) &&
	    cass_room(&little_only, p, p_util))
		cand_mask = &little_only;
	else if (cass_skip_prime(p, p_util, cand_mask, &no_prime))
		cand_mask = &no_prime;

	/* The foreground app takes the faster idle CPU, unless its task is light */
	if (rt)
		small = READ_ONCE(rt_mode) == 2;
	else
		small = READ_ONCE(small_idle) &&
			(!cass_foreground(p) || cass_fg_light(p_util, uc_min));

	/* The waker sleeps next, so its CPU frees up without an idle exit or a migration */
	if (sync && !rt && READ_ONCE(sync_wake) && in_task() &&
	    cpu_rq(this_cpu)->nr_running == 1 && !rt_task(current) &&
	    cpumask_test_cpu(this_cpu, cand_mask) &&
	    cpumask_test_cpu(this_cpu, cpu_active_mask) &&
	    uc_min <= arch_scale_cpu_capacity(this_cpu) &&
	    cass_fits(p_util, this_cpu))
		return this_cpu;

	/* Not preemptible here, so idle_get_state() needs no rcu_read_lock() */
	for_each_cpu_and(cpu, cand_mask, cpu_active_mask) {
		struct cass_cpu_cand *curr = &cands[cidx];
		struct cpuidle_state *idle_state;
		struct rq *rq = cpu_rq(cpu);
		unsigned long hw;

		curr->cap_orig = arch_scale_cpu_capacity(cpu);
		/* The larger of the LMh and the cpufreq pressure, as get_actual_cpu_capacity() */
		hw = max(READ_ONCE(rq->avg_hw.load_avg),
			 cass_cpufreq_pressure(cpu, curr->cap_orig));
		curr->cap_max = curr->cap_orig - min(hw, curr->cap_orig - 1);

		/* Prefer the CPU that more closely meets the uclamp minimum */
		if (curr->cap_max < uc_min && curr->cap_max < best->cap_max)
			continue;

		/* For sync wakes the waker's CPU counts as idle if current is its only task */
		curr->cpu = cpu;
		if ((sync && cpu == this_cpu && rq->nr_running == 1) ||
		    cass_idle_cpu(cpu, p) || (rt && cass_rt_bg_cpu(cpu))) {
			/* Idle CPUs win unless @p is boosted past this floor or it is the prime */
			if (!has_idle &&
			    uc_min <= cass_min_freq_cap(cpu, curr->cap_orig) &&
			    !cass_prime_cpu(curr)) {
				best = curr;
				has_idle = true;
			}

			/* Nonzero exit latency indicates this CPU is idle */
			curr->exit_lat = 1;
			idle_state = idle_get_state(rq);
			if (idle_state)
				curr->exit_lat += idle_state->exit_latency;
		} else {
			/* Skip non-idle CPUs if there's an idle candidate */
			if (has_idle)
				continue;

			curr->exit_lat = 0;
		}

		cass_cpu_util(curr, this_cpu, sync);

		/* Add @p's util to a CPU that isn't its own to see the load it would have */
		if (cpu != task_cpu(p))
			curr->util += p_util;

		/* What the CPU governor sees; tells whether a throttled CPU is overloaded */
		curr->eff_util = max(curr->util + curr->hard_util, uc_min);

		/* Clamp the utilization to the minimum performance threshold */
		if (curr->util < uc_min)
			curr->util = uc_min;

		/* Relative util without thermal pressure: throttled CPUs get no higher P-states */
		curr->util = curr->util * SCHED_CAPACITY_SCALE / curr->cap_no_therm;

		if (best == curr ||
		    cass_cpu_better(curr, best, p_util, this_cpu, prev_cpu, sync, small)) {
			best = curr;
			cidx ^= 1;
		}
	}

	return best->cpu;
}

static bool cass_fork_little(struct task_struct *p)
{
	unsigned long util = cass_task_util(p);
	struct cpumask little_only;

	return cass_light(p, util) &&
	       cpumask_and(&little_only, p->cpus_ptr, &cass_little_mask) &&
	       cass_room(&little_only, p, util);
}

static void cass_select_task_rq_fair(void *unused, struct task_struct *p,
				     int prev_cpu, int sd_flag, int wake_flags,
				     int *new_cpu)
{
	bool sync;

	if (!READ_ONCE(enable))
		return;

	/* Don't balance on exec since we don't know what @p will look like */
	if (sd_flag & SD_BALANCE_EXEC) {
		*new_cpu = prev_cpu;
		return;
	}

	if ((wake_flags & WF_CURRENT_CPU) ||
	    unlikely(!cpumask_intersects(p->cpus_ptr, cpu_active_mask)))
		return;

	/* Light unboosted background wakeups stay with energy aware placement while it runs */
	if ((wake_flags & WF_TTWU) && sched_energy_enabled() &&
	    !READ_ONCE(this_rq()->rd->overutilized) &&
	    cass_task_util(p) < READ_ONCE(eas_gate) &&
	    !uclamp_eff_value(p, UCLAMP_MIN) && !cass_foreground(p))
		return;

	/*
	 * A fork inside a stream of work is placed the kernel's way, which
	 * spreads it to the idlest cluster. A light child stays with CASS
	 * while a little CPU has room, so shell polls don't wake a big core.
	 */
	if ((sd_flag & SD_BALANCE_FORK) && cass_sustained() && !cass_fork_little(p))
		return;

	sync = (wake_flags & WF_SYNC) && !(current->flags & PF_EXITING);
	*new_cpu = cass_best_cpu(p, prev_cpu, sync, cass_task_util(p), false);
}

/*
 * The RT class pushes a task off a CPU running higher priority RT work to the
 * lowest priority CPU it finds, by default the first or the task's own one in
 * the mask, which is often a big core. Take a little CPU from those targets:
 * the task's own, an idle one, or one running only background work, and the
 * prime only when nothing else is in the mask.
 */
static void cass_find_lowest_rq(void *unused, struct task_struct *sched_ctx,
				struct task_struct *exec_ctx, struct cpumask *lowest_mask,
				int ret, int *lowest_cpu)
{
	/*
	 * 7.3 proxy execution: find_lock_lowest_rq() passes no exec_ctx when it
	 * pushes a task that is not running (find_lowest_rq() checks for that
	 * itself). Fall back to the task being placed; reading task_cpu() of a
	 * NULL exec_ctx oopsed in push_rt_tasks() with the rq lock held, and the
	 * phone froze.
	 */
	struct task_struct *p = exec_ctx ?: sched_ctx;
	int prime = READ_ONCE(cass_prime), this_cpu;
	int cpu, pick = -1, other = -1;

	if (!p)
		return;
	this_cpu = task_cpu(p);

	if (!ret || !lowest_mask || !READ_ONCE(rt_little) || !READ_ONCE(rt_mode) ||
	    cpumask_empty(&cass_little_mask) ||
	    uclamp_eff_value(p, UCLAMP_MIN) >
	    arch_scale_cpu_capacity(cpumask_first(&cass_little_mask)))
		return;

	if (cpumask_test_cpu(this_cpu, lowest_mask) &&
	    cpumask_test_cpu(this_cpu, &cass_little_mask)) {
		*lowest_cpu = this_cpu;
		return;
	}

	for_each_cpu_and(cpu, lowest_mask, cpu_active_mask) {
		if (cpumask_test_cpu(cpu, &cass_little_mask)) {
			if (available_idle_cpu(cpu)) {
				*lowest_cpu = cpu;
				return;
			}
			/* A busy little CPU only when it runs background work, never the app's threads */
			if (pick < 0 && cass_rt_bg_cpu(cpu))
				pick = cpu;
		} else if (cpu != prime && other < 0) {
			other = cpu;
		}
	}

	if (pick >= 0)
		*lowest_cpu = pick;
	else if (READ_ONCE(prime_last) && other >= 0 && cpumask_test_cpu(prime, lowest_mask))
		*lowest_cpu = other;
}

/*
 * A big CPU about to run something of lower priority pulls a waiting RT task
 * from an overloaded CPU. With rt_pull_big off, it leaves RT tasks waiting on
 * little CPUs to them, so surfaceflinger and the composer don't wake the big
 * cluster; RT work overloading a big CPU is still pulled. Off by default: a
 * Settings scroll drew 70-160 mA less with the same jank and frame times.
 */
static void cass_balance_rt(void *unused, struct rq *rq, struct task_struct *p, int *done)
{
	int cpu;

	if (READ_ONCE(rt_pull_big) || cpumask_empty(&cass_little_mask) ||
	    cpumask_test_cpu(cpu_of(rq), &cass_little_mask))
		return;

	for_each_cpu(cpu, rq->rd->rto_mask)
		if (!cpumask_test_cpu(cpu, &cass_little_mask))
			return;

	*done = 1;
}

static void cass_select_task_rq_rt(void *unused, struct task_struct *p,
				   int prev_cpu, int sd_flag, int wake_flags,
				   int *new_cpu)
{
	bool sync;

	if (!READ_ONCE(rt_mode))
		return;

	/* Only wakeups and forks pick a CPU; RT tasks have no PELT util of their own */
	if (!(wake_flags & (WF_TTWU | WF_FORK)) ||
	    unlikely(!cpumask_intersects(p->cpus_ptr, cpu_active_mask)))
		return;

	sync = (wake_flags & WF_SYNC) && !(current->flags & PF_EXITING);
	*new_cpu = cass_best_cpu(p, prev_cpu, sync, 0, true);
}

/*
 * The load balancer leaves light work on the little CPUs while they have room,
 * and pulls to the prime CPU only work that needs it.
 */
static void cass_can_migrate_task(void *unused, struct task_struct *p, int dst_cpu,
				  int *can_migrate)
{
	struct cpumask mask;
	unsigned long util;

	if (!*can_migrate || !READ_ONCE(enable) || rt_task(p) ||
	    cpumask_test_cpu(dst_cpu, &cass_little_mask))
		return;

	util = cass_task_util(p);
	if (cpumask_test_cpu(task_cpu(p), &cass_little_mask) && cass_light(p, util) &&
	    cpumask_and(&mask, p->cpus_ptr, &cass_little_mask) && cass_room(&mask, p, 0)) {
		*can_migrate = 0;
		return;
	}

	if (dst_cpu == READ_ONCE(cass_prime) && cass_skip_prime(p, util, p->cpus_ptr, &mask))
		*can_migrate = 0;
}

/* PELT forgets the work of ended tasks, so a cluster's busy share keeps a floor under the clock */
static void cass_cpu_util_cfs_boost(void *unused, int cpu, unsigned long *ret)
{
	u64 win = (u64)READ_ONCE(busy_window_ms) * NSEC_PER_MSEC;
	struct cfs_rq *cfs_rq = &cpu_rq(cpu)->cfs;
	struct cpufreq_policy *policy;
	unsigned long util, cap = arch_scale_cpu_capacity(cpu);
	u64 now, busy = 0, last, before;
	int i;

	if (!win)
		return;

	policy = cpufreq_cpu_get_raw(cpu);
	if (!policy)
		return;

	/* The kernel's own value first, as cpu_util(cpu, NULL, -1, 1) gives it */
	util = max(READ_ONCE(cfs_rq->avg.util_avg), READ_ONCE(cfs_rq->avg.runnable_avg));
	if (sched_feat(UTIL_EST))
		util = max_t(unsigned long, util, READ_ONCE(cfs_rq->avg.util_est));
	util = min(util, cap);

	now = sched_clock();
	for_each_cpu(i, policy->related_cpus) {
		cass_busy_windows(i, now, win, &last, &before);
		busy += last;
	}
	busy = min(busy, win);

	/* Busy share times the capacity at the current clock = the work the cluster did */
	busy = div64_u64(busy * cap * per_cpu(arch_freq_scale, cpu), win * SCHED_CAPACITY_SCALE);
	*ret = max_t(unsigned long, util, min_t(unsigned long, busy, cap));
}

static void cass_post_init_entity_util_avg(void *unused, struct sched_entity *se)
{
	int max = READ_ONCE(newborn_util_max);

	if (max < 0 || !entity_is_task(se) || se->avg.util_avg <= max)
		return;

	/* During a launch the app on screen starts its threads as usual */
	if (cass_launch_boost() && task_group(task_of(se))->latency_sensitive)
		return;

	/*
	 * Inside a stream of work the child keeps the kernel's estimate, but
	 * no more than counts as light for the little CPUs: the estimate is
	 * a share of its CPU's load, not its own, and above the light line a
	 * short-lived helper like cat was pulled to a big core at once.
	 */
	if (cass_sustained()) {
		unsigned int pct = READ_ONCE(active_fg_pct);
		unsigned long light;

		if (!READ_ONCE(active_little) || !pct || cpumask_empty(&cass_little_mask))
			return;
		light = arch_scale_cpu_capacity(cpumask_first(&cass_little_mask)) * pct / 100;
		if (!light || se->avg.util_avg < light)
			return;
		max = light - 1;
	}

	se->avg.util_avg = max;
	se->avg.runnable_avg = max;
}

/*
 * The QTI perf HAL sets WALT's sched_boost on touches, launches and screen on,
 * and logged a failure for each one since 6.18 has no WALT. Take the value so
 * its boosts go through; CASS doesn't act on it, the HAL's clock floors and
 * uclamp boosts still do the boosting, and the big cores aren't forced on.
 */
static int sched_boost;
static int sched_boost_min = -3;
static int sched_boost_max = 3;

static const struct ctl_table cass_sched_boost_table[] = {
	{
		.procname	= "sched_boost",
		.data		= &sched_boost,
		.maxlen		= sizeof(int),
		.mode		= 0644,
		.proc_handler	= proc_dointvec_minmax,
		.extra1		= &sched_boost_min,
		.extra2		= &sched_boost_max,
	},
};

/*
 * Screen state from the panel: with the screen off, light work stays on the
 * little CPUs and the big clusters get a clock cap, so background work and
 * idle wakeups don't run up the big cores.
 */
static struct freq_qos_request cass_big_qos, cass_prime_qos;
static bool cass_big_qos_on, cass_prime_qos_on;
static void *cass_panel_cookie;
static int cass_panel_tries;

static void cass_caps_update(struct work_struct *work)
{
	bool off = READ_ONCE(cass_screen_off);
	unsigned int big = READ_ONCE(screen_off_big_khz);
	unsigned int prime = READ_ONCE(screen_off_prime_khz);

	if (cass_big_qos_on)
		freq_qos_update_request(&cass_big_qos,
					off && big ? big : FREQ_QOS_MAX_DEFAULT_VALUE);
	if (cass_prime_qos_on)
		freq_qos_update_request(&cass_prime_qos,
					off && prime ? prime : FREQ_QOS_MAX_DEFAULT_VALUE);
}
static DECLARE_WORK(cass_caps_work, cass_caps_update);

static void cass_panel_event(enum panel_event_notifier_tag tag,
			     struct panel_event_notification *notification, void *data)
{
	bool off;

	if (!notification)
		return;

	switch (notification->notif_type) {
	case DRM_PANEL_EVENT_UNBLANK:
		/* Lift the limits as early as the panel tells */
		off = false;
		break;
	case DRM_PANEL_EVENT_BLANK:
	case DRM_PANEL_EVENT_BLANK_LP:
		if (notification->notif_data.early_trigger)
			return;
		off = true;
		break;
	default:
		return;
	}

	if (READ_ONCE(cass_screen_off) == off)
		return;
	WRITE_ONCE(cass_screen_off, off);
	/* let teo stop the tick more readily while the screen is off */
	if (IS_BUILTIN(CONFIG_CPU_IDLE_GOV_TEO))
		teo_set_screen_off(off);
	schedule_work(&cass_caps_work);
}

static void cass_add_cap(struct freq_qos_request *req, bool *on, int cpu)
{
	struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);

	if (!policy)
		return;
	if (freq_qos_add_request(&policy->constraints, req, FREQ_QOS_MAX,
				 FREQ_QOS_MAX_DEFAULT_VALUE) >= 0)
		*on = true;
	cpufreq_cpu_put(policy);
}

static void cass_panel_find(struct work_struct *work);
static DECLARE_DELAYED_WORK(cass_panel_work, cass_panel_find);

static void cass_panel_find(struct work_struct *work)
{
	unsigned long cap, min_cap = ULONG_MAX, max_cap = 0;
	int cpu, big_cpu = -1, prime_cpu = -1;
	struct device_node *np, *pnode;
	struct drm_panel *panel;
	void *cookie;

	np = of_find_node_by_path("/soc/qcom,dsi-display-primary");
	pnode = np ? of_parse_phandle(np, "qcom,dsi-default-panel", 0) : NULL;
	of_node_put(np);
	if (!pnode) {
		pr_info("sched_cass: no primary panel, not following the screen\n");
		return;
	}
	panel = of_drm_find_panel(pnode);
	of_node_put(pnode);
	if (IS_ERR(panel)) {
		if (++cass_panel_tries < 60)
			schedule_delayed_work(&cass_panel_work, 2 * HZ);
		return;
	}

	for_each_possible_cpu(cpu) {
		cap = arch_scale_cpu_capacity(cpu);
		min_cap = min(min_cap, cap);
		max_cap = max(max_cap, cap);
	}
	for_each_possible_cpu(cpu) {
		cap = arch_scale_cpu_capacity(cpu);
		if (cap == max_cap && prime_cpu < 0)
			prime_cpu = cpu;
		else if (cap != max_cap && cap != min_cap && big_cpu < 0)
			big_cpu = cpu;
	}
	if (big_cpu >= 0)
		cass_add_cap(&cass_big_qos, &cass_big_qos_on, big_cpu);
	if (prime_cpu >= 0 && max_cap != min_cap)
		cass_add_cap(&cass_prime_qos, &cass_prime_qos_on, prime_cpu);

	cookie = panel_event_notifier_register(PANEL_EVENT_NOTIFICATION_PRIMARY,
					       PANEL_EVENT_NOTIFIER_CLIENT_SCHED,
					       panel, cass_panel_event, NULL);
	if (IS_ERR(cookie)) {
		pr_warn("sched_cass: panel notifier failed: %ld\n", PTR_ERR(cookie));
		return;
	}
	cass_panel_cookie = cookie;
	pr_info("sched_cass: following the screen, little CPUs %*pbl\n",
		cpumask_pr_args(&cass_little_mask));
}

/*
 * The little and prime CPUs, set before any hook is registered: until then
 * the little mask is empty, and a wakeup that read a capacity from it would
 * read past the CPUs.
 */
static void __init cass_cpus_init(void)
{
	unsigned long cap, min_cap = ULONG_MAX, max_cap = 0;
	int cpu;

	for_each_possible_cpu(cpu) {
		cap = arch_scale_cpu_capacity(cpu);
		min_cap = min(min_cap, cap);
		max_cap = max(max_cap, cap);
	}
	if (min_cap == max_cap)
		return;

	for_each_possible_cpu(cpu)
		if (arch_scale_cpu_capacity(cpu) == min_cap)
			cpumask_set_cpu(cpu, &cass_little_mask);

	/* The prime is the single fastest CPU, the last one */
	cpu = nr_cpu_ids - 1;
	if (cpu > 0 && arch_scale_cpu_capacity(cpu) == max_cap &&
	    arch_scale_cpu_capacity(cpu - 1) < max_cap)
		cass_prime = cpu;
}

static int __init sched_cass_init(void)
{
	int ret;

	cass_cpus_init();

	if (!register_sysctl("kernel", cass_sched_boost_table))
		pr_warn("sched_cass: no /proc/sys/kernel/sched_boost\n");

	ret = register_trace_android_rvh_select_task_rq_fair(cass_select_task_rq_fair, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_rvh_select_task_rq_rt(cass_select_task_rq_rt, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_rvh_sched_balance_rt(cass_balance_rt, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_rvh_find_lowest_rq(cass_find_lowest_rq, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_rvh_can_migrate_task(cass_can_migrate_task, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_rvh_cpu_util_cfs_boost(cass_cpu_util_cfs_boost, NULL);
	if (ret)
		return ret;

	ret = register_trace_sched_switch(cass_sched_switch, NULL);
	if (ret)
		return ret;

	ret = register_trace_android_rvh_post_init_entity_util_avg(cass_post_init_entity_util_avg,
								   NULL);
	if (ret)
		return ret;

	schedule_delayed_work(&cass_panel_work, 0);
	return 0;
}
module_init(sched_cass_init);

MODULE_DESCRIPTION("Capacity Aware Superset Scheduler task placement");
MODULE_LICENSE("GPL");
