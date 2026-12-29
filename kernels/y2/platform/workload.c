// SPDX-License-Identifier: GPL-2.0-only
/* Per-open bounded QoS leases. Linux cpufreq/thermal retain final authority. */
#include <linux/cpufreq.h>
#include "system-idle.h"
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/list.h>
#include <linux/jiffies.h>

static LIST_HEAD(leases);
static DEFINE_MUTEX(leases_lock);
static atomic_t idle_blocking_leases = ATOMIC_INIT(0);
struct y2_workload {
	struct list_head node;
	char name[32];
	unsigned long deadline;
	struct cpufreq_policy *policy;
	struct freq_qos_request minimum, maximum;
	struct pm_qos_request latency;
	struct delayed_work expiry;
	struct mutex lock;
	bool idle_blocking;
};

/* IRQ-disabled idle entry cannot walk the mutex-protected lease list.
 * Writers/expiry hold hint->lock; an expired pending worker stays conservative. */
static void y2_workload_idle_blocker(struct y2_workload *hint, bool active)
{
	if (hint->idle_blocking == active) return;
	if (active) atomic_inc(&idle_blocking_leases);
	else atomic_dec(&idle_blocking_leases);
	hint->idle_blocking = active;
}
bool y2_workload_idle_blocked(void) { return atomic_read(&idle_blocking_leases) != 0; }

/* PlaybackNormal is "soft" for core parking: music on one core at the lowest clock is the normal
 * case (about 0.24 cores of load, 9.3.35). Only the parking coordinator treats it so (the idle
 * blocker above is unchanged, so DORMANT is still refused during playback). Every other lease,
 * and PlaybackNormal while the screen is lit, still restores cores and blocks parking. The
 * `soft_playback` parameter (0644) turns this off at run time for A/B tests. */
static bool soft_playback = true;
module_param(soft_playback, bool, 0644);

/* Power plan 2026-12, 4a: stock enters dpidle between the audio DMA periods of screen-off
 * playback; ours refuses DORMANT for any lease. With dormant_playback=Y an ordinary playback
 * lease (PlaybackNormal) no longer blocks it; DORMANT still needs a dark screen, one core and its
 * clock/domain checks (deep_idle_audio for the audio clock). Off by default until a meter or an
 * A/B night shows it saves more than it risks (xruns); it applies from the next lease write. */
static bool dormant_playback;
module_param(dormant_playback, bool, 0644);
static bool y2_lease_blocks_idle(const char *name)
{
	if (!strcmp(name, "Idle")) return false;
	return !(READ_ONCE(dormant_playback) && !strcmp(name, "PlaybackNormal"));
}
static bool y2_playback_is_soft(const char *name)
{
	return READ_ONCE(soft_playback) && !strcmp(name, "PlaybackNormal");
}

static void y2_workload_idle(struct y2_workload *hint)
{
	y2_workload_idle_blocker(hint, false);
	strscpy(hint->name, "Idle", sizeof(hint->name));
	hint->deadline = 0;
	freq_qos_update_request(&hint->minimum, 0);
	cpu_latency_qos_update_request(&hint->latency, PM_QOS_DEFAULT_VALUE);
}

static void y2_workload_expire(struct work_struct *work)
{
	struct y2_workload *hint = container_of(to_delayed_work(work), struct y2_workload, expiry);
	mutex_lock(&hint->lock);
	if (hint->deadline && time_before(jiffies, hint->deadline))
		mod_delayed_work(system_wq, &hint->expiry, hint->deadline - jiffies);
	else y2_workload_idle(hint);
	mutex_unlock(&hint->lock);
}

static int y2_workload_open(struct inode *inode, struct file *file)
{
	struct y2_workload *hint;
	int ret;
	hint = kzalloc(sizeof(*hint), GFP_KERNEL);
	if (!hint) return -ENOMEM;
	hint->policy = cpufreq_cpu_get(0);
	if (!hint->policy) { ret = -EAGAIN; goto free; }
	ret = freq_qos_add_request(&hint->policy->constraints, &hint->minimum, FREQ_QOS_MIN, 0);
	if (ret < 0) goto put;
	ret = freq_qos_add_request(&hint->policy->constraints, &hint->maximum, FREQ_QOS_MAX, FREQ_QOS_MAX_DEFAULT_VALUE);
	if (ret < 0) goto minimum;
	mutex_init(&hint->lock);
	INIT_DELAYED_WORK(&hint->expiry, y2_workload_expire);
	cpu_latency_qos_add_request(&hint->latency, PM_QOS_DEFAULT_VALUE);
	strscpy(hint->name, "Idle", sizeof(hint->name));
	mutex_lock(&leases_lock);
	list_add_tail(&hint->node, &leases);
	mutex_unlock(&leases_lock);
	file->private_data = hint;
	return nonseekable_open(inode, file);
minimum:
	freq_qos_remove_request(&hint->minimum);
put:
	cpufreq_cpu_put(hint->policy);
free:
	kfree(hint);
	return ret;
}

