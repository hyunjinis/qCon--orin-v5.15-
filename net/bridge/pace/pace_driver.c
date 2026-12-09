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

#define MAX_CREDIT	11500000ULL
#define PERIOD_MS	100
#define CNI_BRIDGE	"cni0"

struct pace_vif {
	struct list_head vif_list;
	struct rcu_head rcu;
	struct net_bridge_port *p;
	int id;
	char name[16];
	char ifname[IFNAMSIZ];
	struct proc_dir_entry *dir;

	unsigned int weight;
	unsigned int min_credit;
	unsigned int max_credit;
	u64 remaining_credit;
	u64 share_credit;
	u64 alloc_credit;
	unsigned int used_credit;
	u64 image_size;
};

struct credit_allocator {
	unsigned int total_weight;
	u64 credit_balance;
	unsigned int num_vif;
	struct timer_list account_timer;
	spinlock_t active_vif_list_lock;
};

static struct credit_allocator ca;
static struct credit_allocator *CA = &ca;
static LIST_HEAD(active_vif_list);
static int vif_cnt = 1;
static unsigned long counter;
static bool stopping;

static struct proc_dir_entry *proc_root_dir;

static void credit_accounting(struct timer_list *timer)
{
	struct pace_vif *temp_vif, *next_vif;
	u64 total, weight_left, credit_fair;
	u64 min_credit_calc, max_credit_calc;
	s64 credit_total, credit_left = 0;
	s64 share_total = MAX_CREDIT;
	u64 share_weight, share;
	bool seen = false, bound;

	spin_lock(&CA->active_vif_list_lock);
	counter++;

	total = CA->total_weight;
	weight_left = total;
	share_weight = total;
	if (list_empty(&active_vif_list) || total == 0)
		goto out;

	credit_total = MAX_CREDIT + CA->credit_balance;

	list_for_each_entry_safe(temp_vif, next_vif, &active_vif_list, vif_list) {
		if (counter % 10 == 0)
			temp_vif->used_credit = 0;

		if (total > 0 && credit_total > 0)
			credit_fair = div64_u64((u64)credit_total * temp_vif->weight +
						(total - 1), total);
		else
			credit_fair = 0;
		temp_vif->remaining_credit += credit_fair;
		temp_vif->alloc_credit = credit_fair;
		weight_left = weight_left > temp_vif->weight ?
			      weight_left - temp_vif->weight : 0;

		if (share_weight > 0 && share_total > 0)
			share = div64_u64((u64)share_total * temp_vif->weight +
					  (share_weight - 1), share_weight);
		else
			share = 0;
		min_credit_calc = (MAX_CREDIT / 100) * temp_vif->min_credit;
		max_credit_calc = (MAX_CREDIT / 100) * temp_vif->max_credit;
		bound = false;
		if (temp_vif->min_credit && share < min_credit_calc) {
			share = min_credit_calc;
			bound = true;
		} else if (temp_vif->max_credit && share > max_credit_calc) {
			share = max_credit_calc;
			bound = true;
		}
		if (bound) {
			share_total -= share;
			share_weight = share_weight > temp_vif->weight ?
				       share_weight - temp_vif->weight : 0;
		}
		temp_vif->share_credit = share;

		if (!temp_vif->min_credit && !temp_vif->max_credit) {
			if (temp_vif->remaining_credit - credit_fair >= share) {
				temp_vif->remaining_credit -= credit_fair;
				temp_vif->alloc_credit = 0;
				if (temp_vif->remaining_credit > MAX_CREDIT)
					temp_vif->remaining_credit = MAX_CREDIT;
				total = total > temp_vif->weight ? total - temp_vif->weight : 0;
				if (seen)
					list_move(&temp_vif->vif_list, &active_vif_list);
				if (CA->num_vif == 1)
					temp_vif->remaining_credit = MAX_CREDIT;
			} else {
				seen = true;
			}
		}

		if (temp_vif->min_credit &&
		    temp_vif->remaining_credit < min_credit_calc) {
			credit_total -= min_credit_calc - temp_vif->remaining_credit;
			credit_total -= credit_fair;
			temp_vif->alloc_credit += min_credit_calc - temp_vif->remaining_credit;
			temp_vif->remaining_credit = min_credit_calc;
			total = total > temp_vif->weight ? total - temp_vif->weight : 0;
			list_move(&temp_vif->vif_list, &active_vif_list);
			continue;
		}

		if (temp_vif->max_credit &&
		    temp_vif->remaining_credit > max_credit_calc) {
			credit_total += temp_vif->remaining_credit - max_credit_calc;
			credit_total -= credit_fair;
			temp_vif->alloc_credit -= min(temp_vif->alloc_credit,
						      temp_vif->remaining_credit - max_credit_calc);
			temp_vif->remaining_credit = max_credit_calc;
			total = total > temp_vif->weight ? total - temp_vif->weight : 0;
			list_move(&temp_vif->vif_list, &active_vif_list);
		}
	}

	CA->credit_balance = credit_left < MAX_CREDIT ? credit_left : MAX_CREDIT;

	if (counter % 10 == 9) {
		list_for_each_entry(temp_vif, &active_vif_list, vif_list)
			pr_info("KNU: vif_id:%d, weight:%u, min:%u, max:%u, credit:%llu, extra:%lld, used:%u\n",
				temp_vif->id, temp_vif->weight, temp_vif->min_credit,
				temp_vif->max_credit, temp_vif->share_credit,
				(s64)(temp_vif->alloc_credit - temp_vif->share_credit),
				temp_vif->used_credit);
		pr_info("KNU: credit_total:%lld, balance:%llu\n",
			credit_total, CA->credit_balance);
	}
out:
	spin_unlock(&CA->active_vif_list_lock);
	if (!READ_ONCE(stopping))
		mod_timer(&CA->account_timer, jiffies + msecs_to_jiffies(PERIOD_MS));
}

