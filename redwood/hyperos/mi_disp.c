// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Vinicius Sebold <vinisebold@gmail.com>
 *
 * Xiaomi mi_display Out-of-Tree Kernel Module for Linux 6.18 (POCO X5 Pro 5G / redwood)
 *
 * Implements the userspace and HAL contracts expected by HyperOS display stack:
 *  - Sysfs directory: /sys/class/mi_display/disp-DSI-0/
 *      * brightness_clone     (rw: syncs with panel0-backlight)
 *      * max_brightness_clone (ro: panel0-backlight max_brightness)
 *      * panel_info           (ro: "panel_name=<panel from msm_drm.dsi_display0>\n")
 *      * wp_info              (ro: "0.3060 0.3200 480\n")
 *      * disp_param           (rw: flat mode and panel parameters)
 *      * dynamic_fps          (ro: "120\n")
 *      * doze_brightness      (rw: always-on display doze brightness)
 *      * disp_count           (rw: "1\n")
 *      * mipi_rw              (rw: debug interface)
 *  - Sysfs directory: /sys/class/mi_display/disp-DSI-1/
 *  - Char device: /dev/mi_display/disp_feature (cdev with major/minor dynamically allocated,
 *    registered under "mi_display" class so Android ueventd places it at /dev/mi_display/disp_feature).
 *
 * Uses only exported symbols. Ported to Suvkernel from redwood-hyperos-kernel (hos4).
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/wait.h>
#include <linux/atomic.h>
#include <linux/string.h>
#include <linux/backlight.h>
#include <linux/of.h>

#include "mi_disp.h"

#define DRIVER_NAME "mi_disp"
#define MI_DISP_VERSION_CODE 0x00010000

/* Module Parameters */
#define MI_DISP_DEFAULT_PANEL "mdss_dsi_m20_36_02_0a_dsc_vid"
static char *panel_name;
module_param(panel_name, charp, 0444);
MODULE_PARM_DESC(panel_name, "Primary panel name; empty = read msm_drm.dsi_display0 from the boot cmdline");
static char detected_panel[64];

static char *wp_info_str = "0.3060 0.3200 480";
module_param(wp_info_str, charp, 0444);
MODULE_PARM_DESC(wp_info_str, "Factory white point calibration string (x y nits)");

static unsigned int max_brightness;
module_param(max_brightness, uint, 0444);
MODULE_PARM_DESC(max_brightness, "Maximum brightness level; 0 = the panel backlight's own maximum");

static unsigned int doze_hbm_brightness = 110;
module_param(doze_hbm_brightness, uint, 0644);
MODULE_PARM_DESC(doze_hbm_brightness, "Panel backlight level for DOZE_BRIGHTNESS_HBM (0 = disabled)");

static unsigned int doze_lbm_brightness = 20;
module_param(doze_lbm_brightness, uint, 0644);
MODULE_PARM_DESC(doze_lbm_brightness, "Panel backlight level for DOZE_BRIGHTNESS_LBM (0 = disabled)");

static unsigned int panel_mm_scale = 10;
module_param(panel_mm_scale, uint, 0444);
MODULE_PARM_DESC(panel_mm_scale, "Factor for the panel size msm_drm reports; HyperOS reads tenths of a millimetre");

/* A client that registers for events and never reads must not grow the queue forever */
#define MI_DISP_MAX_QUEUED 64

/* Internal State */
static struct class *mi_disp_class;
static dev_t mi_disp_devno;
static struct cdev mi_disp_cdev;
static struct device *mi_disp_cdev_device;
static struct device *mi_disp_dsi0_dev;
static struct device *mi_disp_dsi1_dev;

static atomic_t current_brightness = ATOMIC_INIT(1024);
static atomic_t current_doze_brightness = ATOMIC_INIT(0);
static atomic_t current_disp_param = ATOMIC_INIT(0);
static atomic_t current_fps = ATOMIC_INIT(120);

/* Stored feature state: [display_id][feature_id] */
static DEFINE_MUTEX(feature_lock);
static u32 feature_state[2][DISP_FEATURE_MAX];

/* Event Queuing Subsystem */
struct mi_disp_event_node {
	struct list_head list;
	struct disp_event base;
	u8 payload[16];
};

struct mi_disp_file_ctx {
	struct list_head event_list;
	unsigned int queued;
	spinlock_t lock;
	wait_queue_head_t wait_queue;
	u32 registered_events_mask[2];
};

