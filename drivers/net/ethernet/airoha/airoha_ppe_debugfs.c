// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#include <linux/rtnetlink.h>
#include <linux/seq_file.h>
#include "airoha_regs.h"
#include "airoha_ppe.h"

static void ipv6_addr_cpu_to_be32(__be32 *addr, const u32 *src)
{
	int i;

	for (i = 0; i < 4; i++)
		addr[i] = cpu_to_be32(src[i]);
}

static void airoha_debugfs_ppe_print_tuple(struct seq_file *m,
					   void *src_addr, void *dest_addr,
					   u16 *src_port, u16 *dest_port,
					   bool ipv6)
{
	__be32 n_addr[4];

	if (ipv6) {
		ipv6_addr_cpu_to_be32(n_addr, src_addr);
		seq_printf(m, "%pI6", n_addr);
	} else {
		seq_printf(m, "%pI4h", src_addr);
	}
	if (src_port)
		seq_printf(m, ":%d", *src_port);

	seq_puts(m, "->");

	if (ipv6) {
		ipv6_addr_cpu_to_be32(n_addr, dest_addr);
		seq_printf(m, "%pI6", n_addr);
	} else {
		seq_printf(m, "%pI4h", dest_addr);
	}
	if (dest_port)
		seq_printf(m, ":%d", *dest_port);
}

