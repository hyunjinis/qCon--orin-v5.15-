// SPDX-License-Identifier: GPL-2.0
/*
 * PACE Driver
 *
 * Per-container credit scheduler on the Linux bridge (adopted from qCon)
 * and the /proc/oslab interface used by the modified kubelet and the
 * Priority Mapper.
 *
 * A vif is created automatically when a port joins the container bridge
 * (module parameter "bridge", default cni0), i.e. when a pod's veth is
 * attached by the CNI plugin, and removed when the port leaves it. Ports of
 * other bridges, such as the Jetson USB ports on l4tbr0, get no vif and are
 * not rate controlled. kubelet fills in the vif of the pods it manages.
 *
 *   /proc/oslab/vif<N>/ifname            r   host-side interface name
 *   /proc/oslab/vif<N>/image_size        rw  container image size (bytes),
 *                                            written by kubelet
 *   /proc/oslab/vif<N>/weight            rw  proportional share
 *   /proc/oslab/vif<N>/min_credit        rw  minimum rate, % of max_cap
 *   /proc/oslab/vif<N>/max_credit        rw  maximum rate, % of max_cap
 *   /proc/oslab/vif<N>/remaining_credit  r
 *   /proc/oslab/vif<N>/used_credit       rw
 *
 * vif numbers are never reused while the module is loaded. Use the ifname
 * entry, not the number, to find the vif that belongs to a container.
 *
 * Requires bridge.ko built from this tree (net/bridge/br_pace.c).
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/netdevice.h>
#include <linux/proc_fs.h>
#include <linux/rcupdate.h>
#include <linux/rtnetlink.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/uaccess.h>

#include "../br_private.h"

/* Max Cap: link capacity in credits (bytes) per period.
 * Default = 1 Gbit/s x 200 ms = 25,000,000 bytes.
 */
static unsigned int max_cap = 25000000;
module_param(max_cap, uint, 0644);
MODULE_PARM_DESC(max_cap, "Link capacity in bytes per period (default 25000000 = 1 Gbit/s x 200 ms)");

static unsigned int period_ms = 200;
module_param(period_ms, uint, 0644);
MODULE_PARM_DESC(period_ms, "Credit allocation period in ms (default 200)");

static char *bridge = "cni0";
module_param(bridge, charp, 0444);
MODULE_PARM_DESC(bridge, "Container bridge whose ports get a vif (default cni0)");

static bool debug_log = true;
module_param(debug_log, bool, 0644);
MODULE_PARM_DESC(debug_log, "Print per-vif credit state every 10 periods (default on)");

enum pace_attr {
	PACE_IFNAME,
	PACE_IMAGE_SIZE,
	PACE_WEIGHT,
	PACE_MIN_CREDIT,
	PACE_MAX_CREDIT,
	PACE_REMAINING_CREDIT,
	PACE_USED_CREDIT,
	PACE_NR_ATTRS,
};

static const struct {
	const char *name;
	umode_t mode;
} pace_attr_def[PACE_NR_ATTRS] = {
	[PACE_IFNAME]		= { "ifname",		0444 },
	[PACE_IMAGE_SIZE]	= { "image_size",	0666 },
	[PACE_WEIGHT]		= { "weight",		0666 },
	[PACE_MIN_CREDIT]	= { "min_credit",	0666 },
	[PACE_MAX_CREDIT]	= { "max_credit",	0666 },
	[PACE_REMAINING_CREDIT]	= { "remaining_credit",	0444 },
	[PACE_USED_CREDIT]	= { "used_credit",	0666 },
};

struct pace_vif;

/* proc file private data: which vif and which attribute */
struct pace_attr_ref {
	struct pace_vif *vif;
	enum pace_attr attr;
};

struct pace_vif {
	struct list_head list;		/* pace_vif_list, under pace_lock */
	struct rcu_head rcu;
	struct net_bridge_port *p;
	int id;
	char name[16];			/* "vif<id>" */
	char ifname[IFNAMSIZ];
	struct proc_dir_entry *dir;
	struct pace_attr_ref refs[PACE_NR_ATTRS];