static LIST_HEAD(open_files_list);
static DEFINE_MUTEX(open_files_lock);

struct mi_disp_file_entry {
	struct list_head list;
	struct mi_disp_file_ctx *ctx;
};

static void mi_disp_queue_event(struct mi_disp_file_ctx *ctx, u32 disp_id, u32 event_type, u32 value)
{
	struct mi_disp_event_node *node;
	unsigned long flags;

	node = kmalloc(sizeof(*node), GFP_ATOMIC);
	if (!node)
		return;

	memset(node, 0, sizeof(*node));
	node->base.disp_id = (s32)disp_id;
	node->base.type = event_type;
	node->base.length = sizeof(struct disp_event) + sizeof(u32);
	memcpy(node->payload, &value, sizeof(u32));

	spin_lock_irqsave(&ctx->lock, flags);
	if (ctx->queued >= MI_DISP_MAX_QUEUED) {
		struct mi_disp_event_node *old;

		old = list_first_entry(&ctx->event_list, struct mi_disp_event_node, list);
		list_del(&old->list);
		kfree(old);
		ctx->queued--;
	}
	list_add_tail(&node->list, &ctx->event_list);
	ctx->queued++;
	spin_unlock_irqrestore(&ctx->lock, flags);

	wake_up_interruptible(&ctx->wait_queue);
}

/* Helper: Notify registered clients of an event */
static void mi_disp_broadcast_event(u32 disp_id, u32 event_type, u32 value)
{
	struct mi_disp_file_entry *entry;
	u32 idx = disp_id > 1 ? 1 : disp_id;

	if (event_type >= MI_DISP_EVENT_MAX)
		return;

	mutex_lock(&open_files_lock);
	list_for_each_entry(entry, &open_files_list, list) {
		struct mi_disp_file_ctx *ctx = entry->ctx;

		if (!(ctx->registered_events_mask[idx] & (1U << event_type)))
			continue;

		mi_disp_queue_event(ctx, idx, event_type, value);
	}
	mutex_unlock(&open_files_lock);
}

/* Helper: Synchronize with raw backlight device (panel0-backlight) */
static struct backlight_device *get_active_backlight(void)
{
	return backlight_device_get_by_type(BACKLIGHT_RAW);
}

static void sync_to_backlight(int val)
{
	struct backlight_device *bd = get_active_backlight();
	if (bd && bd->props.brightness != val)
		backlight_device_set_brightness(bd, val);
}

static unsigned int get_max_brightness(void)
{
	struct backlight_device *bd;

	if (max_brightness)
		return max_brightness;
	bd = get_active_backlight();
	if (bd && bd->props.max_brightness > 0)
		return bd->props.max_brightness;
	return 4095;
}

static int sync_from_backlight(void)
{
	struct backlight_device *bd = get_active_backlight();
	if (bd)
		return bd->props.brightness;
	return atomic_read(&current_brightness);
}

/* doze_brightness values HyperOS writes */
#define MI_DISP_DOZE_HBM	1
#define MI_DISP_DOZE_LBM	2

static void mi_disp_apply_doze_brightness(int mode)
{
	unsigned int target, max_b;

	if (mode == MI_DISP_DOZE_HBM)
		target = READ_ONCE(doze_hbm_brightness);
	else if (mode == MI_DISP_DOZE_LBM)
		target = READ_ONCE(doze_lbm_brightness);
	else
		return;

	if (!target)
		return;

	max_b = get_max_brightness();
	if (target > max_b)
		target = max_b;

	sync_to_backlight((int)target);
}

/*
 * The bootloader names the panel it brought up in the kernel cmdline, as
 * "msm_drm.dsi_display0=qcom,mdss_dsi_m20_36_02_0a_dsc_vid:...". The stock
 * kernel's panel_info reports that same name, and the displayfeature HAL
 * picks /vendor/etc/<name>_mi.xml from it, so the 42 0d panel gets its own
 * calibration instead of the 36 02 one.
 */
