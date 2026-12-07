// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Vinicius Sebold <vinisebold@gmail.com>
 */
/*
 * metis - TurboSched VIP + frame-aware vload for the redwood 6.18.63 kernel
 * Userspace protocol: HyperOS 4.0.29.
 *
 * Phases 0 + 1 + 2 (ADPF-safe approach):
 *   - /dev/metis and /dev/metis_link (misc, 0666): ioctl dispatched by _IOC_NR with type 0, 'U' or 'T'.
 *       0 / 3 {tid,...} : UI frame start / end (frame token)
 *       1 / 4 {tid,...} : RenderThread frame start / end
 *       7 {tid,sec}     : task boost (camera/codec): sec=0x7fffffff start, 0 end
 *       8 / 10 {tid,ms} : dynamic VIP (10 = async binder link)
 *       9 / 11          : remove VIP (11: the current thread)
 *   - Fixed tables protected by raw_spinlock_t (safe under rq->lock in the vendor hooks).
 *   - android_rvh_uclamp_eff_get: applies the VIP / vload floor at enqueue/wakeup WITHOUT calling
 *     sched_setattr (no conflict with the PowerHAL ADPF; honors uc_req and uc_max; if ADPF or
 *     userspace requested a higher uclamp.min, the higher value is kept).
 *   - android_vh_map_util_freq: raises the schedutil frequency floor when a UI/RT frame running
 *     on the CPU exceeds 50%/75%/90% of the budget (8.33 ms @ 120 Hz), with a watchdog.
 */
#include <linux/atomic.h>
#include <linux/cgroup.h>
#include <linux/cpufreq.h>
#include <linux/cpumask.h>
#include <linux/cred.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernfs.h>
#include <linux/ktime.h>
#include <linux/math.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/percpu.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <trace/events/sched.h>
#include <trace/hooks/sched.h>
#include <uapi/linux/sched.h>
#include <uapi/linux/sched/types.h>

#define METIS_MAX_MS		15000
#define METIS_DEFAULT_MS	30
#define METIS_GC_MS		5000
#define METIS_VIP_SLOTS		256
#define METIS_FRAME_SLOTS	64

#define METIS_FRAME_UI		0
#define METIS_FRAME_RT		1

static unsigned int vip_uclamp_min = 512;	/* ~A78 at mid range; > 397 moves it off the A55s */
module_param(vip_uclamp_min, uint, 0660);
static bool vip_enable = true;
module_param(vip_enable, bool, 0660);
static bool vip_rvh_enable = true;
module_param(vip_rvh_enable, bool, 0660);
static unsigned int vip_max_entries = METIS_VIP_SLOTS;
module_param(vip_max_entries, uint, 0660);

/* Per-frame vload parameters: off by default until A/B testing is done */
static bool frame_vload_enable;
module_param(frame_vload_enable, bool, 0660);
static unsigned int frame_budget_ns = 8333333;	/* 120 Hz = 8.33 ms */
module_param(frame_budget_ns, uint, 0660);
static unsigned int frame_watchdog_ns = 25000000; /* 25 ms watchdog for a token with no end ioctl */
module_param(frame_watchdog_ns, uint, 0660);
static unsigned int vload_lvl1 = 512;		/* >= 50% of the budget */
module_param(vload_lvl1, uint, 0660);
static unsigned int vload_lvl2 = 700;		/* >= 75% of the budget */
module_param(vload_lvl2, uint, 0660);
static unsigned int vload_lvl3 = 896;		/* >= 90% of the budget */
module_param(vload_lvl3, uint, 0660);

struct vip_slot {
	pid_t tid;
	unsigned long expires;	/* jiffies; ignorado se persistent */
	bool persistent;
	bool active;
};

struct frame_slot {
	pid_t tid;
	u64 start_ns;
	u8 kind;
	bool active;
};

struct metis_cpu_frame {
	pid_t tid;
	u64 start_ns;
};

static DEFINE_RAW_SPINLOCK(metis_lock);
static struct vip_slot vip_slots[METIS_VIP_SLOTS];
static struct frame_slot frame_slots[METIS_FRAME_SLOTS];
static DEFINE_PER_CPU(struct metis_cpu_frame, cpu_frame);

static atomic_t vip_active_cnt = ATOMIC_INIT(0);
static atomic_t frame_active_cnt = ATOMIC_INIT(0);