static int airoha_ppe_debugfs_foe_show(struct seq_file *m, void *private,
				       bool bind)
{
	static const char *const ppe_type_str[] = {
		[PPE_PKT_TYPE_IPV4_HNAPT] = "IPv4 5T",
		[PPE_PKT_TYPE_IPV4_ROUTE] = "IPv4 3T",
		[PPE_PKT_TYPE_BRIDGE] = "L2B",
		[PPE_PKT_TYPE_IPV4_DSLITE] = "DS-LITE",
		[PPE_PKT_TYPE_IPV6_ROUTE_3T] = "IPv6 3T",
		[PPE_PKT_TYPE_IPV6_ROUTE_5T] = "IPv6 5T",
		[PPE_PKT_TYPE_IPV6_6RD] = "6RD",
	};
	static const char *const ppe_state_str[] = {
		[AIROHA_FOE_STATE_INVALID] = "INV",
		[AIROHA_FOE_STATE_UNBIND] = "UNB",
		[AIROHA_FOE_STATE_BIND] = "BND",
		[AIROHA_FOE_STATE_FIN] = "FIN",
	};
	struct airoha_ppe *ppe = m->private;
	u32 ppe_num_entries = PPE_ENTRIES;
	int i;

	for (i = 0; i < ppe_num_entries; i++) {
		const char *state_str, *type_str = "UNKNOWN";
		void *src_addr = NULL, *dest_addr = NULL;
		u16 *src_port = NULL, *dest_port = NULL;
		struct airoha_foe_mac_info_common native_l2 = {};
		struct airoha_foe_mac_info_common *l2;
		unsigned char h_source[ETH_ALEN] = {};
		struct airoha_foe_stats64 stats = {};
		unsigned char h_dest[ETH_ALEN];
		struct airoha_foe_entry copy, *hwe;
		u32 type, state, ib2, data;
		bool ipv6 = false, wifi = false;

		if (seq_has_overflowed(m))
			break;
		cond_resched();
		spin_lock_bh(&ppe->lock);
		hwe = airoha_ppe_read(ppe, i);
		if (hwe)
			copy = *hwe;
		if (ppe->owners[i]) {
			wifi = ppe->owners[i]->wifi;
			if (ppe->owners[i]->ct)
				airoha_ppe_foe_entry_get_stats(ppe, ppe->owners[i], &stats);
		}
		spin_unlock_bh(&ppe->lock);
		if (!hwe)
			continue;

		hwe = &copy;
		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe->ib1);
		if (!state)
			continue;

		if (bind && state != AIROHA_FOE_STATE_BIND)
			continue;

		state_str = ppe_state_str[state % ARRAY_SIZE(ppe_state_str)];
		type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
		if (type < ARRAY_SIZE(ppe_type_str) && ppe_type_str[type])
			type_str = ppe_type_str[type];

		seq_printf(m, "%05x %s %7s", i, state_str, type_str);

		switch (type) {
		case PPE_PKT_TYPE_IPV4_HNAPT:
		case PPE_PKT_TYPE_IPV4_DSLITE:
			src_port = &hwe->ipv4.orig_tuple.src_port;
			dest_port = &hwe->ipv4.orig_tuple.dest_port;
			/* fall through */
		case PPE_PKT_TYPE_IPV4_ROUTE:
			src_addr = &hwe->ipv4.orig_tuple.src_ip;
			dest_addr = &hwe->ipv4.orig_tuple.dest_ip;
			break;
		case PPE_PKT_TYPE_IPV6_ROUTE_5T:
			src_port = &hwe->ipv6.src_port;
			dest_port = &hwe->ipv6.dest_port;
			/* fall through */
		case PPE_PKT_TYPE_IPV6_ROUTE_3T:
		case PPE_PKT_TYPE_IPV6_6RD:
			src_addr = &hwe->ipv6.src_ip;
			dest_addr = &hwe->ipv6.dest_ip;
			ipv6 = true;
			break;
		default:
			break;
		}

		if (src_addr && dest_addr) {
			seq_puts(m, " orig=");
			airoha_debugfs_ppe_print_tuple(m, src_addr, dest_addr,
						       src_port, dest_port, ipv6);
		}

		switch (type) {
		case PPE_PKT_TYPE_IPV4_HNAPT:
		case PPE_PKT_TYPE_IPV4_DSLITE:
			src_port = &hwe->ipv4.new_tuple.src_port;
			dest_port = &hwe->ipv4.new_tuple.dest_port;
			src_addr = &hwe->ipv4.new_tuple.src_ip;
			dest_addr = &hwe->ipv4.new_tuple.dest_ip;
			seq_puts(m, " new=");
			airoha_debugfs_ppe_print_tuple(m, src_addr, dest_addr,
						       src_port, dest_port,
						       ipv6);
			break;
		default:
			break;
		}

		if (type == PPE_PKT_TYPE_BRIDGE) {
			data = hwe->l2b.data;
			ib2 = hwe->l2b.ib2;
			native_l2.dest_mac_hi = hwe->l2b.dest_mac_hi;
			native_l2.dest_mac_lo = hwe->l2b.dest_mac_lo;
			native_l2.src_mac_hi = hwe->l2b.src_mac_hi;
			native_l2.vlan1 = hwe->l2b.vlan1;
			native_l2.vlan2 = hwe->l2b.vlan2;
			native_l2.etype = hwe->l2b.etype;
			l2 = &native_l2;
			*((__be16 *)&h_source[4]) = cpu_to_be16(hwe->l2b.src_mac_lo);
		} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
			data = hwe->ipv6.data;
			ib2 = hwe->ipv6.ib2;
			l2 = &hwe->ipv6.l2;
		} else {
			data = hwe->ipv4.data;
			ib2 = hwe->ipv4.ib2;
			l2 = &hwe->ipv4.l2.common;
			*((__be16 *)&h_source[4]) =
				cpu_to_be16(hwe->ipv4.l2.src_mac_lo);
		}

		*((__be32 *)h_dest) = cpu_to_be32(l2->dest_mac_hi);
		*((__be16 *)&h_dest[4]) = cpu_to_be16(l2->dest_mac_lo);
		*((__be32 *)h_source) = cpu_to_be32(l2->src_mac_hi);

		seq_printf(m, " eth=%pM->%pM etype=%04x data=%08x"
			      " vlan=%d,%d ib1=%08x ib2=%08x"
			      " packets=%llu bytes=%llu wifi=%u\n",
			   h_source, h_dest, l2->etype, data,
			   l2->vlan1, l2->vlan2, hwe->ib1, ib2,
			   stats.packets, stats.bytes, wifi);
	}

	return 0;
}