static void mi_disp_detect_panel(void)
{
	static const char key[] = "msm_drm.dsi_display0=";
	struct device_node *np;
	const char *args, *p;
	size_t n = 0;

	if (panel_name && *panel_name)
		return;
	panel_name = MI_DISP_DEFAULT_PANEL;

	np = of_find_node_by_path("/chosen");
	if (!np)
		return;
	if (!of_property_read_string(np, "bootargs", &args) && (p = strstr(args, key))) {
		p += sizeof(key) - 1;
		if (!strncmp(p, "qcom,", 5))
			p += 5;
		while (p[n] && p[n] != ':' && p[n] != ' ' && n < sizeof(detected_panel) - 1)
			n++;
		if (n) {
			memcpy(detected_panel, p, n);
			detected_panel[n] = '\0';
			panel_name = detected_panel;
		}
	}
	of_node_put(np);
}

/*
 * Sysfs Attributes for disp-DSI-0
 */

static ssize_t brightness_clone_show(struct device *d, struct device_attribute *a, char *buf)
{
	int val = sync_from_backlight();
	return sysfs_emit(buf, "%d\n", val);
}

static ssize_t brightness_clone_store(struct device *d, struct device_attribute *a,
				      const char *buf, size_t len)
{
	int val;
	if (kstrtoint(buf, 10, &val))
		return -EINVAL;

	if (val < 0)
		val = 0;
	if (val > (int)get_max_brightness())
		val = (int)get_max_brightness();

	atomic_set(&current_brightness, val);
	sync_to_backlight(val);

	/* Broadcast both Backlight (1) and Brightness_clone (5) for FodMonitorThread */
	mi_disp_broadcast_event(MI_DISP_PRIMARY, MI_DISP_EVENT_BACKLIGHT, (u32)val);
	mi_disp_broadcast_event(MI_DISP_PRIMARY, MI_DISP_EVENT_BRIGHTNESS_CLONE, (u32)val);

	if (mi_disp_dsi0_dev)
		sysfs_notify(&mi_disp_dsi0_dev->kobj, NULL, "brightness_clone");

	return len;
}
static DEVICE_ATTR_RW(brightness_clone);

static ssize_t max_brightness_clone_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%u\n", get_max_brightness());
}
static DEVICE_ATTR_RO(max_brightness_clone);

static ssize_t panel_info_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "panel_name=%s\n", panel_name);
}
static DEVICE_ATTR_RO(panel_info);

static ssize_t wp_info_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%s\n", wp_info_str);
}
static DEVICE_ATTR_RO(wp_info);

static ssize_t disp_param_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&current_disp_param));
}

static ssize_t disp_param_store(struct device *d, struct device_attribute *a,
				const char *buf, size_t len)
{
	int val;
	if (kstrtoint(buf, 10, &val))
		return -EINVAL;
	atomic_set(&current_disp_param, val);
	return len;
}
static DEVICE_ATTR_RW(disp_param);

static ssize_t dynamic_fps_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&current_fps));
}
static DEVICE_ATTR_RO(dynamic_fps);

static ssize_t doze_brightness_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "%d\n", atomic_read(&current_doze_brightness));
}

static ssize_t doze_brightness_store(struct device *d, struct device_attribute *a,
				     const char *buf, size_t len)
{
	int val;
	if (kstrtoint(buf, 10, &val))
		return -EINVAL;
	atomic_set(&current_doze_brightness, val);
	mi_disp_apply_doze_brightness(val);
	return len;
}
static DEVICE_ATTR_RW(doze_brightness);

static ssize_t disp_count_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "1\n");
}
static ssize_t disp_count_store(struct device *d, struct device_attribute *a,
				const char *buf, size_t len)
{
	return len;
}
static DEVICE_ATTR_RW(disp_count);

static ssize_t mipi_rw_show(struct device *d, struct device_attribute *a, char *buf)
{
	return sysfs_emit(buf, "0\n");
}
static ssize_t mipi_rw_store(struct device *d, struct device_attribute *a,
			     const char *buf, size_t len)
{
	return len;
}
static DEVICE_ATTR_RW(mipi_rw);

static struct attribute *dsi0_attrs[] = {
	&dev_attr_brightness_clone.attr,
	&dev_attr_max_brightness_clone.attr,
	&dev_attr_panel_info.attr,
	&dev_attr_wp_info.attr,
	&dev_attr_disp_param.attr,
	&dev_attr_dynamic_fps.attr,
	&dev_attr_doze_brightness.attr,
	&dev_attr_disp_count.attr,
	&dev_attr_mipi_rw.attr,
	NULL,
};
ATTRIBUTE_GROUPS(dsi0);

