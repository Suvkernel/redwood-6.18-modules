// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Vinicius Sebold <vinisebold@gmail.com>
 */
/*
 * low_lat_mem - HyperOS 4 Memory Preloading for the redwood 6.18 kernel.
 *
 * The HyperOS 4 system_server (com.android.server.am.MiuiLowLatMemService, enabled by
 * persist.sys.llm.enable) writes to /sys/kernel/low_lat_mem:
 *   enable          0/1
 *   start           101 fling, 102 lockscreen password, 103 cold start, 104 camera, 105 game;
 *                   +100 = end of scene
 *   predo           302 screen off (prepare for unlock), 303 back at home after opening an app
 *                   (prepare for the next one)
 *   dfx/enable, dfx/reset
 * Xiaomi's (closed) kernel pre-compacts on predo and serves the scene from a pool. Here, using only
 * exported APIs (out-of-tree module):
 *   predo -> a worker (outside any UI thread) allocates high-order blocks up to pool_kb. Allocation
 *            with direct reclaim/compaction happens in THIS worker, so compaction is done before
 *            the scene. The pool is held until the next scene or hold_ms (302: hold_302_ms,
 *            default 0 = compact only).
 *   start -> returns the whole pool to the buddy allocator: the scene finds contiguous free blocks
 *            without direct reclaim.
 * Safety: does not fill if MemAvailable - pool < min_avail_kb; stops at the first block that
 * fails (NORETRY); enable=0, timeout or rmmod release everything.
 */
#include <linux/cgroup.h>
#include <linux/gfp.h>
#include <linux/jiffies.h>
#include <linux/kernfs.h>
#include <linux/kobject.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rcupdate.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>
#include <trace/hooks/mm.h>

static unsigned int pool_kb = 98304;	/* 96 MiB */
module_param(pool_kb, uint, 0644);
static unsigned int order = 3;		/* 32 KiB blocks */
/* Read-only: the pool frees its blocks with this order, so it must not change under it */
module_param(order, uint, 0444);
static unsigned int min_avail_kb = 786432; /* 768 MiB free beyond the pool */
module_param(min_avail_kb, uint, 0644);
static unsigned int hold_ms = 8000;	/* 303 and the rest */
module_param(hold_ms, uint, 0644);
static unsigned int hold_302_ms;	/* screen off: compact only, do not hold */
module_param(hold_302_ms, uint, 0644);
static bool mthp_topapp_only;		/* restrict mTHP to top-app tasks */
module_param(mthp_topapp_only, bool, 0644);

static atomic64_t st_mthp_allowed, st_mthp_blocked;
static bool thp_hook_registered;

static void llm_customize_thp_orders(void *unused, gfp_t *gfp_mask,
				     unsigned long *orders, int *order_p)
{
	bool topapp = false;
#ifdef CONFIG_CGROUPS
	struct css_set *cset;
	struct cgroup_subsys_state *css;
#endif

	if (!READ_ONCE(mthp_topapp_only) || !orders || !*orders)
		return;

#ifdef CONFIG_CGROUPS
	rcu_read_lock();
	cset = rcu_dereference(current->cgroups);
	if (cset) {
		css = cset->subsys[cpuset_cgrp_id];
		if (css && css->cgroup && css->cgroup->kn &&
		    css->cgroup->kn->name &&
		    !strcmp(css->cgroup->kn->name, "top-app"))
			topapp = true;
	}
	rcu_read_unlock();
#endif

	if (topapp) {
		atomic64_inc(&st_mthp_allowed);
	} else {
		*orders = 0;
		atomic64_inc(&st_mthp_blocked);
	}
}

#define NSCENES 5
static const char *const scene_name[NSCENES] = { "fling", "unlock", "launch", "cam", "game" };

struct llm_stats {
	u64 predo[NSCENES];
	u64 start[NSCENES];
	u64 hit[NSCENES];
	u64 fills, fill_ms_total, last_fill_ms;
	u64 blocks_req, blocks_got;
	u64 skipped_lowmem;
};

static DEFINE_MUTEX(llm_lock);
static LIST_HEAD(pool);			/* page->lru of the held blocks */
static unsigned long pool_blocks;
static bool llm_enabled;
static bool dfx_enabled = true;
static int pending_predo;
static bool abort_fill;		/* start/enable=0 abort a fill in progress */
static struct llm_stats st;
static struct workqueue_struct *llm_wq;
static void fill_fn(struct work_struct *w);
static void release_fn(struct work_struct *w);
static DECLARE_WORK(fill_work, fill_fn);
static DECLARE_DELAYED_WORK(release_work, release_fn);

static void pool_release_locked(void)
{
	struct page *p, *n;

	list_for_each_entry_safe(p, n, &pool, lru) {
		list_del(&p->lru);
		__free_pages(p, order);
	}
	pool_blocks = 0;
}

static void release_fn(struct work_struct *w)
{
	mutex_lock(&llm_lock);
	pool_release_locked();
	mutex_unlock(&llm_lock);
}