	/* protected by pace_lock */
	u64 image_size;
	unsigned int weight;
	unsigned int min_credit;	/* % of max_cap, 0 = unset */
	unsigned int max_credit;	/* % of max_cap, 0 = unset */
	unsigned int remaining_credit;
	unsigned int used_credit;
};

static DEFINE_SPINLOCK(pace_lock);
static LIST_HEAD(pace_vif_list);
static unsigned int pace_num_vif;	/* under pace_lock */
static unsigned int pace_total_weight;	/* under pace_lock */
static unsigned long pace_tick;		/* under pace_lock */
static int pace_next_id = 1;		/* under RTNL */

static struct proc_dir_entry *pace_proc_root;
static struct timer_list pace_timer;
static bool pace_stopping;

/* ------------------------------------------------------------------ */
/* Credit allocation (same policy as the previous vif.c)               */
/* ------------------------------------------------------------------ */

static void pace_credit_accounting(struct timer_list *t)
{
	struct pace_vif *vif;
	unsigned int total, credit_total, credit_fair;
	unsigned int min_calc, max_calc;
	bool dump;

	spin_lock(&pace_lock);
	pace_tick++;
	total = pace_total_weight;
	credit_total = max_cap;

	if (list_empty(&pace_vif_list) || total == 0)
		goto out;

	dump = debug_log && (pace_tick % 10 == 9);

	list_for_each_entry(vif, &pace_vif_list, list) {
		vif->remaining_credit = 0;
		if (pace_tick % 10 == 0)
			vif->used_credit = 0;

		/* Step 1: minimum guarantee */
		if (vif->min_credit) {
			min_calc = (max_cap / 100) * vif->min_credit;
			if (pace_num_vif == 1) {
				vif->remaining_credit = max_cap;
			} else if (vif->remaining_credit < min_calc) {
				unsigned int need = min_calc - vif->remaining_credit;

				credit_total = credit_total > need ? credit_total - need : 0;
				vif->remaining_credit = min_calc;
				total = total > vif->weight ? total - vif->weight : 0;
			}
		}
		/* maximum limit */
		if (vif->max_credit) {
			max_calc = (max_cap / 100) * vif->max_credit;
			if (pace_num_vif == 1) {
				vif->remaining_credit = max_cap;
			} else if (vif->remaining_credit > max_calc) {
				credit_total += vif->remaining_credit - max_calc;
				vif->remaining_credit = max_calc;
				total = total > vif->weight ? total - vif->weight : 0;
			}
		}

		if (vif->remaining_credit > 0)
			continue;

		/* Step 2: fair share by weight */
		if (total > 0)
			credit_fair = (unsigned int)div_u64((u64)credit_total * vif->weight +
							    (total - 1), total);
		else
			credit_fair = 0;

		vif->remaining_credit = pace_num_vif > 1 ? credit_fair : max_cap;
	}

	if (dump) {
		list_for_each_entry(vif, &pace_vif_list, list)
			pr_info("KNU: vif_id:%d, weight:%u, min:%u, max:%u, credit:%u, used:%u, credit_total:%u\n",
				vif->id, vif->weight, vif->min_credit, vif->max_credit,
				vif->remaining_credit, vif->used_credit, credit_total);
	}
out:
	spin_unlock(&pace_lock);
	if (!READ_ONCE(pace_stopping))
		mod_timer(&pace_timer, jiffies + msecs_to_jiffies(period_ms));
}

/* Called for every frame a container sends into the bridge (RCU held). */
static bool pace_pay(struct net_bridge_port *p, struct sk_buff *skb)
{
	struct pace_vif *vif = READ_ONCE(p->vif);
	bool ok = true;

	if (!vif)
		return true;

	spin_lock_bh(&pace_lock);
	if (pace_num_vif == 1 || vif->remaining_credit == max_cap) {
		/* a single container owns the whole link */
	} else if (vif->remaining_credit < skb->len) {
		ok = false;
	} else {
		vif->remaining_credit -= skb->len;
	}
	if (ok)
		vif->used_credit += skb->len;
	spin_unlock_bh(&pace_lock);

	return ok;
}

