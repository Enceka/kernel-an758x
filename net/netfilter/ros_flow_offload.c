// SPDX-License-Identifier: GPL-2.0-only
/* Opt-in RouterOS flow offload for AN7581 PPE and ZX279133 NPPT. */
#include <linux/debugfs.h>
#include <linux/etherdevice.h>
#include <linux/init.h>
#include <linux/if_bridge.h>
#include <linux/if_arp.h>
#include <linux/netfilter_bridge.h>
#include <linux/soc/airoha/airoha_offload.h>
#include <net/switchdev.h>
#include <linux/netdevice.h>
#include <linux/netfilter/x_tables.h>
#include <linux/netfilter_ipv4.h>
#include <linux/of.h>
#include <net/dsa.h>
#include <net/ip.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_flow_table.h>
#include <net/netfilter/nf_tables.h>
#include <net/netfilter/nf_tables_ipv4.h>
#include <net/netfilter/nf_tables_ipv6.h>

static bool ros_ppe;
static bool ros_nppt __ro_after_init;
static bool ros_pon_blocked;
static bool ros_enabled = true;
static DEFINE_MUTEX(ros_filter_lock);
static u32 ros_filter_gen;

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

#if IS_BUILTIN(CONFIG_ZTE_ZX279133_FNOFFLOAD)
bool ros_nppt_flowtable(const struct nf_flowtable *table)
{
	return ros_nppt && table == &ros_ft.data;
}
#endif

/* RouterOS exposes etherN while the Linux netdev can be named ethN. */
static bool ros_ether_port(const struct device_node *node)
{
	const char *name;

	return !of_property_read_string(node, "ros-name", &name) &&
	       str_has_prefix(name, "ether");
}

#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
static struct airoha_ppe_dev __rcu *ros_bridge_ppe;
static bool ros_ppe_l2;
static bool ros_wifi_peer;
static bool ros_wifi = true;
static bool ros_fdb_registered;

static int __init ros_ppe_l2_setup(char *arg)
{
	return !kstrtobool(arg, &ros_ppe_l2);
}
__setup("ros_ppe_l2=", ros_ppe_l2_setup);

static void ros_bridge_flush(bool peers_only)
{
	rcu_read_lock();
	airoha_ppe_bridge_flush(rcu_dereference(ros_bridge_ppe), peers_only);
	rcu_read_unlock();
}

void ros_bridge_changed(void)
{
	if (rcu_access_pointer(ros_bridge_ppe))
		ros_bridge_flush(false);
}

static int ros_fdb_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	const struct switchdev_notifier_fdb_info *fdb = ptr;
	struct net_device *dev;

	if (event != SWITCHDEV_FDB_DEL_TO_DEVICE)
		return NOTIFY_DONE;

	dev = switchdev_notifier_info_to_dev(&fdb->info);
	if (dev && !net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	/* Only VLAN-unaware bridges can own leases. */
	if (fdb->vid)
		return NOTIFY_DONE;
	if (!dev || !fdb->addr ||
	    (!netif_is_bridge_master(dev) && !netif_is_bridge_port(dev))) {
		ros_bridge_flush(false);
		return NOTIFY_DONE;
	}

	rcu_read_lock();
	airoha_ppe_bridge_fdb_del(rcu_dereference(ros_bridge_ppe), dev->ifindex, fdb->addr);
	rcu_read_unlock();
	return NOTIFY_DONE;
}

static struct notifier_block ros_fdb_nb = {
	.notifier_call = ros_fdb_event,
};

static bool ros_port_attached(const struct net_device *dev)
{
	const struct nft_hook *hook;

	list_for_each_entry_rcu(hook, &ros_ft.hook_list, list)
		if (nft_hook_find_ops_rcu(hook, dev))
			return true;
	return false;
}

static void ros_bridge_learn(struct sk_buff *skb, struct net_device *in,
			     struct net_device *out, bool intra_bss)
{
	struct airoha_ppe_dev *ppe = rcu_dereference(ros_bridge_ppe);
	struct net_device *br;
	bool wifi_in, wifi_out;
	u32 generation;