static void fill_fn(struct work_struct *w)
{
	/* No lock during allocation: reclaim/compaction can take hundreds of ms and system_server
	 * must not wait on that when writing start. */
	/* MOVABLE: the goal is to empty *movable* pageblocks (where the app's pages land during the
	 * scene). With GFP_HIGHUSER (unmovable), the buddy fallback would claim movable pageblocks as
	 * UNMOVABLE and, once the pages are returned, they would stay typed unmovable -> more
	 * fragmentation, the opposite of the intent. */
	const gfp_t gfp = GFP_HIGHUSER_MOVABLE | __GFP_NORETRY | __GFP_NOWARN | __GFP_NOMEMALLOC;
	unsigned long want, have, got = 0, pages_per = 1UL << order;
	struct page *p, *n;
	LIST_HEAD(local);
	long avail_kb;
	ktime_t t0 = ktime_get();
	int code;

	mutex_lock(&llm_lock);
	code = pending_predo;
	have = pool_blocks;
	if (!llm_enabled || order > MAX_PAGE_ORDER) {
		mutex_unlock(&llm_lock);
		return;
	}
	want = (pool_kb / (PAGE_SIZE / 1024)) / pages_per;
	avail_kb = (long)si_mem_available() * (long)(PAGE_SIZE / 1024);
	if (avail_kb - (long)pool_kb < (long)min_avail_kb) {
		st.skipped_lowmem++;
		mutex_unlock(&llm_lock);
		return;
	}
	mutex_unlock(&llm_lock);

	while (have + got < want && !READ_ONCE(abort_fill)) {
		p = alloc_pages(gfp, order);
		if (!p)
			break;
		list_add(&p->lru, &local);
		got++;
		if ((got & 63) == 0)
			cond_resched();
	}

	mutex_lock(&llm_lock);
	if (READ_ONCE(abort_fill) || !llm_enabled) {
		list_for_each_entry_safe(p, n, &local, lru) {
			list_del(&p->lru);
			__free_pages(p, order);
		}
		mutex_unlock(&llm_lock);
		return;
	}
	list_splice(&local, &pool);
	pool_blocks += got;
	st.fills++;
	st.last_fill_ms = ktime_ms_delta(ktime_get(), t0);
	st.fill_ms_total += st.last_fill_ms;
	st.blocks_req += want > have ? want - have : 0;
	st.blocks_got += got;
	mutex_unlock(&llm_lock);

	mod_delayed_work(llm_wq, &release_work,
			 msecs_to_jiffies(code == 302 ? hold_302_ms : hold_ms));
}

/* ------------------------------------------------------------------ sysfs */
static ssize_t enable_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", llm_enabled);
}

static ssize_t enable_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	if (!v)
		WRITE_ONCE(abort_fill, true);
	mutex_lock(&llm_lock);
	llm_enabled = v;
	if (!v)
		pool_release_locked();
	mutex_unlock(&llm_lock);
	return n;
}

static ssize_t start_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	int code, i;

	if (kstrtoint(buf, 10, &code))
		return -EINVAL;
	if (code >= 101 && code <= 105) {
		i = code - 101;
		WRITE_ONCE(abort_fill, true);
		mutex_lock(&llm_lock);
		if (dfx_enabled) {
			st.start[i]++;
			if (pool_blocks)
				st.hit[i]++;
		}
		/* return the pool: the scene allocates from blocks that are already free and contiguous */
		pool_release_locked();
		mutex_unlock(&llm_lock);
		cancel_delayed_work(&release_work);
	} else if (code < 201 || code > 205) {
		return -EINVAL;
	}
	return n;
}

static ssize_t predo_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	int code;

	if (kstrtoint(buf, 10, &code))
		return -EINVAL;
	if (code < 301 || code > 305)
		return -EINVAL;
	mutex_lock(&llm_lock);
	if (dfx_enabled)
		st.predo[code - 301]++;
	pending_predo = code;
	WRITE_ONCE(abort_fill, false);
	mutex_unlock(&llm_lock);
	if (llm_enabled)
		queue_work(llm_wq, &fill_work);
	return n;
}

static ssize_t status_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "enabled: %d\npool_blocks: %lu\npool_kb: %lu\norder: %u\n",
			  llm_enabled, pool_blocks, pool_blocks << order << (PAGE_SHIFT - 10), order);
}

static struct kobj_attribute enable_attr = __ATTR_RW(enable);
static struct kobj_attribute start_attr = __ATTR_WO(start);
static struct kobj_attribute predo_attr = __ATTR_WO(predo);
static struct kobj_attribute status_attr = __ATTR_RO(status);
static struct attribute *llm_attrs[] = { &enable_attr.attr, &start_attr.attr, &predo_attr.attr,
					 &status_attr.attr, NULL };
static const struct attribute_group llm_group = { .attrs = llm_attrs };

/* dfx: our own "key: value" format (Xiaomi's only feeds telemetry) */
static ssize_t dfx_enable_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", dfx_enabled);
}

static ssize_t dfx_enable_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	bool v;

	if (kstrtobool(buf, &v))
		return -EINVAL;
	dfx_enabled = v;
	return n;
}

