// SPDX-License-Identifier: GPL-2.0
/*
 * yucca_fast_charge.c - Universal Samsung S23/S24/S25 fast-charge thermal offset driver.
 *
 * Dynamically attaches a kretprobe to sec_battery.ko's exported
 * sec_bat_get_temperature() symbol without modifying vendor_dlkm.img or breaking
 * on official Samsung security patch updates.
 *
 * Default is UNLOADED / DISABLED (0) at boot: no kretprobe is attached until an
 * activated YuccaSettings explicitly writes "1" to the root-only control node
 * /proc/yucca_fast_charge (0600). Writing "0" dynamically unregisters/detaches
 * the kretprobe at runtime, restoring stock Samsung battery thermal behavior.
 * Safety ceiling: temperatures >= 45.0 C (450) are always reported unmodified.
 */

#include <linux/atomic.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define YUCCA_FC_PROC_NAME       "yucca_fast_charge"
#define YUCCA_FC_TARGET_MOD      "sec_battery"
#define YUCCA_FC_TARGET_SYM      "sec_bat_get_temperature"

/* Values are in tenths of a degree Celsius (Samsung sec_battery convention). */
#define YUCCA_FC_TEMP_OFFSET     32   /* -3.2 C thermal step-down relief */
#define YUCCA_FC_CLAMP_THRESHOLD 291  /* < 29.1 C -> clamp to 26.0 C */
#define YUCCA_FC_CLAMP_VALUE     260  /* 26.0 C */
#define YUCCA_FC_SAFETY_CEILING  450  /* >= 45.0 C -> always report real temp */

static atomic_t yucca_fc_enabled = ATOMIC_INIT(0);

#ifdef CONFIG_KRETPROBES
static DEFINE_MUTEX(yucca_fc_lock);
static bool yucca_fc_probed;

static int yucca_fc_ret_handler(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	int temp;

	if (!atomic_read(&yucca_fc_enabled))
		return 0;

	temp = (int)regs_return_value(regs);
	if (temp <= 0 || temp >= YUCCA_FC_SAFETY_CEILING)
		return 0;

	if (temp < YUCCA_FC_CLAMP_THRESHOLD)
		temp = YUCCA_FC_CLAMP_VALUE;
	else
		temp -= YUCCA_FC_TEMP_OFFSET;

#ifdef CONFIG_ARM64
	regs->regs[0] = (u64)(s64)temp;
#endif
	return 0;
}

static struct kretprobe yucca_fc_krp;

/* Must be called with yucca_fc_lock held. */
static int yucca_fc_attach_locked(void)
{
	int ret;

	if (yucca_fc_probed)
		return 0;

	/* Reset kretprobe struct cleanly before every (re-)registration. */
	memset(&yucca_fc_krp, 0, sizeof(yucca_fc_krp));
	yucca_fc_krp.kp.symbol_name = YUCCA_FC_TARGET_SYM;
	yucca_fc_krp.handler = yucca_fc_ret_handler;
	yucca_fc_krp.maxactive = 16;

	ret = register_kretprobe(&yucca_fc_krp);
	if (ret == 0) {
		yucca_fc_probed = true;
		pr_info("yucca_fast_charge: attached kretprobe to %s\n",
			YUCCA_FC_TARGET_SYM);
	} else if (ret != -ENOENT) {
		pr_warn("yucca_fast_charge: kretprobe %s failed (%d)\n",
			YUCCA_FC_TARGET_SYM, ret);
	}
	return ret;
}

/* Must be called with yucca_fc_lock held. */
static void yucca_fc_detach_locked(void)
{
	if (!yucca_fc_probed)
		return;

	unregister_kretprobe(&yucca_fc_krp);
	yucca_fc_probed = false;
	pr_info("yucca_fast_charge: detached kretprobe from %s\n",
		YUCCA_FC_TARGET_SYM);
}

static void yucca_fc_attach_fn(struct work_struct *work)
{
	mutex_lock(&yucca_fc_lock);
	if (atomic_read(&yucca_fc_enabled))
		yucca_fc_attach_locked();
	mutex_unlock(&yucca_fc_lock);
}

static DECLARE_WORK(yucca_fc_attach_work, yucca_fc_attach_fn);

static int yucca_fc_module_cb(struct notifier_block *nb,
			      unsigned long action, void *data)
{
	struct module *mod = data;

	if (!mod || strcmp(mod->name, YUCCA_FC_TARGET_MOD) != 0)
		return NOTIFY_DONE;

	if (action == MODULE_STATE_LIVE) {
		if (atomic_read(&yucca_fc_enabled))
			schedule_work(&yucca_fc_attach_work);
	} else if (action == MODULE_STATE_GOING) {
		cancel_work_sync(&yucca_fc_attach_work);
		mutex_lock(&yucca_fc_lock);
		yucca_fc_detach_locked();
		mutex_unlock(&yucca_fc_lock);
	}
	return NOTIFY_OK;
}

static struct notifier_block yucca_fc_nb = {
	.notifier_call = yucca_fc_module_cb,
};
#endif /* CONFIG_KRETPROBES */

static int yucca_fc_proc_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%d\n", atomic_read(&yucca_fc_enabled));
	return 0;
}

static int yucca_fc_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, yucca_fc_proc_show, NULL);
}

static ssize_t yucca_fc_proc_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	char kbuf[8];
	size_t len = min(count, sizeof(kbuf) - 1);
	int val;

	if (len == 0)
		return 0;
	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	val = (kbuf[0] == '1') ? 1 : 0;
	atomic_set(&yucca_fc_enabled, val);

#ifdef CONFIG_KRETPROBES
	if (val) {
		mutex_lock(&yucca_fc_lock);
		yucca_fc_attach_locked();
		mutex_unlock(&yucca_fc_lock);
	} else {
		cancel_work_sync(&yucca_fc_attach_work);
		mutex_lock(&yucca_fc_lock);
		yucca_fc_detach_locked();
		mutex_unlock(&yucca_fc_lock);
	}
#endif
	pr_info("yucca_fast_charge: enabled=%d\n", val);
	return count;
}

static const struct proc_ops yucca_fc_proc_ops = {
	.proc_open    = yucca_fc_proc_open,
	.proc_read    = seq_read,
	.proc_write   = yucca_fc_proc_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int __init yucca_fast_charge_init(void)
{
	if (!proc_create(YUCCA_FC_PROC_NAME, 0600, NULL, &yucca_fc_proc_ops))
		pr_warn("yucca_fast_charge: failed to create /proc/%s\n",
			YUCCA_FC_PROC_NAME);

#ifdef CONFIG_KRETPROBES
	register_module_notifier(&yucca_fc_nb);
	if (atomic_read(&yucca_fc_enabled))
		schedule_work(&yucca_fc_attach_work);
#endif
	pr_info("yucca_fast_charge: initialized (default=0, unloaded; gated by YuccaSettings, safety_ceiling=%d.%dC)\n",
		YUCCA_FC_SAFETY_CEILING / 10, YUCCA_FC_SAFETY_CEILING % 10);
	return 0;
}

late_initcall(yucca_fast_charge_init);