static void metis_gc_fn(struct work_struct *w);
static DECLARE_DELAYED_WORK(metis_gc_work, metis_gc_fn);
static bool metis_unloading;

static atomic64_t st_ioctl[32];
static atomic64_t st_vip_add, st_vip_denied, st_vip_expired;
static atomic64_t st_frame_start, st_frame_end, st_frame_wdog;
static atomic64_t st_rvh_vip, st_rvh_frame, st_freq_boost;

int metis_vip_add(pid_t tid, unsigned int ms);
int metis_parse_viptask(const char *val);

#define METIS_UCLAMP_BUCKET_DELTA DIV_ROUND_CLOSEST(SCHED_CAPACITY_SCALE, UCLAMP_BUCKETS)

static inline unsigned int metis_uclamp_bucket_id(unsigned int clamp_value)
{
	return min_t(unsigned int, clamp_value / METIS_UCLAMP_BUCKET_DELTA, UCLAMP_BUCKETS - 1);
}

static inline void metis_uclamp_se_set(struct uclamp_se *uc_se, unsigned int value)
{
	uc_se->value = value;
	uc_se->bucket_id = metis_uclamp_bucket_id(value);
	uc_se->active = 0;
	uc_se->user_defined = 0;
}

static unsigned int compute_vload_locked_time(u64 elapsed_ns)
{
	u64 budget = max_t(u64, READ_ONCE(frame_budget_ns), 1000000ULL);
	u64 wdog = max_t(u64, READ_ONCE(frame_watchdog_ns), budget * 2);

	if (elapsed_ns > wdog)
		return 0;
	if (elapsed_ns >= (budget * 9) / 10)
		return min_t(unsigned int, READ_ONCE(vload_lvl3), SCHED_CAPACITY_SCALE);
	if (elapsed_ns >= (budget * 3) / 4)
		return min_t(unsigned int, READ_ONCE(vload_lvl2), SCHED_CAPACITY_SCALE);
	if (elapsed_ns >= budget / 2)
		return min_t(unsigned int, READ_ONCE(vload_lvl1), SCHED_CAPACITY_SCALE);
	return 0;
}

static bool caller_may_target(struct task_struct *p)
{
	kuid_t me = current_euid();

	if (uid_eq(me, GLOBAL_ROOT_UID) || __kuid_val(me) == 1000)
		return true;
	return uid_eq(task_uid(p), current_uid()) || same_thread_group(p, current);
}

static struct task_struct *get_task_by_tid(pid_t tid)
{
	struct task_struct *p;

	rcu_read_lock();
	p = pid_task(find_vpid(tid), PIDTYPE_PID);
	if (p)
		get_task_struct(p);
	rcu_read_unlock();
	return p;
}

static void schedule_gc_unlocked(void)
{
	if (!READ_ONCE(metis_unloading) &&
	    (atomic_read(&vip_active_cnt) > 0 || atomic_read(&frame_active_cnt) > 0))
		mod_delayed_work(system_wq, &metis_gc_work, msecs_to_jiffies(METIS_GC_MS));
}

static void metis_gc_fn(struct work_struct *w)
{
	unsigned long flags, now_j = jiffies;
	u64 now_ns = ktime_get_mono_fast_ns();
	u64 wdog = READ_ONCE(frame_watchdog_ns);
	int i;

	raw_spin_lock_irqsave(&metis_lock, flags);
	for (i = 0; i < METIS_VIP_SLOTS; i++) {
		if (!vip_slots[i].active || vip_slots[i].persistent)
			continue;
		if (time_after_eq(now_j, vip_slots[i].expires)) {
			vip_slots[i].active = false;
			atomic_dec(&vip_active_cnt);
			atomic64_inc(&st_vip_expired);
		}
	}
	for (i = 0; i < METIS_FRAME_SLOTS; i++) {
		if (!frame_slots[i].active)
			continue;
		if (now_ns > frame_slots[i].start_ns &&
		    (now_ns - frame_slots[i].start_ns) > wdog) {
			frame_slots[i].active = false;
			atomic_dec(&frame_active_cnt);
			atomic64_inc(&st_frame_wdog);
		}
	}
	raw_spin_unlock_irqrestore(&metis_lock, flags);

	schedule_gc_unlocked();
}