/* ------------------------------------------------------------------ */
/* /proc/oslab                                                         */
/* ------------------------------------------------------------------ */

static ssize_t pace_proc_read(struct file *file, char __user *buf,
			      size_t count, loff_t *ppos)
{
	struct pace_attr_ref *ref = PDE_DATA(file_inode(file));
	struct pace_vif *vif = ref->vif;
	char tmp[32];
	u64 val = 0;
	int len;

	if (ref->attr == PACE_IFNAME) {
		len = scnprintf(tmp, sizeof(tmp), "%s\n", vif->ifname);
		return simple_read_from_buffer(buf, count, ppos, tmp, len);
	}

	spin_lock_bh(&pace_lock);
	switch (ref->attr) {
	case PACE_IMAGE_SIZE:		val = vif->image_size; break;
	case PACE_WEIGHT:		val = vif->weight; break;
	case PACE_MIN_CREDIT:		val = vif->min_credit; break;
	case PACE_MAX_CREDIT:		val = vif->max_credit; break;
	case PACE_REMAINING_CREDIT:	val = vif->remaining_credit; break;
	case PACE_USED_CREDIT:		val = vif->used_credit; break;
	default:			break;
	}
	spin_unlock_bh(&pace_lock);

	len = scnprintf(tmp, sizeof(tmp), "%llu\n", val);
	return simple_read_from_buffer(buf, count, ppos, tmp, len);
}

static ssize_t pace_proc_write(struct file *file, const char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct pace_attr_ref *ref = PDE_DATA(file_inode(file));
	struct pace_vif *vif = ref->vif;
	u64 val;
	int err;

	if (ref->attr == PACE_IFNAME || ref->attr == PACE_REMAINING_CREDIT)
		return -EPERM;

	err = kstrtou64_from_user(buf, count, 10, &val);
	if (err)
		return err;

	switch (ref->attr) {
	case PACE_WEIGHT:
	case PACE_USED_CREDIT:
		if (val > UINT_MAX)
			return -ERANGE;
		break;
	case PACE_MIN_CREDIT:
	case PACE_MAX_CREDIT:
		if (val > 100)
			return -ERANGE;
		break;
	default:
		break;
	}

	spin_lock_bh(&pace_lock);
	switch (ref->attr) {
	case PACE_IMAGE_SIZE:
		vif->image_size = val;
		break;
	case PACE_WEIGHT:
		pace_total_weight = pace_total_weight - vif->weight + (unsigned int)val;
		vif->weight = val;
		break;
	case PACE_MIN_CREDIT:
		vif->min_credit = val;
		break;
	case PACE_MAX_CREDIT:
		vif->max_credit = val;
		break;
	case PACE_USED_CREDIT:
		vif->used_credit = val;
		break;
	default:
		break;
	}
	spin_unlock_bh(&pace_lock);

	if (debug_log)
		pr_info("%s (%s): %s=%llu\n", vif->name, vif->ifname,
			pace_attr_def[ref->attr].name, val);

	return count;
}

static const struct proc_ops pace_proc_ops = {
	.proc_read	= pace_proc_read,
	.proc_write	= pace_proc_write,
	.proc_lseek	= default_llseek,
};

/* ------------------------------------------------------------------ */
/* Bridge port lifecycle (RTNL held)                                   */
/* ------------------------------------------------------------------ */

static void pace_vif_destroy(struct pace_vif *vif)
{
	WRITE_ONCE(vif->p->vif, NULL);	/* no new pay() will see it */

	proc_remove(vif->dir);		/* waits for running proc handlers */

	spin_lock_bh(&pace_lock);
	list_del(&vif->list);
	pace_num_vif--;
	pace_total_weight -= vif->weight;
	spin_unlock_bh(&pace_lock);

	kfree_rcu(vif, rcu);		/* pay() may still hold it under RCU */
}