/* Sysfs Attributes for disp-DSI-1 (secondary) */
static struct attribute *dsi1_attrs[] = {
	&dev_attr_brightness_clone.attr,
	&dev_attr_max_brightness_clone.attr,
	&dev_attr_panel_info.attr,
	&dev_attr_dynamic_fps.attr,
	&dev_attr_disp_count.attr,
	NULL,
};
ATTRIBUTE_GROUPS(dsi1);

/*
 * File Operations for /dev/mi_display/disp_feature
 */

static int mi_disp_open(struct inode *inode, struct file *file)
{
	struct mi_disp_file_ctx *ctx;
	struct mi_disp_file_entry *entry;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	INIT_LIST_HEAD(&ctx->event_list);
	spin_lock_init(&ctx->lock);
	init_waitqueue_head(&ctx->wait_queue);
	ctx->registered_events_mask[0] = 0;
	ctx->registered_events_mask[1] = 0;

	entry = kzalloc(sizeof(*entry), GFP_KERNEL);
	if (!entry) {
		kfree(ctx);
		return -ENOMEM;
	}
	entry->ctx = ctx;

	mutex_lock(&open_files_lock);
	list_add_tail(&entry->list, &open_files_list);
	mutex_unlock(&open_files_lock);

	file->private_data = ctx;
	return 0;
}

static int mi_disp_release(struct inode *inode, struct file *file)
{
	struct mi_disp_file_ctx *ctx = file->private_data;
	struct mi_disp_file_entry *entry, *tmp;
	struct mi_disp_event_node *node, *n;
	unsigned long flags;

	if (!ctx)
		return 0;

	mutex_lock(&open_files_lock);
	list_for_each_entry_safe(entry, tmp, &open_files_list, list) {
		if (entry->ctx == ctx) {
			list_del(&entry->list);
			kfree(entry);
			break;
		}
	}
	mutex_unlock(&open_files_lock);

	spin_lock_irqsave(&ctx->lock, flags);
	list_for_each_entry_safe(node, n, &ctx->event_list, list) {
		list_del(&node->list);
		kfree(node);
	}
	spin_unlock_irqrestore(&ctx->lock, flags);

	kfree(ctx);
	file->private_data = NULL;
	return 0;
}

static __poll_t mi_disp_poll(struct file *file, poll_table *wait)
{
	struct mi_disp_file_ctx *ctx = file->private_data;
	__poll_t mask = 0;
	unsigned long flags;

	if (!ctx)
		return EPOLLERR;

	poll_wait(file, &ctx->wait_queue, wait);

	spin_lock_irqsave(&ctx->lock, flags);
	if (!list_empty(&ctx->event_list))
		mask |= EPOLLIN | EPOLLRDNORM;
	spin_unlock_irqrestore(&ctx->lock, flags);

	return mask;
}

static ssize_t mi_disp_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct mi_disp_file_ctx *ctx = file->private_data;
	struct mi_disp_event_node *node = NULL;
	unsigned long flags;
	size_t copy_len;
	ssize_t ret = 0;

	if (!ctx)
		return -EINVAL;

	if (count < sizeof(struct disp_event))
		return -EINVAL;

	while (1) {
		spin_lock_irqsave(&ctx->lock, flags);
		if (!list_empty(&ctx->event_list)) {
			node = list_first_entry(&ctx->event_list, struct mi_disp_event_node, list);
			list_del(&node->list);
			ctx->queued--;
		}
		spin_unlock_irqrestore(&ctx->lock, flags);

		if (node)
			break;

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		if (wait_event_interruptible(ctx->wait_queue, !list_empty(&ctx->event_list)))
			return -ERESTARTSYS;
	}

	copy_len = node->base.length;
	if (copy_len < sizeof(struct disp_event))
		copy_len = sizeof(struct disp_event);
	if (copy_len > count)
		copy_len = count;

	if (copy_to_user(buf, &node->base, sizeof(struct disp_event))) {
		ret = -EFAULT;
		goto out;
	}

	if (copy_len > sizeof(struct disp_event)) {
		size_t payload_len = min_t(size_t, copy_len - sizeof(struct disp_event), sizeof(node->payload));
		if (copy_to_user(buf + sizeof(struct disp_event), node->payload, payload_len)) {
			ret = -EFAULT;
			goto out;
		}
	}

	ret = copy_len;