/* ms == 0 => METIS_DEFAULT_MS; persistent ignora ms. */
static int vip_add(pid_t tid, unsigned int ms, bool persistent, bool check_caller)
{
	struct task_struct *p;
	pid_t ktid;
	unsigned int limit = min_t(unsigned int, READ_ONCE(vip_max_entries), METIS_VIP_SLOTS);
	unsigned long flags, exp;
	int i, free_idx = -1, active = 0;

	if (!READ_ONCE(vip_enable) || tid <= 0)
		return 0;
	p = get_task_by_tid(tid);
	if (!p)
		return 0;	/* task already exited: not an error for userspace */
	if (check_caller && !caller_may_target(p)) {
		atomic64_inc(&st_vip_denied);
		put_task_struct(p);
		return 0;
	}
	ktid = p->pid;
	put_task_struct(p);

	if (ms == 0)
		ms = METIS_DEFAULT_MS;
	ms = min_t(unsigned int, ms, METIS_MAX_MS);
	exp = jiffies + msecs_to_jiffies(ms);

	raw_spin_lock_irqsave(&metis_lock, flags);
	for (i = 0; i < METIS_VIP_SLOTS; i++) {
		if (vip_slots[i].active) {
			if (!vip_slots[i].persistent && time_after_eq(jiffies, vip_slots[i].expires)) {
				vip_slots[i].active = false;
				atomic_dec(&vip_active_cnt);
				atomic64_inc(&st_vip_expired);
				if (free_idx < 0)
					free_idx = i;
				continue;
			}
			active++;
			if (vip_slots[i].tid == ktid) {
				if (persistent)
					vip_slots[i].persistent = true;
				else if (time_after(exp, vip_slots[i].expires))
					vip_slots[i].expires = exp;
				raw_spin_unlock_irqrestore(&metis_lock, flags);
				schedule_gc_unlocked();
				return 0;
			}
		} else if (free_idx < 0) {
			free_idx = i;
		}
	}
	if (free_idx < 0 || active >= limit) {
		raw_spin_unlock_irqrestore(&metis_lock, flags);
		return -ENOSPC;
	}
	vip_slots[free_idx].tid = ktid;
	vip_slots[free_idx].expires = exp;
	vip_slots[free_idx].persistent = persistent;
	vip_slots[free_idx].active = true;
	atomic_inc(&vip_active_cnt);
	atomic64_inc(&st_vip_add);
	raw_spin_unlock_irqrestore(&metis_lock, flags);

	schedule_gc_unlocked();
	return 0;
}

static void vip_del(pid_t tid, bool check_caller)
{
	struct task_struct *p;
	pid_t ktid = tid;
	unsigned long flags;
	int i;

	if (tid <= 0)
		return;
	p = get_task_by_tid(tid);
	if (p) {
		if (check_caller && !caller_may_target(p)) {
			put_task_struct(p);
			return;
		}
		ktid = p->pid;
		put_task_struct(p);
	} else if (check_caller) {
		return;
	}

	raw_spin_lock_irqsave(&metis_lock, flags);
	for (i = 0; i < METIS_VIP_SLOTS; i++) {
		if (!vip_slots[i].active || vip_slots[i].tid != ktid)
			continue;
		if (vip_slots[i].persistent)
			break;
		vip_slots[i].active = false;
		atomic_dec(&vip_active_cnt);
		break;
	}
	raw_spin_unlock_irqrestore(&metis_lock, flags);
}