static int airoha_ppe_debugfs_foe_all_show(struct seq_file *m, void *private)
{
	return airoha_ppe_debugfs_foe_show(m, private, false);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_foe_all);

static int airoha_ppe_debugfs_foe_bind_show(struct seq_file *m, void *private)
{
	return airoha_ppe_debugfs_foe_show(m, private, true);
}
DEFINE_SHOW_ATTRIBUTE(airoha_ppe_debugfs_foe_bind);

static int ppe_enabled_get(void *data, u64 *val)
{
	struct airoha_ppe *ppe = data;

	*val = READ_ONCE(ppe->enabled);
	return 0;
}

static int ppe_enabled_set(void *data, u64 val)
{
	if (val > 1)
		return -EINVAL;
	rtnl_lock();
	airoha_ppe_enable(data, val);
	rtnl_unlock();
	return 0;
}
DEFINE_SIMPLE_ATTRIBUTE(enabled_fops, ppe_enabled_get, ppe_enabled_set, "%llu\n");

static int wifi_enabled_get(void *data, u64 *val)
{
	struct airoha_ppe *ppe = data;

	*val = READ_ONCE(ppe->wifi_enabled);
	return 0;
}

static int wifi_enabled_set(void *data, u64 val)
{
	struct airoha_ppe *ppe = data;

	if (val > 1)
		return -EINVAL;
	rtnl_lock();
	WRITE_ONCE(ppe->wifi_enabled, !!val);
	if (!val)
		airoha_ppe_flush_wifi(ppe);
	rtnl_unlock();
	return 0;
}
DEFINE_SIMPLE_ATTRIBUTE(wifi_fops, wifi_enabled_get, wifi_enabled_set, "%llu\n");

static int wifi_peer_enabled_get(void *data, u64 *val)
{
	struct airoha_ppe *ppe = data;

	*val = READ_ONCE(ppe->wifi_peer_enabled);
	return 0;
}

static int wifi_peer_enabled_set(void *data, u64 val)
{
	struct airoha_ppe *ppe = data;

	if (val > 1)
		return -EINVAL;
	rtnl_lock();
	WRITE_ONCE(ppe->wifi_peer_enabled, !!val);
	if (!val)
		airoha_ppe_flush_peers(ppe);
	rtnl_unlock();
	return 0;
}
DEFINE_SIMPLE_ATTRIBUTE(wifi_peer_fops, wifi_peer_enabled_get, wifi_peer_enabled_set, "%llu\n");

static int l2_enabled_get(void *data, u64 *val)
{
	struct airoha_ppe *ppe = data;

	*val = READ_ONCE(ppe->l2_enabled);
	return 0;
}

static int l2_enabled_set(void *data, u64 val)
{
	struct airoha_ppe *ppe = data;

	if (val > 1)
		return -EINVAL;
	rtnl_lock();
	WRITE_ONCE(ppe->l2_enabled, !!val);
	airoha_ppe_update_ports(ppe);
	if (!val)
		airoha_ppe_flush_l2(ppe);
	rtnl_unlock();
	return 0;
}
DEFINE_SIMPLE_ATTRIBUTE(l2_fops, l2_enabled_get, l2_enabled_set, "%llu\n");

static ssize_t flush_write(struct file *file, const char __user *buf,
			   size_t len, loff_t *pos)
{
	if (len)
		airoha_ppe_flush(file->private_data);
	return len;
}

static const struct file_operations flush_fops = {
	.open = simple_open,
	.write = flush_write,
	.llseek = no_llseek,
};