static ssize_t reset_store(struct kobject *k, struct kobj_attribute *a, const char *buf, size_t n)
{
	mutex_lock(&llm_lock);
	memset(&st, 0, sizeof(st));
	mutex_unlock(&llm_lock);
	return n;
}

static ssize_t pre_compact_time_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "last_ms: %llu\navg_ms: %llu\nfills: %llu\nskipped_lowmem: %llu\n",
			  st.last_fill_ms, st.fills ? st.fill_ms_total / st.fills : 0, st.fills,
			  st.skipped_lowmem);
}

static ssize_t pre_compact_success_rate_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "success_rate: %llu\nblocks_req: %llu\nblocks_got: %llu\n",
			  st.blocks_req ? st.blocks_got * 100 / st.blocks_req : 0, st.blocks_req,
			  st.blocks_got);
}

static ssize_t pool_hit_rate_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	u64 s = 0, h = 0;
	int i, len;

	for (i = 0; i < NSCENES; i++) {
		s += st.start[i];
		h += st.hit[i];
	}
	len = sysfs_emit(buf, "hit_rate: %llu\n", s ? h * 100 / s : 0);
	for (i = 0; i < NSCENES; i++)
		len += sysfs_emit_at(buf, len, "%s: start=%llu hit=%llu predo=%llu\n", scene_name[i],
				     st.start[i], st.hit[i], st.predo[i]);
	return len;
}

static ssize_t mthp_stats_show(struct kobject *k, struct kobj_attribute *a, char *buf)
{
	return sysfs_emit(buf, "topapp_only=%d allowed=%lld blocked=%lld\n",
			  READ_ONCE(mthp_topapp_only),
			  atomic64_read(&st_mthp_allowed),
			  atomic64_read(&st_mthp_blocked));
}

static struct kobj_attribute dfx_enable_attr = __ATTR(enable, 0664, dfx_enable_show, dfx_enable_store);
static struct kobj_attribute reset_attr = __ATTR_WO(reset);
static struct kobj_attribute pct_attr = __ATTR_RO(pre_compact_time);
static struct kobj_attribute pcs_attr = __ATTR_RO(pre_compact_success_rate);
static struct kobj_attribute phr_attr = __ATTR_RO(pool_hit_rate);
static struct kobj_attribute mthp_stats_attr = __ATTR_RO(mthp_stats);
static struct attribute *dfx_attrs[] = { &dfx_enable_attr.attr, &reset_attr.attr, &pct_attr.attr,
					 &pcs_attr.attr, &phr_attr.attr, &mthp_stats_attr.attr, NULL };
static const struct attribute_group dfx_group = { .name = "dfx", .attrs = dfx_attrs };

static struct kobject *llm_kobj;

static int __init llm_init(void)
{
	int ret;

	llm_wq = alloc_workqueue("low_lat_mem", WQ_UNBOUND | WQ_FREEZABLE, 1);
	if (!llm_wq)
		return -ENOMEM;
	llm_kobj = kobject_create_and_add("low_lat_mem", kernel_kobj);
	if (!llm_kobj) {
		ret = -ENOMEM;
		goto err_wq;
	}
	ret = sysfs_create_group(llm_kobj, &llm_group);
	if (ret)
		goto err_kobj;
	ret = sysfs_create_group(llm_kobj, &dfx_group);
	if (ret)
		goto err_grp;
	if (!register_trace_android_vh_customize_thp_gfp_orders(llm_customize_thp_orders, NULL))
		thp_hook_registered = true;
	else
		pr_warn("low_lat_mem: android_vh_customize_thp_gfp_orders unavailable\n");
	pr_info("low_lat_mem: pool %u KiB order %u hold %u ms (mthp_topapp=%d)\n",
		pool_kb, order, hold_ms, mthp_topapp_only);
	return 0;
err_grp:
	sysfs_remove_group(llm_kobj, &llm_group);
err_kobj:
	kobject_put(llm_kobj);
err_wq:
	destroy_workqueue(llm_wq);
	return ret;
}

static void __exit llm_exit(void)
{
	if (thp_hook_registered) {
		unregister_trace_android_vh_customize_thp_gfp_orders(llm_customize_thp_orders, NULL);
		tracepoint_synchronize_unregister();
	}
	sysfs_remove_group(llm_kobj, &dfx_group);
	sysfs_remove_group(llm_kobj, &llm_group);
	kobject_put(llm_kobj);
	WRITE_ONCE(abort_fill, true);
	mutex_lock(&llm_lock);
	llm_enabled = false;
	mutex_unlock(&llm_lock);
	cancel_work_sync(&fill_work);
	cancel_delayed_work_sync(&release_work);
	destroy_workqueue(llm_wq);
	mutex_lock(&llm_lock);
	pool_release_locked();
	mutex_unlock(&llm_lock);
}

module_init(llm_init);
module_exit(llm_exit);
MODULE_DESCRIPTION("HyperOS 4 Memory Preloading (low_lat_mem) for redwood 6.18");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Vinicius Sebold <vinisebold@gmail.com>");