	if (!ppe)
		return;
	if (!READ_ONCE(ros_filter_gen) || !READ_ONCE(ros_enabled) ||
	    !READ_ONCE(ros_ppe_l2) || !in || !out) {
		atomic64_inc(&ppe->l2.policy);
		return;
	}
	if (skb->mark) {
		atomic64_inc(&ppe->l2.mark);
		return;
	}
	if (skb_nfct(skb)) {
		atomic64_inc(&ppe->l2.ct);
		return;
	}
	if (!is_valid_ether_addr(eth_hdr(skb)->h_dest)) {
		atomic64_inc(&ppe->l2.multicast);
		return;
	}
	generation = READ_ONCE(ppe->bridge_gen);
	wifi_in = str_has_prefix(in->name, "wifi");
	wifi_out = str_has_prefix(out->name, "wifi");
	if ((wifi_in || wifi_out) && !READ_ONCE(ros_wifi)) {
		atomic64_inc(&ppe->l2.policy);
		return;
	}
	if (wifi_in && wifi_out && !READ_ONCE(ros_wifi_peer)) {
		atomic64_inc(&ppe->l2.policy);
		return;
	}
	if (in == out && (!wifi_in ||
			  (!intra_bss && !br_port_flag_is_set(in, BR_HAIRPIN_MODE)))) {
		atomic64_inc(&ppe->l2.port);
		return;
	}
	if ((!wifi_in && !ros_ether_port(in->dev.of_node)) ||
	    (!wifi_out && !ros_ether_port(out->dev.of_node)) ||
	    !ros_port_attached(in) || !ros_port_attached(out)) {
		atomic64_inc(&ppe->l2.port);
		return;
	}
	br = netdev_master_upper_dev_get_rcu(in);
	if (!br || !netif_is_bridge_master(br) ||
	    br != netdev_master_upper_dev_get_rcu(out)) {
		atomic64_inc(&ppe->l2.port);
		return;
	}
	if (br_vlan_enabled(br)) {
		atomic64_inc(&ppe->l2.vlan);
		return;
	}
	if (br_port_flag_is_set(in, BR_ISOLATED | BR_PORT_LOCKED) ||
	    br_port_flag_is_set(out, BR_ISOLATED | BR_PORT_LOCKED)) {
		atomic64_inc(&ppe->l2.locked);
		return;
	}
	if (!br_port_has_fdb_rcu(in, eth_hdr(skb)->h_source) ||
	    !br_port_has_fdb_rcu(out, eth_hdr(skb)->h_dest)) {
		atomic64_inc(&ppe->l2.fdb);
		return;
	}

	airoha_ppe_bridge_learn(ppe, skb, br, in, out, wifi_in, wifi_out, generation);
}

/* Called under RCU for unicast already selected for intra-BSS forwarding.
 * Present the same header layout as NF_BR_FORWARD on a private skb view.
 */
void ros_wifi_peer_learn(struct net_device *dev, struct sk_buff *skb)
{
	struct sk_buff *view;

	if (!READ_ONCE(ros_wifi_peer) || !READ_ONCE(ros_ppe_l2) ||
	    !READ_ONCE(ros_wifi) || !READ_ONCE(ros_enabled) ||
	    skb_headlen(skb) < ETH_HLEN)
		return;
	view = skb_clone(skb, GFP_ATOMIC);
	if (!view)
		return;
	view->protocol = eth_type_trans(view, dev);
	skb_reset_network_header(view);
	ros_bridge_learn(view, dev, dev, true);
	consume_skb(view);
}

static unsigned int ros_bridge_forward(void *priv, struct sk_buff *skb,
				       const struct nf_hook_state *state)
{
	ros_bridge_learn(skb, state->in, state->out, false);
	return NF_ACCEPT;
}
#else
static inline void ros_bridge_flush(bool peers_only) { }
#endif

static void ros_drain_flows(struct net_device *dev)
{
	/* GC skips pending hardware operations. Revisit those flows
	 * after the first pass has drained the workers.
	 */
	nf_flow_table_gc_cleanup(&ros_ft.data, dev);
	nf_flow_table_gc_cleanup(&ros_ft.data, dev);
}

