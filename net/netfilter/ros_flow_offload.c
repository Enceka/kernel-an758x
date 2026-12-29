// SPDX-License-Identifier: GPL-2.0-only
/* Opt-in RouterOS flow offload for AN7581 Ethernet ports. */
#include <linux/init.h>
#include <linux/netdevice.h>
#include <linux/netfilter_ipv4.h>
#include <linux/of.h>
#include <net/dsa.h>
#include <net/ip.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_flow_table.h>
#include <net/netfilter/nf_tables.h>
#include <net/netfilter/nf_tables_ipv4.h>
#include <net/netfilter/nf_tables_ipv6.h>

static bool ros_ppe __initdata;

static int __init ros_ppe_setup(char *arg)
{
	return !kstrtobool(arg, &ros_ppe);
}
__setup("ros_ppe=", ros_ppe_setup);

static struct nft_flowtable ros_ft = {
	.hook_list = LIST_HEAD_INIT(ros_ft.hook_list),
	.data = {
		.type = &nf_flowtable_inet,
		.flags = NF_FLOWTABLE_HW_OFFLOAD | NF_FLOWTABLE_COUNTER,
	},
};

struct ros_port {
	struct nft_hook hook;
	struct nf_hook_ops ingress;
	bool provider;
};

static int ros_add_port(struct net_device *dev, bool provider)
{
	struct ros_port *port;
	int err;

	list_for_each_entry(port, &ros_ft.hook_list, hook.list) {
		if (port->ingress.dev == dev)
			return 0;
	}

	port = kzalloc_obj(*port);
	if (!port)
		return -ENOMEM;

	INIT_LIST_HEAD(&port->hook.ops_list);
	port->provider = provider;
	port->ingress.dev = dev;
	port->ingress.pf = NFPROTO_NETDEV;
	port->ingress.hooknum = NF_NETDEV_INGRESS;
	port->ingress.hook = nf_flowtable_inet.hook;
	port->ingress.priv = &ros_ft.data;

	/* One GDM callback serves both directions, including DSA redirects. */
	if (provider) {
		err = nf_flow_table_offload_setup(&ros_ft.data, dev, FLOW_BLOCK_BIND);
		if (err)
			goto free;
	}

	err = nf_register_net_hook(&init_net, &port->ingress);
	if (err) {
		if (provider)
			nf_flow_table_offload_setup(&ros_ft.data, dev, FLOW_BLOCK_UNBIND);
		goto free;
	}

	list_add(&port->ingress.list, &port->hook.ops_list);
	list_add_rcu(&port->hook.list, &ros_ft.hook_list);
	return 0;
free:
	kfree(port);
	return err;
}

static void ros_remove_port(struct net_device *dev)
{
	struct ros_port *port;

	list_for_each_entry(port, &ros_ft.hook_list, hook.list) {
		if (port->ingress.dev != dev)
			continue;

		list_del_rcu(&port->hook.list);
		nf_unregister_net_hook(&init_net, &port->ingress);
		synchronize_net();
		nf_flow_table_cleanup(dev);
		if (port->provider)
			nf_flow_table_offload_setup(&ros_ft.data, dev, FLOW_BLOCK_UNBIND);
		kfree(port);
		return;
	}
}

static int ros_port_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);
	struct device_node *node = dev->dev.of_node;
	const char *name;
	bool provider;
	u32 id;
	int err;

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;
	if (event == NETDEV_DOWN || event == NETDEV_UNREGISTER) {
		ros_remove_port(dev);
		return NOTIFY_DONE;
	}
	if (event != NETDEV_UP ||
	    of_property_read_string(node, "ros-name", &name) ||
	    !str_has_prefix(name, "ether"))
		return NOTIFY_DONE;

	/* GDM4 is the external Ethernet MAC. GDM2 serves the optical link. */
	provider = of_device_is_compatible(node, "airoha,eth-mac") &&
		   !of_property_read_u32(node, "reg", &id) && id == 4;
	if (!provider && !dsa_user_dev_check(dev))
		return NOTIFY_DONE;

	err = ros_add_port(dev, provider);
	if (err)
		netdev_warn(dev, "flowtable attachment failed: %d\n", err);
	return NOTIFY_DONE;
}

static struct notifier_block ros_port_nb = {
	.notifier_call = ros_port_event,
};

static unsigned int ros_forward(void *priv, struct sk_buff *skb,
				const struct nf_hook_state *state)
{
	enum ip_conntrack_info info;
	struct nft_pktinfo pkt;
	struct nf_conn *ct;
	u8 proto;

	if (skb->mark)
		return NF_ACCEPT;

	ct = nf_ct_get(skb, &info);
	if (!ct || (info != IP_CT_ESTABLISHED && info != IP_CT_ESTABLISHED_REPLY) ||
	    ct->status & (IPS_DST_NAT | IPS_OFFLOAD | IPS_DYING) ||
	    !test_bit(IPS_ASSURED_BIT, &ct->status))
		return NF_ACCEPT;

	/* A UDP download may become assured on the reply path only. */
	if (info == IP_CT_ESTABLISHED_REPLY) {
		if (nf_ct_protonum(ct) != IPPROTO_UDP ||
		    !netif_is_bridge_master(state->out))
			return NF_ACCEPT;
	} else if (!netif_is_bridge_master(state->in)) {
		return NF_ACCEPT;
	}

	nft_set_pktinfo(&pkt, skb, state);
	if (state->pf == NFPROTO_IPV4) {
		if (!(ct->status & IPS_SRC_NAT) || ip_is_fragment(ip_hdr(skb)))
			return NF_ACCEPT;
		proto = ip_hdr(skb)->protocol;
		nft_set_pktinfo_ipv4(&pkt);
	} else {
		if (ct->status & IPS_NAT_MASK)
			return NF_ACCEPT;
		/* Leave extension headers and fragments on the slow path. */
		proto = ipv6_hdr(skb)->nexthdr;
		nft_set_pktinfo_ipv6(&pkt);
	}
	if (proto != IPPROTO_TCP && proto != IPPROTO_UDP)
		return NF_ACCEPT;
#ifdef CONFIG_NF_CONNTRACK_MARK
	if (READ_ONCE(ct->mark))
		return NF_ACCEPT;
#endif

	nft_flow_offload_add(&ros_ft, &pkt);
	return NF_ACCEPT;
}

static const struct nf_hook_ops ros_forward_hooks[] = {
	{
		.hook = ros_forward,
		.pf = NFPROTO_IPV4,
		.hooknum = NF_INET_FORWARD,
		.priority = NF_IP_PRI_LAST,
	},
	{
		.hook = ros_forward,
		.pf = NFPROTO_IPV6,
		.hooknum = NF_INET_FORWARD,
		.priority = NF_IP_PRI_LAST,
	},
};

static int __init ros_flow_init(void)
{
	int err;

	if (!ros_ppe || !of_machine_is_compatible("airoha,en7581"))
		return 0;

	write_pnet(&ros_ft.data.net, &init_net);
	err = nf_flow_table_init(&ros_ft.data);
	if (err)
		return err;

	err = register_netdevice_notifier(&ros_port_nb);
	if (err)
		goto free;

	err = nf_register_net_hooks(&init_net, ros_forward_hooks,
				    ARRAY_SIZE(ros_forward_hooks));
	if (!err)
		return 0;

	unregister_netdevice_notifier(&ros_port_nb);
free:
	nf_flow_table_free(&ros_ft.data);
	return err;
}
late_initcall_sync(ros_flow_init);