static void frame_token_event(pid_t tid, u8 kind, bool start)
{
	pid_t ktid;
	u64 now_ns = ktime_get_mono_fast_ns();
	u64 wdog = READ_ONCE(frame_watchdog_ns);
	unsigned long flags;
	int i, free_idx = -1;

	if (tid <= 0 || tid == current->pid) {
		ktid = current->pid;
	} else {
		struct task_struct *p = get_task_by_tid(tid);

		if (!p)
			return;
		if (!caller_may_target(p)) {
			put_task_struct(p);
			return;
		}
		ktid = p->pid;
		put_task_struct(p);
	}

	raw_spin_lock_irqsave(&metis_lock, flags);
	for (i = 0; i < METIS_FRAME_SLOTS; i++) {
		if (!frame_slots[i].active) {
			if (free_idx < 0)
				free_idx = i;
			continue;
		}
		if (now_ns > frame_slots[i].start_ns &&
		    (now_ns - frame_slots[i].start_ns) > wdog) {
			frame_slots[i].active = false;
			atomic_dec(&frame_active_cnt);
			atomic64_inc(&st_frame_wdog);
			if (free_idx < 0)
				free_idx = i;
			continue;
		}
		if (frame_slots[i].tid == ktid && frame_slots[i].kind == kind) {
			if (start) {
				frame_slots[i].start_ns = now_ns;
				atomic64_inc(&st_frame_start);
			} else {
				frame_slots[i].active = false;
				atomic_dec(&frame_active_cnt);
				atomic64_inc(&st_frame_end);
			}
			goto sync_pcpu;
		}
	}
	if (start && free_idx >= 0) {
		frame_slots[free_idx].tid = ktid;
		frame_slots[free_idx].start_ns = now_ns;
		frame_slots[free_idx].kind = kind;
		frame_slots[free_idx].active = true;
		atomic_inc(&frame_active_cnt);
		atomic64_inc(&st_frame_start);
	}
sync_pcpu:
	raw_spin_unlock_irqrestore(&metis_lock, flags);

	if (ktid == current->pid) {
		preempt_disable();
		if (start) {
			this_cpu_write(cpu_frame.tid, ktid);
			this_cpu_write(cpu_frame.start_ns, now_ns);
		} else if (this_cpu_read(cpu_frame.tid) == ktid) {
			this_cpu_write(cpu_frame.tid, 0);
			this_cpu_write(cpu_frame.start_ns, 0);
		}
		preempt_enable();
	}
	if (start)
		schedule_gc_unlocked();
}

static bool task_is_background_cgroup(struct task_struct *p)
{
	bool bg = false;

#ifdef CONFIG_CGROUPS
	struct css_set *cset;
	struct cgroup_subsys_state *css;

	rcu_read_lock();
	cset = rcu_dereference(p->cgroups);
	if (cset) {
		css = cset->subsys[cpuset_cgrp_id];
		if (css && css->cgroup && css->cgroup->kn && css->cgroup->kn->name) {
			const char *cname = css->cgroup->kn->name;

			if (!strcmp(cname, "background") ||
			    !strcmp(cname, "system-background"))
				bg = true;
		}
	}
	rcu_read_unlock();
#endif
	return bg;
}

static void metis_uclamp_eff_get(void *unused, struct task_struct *p,
				 enum uclamp_id clamp_id,
				 struct uclamp_se *uclamp_max,
				 struct uclamp_se *uclamp_eff, int *ret)
{
	bool do_vip = READ_ONCE(vip_enable) && READ_ONCE(vip_rvh_enable) &&
		      atomic_read(&vip_active_cnt) > 0;
	bool do_frame = READ_ONCE(frame_vload_enable) &&
			atomic_read(&frame_active_cnt) > 0;
	unsigned int vip_boost = 0, frame_boost = 0, boost = 0;
	unsigned int req_min, val;
	unsigned long flags, now_j;
	u64 now_ns = 0, wdog;
	pid_t ktid;
	int i;

	if (clamp_id != UCLAMP_MIN || (!do_vip && !do_frame) || !p)
		return;
	if (task_is_background_cgroup(p))
		return;

	ktid = p->pid;
	now_j = jiffies;
	if (do_frame)
		now_ns = ktime_get_mono_fast_ns();
	wdog = READ_ONCE(frame_watchdog_ns);

	raw_spin_lock_irqsave(&metis_lock, flags);
	if (do_vip) {
		for (i = 0; i < METIS_VIP_SLOTS; i++) {
			if (!vip_slots[i].active || vip_slots[i].tid != ktid)
				continue;
			if (!vip_slots[i].persistent && time_after_eq(now_j, vip_slots[i].expires)) {
				vip_slots[i].active = false;
				atomic_dec(&vip_active_cnt);
				atomic64_inc(&st_vip_expired);
				break;
			}
			vip_boost = min_t(unsigned int, READ_ONCE(vip_uclamp_min), SCHED_CAPACITY_SCALE);
			break;
		}
	}
	if (do_frame) {
		for (i = 0; i < METIS_FRAME_SLOTS; i++) {
			u64 elapsed;

			if (!frame_slots[i].active || frame_slots[i].tid != ktid)
				continue;
			if (now_ns > frame_slots[i].start_ns)
				elapsed = now_ns - frame_slots[i].start_ns;
			else
				elapsed = 0;
			if (elapsed > wdog) {
				frame_slots[i].active = false;
				atomic_dec(&frame_active_cnt);
				atomic64_inc(&st_frame_wdog);
				break;
			}
			frame_boost = max(frame_boost, compute_vload_locked_time(elapsed));
		}
	}
	raw_spin_unlock_irqrestore(&metis_lock, flags);