static void ros_invalidate(void)
{
	u32 gen = ros_filter_gen;

	lockdep_assert_held(&ros_filter_lock);
	if (gen) {
		/* Drain packets that passed the previous FORWARD policy before
		 * invalidating both ingress shortcuts and their PPE entries.
		 */
		WRITE_ONCE(ros_filter_gen, 0);
		synchronize_net();
		ros_bridge_flush(false);
		ros_drain_flows(NULL);
		WRITE_ONCE(ros_filter_gen, gen + 1 ?: 1);
	}
}

void ros_flow_filter_changed(struct net *net)
{
	if (!net_eq(net, &init_net))
		return;

	mutex_lock(&ros_filter_lock);
	ros_invalidate();
	mutex_unlock(&ros_filter_lock);
}
EXPORT_SYMBOL_GPL(ros_flow_filter_changed);

static int ros_control_get(void *data, u64 *value)
{
	bool *flag = data;

	*value = READ_ONCE(*flag);
	return 0;
}

static int ros_control_set(void *data, u64 value)
{
	bool *flag = data;

	if (value > 1 || (!flag && !value))
		return -EINVAL;
	guard(mutex)(&ros_filter_lock);
	if (!ros_filter_gen)
		return -ENODEV;
	if (!flag) {
		ros_invalidate();
		return 0;
	}
	if (value == *flag)
		return 0;
#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
	if (flag == &ros_ppe_l2 || flag == &ros_wifi_peer) {
		if (!ros_fdb_registered)
			return -EOPNOTSUPP;
		WRITE_ONCE(*flag, value);
		if (!value) {
			synchronize_net();
			ros_bridge_flush(flag == &ros_wifi_peer);
		}
		return 0;
	}
#endif
	WRITE_ONCE(*flag, value);
	/* The routed table holds both directions of a connection. */
	if (!value)
		ros_invalidate();
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(ros_control_fops, ros_control_get, ros_control_set, "%llu\n");
DEFINE_DEBUGFS_ATTRIBUTE(ros_flush_fops, NULL, ros_control_set, "%llu\n");

#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
bool ros_ppe_pon_enabled(void)
{
	return ros_ppe;
}

/* The single GDM2 can sit below both PPP and VLAN devices. Quiesce
 * admission while the physical ifindex is being retired, including
 * hardware additions already queued by the previous mapping.
 */
void ros_ppe_pon_gate(struct net_device *dev, bool blocked)
{
	mutex_lock(&ros_filter_lock);
	WRITE_ONCE(ros_pon_blocked, blocked);
	if (blocked && ros_filter_gen) {
		synchronize_net();
		ros_drain_flows(dev);
	}
	mutex_unlock(&ros_filter_lock);
}

bool ros_ppe_wifi_enabled(void)
{
	return READ_ONCE(ros_wifi);
}

void ros_ppe_config_show(struct seq_file *m)
{
	seq_printf(m, "offload_enable %u\n", READ_ONCE(ros_enabled));
	seq_printf(m, "l2_offload %u\n", READ_ONCE(ros_ppe_l2));
	seq_printf(m, "wifi_peer_offload %u\n", READ_ONCE(ros_wifi_peer));
	seq_printf(m, "wifi_offload_enable %u\n", READ_ONCE(ros_wifi));
	seq_printf(m, "filter_generation %u\n", READ_ONCE(ros_filter_gen));
}

bool ros_ppe_debugfs_init(struct dentry *dir)
{
	if (!ros_ppe)
		return false;
	debugfs_create_file("offload_enable", 0600, dir, &ros_enabled, &ros_control_fops);
	debugfs_create_file("l2_offload", 0600, dir, &ros_ppe_l2, &ros_control_fops);
	debugfs_create_file("wifi_peer_offload", 0600, dir, &ros_wifi_peer, &ros_control_fops);
	debugfs_create_file("wifi_offload_enable", 0600, dir, &ros_wifi, &ros_control_fops);
	debugfs_create_file("flush", 0200, dir, NULL, &ros_flush_fops);
	return true;
}
#endif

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

	/* A single hardware callback serves every ingress on this table. */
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

#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
	if (!ros_nppt && provider && ros_fdb_registered)
		rcu_assign_pointer(ros_bridge_ppe, airoha_ppe_bridge_start(dev));
#endif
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
#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
		if (port->provider && !ros_nppt) {
			struct airoha_ppe_dev *ppe;

			ppe = rcu_replace_pointer(ros_bridge_ppe, NULL, lockdep_rtnl_is_held());
			synchronize_net();
			airoha_ppe_bridge_flush(ppe, false);
		} else {
			synchronize_net();
			ros_bridge_flush(false);
		}
#endif
		nf_unregister_net_hook(&init_net, &port->ingress);
		synchronize_net();
		/* NPPT is a hidden conduit, so no tuple carries its ifindex. */
		if (ros_nppt && port->provider)
			ros_flow_filter_changed(&init_net);
		else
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
	bool provider;
	u32 id;
	int err;

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;
	if (event == NETDEV_CHANGEUPPER || event == NETDEV_CHANGEADDR ||
	    event == NETDEV_CHANGENAME)
		ros_bridge_flush(false);
	/* PPP session IDs belong to the physical flow tuple. Tear down
	 * shortcuts before a redial can reuse the same IP endpoints.
	 */
	if (event == NETDEV_DOWN && dev->type == ARPHRD_PPP)
		ros_flow_filter_changed(dev_net(dev));
	if (event == NETDEV_DOWN || event == NETDEV_UNREGISTER) {
		ros_remove_port(dev);
		return NOTIFY_DONE;
	}
	if (event != NETDEV_UP)
		return NOTIFY_DONE;

	if (ros_nppt) {
		/* FLOW_DISSECTOR_KEY_META supplies the actual ingress, including
		 * UNI57, the direct SMACs, PON and WOE. Only bind the NPPT block
		 * once, even when both ends of a flow are bridge members.
		 */
		provider = of_device_is_compatible(node, "zte,zx279133-nppt");
		if (provider || ros_ether_port(node) ||
		    of_device_is_compatible(node, "zte,zx279133-pon"))
			goto attach;
#if IS_ENABLED(CONFIG_CFG80211)
		if (dev->ieee80211_ptr && dev->type == ARPHRD_ETHER)
			goto attach;
#endif
		return NOTIFY_DONE;
	}

	/* Share the Ethernet provider for PON and WDMA redirects. */
	if (of_property_read_bool(node, "airoha,pon-data-path") ||
	    (str_has_prefix(dev->name, "wifi") &&
	     dev->netdev_ops->ndo_fill_forward_path)) {
		provider = false;
		goto attach;
	}
	/* CU has no GDM4. Use its DSA conduit as the single PPE provider. */
	if (of_machine_is_compatible("fiberhome,hg5585f-cu") &&
	    of_device_is_compatible(node, "airoha,eth-mac") &&
	    !of_property_read_u32(node, "reg", &id) && id == 1) {
		provider = true;
		goto attach;
	}
	if (!ros_ether_port(node))
		return NOTIFY_DONE;

	/* GDM4 is the external Ethernet MAC. GDM2 serves the optical link. */
	provider = of_device_is_compatible(node, "airoha,eth-mac") &&
		   !of_property_read_u32(node, "reg", &id) && id == 4;
	if (!provider && !dsa_user_dev_check(dev))
		return NOTIFY_DONE;

attach:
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
	u32 gen = READ_ONCE(ros_filter_gen);
	enum ip_conntrack_dir dir;
	u8 proto;

	if (!gen || !READ_ONCE(ros_enabled) || READ_ONCE(ros_pon_blocked) ||
	    skb->mark)
		return NF_ACCEPT;

	ct = nf_ct_get(skb, &info);
	if (!ct || ct->status & (IPS_OFFLOAD | IPS_DYING | IPS_HW_SKIP |
				 IPS_HW_DISABLE | IPS_HW_TRAP))
		return NF_ACCEPT;

	/* An assured conntrack can outlive a rule change. An accepted reply
	 * alone must never reinstall a blocked original direction.
	 */
	dir = CTINFO2DIR(info);
	WRITE_ONCE(ct->ros_forward_gen[dir], gen);
	if (READ_ONCE(ct->ros_forward_gen[!dir]) != gen ||
	    (info != IP_CT_ESTABLISHED && info != IP_CT_ESTABLISHED_REPLY) ||
	    !test_bit(IPS_ASSURED_BIT, &ct->status))
		return NF_ACCEPT;

	if (ros_nppt) {
		/* Leave pure switching to the NPPT FDB/STP path. Both routed
		 * endpoints must resolve to ports in this table via nft_flow_route.
		 */
		if (state->in == state->out || !skb_dst(skb) ||
		    (skb_dst(skb)->flags & DST_FAKE_RTABLE))
			return NF_ACCEPT;
	} else {
		/* Admit the LAN side of both outbound SNAT and inbound DNAT.
		 * UDP may become assured only on the reply path.
		 */
		if (dir == IP_CT_DIR_REPLY && nf_ct_protonum(ct) != IPPROTO_UDP)
			return NF_ACCEPT;
		if (netif_is_bridge_master(state->in) == netif_is_bridge_master(state->out))
			return NF_ACCEPT;
		/* With both translations the original direction can start on
		 * either side. The flow table programs both tuple rewrites.
		 */
		if ((ct->status & IPS_NAT_MASK) != IPS_NAT_MASK &&
		    netif_is_bridge_master(state->out) !=
		    ((dir == IP_CT_DIR_REPLY) ^ !!(ct->status & IPS_DST_NAT)))
			return NF_ACCEPT;
	}

	nft_set_pktinfo(&pkt, skb, state);
	if (state->pf == NFPROTO_IPV4) {
		if ((!ros_nppt && !(ct->status & IPS_NAT_MASK)) ||
		    ip_is_fragment(ip_hdr(skb)))
			return NF_ACCEPT;
		proto = ip_hdr(skb)->protocol;
		nft_set_pktinfo_ipv4(&pkt);
	} else {
		if (!ros_nppt && (ct->status & IPS_NAT_MASK))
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
#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
	{
		.hook = ros_bridge_forward,
		.pf = NFPROTO_BRIDGE,
		.hooknum = NF_BR_FORWARD,
		.priority = NF_BR_PRI_LAST,
	},
#endif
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

	ros_nppt = IS_BUILTIN(CONFIG_ZTE_ZX279133_FNOFFLOAD) &&
		   of_machine_is_compatible("zte,zx279133");
	if (!ros_ppe || (!ros_nppt && !of_machine_is_compatible("airoha,en7581")))
		return 0;

	write_pnet(&ros_ft.data.net, &init_net);
	err = nf_flow_table_init(&ros_ft.data);
	if (err)
		return err;

#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
	ros_fdb_registered = !ros_nppt && !register_switchdev_notifier(&ros_fdb_nb);
	ros_ppe_l2 &= ros_fdb_registered;
	ros_wifi_peer = ros_ppe_l2;
#endif
	err = register_netdevice_notifier(&ros_port_nb);
	if (err)
		goto free;

	err = nf_register_net_hooks(&init_net, ros_forward_hooks,
				    ARRAY_SIZE(ros_forward_hooks));
	if (!err) {
		WRITE_ONCE(ros_filter_gen, 1);
		if (ros_nppt) {
			struct dentry *dir = debugfs_create_dir("zx279133_ros_offload", NULL);

			if (!IS_ERR_OR_NULL(dir)) {
				debugfs_create_file("offload_enable", 0600, dir, &ros_enabled,
						    &ros_control_fops);
				debugfs_create_file("flush", 0200, dir, NULL, &ros_flush_fops);
			}
		}
		return 0;
	}

	unregister_netdevice_notifier(&ros_port_nb);
free:
#if IS_BUILTIN(CONFIG_NET_AIROHA) && IS_BUILTIN(CONFIG_BRIDGE)
	if (ros_fdb_registered)
		unregister_switchdev_notifier(&ros_fdb_nb);
#endif
	nf_flow_table_free(&ros_ft.data);
	return err;
}
late_initcall_sync(ros_flow_init);
