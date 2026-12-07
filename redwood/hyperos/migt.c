// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (C) 2026 Vinicius Sebold <vinisebold@gmail.com>
 */
/*
 * migt - compatibility shim for the HyperOS 2 (5.4) "migt" driver on the redwood 6.18 kernel.
 *   /dev/migt (misc, 0666): game ioctls ('T' 1,2,4,9,10) are accepted as no-ops so that
 *   libboost/SurfaceFlinger stop retrying or logging errors.
 *   /sys/module/migt/parameters/mi_viptask "tid[:tid...]-ms": TurboSchedManagerService fallback
 *   when the metis node does not exist; forwarded to metis.ko. The other stock init.target.rc
 *   parameters are accepted and stored.
 */
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/string.h>

int metis_parse_viptask(const char *val);

#define MIGT_STR_LEN 64

struct migt_strparam {
	char val[MIGT_STR_LEN];
	bool vip;
};

static int strparam_set(const char *val, const struct kernel_param *kp)
{
	struct migt_strparam *sp = kp->arg;

	strscpy(sp->val, val, sizeof(sp->val));
	strim(sp->val);
	if (sp->vip)
		metis_parse_viptask(sp->val);
	return 0;
}

static int strparam_get(char *buf, const struct kernel_param *kp)
{
	struct migt_strparam *sp = kp->arg;

	return sysfs_emit(buf, "%s\n", sp->val);
}

static const struct kernel_param_ops strparam_ops = { .set = strparam_set, .get = strparam_get };

#define STRPARAM(name, isvip)						\
	static struct migt_strparam sp_##name = { .vip = isvip };	\
	module_param_cb(name, &strparam_ops, &sp_##name, 0660)

STRPARAM(mi_viptask, true);
STRPARAM(migt_freq, false);
STRPARAM(migt_ms, false);
STRPARAM(migt_thresh, false);
STRPARAM(boost_policy, false);
STRPARAM(fps_variance_ratio, false);
STRPARAM(super_task_max_num, false);
STRPARAM(migt_ceiling_freq, false);
STRPARAM(stask_candidate_num, false);
STRPARAM(glk_disable, false);
STRPARAM(glk_fbreak_enable, false);
STRPARAM(glk_freq_limit_walt, false);
STRPARAM(glk_minfreq, false);
STRPARAM(glk_maxfreq, false);
STRPARAM(force_stask_to_big, false);
STRPARAM(force_reset_runtime, false);
STRPARAM(flt_preboost_gamemode, false);

static long migt_ioctl(struct file *f, unsigned int cmd, unsigned long arg)
{
	if (_IOC_TYPE(cmd) != 'T' && _IOC_TYPE(cmd) != 0)
		return -ENOTTY;
	return 0;	/* xgf/vsync/fps/buffer count: no effect for now */
}

static const struct file_operations migt_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = migt_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.llseek = noop_llseek,
};

static struct miscdevice migt_dev = {
	.minor = MISC_DYNAMIC_MINOR, .name = "migt", .fops = &migt_fops, .mode = 0666,
};

static int __init migt_init(void)
{
	return misc_register(&migt_dev);
}

static void __exit migt_exit(void)
{
	misc_deregister(&migt_dev);
}

module_init(migt_init);
module_exit(migt_exit);
MODULE_DESCRIPTION("Xiaomi migt (HyperOS 2 compat) for redwood 6.18");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Vinicius Sebold <vinisebold@gmail.com>");