out:
	kfree(node);
	return ret;
}

static long mi_disp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct mi_disp_file_ctx *ctx = file->private_data;
	void __user *argp = (void __user *)arg;

	switch (cmd) {
	case MI_DISP_IOCTL_VERSION: {
		struct disp_version_info info;
		if (copy_from_user(&info, argp, sizeof(info)))
			return -EFAULT;
		info.version = MI_DISP_VERSION_CODE;
		if (copy_to_user(argp, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_SET_FEATURE: {
		struct disp_feature_req req;
		u32 disp_id, fid;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;

		disp_id = req.base.disp_id > 1 ? 1 : req.base.disp_id;
		fid = req.feature_id;

		if (fid < DISP_FEATURE_MAX) {
			mutex_lock(&feature_lock);
			feature_state[disp_id][fid] = req.value;
			mutex_unlock(&feature_lock);

			if (fid == DISP_FEATURE_PANEL_MODE) {
				atomic_set(&current_disp_param, req.value);
				pr_debug("mi_disp: set flat/panel mode: 0x%x (disp_id=%u)\n", req.value, disp_id);
			} else if (fid == DISP_FEATURE_DC_DIMMING) {
				pr_debug("mi_disp: set DC Dimming [DISP_FEATURE_DC]: %u (disp_id=%u)\n", req.value, disp_id);
				mi_disp_broadcast_event(disp_id, MI_DISP_EVENT_DC, req.value);
			} else if (fid == DISP_FEATURE_HBM || fid == DISP_FEATURE_SUNLIGHT) {
				pr_debug("mi_disp: set Sunlight/HBM [DISP_FEATURE_HBM]: %u (fid=%u, disp_id=%u)\n", req.value, fid, disp_id);
				mi_disp_broadcast_event(disp_id, MI_DISP_EVENT_HBM, req.value);
			} else if (fid == DISP_FEATURE_CABC) {
				pr_debug("mi_disp: set CABC [DISP_FEATURE_CABC]: %u (disp_id=%u)\n", req.value, disp_id);
				mi_disp_broadcast_event(disp_id, MI_DISP_EVENT_CABC, req.value);
			} else if (fid == DISP_FEATURE_DFPS) {
				if (req.value > 0)
					atomic_set(&current_fps, req.value);
				pr_debug("mi_disp: set Dynamic FPS [DISP_FEATURE_DFPS]: %u Hz (disp_id=%u)\n", req.value, disp_id);
				mi_disp_broadcast_event(disp_id, MI_DISP_EVENT_FPS, req.value);
			} else {
				pr_debug("mi_disp: set feature %u: 0x%x (disp_id=%u)\n", fid, req.value, disp_id);
			}
		} else {
			pr_debug("mi_disp: feature_id %u beyond DISP_FEATURE_MAX, stubbed ok\n", fid);
		}
		return 0;
	}

	case MI_DISP_IOCTL_GET_FEATURE: {
		struct disp_feature_req req;
		u32 disp_id, fid;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;

		disp_id = req.base.disp_id > 1 ? 1 : req.base.disp_id;
		fid = req.feature_id;

		if (fid < DISP_FEATURE_MAX) {
			mutex_lock(&feature_lock);
			req.value = feature_state[disp_id][fid];
			mutex_unlock(&feature_lock);
		} else {
			req.value = 0;
		}

		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_SET_DOZE_BRIGHTNESS: {
		struct disp_doze_brightness_req req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		atomic_set(&current_doze_brightness, req.doze_brightness);
		mi_disp_apply_doze_brightness((int)req.doze_brightness);
		mi_disp_broadcast_event(req.base.disp_id > 1 ? 1 : req.base.disp_id,
					MI_DISP_EVENT_DOZE, req.doze_brightness);
		return 0;
	}

	case MI_DISP_IOCTL_GET_DOZE_BRIGHTNESS: {
		struct disp_doze_brightness_req req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.doze_brightness = atomic_read(&current_doze_brightness);
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_GET_PANEL_INFO: {
		struct disp_panel_info req;
		size_t name_len;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;

		name_len = strlen(panel_name);
		if (req.data_ptr && req.len > 0) {
			char zero = '\0';
			size_t to_copy = min_t(size_t, req.len - 1, name_len);
			if (copy_to_user((void __user *)req.data_ptr, panel_name, to_copy))
				return -EFAULT;
			if (copy_to_user((void __user *)(req.data_ptr + to_copy), &zero, 1))
				return -EFAULT;
			req.len = to_copy;
		} else {
			req.len = name_len;
		}

		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_GET_WP_INFO: {
		struct disp_wp_info req;
		size_t wp_len;

		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;

		wp_len = strlen(wp_info_str);
		if (req.data_ptr && req.len > 0) {
			char zero = '\0';
			size_t to_copy = min_t(size_t, req.len - 1, wp_len);
			if (copy_to_user((void __user *)req.data_ptr, wp_info_str, to_copy))
				return -EFAULT;
			if (copy_to_user((void __user *)(req.data_ptr + to_copy), &zero, 1))
				return -EFAULT;
			req.len = to_copy;
		} else {
			req.len = wp_len;
		}

		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_GET_FPS: {
		struct disp_fps_info req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.fps = atomic_read(&current_fps);
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_REGISTER_EVENT: {
		struct disp_event_req req;
		u32 disp_id;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		disp_id = req.base.disp_id > 1 ? 1 : req.base.disp_id;
		if (req.type < MI_DISP_EVENT_MAX && ctx) {
			ctx->registered_events_mask[disp_id] |= (1U << req.type);
			if (disp_id == MI_DISP_PRIMARY &&
			    (req.type == MI_DISP_EVENT_BACKLIGHT ||
			     req.type == MI_DISP_EVENT_BRIGHTNESS_CLONE)) {
				int val = sync_from_backlight();
				if (val < 0)
					val = 0;
				atomic_set(&current_brightness, val);
				mi_disp_queue_event(ctx, disp_id, req.type, (u32)val);
			}
		}
		return 0;
	}

	case MI_DISP_IOCTL_DEREGISTER_EVENT: {
		struct disp_event_req req;
		u32 disp_id;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		disp_id = req.base.disp_id > 1 ? 1 : req.base.disp_id;
		if (req.type < MI_DISP_EVENT_MAX && ctx)
			ctx->registered_events_mask[disp_id] &= ~(1U << req.type);
		return 0;
	}

	case MI_DISP_IOCTL_WRITE_DSI_CMD: {
		struct disp_dsi_cmd_req req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		/* Proxy module: acknowledge command successfully to satisfy HAL */
		return 0;
	}

	case MI_DISP_IOCTL_READ_DSI_CMD: {
		struct disp_dsi_cmd_req req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.rx_len = 0;
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_GET_BRIGHTNESS: {
		struct disp_brightness_info req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		req.brightness = sync_from_backlight();
		req.max_brightness = get_max_brightness();
		if (copy_to_user(argp, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	case MI_DISP_IOCTL_SET_LOCAL_HBM: {
		struct disp_local_hbm_req req;
		if (copy_from_user(&req, argp, sizeof(req)))
			return -EFAULT;
		return 0;
	}

	default:
		pr_debug("mi_disp: unknown ioctl cmd 0x%08x\n", cmd);
		return -EINVAL;
	}
}

#ifdef CONFIG_COMPAT
static long mi_disp_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	return mi_disp_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}
#else
#define mi_disp_compat_ioctl NULL
#endif

static const struct file_operations mi_disp_fops = {
	.owner          = THIS_MODULE,
	.open           = mi_disp_open,
	.release        = mi_disp_release,
	.read           = mi_disp_read,
	.poll           = mi_disp_poll,
	.unlocked_ioctl = mi_disp_ioctl,
	.compat_ioctl   = mi_disp_compat_ioctl,
};

static int __init mi_disp_init(void)
{
	int ret;

	mi_disp_detect_panel();

	/* Create the mi_display class */
	mi_disp_class = class_create(MI_DISP_CLASS_NAME);
	if (IS_ERR(mi_disp_class)) {
		ret = PTR_ERR(mi_disp_class);
		pr_err("mi_disp: failed to create class '%s': %d\n", MI_DISP_CLASS_NAME, ret);
		return ret;
	}

	/* Allocate major/minor for /dev/mi_display/disp_feature */
	ret = alloc_chrdev_region(&mi_disp_devno, 0, 1, MI_DISP_DEVICE_NAME);
	if (ret < 0) {
		pr_err("mi_disp: alloc_chrdev_region failed: %d\n", ret);
		goto err_destroy_class;
	}

	cdev_init(&mi_disp_cdev, &mi_disp_fops);
	mi_disp_cdev.owner = THIS_MODULE;

	ret = cdev_add(&mi_disp_cdev, mi_disp_devno, 1);
	if (ret < 0) {
		pr_err("mi_disp: cdev_add failed: %d\n", ret);
		goto err_unreg_chrdev;
	}

	/*
	 * Create /dev/mi_display/disp_feature.
	 * Android's vendor/ueventd.rc contains:
	 *   subsystem mi_display
	 *       devname uevent_devpath
	 *       dirname /dev/mi_display
	 *   /dev/mi_display/(wildcard)  0666  root  graphics
	 * Creating device with class mi_disp_class places it under /dev/mi_display/.
	 */
	mi_disp_cdev_device = device_create(mi_disp_class, NULL, mi_disp_devno, NULL, MI_DISP_DEVICE_NAME);
	if (IS_ERR(mi_disp_cdev_device)) {
		ret = PTR_ERR(mi_disp_cdev_device);
		pr_err("mi_disp: failed to create device '%s': %d\n", MI_DISP_DEVICE_NAME, ret);
		goto err_cdev_del;
	}

	/* Create /sys/class/mi_display/disp_feature/disp-DSI-0/ under disp_feature (matches stock vendor_file_contexts) */
	mi_disp_dsi0_dev = device_create_with_groups(mi_disp_class, mi_disp_cdev_device, MKDEV(0, 0),
						     NULL, dsi0_groups, MI_DISP_DSI0_DEV_NAME);
	if (IS_ERR(mi_disp_dsi0_dev)) {
		ret = PTR_ERR(mi_disp_dsi0_dev);
		pr_err("mi_disp: failed to create device '%s': %d\n", MI_DISP_DSI0_DEV_NAME, ret);
		goto err_destroy_cdev_device;
	}

	/* Create /sys/class/mi_display/disp_feature/disp-DSI-1/ under disp_feature */
	mi_disp_dsi1_dev = device_create_with_groups(mi_disp_class, mi_disp_cdev_device, MKDEV(0, 0),
						     NULL, dsi1_groups, MI_DISP_DSI1_DEV_NAME);
	if (IS_ERR(mi_disp_dsi1_dev)) {
		ret = PTR_ERR(mi_disp_dsi1_dev);
		pr_err("mi_disp: failed to create device '%s': %d\n", MI_DISP_DSI1_DEV_NAME, ret);
		goto err_destroy_dsi0_device;
	}

	dsi_display_set_mm_scale(panel_mm_scale);
	pr_info("mi_disp: panel %s, max brightness %u\n", panel_name, get_max_brightness());
	return 0;

err_destroy_dsi0_device:
	if (mi_disp_dsi0_dev) {
		device_unregister(mi_disp_dsi0_dev);
		mi_disp_dsi0_dev = NULL;
	}
err_destroy_cdev_device:
	device_destroy(mi_disp_class, mi_disp_devno);
	mi_disp_cdev_device = NULL;
err_cdev_del:
	cdev_del(&mi_disp_cdev);
err_unreg_chrdev:
	unregister_chrdev_region(mi_disp_devno, 1);
err_destroy_class:
	class_destroy(mi_disp_class);
	mi_disp_class = NULL;
	return ret;
}

static void __exit mi_disp_exit(void)
{
	dsi_display_set_mm_scale(1);

	if (mi_disp_dsi1_dev)
		device_unregister(mi_disp_dsi1_dev);
	if (mi_disp_dsi0_dev)
		device_unregister(mi_disp_dsi0_dev);
	if (mi_disp_cdev_device)
		device_destroy(mi_disp_class, mi_disp_devno);

	cdev_del(&mi_disp_cdev);
	unregister_chrdev_region(mi_disp_devno, 1);

	if (mi_disp_class)
		class_destroy(mi_disp_class);
}

module_init(mi_disp_init);
module_exit(mi_disp_exit);

MODULE_DESCRIPTION("Xiaomi mi_display compatibility kernel module for Linux 6.18 (Redwood)");
MODULE_AUTHOR("Vinicius Sebold <vinisebold@gmail.com>");
MODULE_LICENSE("GPL");
MODULE_VERSION("1.0.0");