static ssize_t y2_workload_write(struct file *file, const char __user *buffer,
			       size_t bytes, loff_t *offset)
{
	struct y2_workload *hint = file->private_data;
	char input[64], name[32], extra;
	unsigned ms, floor = 0;
	int latency = PM_QOS_DEFAULT_VALUE, ret;
	if (!bytes || bytes >= sizeof(input)) return -EINVAL;
	if (copy_from_user(input, buffer, bytes)) return -EFAULT;
	input[bytes] = 0;
	if (sscanf(input, "%31s %u %c", name, &ms, &extra) != 2 || !ms || ms > 30000)
		return -EINVAL;
	if (!strcmp(name, "Idle") || !strcmp(name, "PlaybackNormal")) {
		/* No unmeasured playback floor. schedutil follows actual demand. */
	} else if (!strcmp(name, "Interactive") || !strcmp(name, "ArtworkDecode")) {
		if (!strcmp(name, "Interactive") && ms > 500) return -EINVAL;
		floor = 747500; latency = 1000;
	} else if (!strcmp(name, "PlaybackHeavy")) {
		floor = 747500; latency = 1000;
	} else if (!strcmp(name, "LibraryScan")) {
		floor = 747500;
	} else if (!strcmp(name, "NetworkTransfer") || !strcmp(name, "Maintenance")) {
		floor = 598000;
	} else return -EINVAL;
	/* Restore available cores before acknowledging a real workload lease.
	 * Never hold hint/QoS locks across the hotplug transition. */
	if (strcmp(name, "Idle")) {
		/* A renewal of live dark playback is not a new workload: the cores it was granted are
		 * already settled, and restoring on every 1-s renewal would undo every park. The first
		 * write of a playback run, after any other lease, or with the screen lit restores. */
		bool renewal = false;
		if (y2_playback_is_soft(name) && y2_backlight_dark()) {
			mutex_lock(&hint->lock);
			renewal = hint->deadline && time_before(jiffies, hint->deadline) &&
				  !strcmp(hint->name, name);
			mutex_unlock(&hint->lock);
		}
		if (!renewal) {
			ret = y2_system_idle_restore();
			if (ret) return ret;
		}
	}
	mutex_lock(&hint->lock);
	ret = freq_qos_update_request(&hint->minimum, floor);
	if (ret >= 0) {
		y2_workload_idle_blocker(hint, y2_lease_blocks_idle(name));
		strscpy(hint->name, name, sizeof(hint->name));
		hint->deadline = jiffies + msecs_to_jiffies(ms);
		cpu_latency_qos_update_request(&hint->latency, latency);
		mod_delayed_work(system_wq, &hint->expiry, msecs_to_jiffies(ms));
	}
	mutex_unlock(&hint->lock);
	return ret < 0 ? ret : bytes;
}

static int y2_workload_release(struct inode *inode, struct file *file)
{
	struct y2_workload *hint = file->private_data;
	mutex_lock(&leases_lock);
	list_del(&hint->node);
	mutex_unlock(&leases_lock);
	cancel_delayed_work_sync(&hint->expiry);
	y2_workload_idle_blocker(hint, false);
	cpu_latency_qos_remove_request(&hint->latency);
	freq_qos_remove_request(&hint->minimum);
	freq_qos_remove_request(&hint->maximum);
	cpufreq_cpu_put(hint->policy);
	kfree(hint);
	return 0;
}

/* A live lease that is soft (`soft`) or hard (!soft) for parking. Idle and expired leases are neither. */
static bool y2_workload_live(bool soft)
{
	struct y2_workload *hint; bool found = false;
	mutex_lock(&leases_lock);
	list_for_each_entry(hint, &leases, node) {
		mutex_lock(&hint->lock);
		found = hint->deadline && time_before(jiffies, hint->deadline) && strcmp(hint->name, "Idle") &&
			y2_playback_is_soft(hint->name) == soft;
		mutex_unlock(&hint->lock);
		if (found) break;
	}
	mutex_unlock(&leases_lock);
	return found;
}
/* Any lease that keeps the parking coordinator from parking (and restores what it parked). */
bool y2_workload_parking_blocked(void) { return y2_workload_live(false); }
/* Dark-capable ordinary playback: allowed to coexist with parked cores. */
bool y2_workload_playing(void) { return y2_workload_live(true); }
static int leases_get(char *buf, const struct kernel_param *kp)
{
	struct y2_workload *hint;
	int used = 0;
	mutex_lock(&leases_lock);
	list_for_each_entry(hint, &leases, node) {
		if (used > PAGE_SIZE - 128) break;
		mutex_lock(&hint->lock);
		used += scnprintf(buf + used, PAGE_SIZE - used, "%s remaining_ms=%u min_khz=%d\n",
			hint->name, hint->deadline && time_before(jiffies, hint->deadline) ?
			jiffies_to_msecs(hint->deadline - jiffies) : 0, hint->minimum.pnode.prio);
		mutex_unlock(&hint->lock);
	}
	mutex_unlock(&leases_lock);
	return used;
}
static const struct kernel_param_ops leases_ops = { .get = leases_get };
module_param_cb(leases, &leases_ops, NULL, 0400);
static const struct file_operations y2_workload_ops = {
	.owner = THIS_MODULE, .open = y2_workload_open, .write = y2_workload_write,
	.release = y2_workload_release,
};
static struct miscdevice y2_workload_device = {
	.minor = MISC_DYNAMIC_MINOR, .name = "y2-workload", .mode = 0600,
	.fops = &y2_workload_ops,
};
static int __init y2_workload_init(void)
{
	if (!of_machine_is_compatible("innioasis,y2")) return -ENODEV;
	return misc_register(&y2_workload_device);
}
device_initcall(y2_workload_init);
MODULE_LICENSE("GPL");
