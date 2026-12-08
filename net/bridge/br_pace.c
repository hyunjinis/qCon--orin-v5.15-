// SPDX-License-Identifier: GPL-2.0
/*
 * PACE bridge hooks.
 *
 * The bridge only exposes three hook points; all PACE policy (credit
 * accounting, /proc/oslab interface) lives in the out-of-tree PACE Driver
 * (net/bridge/pace/pace.ko), which registers a struct br_pace_ops here.
 *
 *  - port_add: called at the end of a successful br_add_if()  (RTNL held)
 *  - port_del: called at the start of del_nbp()                (RTNL held)
 *  - pay:      called from br_handle_frame() for every ingress
 *              frame of a port, i.e. traffic a container sends (RCU held)
 */

#include <linux/netdevice.h>
#include <linux/rtnetlink.h>
#include <net/net_namespace.h>

#include "br_private.h"

const struct br_pace_ops __rcu *br_pace_ops __read_mostly;

void br_pace_port_add(struct net_bridge_port *p)
{
	const struct br_pace_ops *ops = rtnl_dereference(br_pace_ops);

	if (ops)
		ops->port_add(p);
}

void br_pace_port_del(struct net_bridge_port *p)
{
	const struct br_pace_ops *ops = rtnl_dereference(br_pace_ops);

	if (ops)
		ops->port_del(p);
}

/*
 * Install @ops and replay port_add for the bridge ports that already exist
 * in init_net (container veths and cni0 live there).
 */
int br_pace_register(const struct br_pace_ops *ops)
{
	struct net_device *dev;

	if (!ops || !ops->port_add || !ops->port_del || !ops->pay)
		return -EINVAL;

	rtnl_lock();
	if (rtnl_dereference(br_pace_ops)) {
		rtnl_unlock();
		return -EBUSY;
	}
	rcu_assign_pointer(br_pace_ops, ops);

	for_each_netdev(&init_net, dev) {
		struct net_bridge_port *p;

		if (!netif_is_bridge_port(dev))
			continue;
		p = br_port_get_rtnl(dev);
		if (p)
			ops->port_add(p);
	}
	rtnl_unlock();
	return 0;
}
EXPORT_SYMBOL_GPL(br_pace_register);

/*
 * Remove the hooks. Caller must hold RTNL, so no port can be added or
 * deleted until it has released its own per-port state. On return no CPU
 * is still inside ops->pay().
 */
void br_pace_unregister(void)
{
	ASSERT_RTNL();
	RCU_INIT_POINTER(br_pace_ops, NULL);
	synchronize_net();
}
EXPORT_SYMBOL_GPL(br_pace_unregister);