static bool pay_credit(struct net_bridge_port *p, struct sk_buff *skb)
{
	struct pace_vif *vif = READ_ONCE(p->vif);
	bool ok = true;

	if (!vif)
		return true;

	spin_lock_bh(&CA->active_vif_list_lock);
	if (CA->num_vif == 1)
		ok = true;
	else if (vif->remaining_credit < skb->len)
		ok = false;
	else {
		vif->remaining_credit -= skb->len;
		vif->used_credit += skb->len;
	}
	spin_unlock_bh(&CA->active_vif_list_lock);

	return ok;
}

static ssize_t vif_read(struct file *file, char __user *buf,
			size_t count, loff_t *ppos)
{
	const char *filename = file->f_path.dentry->d_name.name;
	struct pace_vif *vif = PDE_DATA(file_inode(file));
	char temp_buf[32];
	u64 value;
	int len;

	if (!strcmp(filename, "ifname")) {
		len = scnprintf(temp_buf, sizeof(temp_buf), "%s\n", vif->ifname);
		return simple_read_from_buffer(buf, count, ppos, temp_buf, len);
	}

	spin_lock_bh(&CA->active_vif_list_lock);
	if (!strcmp(filename, "min_credit"))
		value = vif->min_credit;
	else if (!strcmp(filename, "max_credit"))
		value = vif->max_credit;
	else if (!strcmp(filename, "weight"))
		value = vif->weight;
	else if (!strcmp(filename, "remaining_credit"))
		value = vif->remaining_credit;
	else if (!strcmp(filename, "used_credit"))
		value = vif->used_credit;
	else
		value = vif->image_size;
	spin_unlock_bh(&CA->active_vif_list_lock);

	len = scnprintf(temp_buf, sizeof(temp_buf), "%llu\n", value);
	return simple_read_from_buffer(buf, count, ppos, temp_buf, len);
}

static ssize_t vif_write(struct file *file, const char __user *user_buffer,
			 size_t count, loff_t *ppos)
{
	const char *filename = file->f_path.dentry->d_name.name;
	struct pace_vif *vif = PDE_DATA(file_inode(file));
	u64 value;
	int err;

	if (!strcmp(filename, "ifname") || !strcmp(filename, "remaining_credit"))
		return -EPERM;

	err = kstrtou64_from_user(user_buffer, count, 10, &value);
	if (err)
		return err;

	if ((!strcmp(filename, "min_credit") || !strcmp(filename, "max_credit")) &&
	    value > 100)
		return -ERANGE;
	if (strcmp(filename, "image_size") && value > UINT_MAX)
		return -ERANGE;

	spin_lock_bh(&CA->active_vif_list_lock);
	if (!strcmp(filename, "min_credit")) {
		vif->min_credit = value;
	} else if (!strcmp(filename, "max_credit")) {
		vif->max_credit = value;
	} else if (!strcmp(filename, "weight")) {
		CA->total_weight = CA->total_weight - vif->weight + (unsigned int)value;
		vif->weight = value;
	} else if (!strcmp(filename, "image_size")) {
		vif->image_size = value;
	} else if (!strcmp(filename, "used_credit")) {
		vif->used_credit = value;
	}
	spin_unlock_bh(&CA->active_vif_list_lock);

	pr_info("%s (%s): %s=%llu\n", vif->name, vif->ifname, filename, value);
	return count;
}