	boost = max(vip_boost, frame_boost);
	if (!boost)
		return;

	req_min = p->uclamp_req[UCLAMP_MIN].value;
	val = min_t(unsigned int, boost, uclamp_max->value);
	if (val <= req_min)
		return;

	metis_uclamp_se_set(uclamp_eff, val);
	*ret = 1;
	if (frame_boost >= vip_boost && frame_boost > 0)
		atomic64_inc(&st_rvh_frame);
	else
		atomic64_inc(&st_rvh_vip);
}

static void metis_sched_switch(void *unused, bool preempt,
			       struct task_struct *prev,
			       struct task_struct *next,
			       unsigned int prev_state)
{
	u64 found_start = 0, now_ns, wdog;
	pid_t ktid;
	unsigned long flags;
	int i;

	if (!READ_ONCE(frame_vload_enable) || atomic_read(&frame_active_cnt) <= 0) {
		if (this_cpu_read(cpu_frame.tid) != 0) {
			this_cpu_write(cpu_frame.tid, 0);
			this_cpu_write(cpu_frame.start_ns, 0);
		}
		return;
	}

	ktid = next->pid;
	now_ns = ktime_get_mono_fast_ns();
	wdog = READ_ONCE(frame_watchdog_ns);

	raw_spin_lock_irqsave(&metis_lock, flags);
	for (i = 0; i < METIS_FRAME_SLOTS; i++) {
		if (!frame_slots[i].active || frame_slots[i].tid != ktid)
			continue;
		if (now_ns > frame_slots[i].start_ns &&
		    (now_ns - frame_slots[i].start_ns) > wdog) {
			frame_slots[i].active = false;
			atomic_dec(&frame_active_cnt);
			atomic64_inc(&st_frame_wdog);
			continue;
		}
		found_start = frame_slots[i].start_ns;
		break;
	}
	raw_spin_unlock_irqrestore(&metis_lock, flags);

	this_cpu_write(cpu_frame.tid, found_start ? ktid : 0);
	this_cpu_write(cpu_frame.start_ns, found_start);
}

static void metis_map_util_freq(void *unused, unsigned long util,
				unsigned long freq, unsigned long cap,
				unsigned long *next_freq,
				struct cpufreq_policy *policy,
				bool *need_freq_update)
{
	u64 now_ns;
	unsigned int max_boost = 0;
	unsigned long boost_freq;
	int cpu;

	if (!READ_ONCE(frame_vload_enable) || atomic_read(&frame_active_cnt) <= 0 ||
	    !cap || !policy || !next_freq)
		return;

	now_ns = ktime_get_mono_fast_ns();
	for_each_cpu(cpu, policy->cpus) {
		struct metis_cpu_frame cf = per_cpu(cpu_frame, cpu);
		u64 elapsed;
		unsigned int b;

		if (!cf.tid || !cf.start_ns || now_ns <= cf.start_ns)
			continue;
		elapsed = now_ns - cf.start_ns;
		b = compute_vload_locked_time(elapsed);
		if (b > max_boost)
			max_boost = b;
	}

	if (!max_boost || max_boost <= util)
		return;

	boost_freq = freq * min_t(unsigned long, max_boost, cap) / cap;
	if (boost_freq > *next_freq) {
		*next_freq = boost_freq;
		if (need_freq_update)
			*need_freq_update = true;
		atomic64_inc(&st_freq_boost);
	}
}

/* Used by migt.ko (mi_viptask in /sys/module/migt). */
int metis_vip_add(pid_t tid, unsigned int ms)
{
	return vip_add(tid, ms, false, false);
}
EXPORT_SYMBOL_GPL(metis_vip_add);

/* "tid[:tid...]-ms" (like the 5.4 migt mi_viptask: up to 5 tids). */
int metis_parse_viptask(const char *val)
{
	char buf[96], *dash, *s, *tok;
	pid_t tids[5];
	unsigned int ms = 0, n = 0, i;

	strscpy(buf, val, sizeof(buf));
	strim(buf);
	dash = strrchr(buf, '-');
	if (dash) {
		*dash = '\0';
		if (kstrtouint(dash + 1, 10, &ms))
			return -EINVAL;
	}
	s = buf;
	while ((tok = strsep(&s, ":")) != NULL) {
		int t;

		if (!*tok)
			continue;
		if (n >= ARRAY_SIZE(tids) || kstrtoint(tok, 10, &t))
			return -EINVAL;
		tids[n++] = t;
	}
	for (i = 0; i < n; i++)
		vip_add(tids[i], ms, false, false);	/* params: only system_server/init write these (sysfs_migt) */
	return 0;
}
EXPORT_SYMBOL_GPL(metis_parse_viptask);