/* Create the vif of a bridge port. RTNL held. */
static int pace_vif_create(struct net_bridge_port *p)
{
	struct pace_vif *vif;
	int i;

	ASSERT_RTNL();
	if (p->vif)
		return -EEXIST;

	vif = kzalloc(sizeof(*vif), GFP_KERNEL);
	if (!vif) {
		pr_err("no memory for vif of %s\n", p->dev->name);
		return -ENOMEM;
	}

	vif->p = p;
	vif->id = pace_next_id++;
	vif->weight = 1;
	snprintf(vif->name, sizeof(vif->name), "vif%d", vif->id);
	strscpy(vif->ifname, p->dev->name, sizeof(vif->ifname));

	spin_lock_bh(&pace_lock);
	list_add(&vif->list, &pace_vif_list);
	pace_num_vif++;
	pace_total_weight += vif->weight;
	spin_unlock_bh(&pace_lock);

	vif->dir = proc_mkdir(vif->name, pace_proc_root);
	if (!vif->dir)
		goto fail;

	for (i = 0; i < PACE_NR_ATTRS; i++) {
		vif->refs[i].vif = vif;
		vif->refs[i].attr = i;
		if (!proc_create_data(pace_attr_def[i].name, pace_attr_def[i].mode,
				      vif->dir, &pace_proc_ops, &vif->refs[i]))
			goto fail;
	}

	WRITE_ONCE(p->vif, vif);	/* publish last: enables pay() */
	pr_info("new %s for %s\n", vif->name, vif->ifname);
	return 0;

fail:
	pr_err("failed to create /proc/oslab/%s for %s\n", vif->name, vif->ifname);
	pace_vif_destroy(vif);
	return -ENOMEM;
}

/* A port joined a bridge: give it a vif if it is the container bridge. */
static void pace_port_add(struct net_bridge_port *p)
{
	if (strcmp(p->br->dev->name, bridge))
		return;
	pace_vif_create(p);
}

static void pace_port_del(struct net_bridge_port *p)
{
	struct pace_vif *vif = p->vif;

	ASSERT_RTNL();
	if (!vif)
		return;

	pr_info("delete %s (%s)\n", vif->name, vif->ifname);
	pace_vif_destroy(vif);
}

static const struct br_pace_ops pace_ops = {
	.port_add	= pace_port_add,
	.port_del	= pace_port_del,
	.pay		= pace_pay,
};

/* ------------------------------------------------------------------ */

static int __init pace_init(void)
{
	int err;

	if (!max_cap || !period_ms)
		return -EINVAL;

	pace_proc_root = proc_mkdir("oslab", NULL);
	if (!pace_proc_root) {
		pr_err("failed to create /proc/oslab\n");
		return -ENOMEM;
	}

	timer_setup(&pace_timer, pace_credit_accounting, 0);

	err = br_pace_register(&pace_ops);	/* also adds existing ports */
	if (err) {
		pr_err("br_pace_register failed: %d\n", err);
		rtnl_lock();
		while (!list_empty(&pace_vif_list))
			pace_vif_destroy(list_first_entry(&pace_vif_list,
							  struct pace_vif, list));
		rtnl_unlock();
		proc_remove(pace_proc_root);
		rcu_barrier();
		return err;
	}

	mod_timer(&pace_timer, jiffies + msecs_to_jiffies(period_ms));
	pr_info("loaded: bridge=%s, max_cap=%u bytes/period, period=%u ms\n",
		bridge, max_cap, period_ms);
	return 0;
}

static void __exit pace_exit(void)
{
	WRITE_ONCE(pace_stopping, true);
	del_timer_sync(&pace_timer);

	rtnl_lock();
	br_pace_unregister();		/* no CPU is inside pace_pay() after this */
	while (!list_empty(&pace_vif_list))
		pace_vif_destroy(list_first_entry(&pace_vif_list,
						  struct pace_vif, list));
	rtnl_unlock();

	proc_remove(pace_proc_root);
	rcu_barrier();			/* finish pending kfree_rcu() */
	pr_info("unloaded\n");
}

module_init(pace_init);
module_exit(pace_exit);

MODULE_AUTHOR("Kyungpook National University OSLAB");
MODULE_DESCRIPTION("PACE Driver: credit-based container bandwidth control on the Linux bridge");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("2.2");