static const struct proc_ops vif_opt = {
	.proc_read	= vif_read,
	.proc_write	= vif_write,
	.proc_lseek	= default_llseek,
};

static void del_vif(struct net_bridge_port *p)
{
	struct pace_vif *vif = p->vif;

	ASSERT_RTNL();
	if (!vif)
		return;

	pr_info("delete %s (%s)\n", vif->name, vif->ifname);
	WRITE_ONCE(p->vif, NULL);

	proc_remove(vif->dir);

	spin_lock_bh(&CA->active_vif_list_lock);
	list_del(&vif->vif_list);
	CA->total_weight -= vif->weight;
	CA->num_vif--;
	spin_unlock_bh(&CA->active_vif_list_lock);

	kfree_rcu(vif, rcu);
}

static void new_vif(struct net_bridge_port *p)
{
	static const struct {
		const char *name;
		umode_t mode;
	} files[] = {
		{ "ifname",		0444 },
		{ "image_size",		0666 },
		{ "weight",		0666 },
		{ "min_credit",		0666 },
		{ "max_credit",		0666 },
		{ "remaining_credit",	0444 },
		{ "used_credit",	0666 },
	};
	struct pace_vif *vif;
	int i;

	ASSERT_RTNL();

	if (strcmp(p->br->dev->name, CNI_BRIDGE) || p->vif)
		return;

	vif = kzalloc(sizeof(*vif), GFP_KERNEL);
	if (!vif)
		return;

	vif->p = p;
	vif->id = vif_cnt++;
	vif->weight = 1;
	snprintf(vif->name, sizeof(vif->name), "vif%d", vif->id);
	strscpy(vif->ifname, p->dev->name, sizeof(vif->ifname));

	spin_lock_bh(&CA->active_vif_list_lock);
	list_add(&vif->vif_list, &active_vif_list);
	CA->total_weight += vif->weight;
	CA->num_vif++;
	spin_unlock_bh(&CA->active_vif_list_lock);
	WRITE_ONCE(p->vif, vif);

	vif->dir = proc_mkdir(vif->name, proc_root_dir);
	if (!vif->dir)
		goto fail;
	for (i = 0; i < ARRAY_SIZE(files); i++)
		if (!proc_create_data(files[i].name, files[i].mode, vif->dir,
				      &vif_opt, vif))
			goto fail;

	pr_info("new %s for %s\n", vif->name, vif->ifname);
	return;

fail:
	pr_err("failed to create /proc/oslab/%s\n", vif->name);
	del_vif(p);
}

static const struct br_pace_ops vif_ops = {
	.port_add	= new_vif,
	.port_del	= del_vif,
	.pay		= pay_credit,
};

static int __init vif_init(void)
{
	int err;

	spin_lock_init(&CA->active_vif_list_lock);
	timer_setup(&CA->account_timer, credit_accounting, 0);

	proc_root_dir = proc_mkdir("oslab", NULL);
	if (!proc_root_dir) {
		pr_err("failed to create /proc/oslab\n");
		return -ENOMEM;
	}

	err = br_pace_register(&vif_ops);
	if (err) {
		pr_err("br_pace_register failed: %d\n", err);
		proc_remove(proc_root_dir);
		return err;
	}

	mod_timer(&CA->account_timer, jiffies + msecs_to_jiffies(PERIOD_MS));
	pr_info("credit allocator init (bridge %s, MAX_CREDIT %llu, period %d ms)\n",
		CNI_BRIDGE, MAX_CREDIT, PERIOD_MS);
	return 0;
}

static void __exit vif_exit(void)
{
	struct pace_vif *vif, *next_vif;

	WRITE_ONCE(stopping, true);
	del_timer_sync(&CA->account_timer);

	rtnl_lock();
	br_pace_unregister();
	list_for_each_entry_safe(vif, next_vif, &active_vif_list, vif_list)
		del_vif(vif->p);
	rtnl_unlock();

	proc_remove(proc_root_dir);
	rcu_barrier();
	pr_info("credit allocator exit\n");
}

module_init(vif_init);
module_exit(vif_exit);

MODULE_AUTHOR("Kyungpook National University");
MODULE_DESCRIPTION("OSLAB");
MODULE_LICENSE("GPL v2");
MODULE_VERSION("ver 2.0");