/* ------------------------------------------------------------------ parameters */
#define METIS_STR_LEN 128

struct metis_strparam {
	char val[METIS_STR_LEN];
	int (*apply)(const char *v);
};

static int strparam_set(const char *val, const struct kernel_param *kp)
{
	struct metis_strparam *sp = kp->arg;
	int ret = 0;

	if (sp->apply)
		ret = sp->apply(val);
	strscpy(sp->val, val, sizeof(sp->val));
	strim(sp->val);
	return ret < 0 ? ret : 0;
}

static int strparam_get(char *buf, const struct kernel_param *kp)
{
	struct metis_strparam *sp = kp->arg;

	return sysfs_emit(buf, "%s\n", sp->val);
}

static const struct kernel_param_ops strparam_ops = {
	.set = strparam_set,
	.get = strparam_get,
};

static int apply_persist_vip(const char *v)
{
	int tid;

	if (kstrtoint(v, 10, &tid) || tid <= 0)
		return 0;
	return vip_add(tid, 0, true, false);
}

static int apply_priority_add(const char *v)
{
	return metis_parse_viptask(v);	/* "tid:tid:tid" without a deadline => 30 ms */
}

#define STRPARAM(name, fn)						\
	static struct metis_strparam sp_##name = { .apply = fn };	\
	module_param_cb(name, &strparam_ops, &sp_##name, 0660)

static int apply_viptask(const char *v) { return metis_parse_viptask(v); }

STRPARAM(mi_viptask, apply_viptask);
STRPARAM(common_persist_vip_task, apply_persist_vip);
STRPARAM(add_mi_viptask_sched_priority, apply_priority_add);
STRPARAM(del_mi_viptask_sched_priority, NULL);
STRPARAM(add_mi_viptask_enqueue_boost, NULL);
STRPARAM(del_mi_viptask_enqueue_boost, NULL);
STRPARAM(add_mi_viptask_sched_lit_core, NULL);
STRPARAM(del_mi_viptask_sched_lit_core, NULL);
STRPARAM(sserver_tgid, NULL);
STRPARAM(metis_wakeup_enable, NULL);
STRPARAM(metis_wakeup_task, NULL);
STRPARAM(mi_fboost_enable, NULL);
STRPARAM(mi_boost_duration, NULL);
STRPARAM(mi_lock_blocked_pid, NULL);
STRPARAM(vip_link_enable, NULL);
STRPARAM(vip_link_async_binder, NULL);
STRPARAM(protect_cs, NULL);
STRPARAM(mi_viptask_balance, NULL);
STRPARAM(metis_schlat_enable, NULL);
STRPARAM(metis_schlat_monitor, NULL);
STRPARAM(is_break_enable, NULL);
STRPARAM(speed_touch_enable, NULL);
STRPARAM(trace_motion_event, NULL);
STRPARAM(flt_enable_other, NULL);

static int stats_get(char *buf, const struct kernel_param *kp)
{
	int len, i;

	len = sysfs_emit(buf,
			 "vip_active=%d add=%lld denied=%lld expired=%lld "
			 "frame_active=%d fstart=%lld fend=%lld fwdog=%lld "
			 "rvh_vip=%lld rvh_frame=%lld freq_boost=%lld\nioctl:",
			 atomic_read(&vip_active_cnt),
			 atomic64_read(&st_vip_add),
			 atomic64_read(&st_vip_denied),
			 atomic64_read(&st_vip_expired),
			 atomic_read(&frame_active_cnt),
			 atomic64_read(&st_frame_start),
			 atomic64_read(&st_frame_end),
			 atomic64_read(&st_frame_wdog),
			 atomic64_read(&st_rvh_vip),
			 atomic64_read(&st_rvh_frame),
			 atomic64_read(&st_freq_boost));
	for (i = 0; i < 32; i++)
		if (atomic64_read(&st_ioctl[i]))
			len += sysfs_emit_at(buf, len, " %d=%lld", i, atomic64_read(&st_ioctl[i]));
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}

static const struct kernel_param_ops stats_ops = { .get = stats_get };
module_param_cb(metis_stats, &stats_ops, NULL, 0444);

/* ------------------------------------------------------------------ /dev/metis, /dev/metis_link */
struct vip_arg {
	s32 tid;
	s32 t;
};

static long metis_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	unsigned int type = _IOC_TYPE(cmd), nr = _IOC_NR(cmd);
	struct vip_arg a = { 0, 0 };
	void __user *up = (void __user *)arg;

	if (type != 0 && type != 'U' && type != 'T')
		return -ENOTTY;
	if (nr >= 32)
		return -ENOTTY;
	atomic64_inc(&st_ioctl[nr]);

	switch (nr) {
	case 0:		/* UI frame start */
	case 1:		/* RenderThread frame start */
	case 3:		/* UI frame end */
	case 4:		/* RenderThread frame end */
		if (arg && copy_from_user(&a, up, sizeof(a)))
			return 0;
		break;
	case 7:		/* {tid, sec}: 0x7fffffff start, 0 end */
	case 8:		/* {tid, ms} dynamic VIP */
	case 9:		/* {tid, 0} remove */
	case 10:	/* {tid, ms} async binder link: VIP for the calling thread */
		if (!arg || copy_from_user(&a, up, sizeof(a)))
			return 0;	/* userspace does not handle errors: avoid log spam */
		break;
	default:
		break;
	}

	switch (nr) {
	case 0:
		frame_token_event(a.tid, METIS_FRAME_UI, true);
		break;
	case 3:
		frame_token_event(a.tid, METIS_FRAME_UI, false);
		break;
	case 1:
		frame_token_event(a.tid, METIS_FRAME_RT, true);
		break;
	case 4:
		frame_token_event(a.tid, METIS_FRAME_RT, false);
		break;
	case 7:
		if (a.t == 0)
			vip_del(a.tid, true);
		else
			vip_add(a.tid, a.t >= METIS_MAX_MS / 1000 ? METIS_MAX_MS : (unsigned int)a.t * 1000, false, true);
		break;
	case 8:
	case 10:
		vip_add(a.tid ? a.tid : task_pid_vnr(current), a.t > 0 ? a.t : 0, false, true);
		break;
	case 9:
		vip_del(a.tid ? a.tid : task_pid_vnr(current), true);
		break;
	case 11:
		vip_del(task_pid_vnr(current), true);
		break;
	default:
		/* 6 frame boost, 12/13 cluster, 15/17 SF, 19, 20/21 */
		break;
	}
	return 0;
}