static int config_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	struct airoha_eth *eth = ppe->eth;

	rtnl_lock();
	seq_printf(m, "ppe1_flow_cfg 0x%08x\nppe2_flow_cfg 0x%08x\n",
		   airoha_fe_rr(eth, REG_PPE_PPE_FLOW_CFG(0)),
		   airoha_fe_rr(eth, REG_PPE_PPE_FLOW_CFG(1)));
	seq_printf(m, "lan_mac_h 0x%06x\nlan_mac_lmin 0x%06x\nlan_mac_lmax 0x%06x\n",
		   airoha_fe_rr(eth, REG_FE_LAN_MAC_H),
		   airoha_fe_rr(eth, REG_FE_MAC_LMIN(REG_FE_LAN_MAC_H)),
		   airoha_fe_rr(eth, REG_FE_MAC_LMAX(REG_FE_LAN_MAC_H)));
	seq_printf(m, "wan_mac_h 0x%06x\nwan_mac_lmin 0x%06x\nwan_mac_lmax 0x%06x\n",
		   airoha_fe_rr(eth, REG_FE_WAN_MAC_H),
		   airoha_fe_rr(eth, REG_FE_MAC_LMIN(REG_FE_WAN_MAC_H)),
		   airoha_fe_rr(eth, REG_FE_MAC_LMAX(REG_FE_WAN_MAC_H)));
	seq_printf(m, "fe_wan_port 0x%08x\ngdm1_fwd 0x%08x\ngdm4_fwd 0x%08x\n",
		   airoha_fe_rr(eth, REG_FE_WAN_PORT),
		   airoha_fe_rr(eth, REG_GDM_FWD_CFG(AIROHA_GDM1_IDX)),
		   airoha_fe_rr(eth, REG_GDM_FWD_CFG(AIROHA_GDM4_IDX)));
	rtnl_unlock();
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(config);

static int stats_show(struct seq_file *m, void *private)
{
	struct airoha_ppe *ppe = m->private;
	struct airoha_ppe_stats stats;
	bool enabled;

	spin_lock_bh(&ppe->lock);
	stats = ppe->stats;
	enabled = ppe->enabled;
	spin_unlock_bh(&ppe->lock);
	seq_printf(m, "enabled %u\nbound_flows %u\nipv4_flows %u\nipv6_flows %u\n",
		   enabled, stats.bound_flows, stats.ipv4_flows, stats.ipv6_flows);
	seq_printf(m, "l2_flows %u\n", stats.l2_flows);
	seq_printf(m, "wifi_peer_flows %u\n", stats.wifi_peer_flows);
	seq_printf(m, "wifi_flows %u\n", stats.wifi_flows);
	seq_printf(m, "offload_adds %llu\noffload_dels %llu\noffload_errs %llu\n",
		   stats.offload_adds, stats.offload_dels, stats.offload_errs);
	seq_printf(m, "aging_refreshes %llu\naging_evicts %llu\nhw_packets %llu\nhw_bytes %llu\n",
		   stats.aging_refreshes, stats.aging_evicts, stats.hw_packets, stats.hw_bytes);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(stats);

int airoha_ppe_debugfs_init(struct airoha_ppe *ppe)
{
	ppe->debugfs_dir = debugfs_create_dir("ppe", NULL);
	debugfs_create_file("l2_offload_enable", 0600, ppe->debugfs_dir, ppe, &l2_fops);
	debugfs_create_file("wifi_peer_enable", 0600, ppe->debugfs_dir, ppe, &wifi_peer_fops);
	debugfs_create_file("wifi_offload_enable", 0600, ppe->debugfs_dir, ppe, &wifi_fops);
	debugfs_create_file("offload_enable", 0600, ppe->debugfs_dir, ppe, &enabled_fops);
	debugfs_create_u32("offload_min_pkts", 0600, ppe->debugfs_dir, &ppe->min_pkts);
	debugfs_create_file("flush", 0200, ppe->debugfs_dir, ppe, &flush_fops);
	debugfs_create_file("config", 0444, ppe->debugfs_dir, ppe, &config_fops);
	debugfs_create_file("stats", 0400, ppe->debugfs_dir, ppe, &stats_fops);
	debugfs_create_file("entries", 0444, ppe->debugfs_dir, ppe,
			    &airoha_ppe_debugfs_foe_all_fops);
	debugfs_create_file("bind", 0444, ppe->debugfs_dir, ppe,
			    &airoha_ppe_debugfs_foe_bind_fops);

	return 0;
}