static const struct file_operations metis_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = metis_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice metis_dev = {
	.minor = MISC_DYNAMIC_MINOR, .name = "metis", .fops = &metis_fops, .mode = 0666,
};
static struct miscdevice metis_link_dev = {
	.minor = MISC_DYNAMIC_MINOR, .name = "metis_link", .fops = &metis_fops, .mode = 0666,
};

static int __init metis_init(void)
{
	int ret;

	ret = misc_register(&metis_dev);
	if (ret)
		return ret;
	ret = misc_register(&metis_link_dev);
	if (ret)
		goto err_dev;

	ret = register_trace_android_rvh_uclamp_eff_get(metis_uclamp_eff_get, NULL);
	if (ret)
		goto err_link;

	ret = register_trace_android_vh_map_util_freq(metis_map_util_freq, NULL);
	if (ret)
		pr_warn("metis: map_util_freq hook unavailable (%d)\n", ret);

	ret = register_trace_sched_switch(metis_sched_switch, NULL);
	if (ret)
		pr_warn("metis: sched_switch hook unavailable (%d)\n", ret);

	pr_info("metis: ADPF-safe VIP (uclamp.min %u, rvh=%d) + frame vload (en=%d, budget=%u ns)\n",
		vip_uclamp_min, vip_rvh_enable, frame_vload_enable, frame_budget_ns);
	return 0;

err_link:
	misc_deregister(&metis_link_dev);
err_dev:
	misc_deregister(&metis_dev);
	return ret;
}

/* Note: android_rvh_uclamp_eff_get is a restricted hook (permanent in GKI); omit module_exit */
module_init(metis_init);
MODULE_DESCRIPTION("Xiaomi metis (TurboSched VIP + frame vload) for redwood 6.18");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Vinicius Sebold <vinisebold@gmail.com>");
