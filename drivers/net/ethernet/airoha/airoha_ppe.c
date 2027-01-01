// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#include <linux/if_bridge.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <net/ip.h>
#include <linux/tcp.h>
#include <linux/udp.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/rhashtable.h>
#include <net/ipv6.h>
#include <net/pkt_cls.h>

#include "airoha_regs.h"
#include "airoha_eth.h"
#include "airoha_wed.h"

/* Serialize airoha_gdm_dev flags, QDMA pointer and PPE CPU port
 * configuration.
 */
DEFINE_MUTEX(flow_offload_mutex);
static DEFINE_SPINLOCK(ppe_lock);

static const struct rhashtable_params airoha_flow_table_params = {
	.head_offset = offsetof(struct airoha_flow_table_entry, node),
	.key_offset = offsetof(struct airoha_flow_table_entry, cookie),
	.key_len = sizeof(unsigned long),
	.automatic_shrinking = true,
};

static const struct rhashtable_params airoha_l2_flow_table_params = {
	.head_offset = offsetof(struct airoha_flow_table_entry, l2_node),
	.key_offset = offsetof(struct airoha_flow_table_entry, data.bridge),
	.key_len = 2 * ETH_ALEN,
	.automatic_shrinking = true,
};

static int airoha_ppe_get_num_stats_entries(struct airoha_ppe *ppe)
{
	if (!IS_ENABLED(CONFIG_NET_AIROHA_FLOW_STATS))
		return -EOPNOTSUPP;

	if (airoha_is_7583(ppe->eth) || ppe->cpu_init)
		return -EOPNOTSUPP;

	return PPE_STATS_NUM_ENTRIES;
}

static int airoha_ppe_get_total_num_stats_entries(struct airoha_ppe *ppe)
{
	int num_stats = airoha_ppe_get_num_stats_entries(ppe);

	if (num_stats > 0) {
		struct airoha_eth *eth = ppe->eth;

		num_stats = num_stats * eth->soc->num_ppe;
	}

	return num_stats;
}

static u32 airoha_ppe_get_total_sram_num_entries(struct airoha_ppe *ppe)
{
	struct airoha_eth *eth = ppe->eth;

	return PPE_SRAM_NUM_ENTRIES * eth->soc->num_ppe;
}

u32 airoha_ppe_get_total_num_entries(struct airoha_ppe *ppe)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);

	return sram_num_entries + PPE_DRAM_NUM_ENTRIES;
}

bool airoha_ppe_is_enabled(struct airoha_eth *eth, int index)
{
	if (index >= eth->soc->num_ppe)
		return false;

	return airoha_fe_rr(eth, REG_PPE_GLO_CFG(index)) & PPE_GLO_CFG_EN_MASK;
}

static u32 airoha_ppe_get_timestamp(struct airoha_ppe *ppe)
{
	return airoha_fe_get(ppe->eth, REG_FE_FOE_TS,
			     AIROHA_FOE_IB1_BIND_TIMESTAMP);
}

void airoha_ppe_set_cpu_port(struct airoha_gdm_dev *dev, u8 ppe_id, u8 fport)
{
	struct airoha_qdma *qdma = airoha_qdma_deref(dev);
	struct airoha_eth *eth = dev->eth;
	u8 qdma_id = qdma - &eth->qdma[0];
	u32 fe_cpu_port;

	fe_cpu_port = qdma_id ? FE_PSE_PORT_CDM2 : FE_PSE_PORT_CDM1;
	airoha_fe_rmw(eth, REG_PPE_DFT_CPORT(ppe_id, fport),
		      DFT_CPORT_MASK(fport),
		      __field_prep(DFT_CPORT_MASK(fport), fe_cpu_port));
}

void airoha_ppe_set_xmit_frame_size(struct airoha_gdm_dev *dev)
{
	struct airoha_gdm_port *port = dev->port;
	struct airoha_eth *eth = dev->eth;
	int i, ppe_id, index;
	u32 len = 0;

	for (i = 0; i < ARRAY_SIZE(port->devs); i++) {
		struct airoha_gdm_dev *d = port->devs[i];
		struct net_device *netdev;

		if (!d)
			continue;

		netdev = netdev_from_priv(d);
		if (netif_running(netdev))
			len = max_t(u32, len, netdev->mtu);
	}
	len += VLAN_ETH_HLEN;

	ppe_id = !airoha_is_lan_gdm_dev(dev) && airoha_ppe_is_enabled(eth, 1);
	index = port->id == AIROHA_GDM4_IDX ? 7 : port->id;
	airoha_fe_rmw(eth, REG_PPE_MTU(ppe_id, index),
		      FP_EGRESS_MTU_MASK(index),
		      __field_prep(FP_EGRESS_MTU_MASK(index), len));
}

static void airoha_ppe_hw_init(struct airoha_ppe *ppe)
{
	u32 sram_ppe_num_data_entries = PPE_SRAM_NUM_ENTRIES, sram_num_entries;
	u32 sram_tb_size, dram_num_entries;
	struct airoha_eth *eth = ppe->eth;
	int i, sram_num_stats_entries;

	sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);
	sram_tb_size = sram_num_entries * sizeof(struct airoha_foe_entry);
	dram_num_entries = PPE_RAM_NUM_ENTRIES_SHIFT(PPE_DRAM_NUM_ENTRIES);

	sram_num_stats_entries = airoha_ppe_get_num_stats_entries(ppe);
	if (sram_num_stats_entries > 0)
		sram_ppe_num_data_entries -= sram_num_stats_entries;
	sram_ppe_num_data_entries =
		PPE_RAM_NUM_ENTRIES_SHIFT(sram_ppe_num_data_entries);

	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_fe_wr(eth, REG_PPE_TB_BASE(i),
			     ppe->foe_dma + sram_tb_size);

		airoha_fe_rmw(eth, REG_PPE_BND_AGE0(i),
			      PPE_BIND_AGE0_DELTA_NON_L4 |
			      PPE_BIND_AGE0_DELTA_UDP,
			      FIELD_PREP(PPE_BIND_AGE0_DELTA_NON_L4, 60) |
			      FIELD_PREP(PPE_BIND_AGE0_DELTA_UDP, 60));
		airoha_fe_rmw(eth, REG_PPE_BND_AGE1(i),
			      PPE_BIND_AGE1_DELTA_TCP_FIN |
			      PPE_BIND_AGE1_DELTA_TCP,
			      FIELD_PREP(PPE_BIND_AGE1_DELTA_TCP_FIN, 1) |
			      FIELD_PREP(PPE_BIND_AGE1_DELTA_TCP, 60));

		airoha_fe_rmw(eth, REG_PPE_TB_HASH_CFG(i),
			      PPE_SRAM_TABLE_EN_MASK |
			      PPE_SRAM_HASH1_EN_MASK |
			      PPE_DRAM_TABLE_EN_MASK |
			      PPE_SRAM_HASH0_MODE_MASK |
			      PPE_SRAM_HASH1_MODE_MASK |
			      PPE_DRAM_HASH0_MODE_MASK |
			      PPE_DRAM_HASH1_MODE_MASK,
			      FIELD_PREP(PPE_SRAM_TABLE_EN_MASK, 1) |
			      FIELD_PREP(PPE_SRAM_HASH1_EN_MASK, 1) |
			      FIELD_PREP(PPE_SRAM_HASH1_MODE_MASK, 1) |
			      FIELD_PREP(PPE_DRAM_HASH1_MODE_MASK, 3));

		airoha_fe_rmw(eth, REG_PPE_TB_CFG(i),
			      PPE_TB_CFG_SEARCH_MISS_MASK |
			      PPE_SRAM_TB_NUM_ENTRY_MASK |
			      PPE_DRAM_TB_NUM_ENTRY_MASK |
			      PPE_TB_CFG_KEEPALIVE_MASK |
			      PPE_TB_ENTRY_SIZE_MASK,
			      FIELD_PREP(PPE_TB_CFG_SEARCH_MISS_MASK, 3) |
			      FIELD_PREP(PPE_TB_ENTRY_SIZE_MASK, 0) |
			      FIELD_PREP(PPE_SRAM_TB_NUM_ENTRY_MASK,
					 sram_ppe_num_data_entries) |
			      FIELD_PREP(PPE_DRAM_TB_NUM_ENTRY_MASK,
					 dram_num_entries));

		airoha_fe_rmw(eth, REG_PPE_BIND_RATE(i),
			      PPE_BIND_RATE_L2B_BIND_MASK |
			      PPE_BIND_RATE_BIND_MASK,
			      FIELD_PREP(PPE_BIND_RATE_L2B_BIND_MASK, 0x1e) |
			      FIELD_PREP(PPE_BIND_RATE_BIND_MASK, 0x1e));

		airoha_fe_wr(eth, REG_PPE_HASH_SEED(i), PPE_HASH_SEED);
		airoha_fe_clear(eth, REG_PPE_PPE_FLOW_CFG(i),
				PPE_FLOW_CFG_IP6_6RD_MASK);
	}

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		struct airoha_gdm_port *port = eth->ports[i];
		int j;

		if (!port)
			continue;

		for (j = 0; j < ARRAY_SIZE(port->devs); j++) {
			struct airoha_gdm_dev *dev = port->devs[j];
			int ppe_id;
			u8 fport;

			if (!dev)
				continue;

			ppe_id = !airoha_is_lan_gdm_dev(dev) &&
				 airoha_ppe_is_enabled(eth, 1);
			fport = airoha_get_fe_port(dev);
			airoha_ppe_set_cpu_port(dev, ppe_id, fport);
			airoha_ppe_set_xmit_frame_size(dev);
		}
	}
}

static void airoha_ppe_flow_mangle_eth(const struct flow_action_entry *act, void *eth)
{
	void *dest = eth + act->mangle.offset;
	const void *src = &act->mangle.val;

	if (act->mangle.offset > 8)
		return;

	if (act->mangle.mask == 0xffff) {
		src += 2;
		dest += 2;
	}

	memcpy(dest, src, act->mangle.mask ? 2 : 4);
}

static int airoha_ppe_flow_mangle_ports(const struct flow_action_entry *act,
					struct airoha_flow_data *data)
{
	u32 val = be32_to_cpu((__force __be32)act->mangle.val);

	switch (act->mangle.offset) {
	case 0:
		if ((__force __be32)act->mangle.mask == ~cpu_to_be32(0xffff))
			data->dst_port = cpu_to_be16(val);
		else
			data->src_port = cpu_to_be16(val >> 16);
		break;
	case 2:
		data->dst_port = cpu_to_be16(val);
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int airoha_ppe_flow_mangle_ipv4(const struct flow_action_entry *act,
				       struct airoha_flow_data *data)
{
	__be32 *dest;

	switch (act->mangle.offset) {
	case offsetof(struct iphdr, saddr):
		dest = &data->v4.src_addr;
		break;
	case offsetof(struct iphdr, daddr):
		dest = &data->v4.dst_addr;
		break;
	default:
		return -EINVAL;
	}

	memcpy(dest, &act->mangle.val, sizeof(u32));

	return 0;
}

static int airoha_ppe_get_wdma_info(struct net_device *dev, const u8 *addr,
				    struct airoha_wdma_info *info)
{
	struct net_device_path_stack stack;
	struct net_device_path_ctx ctx = {
		.dev = dev,
	};
	struct net_device_path *path;
	int err;

	if (!dev)
		return -ENODEV;

	ether_addr_copy(ctx.daddr, addr);

	rcu_read_lock();
	err = dev_fill_forward_path(&ctx, &stack);
	rcu_read_unlock();
	if (err)
		return err;

	if (!stack.num_paths) {
		err = -ENODEV;
		goto err_out;
	}
	path = &stack.path[stack.num_paths - 1];
	if (path->type != DEV_PATH_MTK_WDMA) {
		err = -EINVAL;
		goto err_out;
	}

	info->idx = path->mtk_wdma.wdma_idx;
	info->queue = path->mtk_wdma.queue;
	info->bss = path->mtk_wdma.bss;
	info->wcid = path->mtk_wdma.wcid;
err_out:
	dev_fill_forward_path_release(&stack);

	return err;
}

static int airoha_get_dsa_port(struct net_device **dev)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct dsa_port *dp = dsa_port_from_netdev(*dev);

	if (IS_ERR(dp))
		return -ENODEV;

	*dev = dsa_port_to_conduit(dp);
	return dp->index;
#else
	return -ENODEV;
#endif
}

static void airoha_ppe_foe_set_bridge_addrs(struct airoha_foe_bridge *br,
					    struct ethhdr *eh)
{
	br->dest_mac_hi = get_unaligned_be32(eh->h_dest);
	br->dest_mac_lo = get_unaligned_be16(eh->h_dest + 4);
	br->src_mac_hi = get_unaligned_be16(eh->h_source);
	br->src_mac_lo = get_unaligned_be32(eh->h_source + 2);
}

static void airoha_ppe_set_smac(struct airoha_eth *eth, u8 id, const u8 *addr)
{
	u32 val;

	val = (addr[2] << 24) | (addr[3] << 16) | (addr[4] << 8) | addr[5];
	airoha_fe_wr(eth, REG_UPDMEM_DATA(0), val);
	airoha_fe_wr(eth, REG_UPDMEM_CTRL(0),
		     FIELD_PREP(PPE_UPDMEM_ADDR_MASK, id) |
		     PPE_UPDMEM_WR_MASK | PPE_UPDMEM_REQ_MASK);

	val = (addr[0] << 8) | addr[1];
	airoha_fe_wr(eth, REG_UPDMEM_DATA(0), val);
	airoha_fe_wr(eth, REG_UPDMEM_CTRL(0),
		     FIELD_PREP(PPE_UPDMEM_ADDR_MASK, id) |
		     FIELD_PREP(PPE_UPDMEM_OFFSET_MASK, 1) |
		     PPE_UPDMEM_WR_MASK | PPE_UPDMEM_REQ_MASK);
}

static int airoha_ppe_foe_entry_prepare(struct airoha_eth *eth,
					struct airoha_foe_entry *hwe,
					struct net_device *netdev, int type,
					struct airoha_flow_data *data,
					int l4proto, u8 priority)
{
	u32 qdata = FIELD_PREP(AIROHA_FOE_SHAPER_ID, 0x7f), ports_pad, val;
	int wlan_etype = -EINVAL, dsa_port = airoha_get_dsa_port(&netdev);
	struct airoha_foe_mac_info_common *l2;
	u8 smac_id = 0xf;
	u32 pon_tag = 0;

	memset(hwe, 0, sizeof(*hwe));

	val = FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE, AIROHA_FOE_STATE_BIND) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, type) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_UDP, l4proto == IPPROTO_UDP) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_VLAN_LAYER, data->vlan.num) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, data->vlan.num) |
	      FIELD_PREP(AIROHA_FOE_IB1_BIND_PPPOE, data->pppoe.num) |
	      AIROHA_FOE_IB1_BIND_TTL;
	hwe->ib1 = val;

	val = FIELD_PREP(AIROHA_FOE_IB2_PORT_AG, 0x1f);
	if (netdev) {
		struct airoha_wdma_info info = {};

		if (!airoha_ppe_get_wdma_info(netdev, data->eth.h_dest,
					      &info)) {
			if (airoha_wed_is_active(eth, info.idx)) {
				u8 nbq;

				if (info.queue > 1 || info.wcid > 0xff ||
				    info.bss > 0x3f)
					return -EOPNOTSUPP;

				/* IPv6 has a four-bit source address table. */
				if (type == PPE_PKT_TYPE_IPV6_ROUTE_5T) {
					if (info.bss > 10)
						return -EOPNOTSUPP;
					smac_id = 5 + info.bss;
				}

				nbq = ((info.idx & 0x1) << 1) |
				      (info.queue & 0x1);
				/*
				 * AN7581 WED v1 direct WDMA TX offload:
				 * PSE port 3 (GDM3/WDMA), PSE_QOS=1, nbq=0..3,
				 * channel=6+nbq, shaper_id=0x7f, and
				 * etype=((wcid & 0xff) << 6) | (bss & 0x3f).
				 */
				val |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT,
						  FE_PSE_PORT_GDM3) |
				       FIELD_PREP(AIROHA_FOE_IB2_NBQ, nbq) |
				       AIROHA_FOE_IB2_PSE_QOS;
				qdata &= ~AIROHA_FOE_QID;
				qdata |= FIELD_PREP(AIROHA_FOE_CHANNEL,
						    6 + nbq);
				wlan_etype =
					FIELD_PREP(AIROHA_FOE_MAC_WED_WCID,
						   info.wcid) |
					FIELD_PREP(AIROHA_FOE_MAC_WED_BSS,
						   info.bss);
			} else {
				val |= FIELD_PREP(AIROHA_FOE_IB2_NBQ,
						  info.idx) |
				       FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT,
						  FE_PSE_PORT_CDM4);
				qdata |= FIELD_PREP(AIROHA_FOE_ACTDP,
						    info.bss);
				wlan_etype =
					FIELD_PREP(AIROHA_FOE_MAC_WDMA_BAND,
						   info.idx) |
					FIELD_PREP(AIROHA_FOE_MAC_WDMA_WCID,
						   info.wcid);
			}
		} else {
			struct airoha_gdm_dev *dev = netdev_priv(netdev);
			struct airoha_gdm_port *port;
			u8 pse_port, channel;

			if (!airoha_is_valid_gdm_dev(eth, dev))
				return -EINVAL;

			if (dev->pon) {
				u16 tci = data->vlan.hdr[0].id;
				u16 vid = data->vlan.num ? tci & VLAN_VID_MASK :
					  AIROHA_PON_VID_ANY;

				if (!ros_ppe_pon_enabled() || type == PPE_PKT_TYPE_BRIDGE ||
				    data->vlan.num > 1 || is_multicast_ether_addr(data->eth.h_dest))
					return -EOPNOTSUPP;

				rcu_read_lock();
				if (!smp_load_acquire(&dev->pon->update_blocked))
					pon_tag = airoha_pon_select_flow(dev, vid,
								 tci >> VLAN_PRIO_SHIFT);
				rcu_read_unlock();
				if (!(pon_tag & AIROHA_PON_QDMA_VALID))
					return -EOPNOTSUPP;

				channel = FIELD_GET(AIROHA_PON_QDMA_TCONT_MASK, pon_tag);
				val |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, FE_PSE_PORT_GDM2) |
				       FIELD_PREP(AIROHA_FOE_IB2_NBQ, channel) |
				       AIROHA_FOE_IB2_PSE_QOS | AIROHA_FOE_IB2_FAST_PATH;
				qdata |= FIELD_PREP(AIROHA_FOE_CHANNEL, channel);
				smac_id = dev->port->id;
				goto encode;
			}

			port = dev->port;
			if (dsa_port >= 0 || airoha_is_lan_gdm_dev(dev))
				pse_port = port->id == 4 ? FE_PSE_PORT_GDM4
							 : port->id;
			else
				pse_port = 2; /* uplink relies on GDM2
					       * loopback
					       */

			/* For traffic forwarded to DSA devices select QoS
			 * channel according to the DSA user port index, rely
			 * on port id otherwise.
			 */
			channel = dsa_port >= 0 ? dsa_port : port->id;
			channel = channel % AIROHA_NUM_QOS_CHANNELS;
			priority = priority % AIROHA_NUM_QOS_QUEUES;
			qdata |= FIELD_PREP(AIROHA_FOE_CHANNEL, channel) |
				 FIELD_PREP(AIROHA_FOE_QID, priority);

			val |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, pse_port) |
			       AIROHA_FOE_IB2_PSE_QOS;
			/* For downlink traffic consume SRAM memory for hw
			 * forwarding descriptors queue.
			 */
			if (airoha_is_lan_gdm_dev(dev))
				val |= AIROHA_FOE_IB2_FAST_PATH;
			if (dsa_port >= 0)
				val |= FIELD_PREP(AIROHA_FOE_IB2_NBQ,
						  dsa_port);

			smac_id = port->id;
		}
	}

encode:
	if (is_multicast_ether_addr(data->eth.h_dest))
		val |= AIROHA_FOE_IB2_MULTICAST;

	ports_pad = 0xa5a5a500 | (l4proto & 0xff);
	if (type == PPE_PKT_TYPE_IPV4_ROUTE)
		hwe->ipv4.orig_tuple.ports = ports_pad;
	if (type == PPE_PKT_TYPE_IPV6_ROUTE_3T)
		hwe->ipv6.ports = ports_pad;

	if (type == PPE_PKT_TYPE_BRIDGE) {
		airoha_ppe_foe_set_bridge_addrs(&hwe->bridge, &data->eth);
		hwe->bridge.data = qdata;
		hwe->bridge.ib2 = val;
		l2 = &hwe->bridge.l2.common;
	} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
		hwe->ipv6.data = qdata;
		hwe->ipv6.ib2 = val;
		l2 = &hwe->ipv6.l2;
		l2->etype = ETH_P_IPV6;
	} else {
		hwe->ipv4.data = qdata;
		hwe->ipv4.ib2 = val;
		l2 = &hwe->ipv4.l2.common;
		l2->etype = ETH_P_IP;
	}

	l2->dest_mac_hi = get_unaligned_be32(data->eth.h_dest);
	l2->dest_mac_lo = get_unaligned_be16(data->eth.h_dest + 4);
	if (type <= PPE_PKT_TYPE_IPV4_DSLITE) {
		struct airoha_foe_mac_info *mac_info;

		l2->src_mac_hi = get_unaligned_be32(data->eth.h_source);
		hwe->ipv4.l2.src_mac_lo =
			get_unaligned_be16(data->eth.h_source + 4);

		mac_info = (struct airoha_foe_mac_info *)l2;
		mac_info->pppoe_id = data->pppoe.sid;
	} else {
		l2->src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, smac_id) |
				 FIELD_PREP(AIROHA_FOE_MAC_PPPOE_ID,
					    data->pppoe.sid);
	}

	if (data->vlan.num) {
		l2->vlan1 = data->vlan.hdr[0].id;
		if (data->vlan.num == 2)
			l2->vlan2 = data->vlan.hdr[1].id;
	}

	if (pon_tag) {
		/* The session has its own field. GDM2 consumes etype as GEM. */
		l2->etype = pon_tag & AIROHA_PON_QDMA_EPON ? 0 :
			    FIELD_GET(AIROHA_PON_QDMA_GEM_MASK, pon_tag);
	} else if (wlan_etype >= 0) {
		l2->etype = wlan_etype;
	} else if (dsa_port >= 0) {
		l2->etype = BIT(dsa_port);
		l2->etype |= !data->vlan.num ? BIT(15) : 0;
	} else if (data->pppoe.num) {
		l2->etype = ETH_P_PPP_SES;
	}

	return 0;
}

static int airoha_ppe_foe_entry_set_ipv4_tuple(struct airoha_foe_entry *hwe,
					       struct airoha_flow_data *data,
					       bool egress)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	struct airoha_foe_ipv4_tuple *t;

	switch (type) {
	case PPE_PKT_TYPE_IPV4_HNAPT:
		if (egress) {
			t = &hwe->ipv4.new_tuple;
			break;
		}
		fallthrough;
	case PPE_PKT_TYPE_IPV4_DSLITE:
	case PPE_PKT_TYPE_IPV4_ROUTE:
		t = &hwe->ipv4.orig_tuple;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	t->src_ip = be32_to_cpu(data->v4.src_addr);
	t->dest_ip = be32_to_cpu(data->v4.dst_addr);

	if (type != PPE_PKT_TYPE_IPV4_ROUTE) {
		t->src_port = be16_to_cpu(data->src_port);
		t->dest_port = be16_to_cpu(data->dst_port);
	}

	return 0;
}

static int airoha_ppe_foe_entry_set_ipv6_tuple(struct airoha_foe_entry *hwe,
					       struct airoha_flow_data *data)

{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	u32 *src, *dest;

	switch (type) {
	case PPE_PKT_TYPE_IPV6_ROUTE_5T:
	case PPE_PKT_TYPE_IPV6_6RD:
		hwe->ipv6.src_port = be16_to_cpu(data->src_port);
		hwe->ipv6.dest_port = be16_to_cpu(data->dst_port);
		fallthrough;
	case PPE_PKT_TYPE_IPV6_ROUTE_3T:
		src = hwe->ipv6.src_ip;
		dest = hwe->ipv6.dest_ip;
		break;
	default:
		WARN_ON_ONCE(1);
		return -EINVAL;
	}

	ipv6_addr_be32_to_cpu(src, data->v6.src_addr.s6_addr32);
	ipv6_addr_be32_to_cpu(dest, data->v6.dst_addr.s6_addr32);

	return 0;
}

static u32 airoha_ppe_foe_get_entry_hash(struct airoha_ppe *ppe,
					 struct airoha_foe_entry *hwe)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	u32 ppe_hash_mask = airoha_ppe_get_total_num_entries(ppe) - 1;
	u32 hash, hv1, hv2, hv3;

	switch (type) {
	case PPE_PKT_TYPE_IPV4_ROUTE:
	case PPE_PKT_TYPE_IPV4_HNAPT:
		hv1 = hwe->ipv4.orig_tuple.ports;
		hv2 = hwe->ipv4.orig_tuple.dest_ip;
		hv3 = hwe->ipv4.orig_tuple.src_ip;
		break;
	case PPE_PKT_TYPE_IPV6_ROUTE_3T:
	case PPE_PKT_TYPE_IPV6_ROUTE_5T:
		hv1 = hwe->ipv6.src_ip[3] ^ hwe->ipv6.dest_ip[3];
		hv1 ^= hwe->ipv6.ports;

		hv2 = hwe->ipv6.src_ip[2] ^ hwe->ipv6.dest_ip[2];
		hv2 ^= hwe->ipv6.dest_ip[0];

		hv3 = hwe->ipv6.src_ip[1] ^ hwe->ipv6.dest_ip[1];
		hv3 ^= hwe->ipv6.src_ip[0];
		break;
	case PPE_PKT_TYPE_BRIDGE: {
		struct airoha_foe_mac_info *l2 = &hwe->bridge.l2;

		hv1 = l2->common.src_mac_hi & 0xffff;
		hv1 = hv1 << 16 | l2->src_mac_lo;

		hv2 = l2->common.dest_mac_lo;
		hv2 = hv2 << 16;
		hv2 = hv2 | ((l2->common.src_mac_hi & 0xffff0000) >> 16);

		hv3 = l2->common.dest_mac_hi;
		break;
	}
	case PPE_PKT_TYPE_IPV4_DSLITE:
	case PPE_PKT_TYPE_IPV6_6RD:
	default:
		WARN_ON_ONCE(1);
		return ppe_hash_mask;
	}

	hash = (hv1 & hv2) | ((~hv1) & hv3);
	hash = (hash >> 24) | ((hash & 0xffffff) << 8);
	hash ^= hv1 ^ hv2 ^ hv3;
	hash ^= hash >> 16;
	hash &= ppe_hash_mask;

	return hash;
}

static int airoha_ppe_foe_get_flow_stats_index(struct airoha_ppe *ppe,
					       u32 hash, u32 *index)
{
	int ppe_num_stats_entries;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries < 0)
		return ppe_num_stats_entries;

	*index = hash >= ppe_num_stats_entries ? hash - PPE_STATS_NUM_ENTRIES
					       : hash;

	return 0;
}

static void airoha_ppe_foe_flow_stat_entry_reset(struct airoha_ppe *ppe,
						 struct airoha_npu *npu,
						 int index)
{
	memset_io(&npu->stats[index], 0, sizeof(*npu->stats));
	memset(&ppe->foe_stats[index], 0, sizeof(*ppe->foe_stats));
}

static void airoha_ppe_foe_flow_stats_reset(struct airoha_ppe *ppe,
					    struct airoha_npu *npu)
{
	int i, ppe_num_stats_entries;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries < 0)
		return;

	for (i = 0; i < ppe_num_stats_entries; i++)
		airoha_ppe_foe_flow_stat_entry_reset(ppe, npu, i);
}

static void airoha_ppe_foe_flow_stats_update(struct airoha_ppe *ppe,
					     struct airoha_npu *npu,
					     struct airoha_foe_entry *hwe,
					     u32 hash)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	u32 index, pse_port, val, *data, *ib2, *meter;
	int ppe_num_stats_entries;
	u8 nbq;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries < 0)
		return;

	if (airoha_ppe_foe_get_flow_stats_index(ppe, hash, &index))
		return;

	if (index >= ppe_num_stats_entries)
		return;

	if (type == PPE_PKT_TYPE_BRIDGE) {
		data = &hwe->bridge.data;
		ib2 = &hwe->bridge.ib2;
		meter = &hwe->bridge.l2.meter;
	} else if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
		data = &hwe->ipv6.data;
		ib2 = &hwe->ipv6.ib2;
		meter = &hwe->ipv6.meter;
	} else {
		data = &hwe->ipv4.data;
		ib2 = &hwe->ipv4.ib2;
		meter = &hwe->ipv4.l2.meter;
	}

	pse_port = FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, *ib2);
	if (pse_port == FE_PSE_PORT_CDM4 ||
	    (pse_port == FE_PSE_PORT_GDM3 &&
	     airoha_wed_is_active(ppe->eth,
				  FIELD_GET(AIROHA_FOE_IB2_NBQ, *ib2) >> 1)))
		return;

	airoha_ppe_foe_flow_stat_entry_reset(ppe, npu, index);

	val = FIELD_GET(AIROHA_FOE_CHANNEL | AIROHA_FOE_QID, *data);
	*data = (*data & ~AIROHA_FOE_ACTDP) |
		FIELD_PREP(AIROHA_FOE_ACTDP, val);

	val = *ib2 & (AIROHA_FOE_IB2_NBQ | AIROHA_FOE_IB2_PSE_PORT |
		      AIROHA_FOE_IB2_PSE_QOS | AIROHA_FOE_IB2_FAST_PATH);
	*meter |= FIELD_PREP(AIROHA_FOE_TUNNEL_MTU, val);

	nbq = pse_port == 1 ? 6 : 5;
	*ib2 &= ~(AIROHA_FOE_IB2_NBQ | AIROHA_FOE_IB2_PSE_PORT |
		  AIROHA_FOE_IB2_PSE_QOS);
	*ib2 |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, 6) |
		FIELD_PREP(AIROHA_FOE_IB2_NBQ, nbq);
}

static struct airoha_foe_entry *
airoha_ppe_foe_get_entry_locked(struct airoha_ppe *ppe, u32 hash)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);

	lockdep_assert_held(&ppe_lock);

	if (hash < sram_num_entries) {
		u32 *hwe = ppe->foe + hash * sizeof(struct airoha_foe_entry);
		bool ppe2 = hash >= PPE_SRAM_NUM_ENTRIES;
		struct airoha_eth *eth = ppe->eth;
		u32 val;
		int i;

		airoha_fe_wr(ppe->eth, REG_PPE_RAM_CTRL(ppe2),
			     FIELD_PREP(PPE_SRAM_CTRL_ENTRY_MASK, hash) |
			     PPE_SRAM_CTRL_REQ_MASK);
		if (read_poll_timeout_atomic(airoha_fe_rr, val,
					     val & PPE_SRAM_CTRL_ACK_MASK,
					     10, 100, false, eth,
					     REG_PPE_RAM_CTRL(ppe2))) {
			ppe->errors.foe_sram_read_errors++;
			return NULL;
		}

		for (i = 0; i < sizeof(struct airoha_foe_entry) / sizeof(*hwe);
		     i++)
			hwe[i] = airoha_fe_rr(eth,
					      REG_PPE_RAM_ENTRY(ppe2, i));
	}

	return ppe->foe + hash * sizeof(struct airoha_foe_entry);
}

static bool airoha_ppe_foe_compare_entry(struct airoha_flow_table_entry *e,
					 struct airoha_foe_entry *hwe)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, e->data.ib1);
	int len;

	if ((hwe->ib1 ^ e->data.ib1) & AIROHA_FOE_IB1_BIND_UDP)
		return false;

	if (type > PPE_PKT_TYPE_IPV4_DSLITE)
		len = offsetof(struct airoha_foe_entry, ipv6.data);
	else
		len = offsetof(struct airoha_foe_entry, ipv4.ib2);

	return !memcmp(&e->data.d, &hwe->d, len - sizeof(hwe->ib1));
}

static int airoha_ppe_foe_commit_sram_entry(struct airoha_ppe *ppe, u32 hash)
{
	struct airoha_foe_entry *hwe = ppe->foe + hash * sizeof(*hwe);
	bool ppe2 = hash >= PPE_SRAM_NUM_ENTRIES;
	u32 *ptr = (u32 *)hwe, val;
	int i;

	for (i = 0; i < sizeof(*hwe) / sizeof(*ptr); i++)
		airoha_fe_wr(ppe->eth, REG_PPE_RAM_ENTRY(ppe2, i), ptr[i]);

	wmb();
	airoha_fe_wr(ppe->eth, REG_PPE_RAM_CTRL(ppe2),
		     FIELD_PREP(PPE_SRAM_CTRL_ENTRY_MASK, hash) |
		     PPE_SRAM_CTRL_WR_MASK | PPE_SRAM_CTRL_REQ_MASK);

	return read_poll_timeout_atomic(airoha_fe_rr, val,
					val & PPE_SRAM_CTRL_ACK_MASK,
					10, 100, false, ppe->eth,
					REG_PPE_RAM_CTRL(ppe2));
}

static int airoha_ppe_foe_commit_entry(struct airoha_ppe *ppe,
				       struct airoha_foe_entry *e,
				       u32 hash, bool rx_wlan)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);
	struct airoha_foe_entry *hwe = ppe->foe + hash * sizeof(*hwe);
	u32 ts = airoha_ppe_get_timestamp(ppe);
	struct airoha_eth *eth = ppe->eth;
	struct airoha_npu *npu;
	int err = 0;

	if (!READ_ONCE(ppe->hw_initialized))
		return -ENODEV;

	memcpy(&hwe->d, &e->d, sizeof(*hwe) - sizeof(hwe->ib1));
	/* On AN7581, bursts from 98K TDMA can stall the SRAM fast path
	 * to LAN (PonWrt 6.18 patch 996). Use the normal QDMA path for
	 * wireless IPv4 ingress only, preserving the wired template.
	 */
	if (rx_wlan && airoha_is_7581(eth) &&
	    FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, e->ib1) == PPE_PKT_TYPE_IPV4_HNAPT &&
	    FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, hwe->ipv4.ib2) != FE_PSE_PORT_GDM2)
		hwe->ipv4.ib2 &= ~AIROHA_FOE_IB2_FAST_PATH;
	wmb();

	e->ib1 &= ~AIROHA_FOE_IB1_BIND_TIMESTAMP;
	e->ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_TIMESTAMP, ts);
	hwe->ib1 = e->ib1;

	rcu_read_lock();

	npu = rcu_dereference(eth->npu);
	if (!rx_wlan && npu)
		airoha_ppe_foe_flow_stats_update(ppe, npu, hwe, hash);

	if (hash < sram_num_entries)
		err = airoha_ppe_foe_commit_sram_entry(ppe, hash);

	rcu_read_unlock();

	if (err)
		ppe->errors.foe_sram_commit_errors++;
	return err;
}

static int airoha_ifc_page(struct airoha_eth *eth, u32 bank, int id, int page,
			   bool write, u32 *data, int count)
{
	u32 val;
	int i, err;

	if (write)
		for (i = 0; i < count; i++)
			airoha_fe_wr(eth, CSR_IFC_BASE + 0x10 + i * 4, data[i]);
	airoha_fe_wr(eth, CSR_IFC_BASE + 4, BIT(0) | (write << 1) | (bank << 4) |
		     (page << 8) | (id << 16));
	err = readl_poll_timeout_atomic(eth->fe_regs + CSR_IFC_BASE + 4, val,
					val & BIT(31), 1, 100);
	if (!err && !write)
		for (i = 0; i < count; i++)
			data[i] = airoha_fe_rr(eth, CSR_IFC_BASE + 0x10 + i * 4);
	return err;
}

static bool airoha_ifc_available(struct airoha_eth *eth)
{
	u32 action;
	int i;

	if (airoha_fe_rr(eth, REG_FE_CSR_IFC_CFG) & FE_IFC_EN_MASK)
		return false;
	for (i = 0; i < 64; i++)
		if (airoha_ifc_page(eth, 2, i, 2, false, &action, 1) ||
		    (action & BIT(31)))
			return false;
	return true;
}

static int airoha_ifc_read(struct airoha_ppe *ppe, int group,
			   struct airoha_foe_stats64 *stats)
{
	u32 words[4];
	int err;

	lockdep_assert_held(&ppe_lock);
	err = airoha_ifc_page(ppe->eth, 3, group, 0, false, words, 4);
	if (err)
		return err;

	stats->bytes = ((u64)words[1] << 32) | words[0];
	stats->packets = ((u64)words[3] << 32) | words[2];
	return 0;
}

/* Keep per-BIND samples separate from the owner's unreported TC deltas.
 * A final poll at release may precede TC stats by several rebinds.
 */
static int airoha_ifc_poll(struct airoha_ppe *ppe, int group)
{
	struct airoha_foe_stats64 *prev = &ppe->ifc[group].baseline;
	struct airoha_flow_table_entry *owner = ppe->ifc[group].owner;
	struct airoha_foe_stats64 raw;
	u64 bytes, packets;
	int err;

	lockdep_assert_held(&ppe_lock);
	if (!ppe->ifc[group].active)
		return -ENOENT;

	err = airoha_ifc_read(ppe, group, &raw);
	if (err) {
		ppe->errors.ifc_poll_errors++;
		return err;
	}

	bytes = raw.bytes - prev->bytes;
	packets = (raw.packets - prev->packets) & GENMASK_ULL(55, 0);
	*prev = raw;
	ppe->ifc[group].total.bytes += bytes;
	ppe->ifc[group].total.packets += packets;
	if (!owner->bridge_expires) {
		owner->stats.bytes += bytes;
		owner->stats.packets += packets;
	}
	ppe->hw_bytes += bytes;
	ppe->hw_packets += packets;

	return 0;
}

static void airoha_ppe_schedule_gc(struct airoha_ppe *ppe)
{
	lockdep_assert_held(&ppe_lock);
	if (!timer_pending(&ppe->bridge_gc))
		mod_timer(&ppe->bridge_gc, jiffies + HZ);
}

static void airoha_ifc_disable(struct airoha_ppe *ppe, int i)
{
	u32 zero = 0;
	int err;

	lockdep_assert_held(&ppe_lock);
	/* Disable the terminal action before its IPv6 qualifier. */
	err = airoha_ifc_page(ppe->eth, 2, 2 * i + 1, 2, true, &zero, 1);
	if (!err)
		err = airoha_ifc_page(ppe->eth, 2, 2 * i, 2, true, &zero, 1);
	airoha_ifc_poll(ppe, i);
	ppe->ifc[i].active = false;
	ppe->ifc[i].owner = err ? ERR_PTR(err) : NULL;
	if (!err) {
		ppe->ifc_free |= BIT(i);
		ppe->ifc_release_seq++;
	} else {
		ppe->errors.ifc_release_errors++;
		airoha_ppe_schedule_gc(ppe);
	}
}

static void airoha_ifc_release(struct airoha_ppe *ppe,
			       struct airoha_flow_table_entry *e)
{
	int i;

	lockdep_assert_held(&ppe_lock);
	e->ifc_full_seq = 0;
	if (!e->ifc_attempted)
		return;
	e->ifc_attempted = false;
	if (!ppe->ifc_enabled)
		return;

	for (i = 0; i < ARRAY_SIZE(ppe->ifc); i++) {
		if (ppe->ifc[i].owner != e)
			continue;
		airoha_ifc_disable(ppe, i);
		return;
	}
}

static int airoha_ifc_rule(struct airoha_ppe *ppe, int row, u32 key[][2],
			   u32 action)
{
	u32 zero[3] = {};
	int i;

	for (i = 0; i < 9; i++)
		if (airoha_ifc_page(ppe->eth, 0, row, i, true, key[i], 2))
			return -EIO;
	if (airoha_ifc_page(ppe->eth, 2, row, 0, true, zero, 2) ||
	    airoha_ifc_page(ppe->eth, 2, row, 1, true, zero, 3) ||
	    airoha_ifc_page(ppe->eth, 2, row, 2, true, &action, 1))
		return -EIO;
	return 0;
}

/* Keep the owner on a failed read so the next poll can retry. Destroy
 * may invalidate the hardware row only after verifying a matching BIND.
 */
static bool airoha_ppe_foe_update_l4(struct airoha_ppe *ppe,
				     struct airoha_flow_table_entry *e)
{
	struct airoha_foe_entry *hwe_p, hwe;

	lockdep_assert_held(&ppe_lock);
	if (e->hash == 0xffff)
		return false;

	hwe_p = airoha_ppe_foe_get_entry_locked(ppe, e->hash);
	if (!hwe_p)
		return false;

	memcpy(&hwe, hwe_p, sizeof(*hwe_p));
	if (airoha_ppe_foe_compare_entry(e, &hwe) &&
	    !((e->data.ib1 ^ hwe.ib1) & AIROHA_FOE_IB1_BIND_PACKET_TYPE)) {
		u32 state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe.ib1);

		/* UNBIND packet counts overlap BIND encapsulation flags. */
		if (state == AIROHA_FOE_STATE_BIND) {
			e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_TIMESTAMP;
			e->data.ib1 |= hwe.ib1 & AIROHA_FOE_IB1_BIND_TIMESTAMP;
			return true;
		}
		/* Keep the cookie for destroy, but never rebind a closed TCP flow. */
		if (state == AIROHA_FOE_STATE_FIN && !(hwe.ib1 & AIROHA_FOE_IB1_BIND_UDP))
			hlist_del_init(&e->list);
	}

	e->hash = 0xffff;
	airoha_ifc_release(ppe, e);
	return false;
}

static bool airoha_bridge_reap(struct airoha_ppe *ppe, int slot, bool force);

static void airoha_ifc_reap(struct airoha_ppe *ppe, int group)
{
	struct airoha_flow_table_entry *e = ppe->ifc[group].owner;

	lockdep_assert_held(&ppe_lock);
	if (e->hash == 0xffff) {
		if (ppe->ifc[group].active ||
		    time_after_eq(jiffies, ppe->ifc[group].relearn_until))
			airoha_ifc_release(ppe, e);
		return;
	}

	if (e->bridge_expires)
		airoha_bridge_reap(ppe, e->bridge_slot, false);
	else
		airoha_ppe_foe_update_l4(ppe, e);
}

static int airoha_ifc_free_group(struct airoha_ppe *ppe)
{
	int i;

	lockdep_assert_held(&ppe_lock);
	if (ppe->ifc_free)
		return __ffs(ppe->ifc_free);

	/* Share one batch per 50 ms across hot tuples and bridge admissions,
	 * including batches that free slots. GC retries quarantined writes.
	 */
	if (time_before(jiffies, ppe->ifc_scan_after))
		return -ENOSPC;

	for (i = 0; i < 4; i++) {
		int group = ppe->ifc_scan_pos;

		ppe->ifc_scan_pos = (group + 1) % ARRAY_SIZE(ppe->ifc);
		if (IS_ERR_OR_NULL(ppe->ifc[group].owner))
			continue;
		airoha_ifc_reap(ppe, group);
	}
	ppe->ifc_scan_after = jiffies + msecs_to_jiffies(50);
	if (ppe->ifc_free)
		return __ffs(ppe->ifc_free);
	return -ENOSPC;
}

static int airoha_ifc_bind(struct airoha_ppe *ppe,
			    struct airoha_flow_table_entry *e, bool rx_wlan)
{
	struct airoha_foe_entry *entry = &e->data;
	u32 type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);
	bool ipv6 = type == PPE_PKT_TYPE_IPV6_ROUTE_5T;
	u32 proto = entry->ib1 & AIROHA_FOE_IB1_BIND_UDP ? IPPROTO_UDP : IPPROTO_TCP;
	u32 key[9][2] = {};
	int i, group;

	lockdep_assert_held(&ppe_lock);
	if (!ppe->cpu_init || (!ipv6 && type != PPE_PKT_TYPE_IPV4_HNAPT))
		return 0;
	if (e->ifc_attempted)
		return 0;
	if (!ppe->ifc_enabled) {
		e->ifc_attempted = true;
		return -EOPNOTSUPP;
	}

	group = airoha_ifc_free_group(ppe);
	if (group < 0) {
		if (e->ifc_full_seq == ppe->ifc_release_seq)
			return -EBUSY;
		e->ifc_full_seq = ppe->ifc_release_seq;
		return group;
	}

	e->ifc_attempted = true;
	ppe->ifc_free &= ~BIT(group);
	ppe->ifc[group].owner = e;
	/* Pair the 64 TCAM rows by counter group. IPv6 needs a type 2
	 * address qualifier (low words first) chained to the type 1
	 * next-header/ports row. Only the last row ends the rule and counts.
	 */
	if (ipv6) {
		u32 addr[9][2] = { [8] = { 0x80, 0xc0 } };

		for (i = 0; i < 4; i++) {
			addr[i][0] = entry->ipv6.dest_ip[3 - i];
			addr[i + 4][0] = entry->ipv6.src_ip[3 - i];
			addr[i][1] = addr[i + 4][1] = U32_MAX;
		}
		if (airoha_ifc_rule(ppe, 2 * group, addr, BIT(31)))
			goto fail;

		key[1][0] = proto << 24;
		key[1][1] = GENMASK(31, 24);
		key[6][0] = entry->ipv6.ports;
		key[8][0] = 0x41;
	} else {
		struct airoha_foe_ipv4_tuple *t = &entry->ipv4.orig_tuple;

		key[1][0] = proto;
		key[1][1] = 0xff;
		key[2][0] = t->dest_ip;
		key[3][0] = t->src_ip;
		key[2][1] = key[3][1] = U32_MAX;
		key[6][0] = t->ports;
		key[8][0] = 0x42;
	}
	key[6][1] = U32_MAX;
	key[8][1] = ipv6 ? 0xc1 : 0xc2;
	if (airoha_ifc_rule(ppe, 2 * group + 1, key, 0xc8000000 | (group << 16)))
		goto fail;

	/* Keep GC running even with only active TC owners. */
	airoha_ppe_schedule_gc(ppe);
	/* A new IFC rule can change the FOE hash on wired ingress. */
	if (rx_wlan)
		return 0;

	/* Limit wired IFC reservations to one UNBIND aging interval,
	 * independent of the bridge lease and TC stats polls.
	 */
	ppe->ifc[group].relearn_until = jiffies + 3 * HZ;
	return -EAGAIN;
fail:
	ppe->errors.ifc_program_errors++;
	airoha_ifc_release(ppe, e);
	return -EIO;
}

/* Retry a full meter table, but allow unmetered BIND without IFC support. */
static int airoha_ifc_reserve(struct airoha_ppe *ppe,
			      struct airoha_flow_table_entry *e, bool rx_wlan)
{
	int err = airoha_ifc_bind(ppe, e, rx_wlan);

	if (err == -ENOSPC) {
		ppe->errors.ifc_enospc++;
		return err;
	} else if (err == -EOPNOTSUPP)
		ppe->errors.ifc_unsupported++;
	else
		return err;

	return 0;
}

/* Exclude traffic already counted by the software path before BIND. */
static int airoha_ifc_snapshot(struct airoha_ppe *ppe,
			       struct airoha_flow_table_entry *e, bool **active)
{
	int i, err;

	lockdep_assert_held(&ppe_lock);
	if (!ppe->ifc_enabled || e->hash != 0xffff)
		return 0;

	for (i = 0; i < ARRAY_SIZE(ppe->ifc); i++) {
		if (ppe->ifc[i].owner != e)
			continue;
		err = airoha_ifc_read(ppe, i, &ppe->ifc[i].baseline);
		if (err) {
			ppe->errors.ifc_poll_errors++;
			return err;
		}
		ppe->ifc[i].total = (struct airoha_foe_stats64){};
		*active = &ppe->ifc[i].active;
		break;
	}
	return 0;
}

static int airoha_ifc_stats_locked(struct airoha_ppe *ppe,
				   struct airoha_flow_table_entry *owner,
				   struct airoha_foe_stats64 *stats)
{
	int i, err;

	lockdep_assert_held(&ppe_lock);
	for (i = 0; i < ARRAY_SIZE(ppe->ifc); i++) {
		if (ppe->ifc[i].owner != owner)
			continue;
		err = airoha_ifc_poll(ppe, i);
		if (!err && stats)
			*stats = ppe->ifc[i].total;
		return err;
	}
	return -ENOENT;
}

static void airoha_ppe_foe_remove_flow(struct airoha_ppe *ppe,
				       struct airoha_flow_table_entry *e)
{
	lockdep_assert_held(&ppe_lock);

	airoha_ifc_release(ppe, e);
	hlist_del_init(&e->list);
	if (e->hash != 0xffff) {
		ppe->offload_dels++;
		e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_STATE;
		e->data.ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE,
					  AIROHA_FOE_STATE_INVALID);
		airoha_ppe_foe_commit_entry(ppe, &e->data, e->hash, false);
		e->hash = 0xffff;
	}
	if (e->type == FLOW_TYPE_L2_SUBFLOW) {
		hlist_del_init(&e->l2_subflow_node);
		kfree(e);
	}
}

static void airoha_ppe_foe_remove_l2_flow(struct airoha_ppe *ppe,
					  struct airoha_flow_table_entry *e)
{
	struct hlist_head *head = &e->l2_flows;
	struct hlist_node *n;

	lockdep_assert_held(&ppe_lock);

	rhashtable_remove_fast(&ppe->l2_flows, &e->l2_node,
			       airoha_l2_flow_table_params);
	hlist_for_each_entry_safe(e, n, head, l2_subflow_node)
		airoha_ppe_foe_remove_flow(ppe, e);
}

static void airoha_ppe_foe_flow_remove_entry(struct airoha_ppe *ppe,
					     struct airoha_flow_table_entry *e)
{
	spin_lock_bh(&ppe_lock);

	if (e->type == FLOW_TYPE_L2) {
		airoha_ppe_foe_remove_l2_flow(ppe, e);
	} else {
		/* Destroy can beat GC after the hardware reused this hash. */
		if (ppe->ifc_enabled && !airoha_ppe_foe_update_l4(ppe, e))
			e->hash = 0xffff;
		airoha_ppe_foe_remove_flow(ppe, e);
	}

	spin_unlock_bh(&ppe_lock);
}

static int
airoha_ppe_foe_commit_subflow_entry(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *e,
				    u32 hash, bool rx_wlan)
{
	u32 mask = AIROHA_FOE_IB1_BIND_PACKET_TYPE | AIROHA_FOE_IB1_BIND_UDP;
	struct airoha_foe_entry *hwe_p, hwe;
	struct airoha_flow_table_entry *f;
	int type;

	hwe_p = airoha_ppe_foe_get_entry_locked(ppe, hash);
	if (!hwe_p)
		return -EINVAL;

	f = kzalloc_obj(*f, GFP_ATOMIC);
	if (!f)
		return -ENOMEM;

	hlist_add_head(&f->l2_subflow_node, &e->l2_flows);
	f->type = FLOW_TYPE_L2_SUBFLOW;
	f->hash = hash;

	memcpy(&hwe, hwe_p, sizeof(*hwe_p));
	hwe.ib1 = (hwe.ib1 & mask) | (e->data.ib1 & ~mask);

	type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe.ib1);
	if (type >= PPE_PKT_TYPE_IPV6_ROUTE_3T) {
		memcpy(&hwe.ipv6.l2, &e->data.bridge.l2, sizeof(hwe.ipv6.l2));
		hwe.ipv6.ib2 = e->data.bridge.ib2;
		/* setting smac_id to 0xf instruct the hw to keep original
		 * source mac address
		 */
		hwe.ipv6.l2.src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID,
						    0xf);
	} else {
		memcpy(&hwe.bridge.l2, &e->data.bridge.l2,
		       sizeof(hwe.bridge.l2));
		hwe.bridge.ib2 = e->data.bridge.ib2;
		if (type == PPE_PKT_TYPE_IPV4_HNAPT)
			memcpy(&hwe.ipv4.new_tuple, &hwe.ipv4.orig_tuple,
			       sizeof(hwe.ipv4.new_tuple));
	}

	hwe.bridge.data = e->data.bridge.data;
	airoha_ppe_foe_commit_entry(ppe, &hwe, hash, rx_wlan);

	return 0;
}

static bool airoha_bridge_match(struct airoha_flow_table_entry *e,
				struct sk_buff *skb, bool rx_wlan)
{
	return e->rx_wlan == rx_wlan && !skb_vlan_tag_present(skb) &&
	       !memcmp(&e->bridge_eth, eth_hdr(skb), sizeof(e->bridge_eth));
}

static bool airoha_foe_wifi_out(const struct airoha_foe_entry *entry)
{
	u32 type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);
	u32 ib2 = type >= PPE_PKT_TYPE_IPV6_ROUTE_3T ? entry->ipv6.ib2 : entry->ipv4.ib2;
	u32 port = FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, ib2);

	return port == FE_PSE_PORT_GDM3 || port == FE_PSE_PORT_CDM4;
}

static bool airoha_ppe_hot_unbind(u32 ib1, u32 min_pkts)
{
	return FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, ib1) == AIROHA_FOE_STATE_UNBIND &&
	       FIELD_GET(AIROHA_FOE_IB1_UNBIND_PACKETS, ib1) >= min_pkts;
}

static void airoha_ppe_foe_insert_entry(struct airoha_ppe *ppe,
					struct sk_buff *skb,
					u32 hash, bool rx_wlan, bool rate)
{
	struct airoha_flow_table_entry *e;
	struct airoha_foe_bridge br = {};
	struct airoha_foe_entry *hwe;
	struct hlist_node *n;
	u32 index, state;

	lockdep_assert_held(&ppe_lock);
	hwe = airoha_ppe_foe_get_entry_locked(ppe, hash);
	if (!hwe)
		return;

	state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe->ib1);
	if (state == AIROHA_FOE_STATE_BIND || state == AIROHA_FOE_STATE_FIN)
		return;

	if (ppe->cpu_init &&
	    !airoha_ppe_hot_unbind(hwe->ib1, rate ? 3 : READ_ONCE(ppe->min_pkts))) {
		ppe->cold_hits++;
		return;
	}

	index = airoha_ppe_foe_get_entry_hash(ppe, hwe);
	hlist_for_each_entry_safe(e, n, &ppe->foe_flow[index], list) {
		bool *active = NULL;

		if (e->type == FLOW_TYPE_L2_SUBFLOW) {
			state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hwe->ib1);
			if (state != AIROHA_FOE_STATE_BIND) {
				e->hash = 0xffff;
				airoha_ppe_foe_remove_flow(ppe, e);
			}
			continue;
		}

		if (!airoha_ppe_foe_compare_entry(e, hwe))
			continue;
		if (ppe->cpu_init &&
		    ((e->data.ib1 ^ hwe->ib1) & AIROHA_FOE_IB1_BIND_PACKET_TYPE))
			continue;
		if (e->bridge_expires &&
		    (!airoha_bridge_match(e, skb, rx_wlan) ||
		     (e->hash != 0xffff && e->hash != hash)))
			continue;

		if (ppe->cpu_init && !ros_ppe_wifi_enabled() &&
		    (rx_wlan || airoha_foe_wifi_out(&e->data)))
			continue;
		/* Keep each active meter on its original hash. Retire stale
		 * bindings before the next probe.
		 */
		if (ppe->ifc_enabled && e->hash != 0xffff) {
			if (e->bridge_expires)
				airoha_bridge_reap(ppe, e->bridge_slot, false);
			else
				airoha_ppe_foe_update_l4(ppe, e);
			return;
		}
		/* Reclaim can unlink the saved next node in this bucket. Exit
		 * the walk after attempting IFC admission, even on failure.
		 */
		if (e->hash == 0xffff) {
			int err = airoha_ifc_reserve(ppe, e, rx_wlan);

			if (err == -EAGAIN) {
				/* Drain in-flight hits for the old hash across
				 * both ordinary and rate-reached callbacks.
				 */
				u16 now = jiffies;

				WRITE_ONCE(ppe->foe_check_time[hash][0], now);
				WRITE_ONCE(ppe->foe_check_time[hash][1], now);
				return;
			}
			if (err)
				return;
		}
		e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_STATE;
		e->data.ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE,
					  AIROHA_FOE_STATE_BIND);
		if (airoha_ifc_snapshot(ppe, e, &active) ||
		    airoha_ppe_foe_commit_entry(ppe, &e->data, hash, rx_wlan)) {
			if (e->hash == 0xffff)
				airoha_ifc_release(ppe, e);
			if (ppe->ifc_enabled)
				return;
			continue;
		}
		if (active)
			*active = true;
		/* The NPU starts a new cumulative counter at each BIND. */
		if (!ppe->cpu_init)
			e->stats = (struct airoha_foe_stats64){};
		ppe->offload_adds++;
		if (rx_wlan || airoha_foe_wifi_out(&e->data))
			ppe->wifi_binds[!rx_wlan][rate]++;
		if (e->bridge_expires) {
			atomic64_inc(&ppe->dev.l2.bound);
			e->bridge_expires = (jiffies + 30 * HZ) ?: 1;
		}
		e->bind_id = ++ppe->bind_id;
		e->rx_wlan = rx_wlan;
		e->hash = hash;
		return;
	}

	airoha_ppe_foe_set_bridge_addrs(&br, eth_hdr(skb));
	e = rhashtable_lookup_fast(&ppe->l2_flows, &br,
				   airoha_l2_flow_table_params);
	if (e)
		airoha_ppe_foe_commit_subflow_entry(ppe, e, hash, rx_wlan);
}

static int
airoha_ppe_foe_l2_flow_commit_entry(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *e)
{
	struct airoha_flow_table_entry *prev;

	e->type = FLOW_TYPE_L2;
	prev = rhashtable_lookup_get_insert_fast(&ppe->l2_flows, &e->l2_node,
						 airoha_l2_flow_table_params);
	if (!prev)
		return 0;

	if (IS_ERR(prev))
		return PTR_ERR(prev);

	return rhashtable_replace_fast(&ppe->l2_flows, &prev->l2_node,
				       &e->l2_node,
				       airoha_l2_flow_table_params);
}

static int airoha_ppe_get_entry_idle_time(struct airoha_ppe *ppe, u32 ib1)
{
	u32 state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, ib1);
	u32 ts, ts_mask, now = airoha_ppe_get_timestamp(ppe);
	int idle;

	if (state == AIROHA_FOE_STATE_BIND) {
		ts = FIELD_GET(AIROHA_FOE_IB1_BIND_TIMESTAMP, ib1);
		ts_mask = AIROHA_FOE_IB1_BIND_TIMESTAMP;
	} else {
		ts = FIELD_GET(AIROHA_FOE_IB1_UNBIND_TIMESTAMP, ib1);
		now = FIELD_GET(AIROHA_FOE_IB1_UNBIND_TIMESTAMP, now);
		ts_mask = AIROHA_FOE_IB1_UNBIND_TIMESTAMP;
	}
	idle = now - ts;

	return idle < 0 ? idle + ts_mask + 1 : idle;
}

static void airoha_bridge_refresh(struct airoha_flow_table_entry *e)
{
#if IS_REACHABLE(CONFIG_BRIDGE)
	struct net_device *in, *out;

	/* FDB deletion can hold the bridge hash lock while taking ppe_lock.
	 * Only perform RCU lookups and timestamp updates in this direction.
	 */
	rcu_read_lock();
	in = dev_get_by_index_rcu(&init_net, e->ingress_ifindex);
	out = dev_get_by_index_rcu(&init_net, e->egress_ifindex);
	if (in && out) {
		br_fdb_refresh_rcu(in, e->bridge_ifindex, e->bridge_eth.h_source);
		br_fdb_refresh_rcu(out, e->bridge_ifindex, e->bridge_eth.h_dest);
	}
	rcu_read_unlock();
#endif
}

/* Called with ppe_lock held. Only invalidate a slot still owned by this
 * lease. Hardware updates the BIND timestamp even for uncounted TDMA.
 */
static bool airoha_bridge_reap(struct airoha_ppe *ppe, int slot, bool force)
{
	struct airoha_flow_table_entry *e = ppe->bridge[slot];
	bool early = !force && time_before(jiffies, e->bridge_expires);
	struct airoha_foe_entry *hw;

	lockdep_assert_held(&ppe_lock);
	if (early && e->hash == 0xffff)
		return false;

	if (e->hash != 0xffff) {
		hw = airoha_ppe_foe_get_entry_locked(ppe, e->hash);
		if (!hw && !force)
			return false;
		/* A FIN or aged-out row can strand an IFC meter for a full
		 * lease. Release the owner without rewriting the hardware row.
		 */
		if (!hw || FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hw->ib1) != AIROHA_FOE_STATE_BIND ||
		    !airoha_ppe_foe_compare_entry(e, hw) ||
		    ((e->data.ib1 ^ hw->ib1) & AIROHA_FOE_IB1_BIND_PACKET_TYPE)) {
			e->hash = 0xffff;
			if (early)
				atomic64_inc(&ppe->dev.l2.reaped_early);
		} else if (early) {
			return false;
		} else if (!force && airoha_ppe_get_entry_idle_time(ppe, hw->ib1) < 30) {
			if ((hw->ib1 ^ e->data.ib1) & AIROHA_FOE_IB1_BIND_TIMESTAMP) {
				e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_TIMESTAMP;
				e->data.ib1 |= hw->ib1 & AIROHA_FOE_IB1_BIND_TIMESTAMP;
				airoha_bridge_refresh(e);
			}
			atomic64_inc(&ppe->dev.l2.renewed);
			e->bridge_expires = (jiffies + 30 * HZ) ?: 1;
			return false;
		}
	}
	ppe->bridge[slot] = NULL;
	airoha_ppe_foe_remove_flow(ppe, e);
	kfree(e);
	return true;
}

static int airoha_bridge_slot(struct airoha_ppe *ppe)
{
	int i, oldest = -1;

	lockdep_assert_held(&ppe_lock);
	for (i = 0; i < ARRAY_SIZE(ppe->bridge); i++) {
		struct airoha_flow_table_entry *e = ppe->bridge[i];

		if (!e)
			return i;
		if (time_after_eq(jiffies, e->bridge_expires) &&
		    (e->hash == 0xffff || !ppe->ifc_enabled || ppe->ifc_free) &&
		    airoha_bridge_reap(ppe, i, false))
			return i;
	}

	/* Reclaim can free a lease or change the release generation. Pick
	 * a victim only after the scan, preferring any newly vacant slot.
	 */
	if (ppe->ifc_enabled && airoha_ifc_free_group(ppe) < 0)
		return -ENOSPC;

	for (i = 0; i < ARRAY_SIZE(ppe->bridge); i++) {
		struct airoha_flow_table_entry *e = ppe->bridge[i];

		if (!e)
			return i;
		/* Replacing a hot waiter loses its full-table retry marker.
		 * Keep it until a meter is released, and let reserved flows
		 * finish relearning their wired hash before considering eviction.
		 */
		if (e->hash != 0xffff || e->ifc_attempted ||
		    e->ifc_full_seq == ppe->ifc_release_seq)
			continue;
		if (oldest < 0 ||
		    time_before(e->bridge_expires, ppe->bridge[oldest]->bridge_expires))
			oldest = i;
	}
	if (oldest < 0)
		return -ENOSPC;

	airoha_bridge_reap(ppe, oldest, true);
	return oldest;
}

enum airoha_bridge_purge {
	BRIDGE_EXPIRED,
	BRIDGE_PEERS,
	BRIDGE_ALL,
};

static void airoha_bridge_purge(struct airoha_ppe *ppe, enum airoha_bridge_purge mode)
{
	bool pending = false;
	int i;

	lockdep_assert_held(&ppe_lock);
	if (mode == BRIDGE_EXPIRED) {
		for (i = 0; i < ARRAY_SIZE(ppe->ifc); i++) {
			struct airoha_flow_table_entry *e = ppe->ifc[i].owner;

			if (IS_ERR(e)) {
				airoha_ifc_disable(ppe, i);
				continue;
			}
			/* The bridge loop below checks active leases once. */
			if (!e || (e->bridge_expires && e->hash != 0xffff))
				continue;
			airoha_ifc_reap(ppe, i);
			if (ppe->ifc[i].owner)
				pending = true;
		}
	}
	/* An FDB notification can race a packet preparing its WDMA path. */
	if (mode != BRIDGE_EXPIRED)
		WRITE_ONCE(ppe->dev.bridge_gen, ppe->dev.bridge_gen + 1);
	for (i = 0; i < ARRAY_SIZE(ppe->bridge); i++) {
		struct airoha_flow_table_entry *e = ppe->bridge[i];

		if (!e || (mode == BRIDGE_PEERS && !e->wifi_peer))
			continue;
		if (!airoha_bridge_reap(ppe, i, mode != BRIDGE_EXPIRED))
			pending = true;
	}
	if (pending)
		airoha_ppe_schedule_gc(ppe);
}

static void airoha_bridge_gc(struct timer_list *timer)
{
	struct airoha_ppe *ppe = timer_container_of(ppe, timer, bridge_gc);

	guard(spinlock_bh)(&ppe_lock);
	airoha_bridge_purge(ppe, BRIDGE_EXPIRED);
}

void airoha_ppe_bridge_flush(struct airoha_ppe_dev *dev, bool peers_only)
{
	if (!dev)
		return;

	guard(spinlock_bh)(&ppe_lock);
	airoha_bridge_purge(dev->priv, peers_only ? BRIDGE_PEERS : BRIDGE_ALL);
}

void airoha_ppe_bridge_fdb_del(struct airoha_ppe_dev *dev, int ifindex, const u8 *addr)
{
	struct airoha_ppe *ppe;
	int i;

	if (!dev)
		return;

	ppe = dev->priv;
	spin_lock_bh(&ppe_lock);
	/* Reject in-flight admissions that checked the old FDB. */
	WRITE_ONCE(dev->bridge_gen, dev->bridge_gen + 1);
	for (i = 0; i < ARRAY_SIZE(ppe->bridge); i++) {
		struct airoha_flow_table_entry *e = ppe->bridge[i];

		if (!e)
			continue;
		if (((ifindex == e->bridge_ifindex || ifindex == e->ingress_ifindex) &&
		     ether_addr_equal(addr, e->bridge_eth.h_source)) ||
		    ((ifindex == e->bridge_ifindex || ifindex == e->egress_ifindex) &&
		     ether_addr_equal(addr, e->bridge_eth.h_dest)))
			airoha_bridge_reap(ppe, i, true);
	}
	spin_unlock_bh(&ppe_lock);
}

/* Use IP five-tuples without translation or TTL decrement. The IPv6
 * layout stores an SMAC selector instead of a complete source address.
 */
static bool airoha_bridge_prepare(struct airoha_ppe *ppe, struct sk_buff *skb,
				  struct net_device *out, bool wifi_peer,
				  struct airoha_foe_entry *entry)
{
	struct airoha_flow_data data = { .eth = *eth_hdr(skb) };
	unsigned int offset, len, hlen;
	u8 proto;
	int type;

	if (skb_vlan_tag_present(skb) || skb_network_offset(skb))
		goto reject;
	if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *ip = ip_hdr(skb);

		if (skb_headlen(skb) < sizeof(*ip) || ip->version != 4 ||
		    ip->ihl != 5 || ip_is_fragment(ip) ||
		    ipv4_is_multicast(ip->saddr) || ipv4_is_multicast(ip->daddr) ||
		    ipv4_is_zeronet(ip->saddr) || ipv4_is_zeronet(ip->daddr) ||
		    ipv4_is_lbcast(ip->saddr) || ipv4_is_lbcast(ip->daddr))
			goto reject;
		type = PPE_PKT_TYPE_IPV4_HNAPT;
		data.v4.src_addr = ip->saddr;
		data.v4.dst_addr = ip->daddr;
		proto = ip->protocol;
		offset = sizeof(*ip);
		len = ntohs(ip->tot_len);
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip = ipv6_hdr(skb);

		if (skb_headlen(skb) < sizeof(*ip) || ip->version != 6 ||
		    ipv6_addr_is_multicast(&ip->saddr) || ipv6_addr_is_multicast(&ip->daddr) ||
		    ipv6_addr_any(&ip->saddr) || ipv6_addr_any(&ip->daddr))
			goto reject;
		type = PPE_PKT_TYPE_IPV6_ROUTE_5T;
		data.v6.src_addr = ip->saddr;
		data.v6.dst_addr = ip->daddr;
		proto = ip->nexthdr;
		offset = sizeof(*ip);
		len = offset + ntohs(ip->payload_len);
	} else {
		goto reject;
	}

	if (len > skb->len)
		goto reject;
	if (proto == IPPROTO_UDP) {
		const struct udphdr *udp = (const void *)(skb->data + offset);

		hlen = offset + sizeof(*udp);
		if (len < hlen || skb_headlen(skb) < hlen ||
		    ntohs(udp->len) != len - offset || !udp->dest ||
		    (type == PPE_PKT_TYPE_IPV6_ROUTE_5T && !udp->check))
			goto reject;
		data.src_port = udp->source;
		data.dst_port = udp->dest;
	} else if (proto == IPPROTO_TCP) {
		const struct tcphdr *tcp = (const void *)(skb->data + offset);

		if (skb_headlen(skb) < offset + sizeof(*tcp) || !tcp->ack ||
		    tcp->syn || tcp->fin || tcp->rst || tcp->doff < 5)
			goto reject;
		hlen = offset + tcp->doff * 4;
		if (len < hlen || skb_headlen(skb) < hlen)
			goto reject;
		data.src_port = tcp->source;
		data.dst_port = tcp->dest;
	} else {
		goto reject;
	}

	/* Keep short IPv4 peer control exchanges on the AP path. */
	if (wifi_peer && type == PPE_PKT_TYPE_IPV4_HNAPT && len - hlen < 256)
		goto reject;
	if (airoha_ppe_foe_entry_prepare(ppe->eth, entry, out, type, &data, proto, 0)) {
		atomic64_inc(&ppe->dev.l2.path);
		return false;
	}
	entry->ib1 &= ~AIROHA_FOE_IB1_BIND_TTL;
	if (type == PPE_PKT_TYPE_IPV4_HNAPT) {
		airoha_ppe_foe_entry_set_ipv4_tuple(entry, &data, false);
		entry->ipv4.new_tuple = entry->ipv4.orig_tuple;
	} else {
		airoha_ppe_foe_entry_set_ipv6_tuple(entry, &data);
		entry->ipv6.l2.src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, 0xf);
	}
	return true;
reject:
	atomic64_inc(&ppe->dev.l2.headers);
	return false;
}

void airoha_ppe_bridge_learn(struct airoha_ppe_dev *dev, struct sk_buff *skb,
			     struct net_device *br, struct net_device *in,
			     struct net_device *out, bool wifi_in, bool wifi_out,
			     u32 generation)
{
	struct airoha_ppe *ppe = dev->priv;
	struct airoha_flow_table_entry *e;
	struct airoha_foe_entry entry;
	u32 index;
	int slot;

	/* Pair with publication of the initialized FOE table in offload setup. */
	if (!smp_load_acquire(&ppe->hw_initialized) ||
	    !airoha_bridge_prepare(ppe, skb, out, wifi_in && wifi_out, &entry))
		return;
	index = airoha_ppe_foe_get_entry_hash(ppe, &entry);

	spin_lock_bh(&ppe_lock);
	if (generation != dev->bridge_gen || !ppe->hw_initialized) {
		atomic64_inc(&dev->l2.stale);
		goto unlock;
	}
	hlist_for_each_entry(e, &ppe->foe_flow[index], list) {
		if (airoha_ppe_foe_compare_entry(e, &entry)) {
			atomic64_inc(&dev->l2.duplicate);
			goto unlock;
		}
	}
	slot = airoha_bridge_slot(ppe);
	if (slot < 0) {
		atomic64_inc(&dev->l2.full);
		goto unlock;
	}
	e = kzalloc_obj(*e, GFP_ATOMIC);
	if (!e) {
		atomic64_inc(&dev->l2.nomem);
		goto unlock;
	}
	atomic64_inc(&dev->l2.admitted);
	e->data = entry;
	e->type = FLOW_TYPE_L4;
	e->hash = 0xffff;
	e->bridge_eth = *eth_hdr(skb);
	e->bridge_ifindex = br->ifindex;
	e->ingress_ifindex = in->ifindex;
	e->egress_ifindex = out->ifindex;
	e->rx_wlan = wifi_in;
	e->wifi_peer = wifi_in && wifi_out;
	e->bridge_expires = (jiffies + 30 * HZ) ?: 1;
	e->bridge_slot = slot;
	ppe->bridge[slot] = e;
	hlist_add_head(&e->list, &ppe->foe_flow[index]);
	airoha_ppe_schedule_gc(ppe);
unlock:
	spin_unlock_bh(&ppe_lock);
}

static int airoha_ppe_foe_flow_commit_entry(struct airoha_ppe *ppe,
					    struct airoha_flow_table_entry *e)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, e->data.ib1);
	u32 hash;

	/* Only subflows have hardware hashes for an L2 rule. */
	e->hash = 0xffff;
	if (type == PPE_PKT_TYPE_BRIDGE)
		return airoha_ppe_foe_l2_flow_commit_entry(ppe, e);

	hash = airoha_ppe_foe_get_entry_hash(ppe, &e->data);
	e->type = FLOW_TYPE_L4;

	spin_lock_bh(&ppe_lock);
	hlist_add_head(&e->list, &ppe->foe_flow[hash]);
	spin_unlock_bh(&ppe_lock);

	return 0;
}

static void
airoha_ppe_foe_flow_l2_entry_update(struct airoha_ppe *ppe,
				    struct airoha_flow_table_entry *e)
{
	int min_idle = airoha_ppe_get_entry_idle_time(ppe, e->data.ib1);
	struct airoha_flow_table_entry *iter;
	struct hlist_node *n;

	lockdep_assert_held(&ppe_lock);

	hlist_for_each_entry_safe(iter, n, &e->l2_flows, l2_subflow_node) {
		struct airoha_foe_entry *hwe;
		u32 ib1, state;
		int idle;

		hwe = airoha_ppe_foe_get_entry_locked(ppe, iter->hash);
		if (!hwe)
			continue;

		ib1 = READ_ONCE(hwe->ib1);
		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, ib1);
		if (state != AIROHA_FOE_STATE_BIND) {
			iter->hash = 0xffff;
			airoha_ppe_foe_remove_flow(ppe, iter);
			continue;
		}

		idle = airoha_ppe_get_entry_idle_time(ppe, ib1);
		if (idle >= min_idle)
			continue;

		min_idle = idle;
		e->data.ib1 &= ~AIROHA_FOE_IB1_BIND_TIMESTAMP;
		e->data.ib1 |= ib1 & AIROHA_FOE_IB1_BIND_TIMESTAMP;
	}
}

static int airoha_ppe_flow_offload_replace(struct airoha_eth *eth,
					   struct flow_cls_offload *f)
{
	struct flow_rule *rule = flow_cls_offload_flow_rule(f);
	struct airoha_flow_table_entry *e;
	struct airoha_flow_data data = {};
	struct net_device *odev = NULL;
	struct flow_action_entry *act;
	u8 l4proto = 0, priority = 0;
	struct airoha_foe_entry hwe;
	int err, i, offload_type;
	u16 addr_type = 0;

	if (rhashtable_lookup(&eth->flow_table, &f->cookie,
			      airoha_flow_table_params))
		return -EEXIST;

	if (!flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_META))
		return -EOPNOTSUPP;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_CONTROL)) {
		struct flow_match_control match;

		flow_rule_match_control(rule, &match);
		addr_type = match.key->addr_type;
		if (flow_rule_has_control_flags(match.mask->flags,
						f->common.extack))
			return -EOPNOTSUPP;
	} else {
		return -EOPNOTSUPP;
	}

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_BASIC)) {
		struct flow_match_basic match;

		flow_rule_match_basic(rule, &match);
		l4proto = match.key->ip_proto;
	} else {
		return -EOPNOTSUPP;
	}

	switch (addr_type) {
	case 0:
		offload_type = PPE_PKT_TYPE_BRIDGE;
		if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_ETH_ADDRS)) {
			struct flow_match_eth_addrs match;

			flow_rule_match_eth_addrs(rule, &match);
			memcpy(data.eth.h_dest, match.key->dst, ETH_ALEN);
			memcpy(data.eth.h_source, match.key->src, ETH_ALEN);
		} else {
			return -EOPNOTSUPP;
		}
		break;
	case FLOW_DISSECTOR_KEY_IPV4_ADDRS:
		offload_type = PPE_PKT_TYPE_IPV4_HNAPT;
		break;
	case FLOW_DISSECTOR_KEY_IPV6_ADDRS:
		offload_type = PPE_PKT_TYPE_IPV6_ROUTE_5T;
		break;
	default:
		return -EOPNOTSUPP;
	}

	flow_action_for_each(i, act, &rule->action) {
		switch (act->id) {
		case FLOW_ACTION_MANGLE:
			if (offload_type == PPE_PKT_TYPE_BRIDGE)
				return -EOPNOTSUPP;

			if (act->mangle.htype == FLOW_ACT_MANGLE_HDR_TYPE_ETH)
				airoha_ppe_flow_mangle_eth(act, &data.eth);
			break;
		case FLOW_ACTION_REDIRECT:
			odev = act->dev;
			break;
		case FLOW_ACTION_CSUM:
			break;
		case FLOW_ACTION_VLAN_PUSH:
			if (data.vlan.num == 2 ||
			    act->vlan.proto != htons(ETH_P_8021Q))
				return -EOPNOTSUPP;

			data.vlan.hdr[data.vlan.num].id = act->vlan.vid |
				FIELD_PREP(VLAN_PRIO_MASK, act->vlan.prio);
			data.vlan.hdr[data.vlan.num].proto = act->vlan.proto;
			data.vlan.num++;
			break;
		case FLOW_ACTION_VLAN_POP:
			break;
		case FLOW_ACTION_PPPOE_PUSH:
			if (data.pppoe.num == 1 || data.vlan.num == 2)
				return -EOPNOTSUPP;

			data.pppoe.sid = act->pppoe.sid;
			data.pppoe.num++;
			break;
		default:
			return -EOPNOTSUPP;
		}
	}

	if (!is_valid_ether_addr(data.eth.h_source) ||
	    !is_valid_ether_addr(data.eth.h_dest))
		return -EINVAL;

	err = airoha_ppe_foe_entry_prepare(eth, &hwe, odev, offload_type,
					   &data, l4proto, priority);
	if (err)
		return err;

	if (flow_rule_match_key(rule, FLOW_DISSECTOR_KEY_PORTS)) {
		struct flow_match_ports ports;

		if (offload_type == PPE_PKT_TYPE_BRIDGE)
			return -EOPNOTSUPP;

		flow_rule_match_ports(rule, &ports);
		data.src_port = ports.key->src;
		data.dst_port = ports.key->dst;
	} else if (offload_type != PPE_PKT_TYPE_BRIDGE) {
		return -EOPNOTSUPP;
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		struct flow_match_ipv4_addrs addrs;

		flow_rule_match_ipv4_addrs(rule, &addrs);
		data.v4.src_addr = addrs.key->src;
		data.v4.dst_addr = addrs.key->dst;
		airoha_ppe_foe_entry_set_ipv4_tuple(&hwe, &data, false);
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV6_ADDRS) {
		struct flow_match_ipv6_addrs addrs;

		flow_rule_match_ipv6_addrs(rule, &addrs);

		data.v6.src_addr = addrs.key->src;
		data.v6.dst_addr = addrs.key->dst;
		airoha_ppe_foe_entry_set_ipv6_tuple(&hwe, &data);
	}

	flow_action_for_each(i, act, &rule->action) {
		if (act->id != FLOW_ACTION_MANGLE)
			continue;

		if (offload_type == PPE_PKT_TYPE_BRIDGE)
			return -EOPNOTSUPP;

		switch (act->mangle.htype) {
		case FLOW_ACT_MANGLE_HDR_TYPE_TCP:
		case FLOW_ACT_MANGLE_HDR_TYPE_UDP:
			err = airoha_ppe_flow_mangle_ports(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_IP4:
			err = airoha_ppe_flow_mangle_ipv4(act, &data);
			break;
		case FLOW_ACT_MANGLE_HDR_TYPE_ETH:
			/* handled earlier */
			break;
		default:
			return -EOPNOTSUPP;
		}

		if (err)
			return err;
	}

	if (addr_type == FLOW_DISSECTOR_KEY_IPV4_ADDRS) {
		err = airoha_ppe_foe_entry_set_ipv4_tuple(&hwe, &data, true);
		if (err)
			return err;
	}

	e = kzalloc_obj(*e);
	if (!e)
		return -ENOMEM;

	e->cookie = f->cookie;
	if (eth->ppe->ifc_enabled && odev && net_eq(dev_net(odev), &init_net)) {
		struct flow_match_meta meta;

		flow_rule_match_meta(rule, &meta);
		e->ingress_ifindex = meta.key->ingress_ifindex;
		e->egress_ifindex = odev->ifindex;
	}
	memcpy(&e->data, &hwe, sizeof(e->data));

	if (offload_type == PPE_PKT_TYPE_IPV6_ROUTE_5T && eth->ppe->cpu_init) {
		u8 id = FIELD_GET(AIROHA_FOE_MAC_SMAC_ID, hwe.ipv6.l2.src_mac_hi);

		if (id != 0xf || FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, hwe.ipv6.ib2) ==
				 FE_PSE_PORT_GDM3) {
			spin_lock_bh(&ppe_lock);
			airoha_ppe_set_smac(eth, id, data.eth.h_source);
			spin_unlock_bh(&ppe_lock);
		}
	}

	err = airoha_ppe_foe_flow_commit_entry(eth->ppe, e);
	if (err)
		goto free_entry;

	err = rhashtable_insert_fast(&eth->flow_table, &e->node,
				     airoha_flow_table_params);
	if (err < 0)
		goto remove_foe_entry;

	return 0;

remove_foe_entry:
	airoha_ppe_foe_flow_remove_entry(eth->ppe, e);
free_entry:
	kfree(e);

	return err;
}

static int airoha_ppe_flow_offload_destroy(struct airoha_eth *eth,
					   struct flow_cls_offload *f)
{
	struct airoha_flow_table_entry *e;

	e = rhashtable_lookup(&eth->flow_table, &f->cookie,
			      airoha_flow_table_params);
	if (!e)
		return -ENOENT;

	airoha_ppe_foe_flow_remove_entry(eth->ppe, e);
	rhashtable_remove_fast(&eth->flow_table, &e->node,
			       airoha_flow_table_params);
	kfree(e);

	return 0;
}

void airoha_ppe_foe_entry_get_stats(struct airoha_ppe *ppe, u32 hash,
				    struct airoha_foe_stats64 *stats)
{
	struct airoha_eth *eth = ppe->eth;
	int ppe_num_stats_entries;
	struct airoha_npu *npu;
	u32 index;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries < 0)
		return;

	if (airoha_ppe_foe_get_flow_stats_index(ppe, hash, &index))
		return;

	if (index >= ppe_num_stats_entries)
		return;

	rcu_read_lock();

	npu = rcu_dereference(eth->npu);
	if (npu) {
		u64 packets = ppe->foe_stats[index].packets;
		u64 bytes = ppe->foe_stats[index].bytes;
		struct airoha_foe_stats npu_stats;

		memcpy_fromio(&npu_stats, &npu->stats[index],
			      sizeof(*npu->stats));
		stats->packets = packets << 32 | npu_stats.packets;
		stats->bytes = bytes << 32 | npu_stats.bytes;
	}

	rcu_read_unlock();
}

/* Snapshot the row, its current owner and its IFC baseline together.
 * Never use a slot number alone as the identity of a reused flow.
 */
bool airoha_ppe_sample(struct airoha_ppe *ppe, u32 hash, struct airoha_foe_entry *entry,
		       struct airoha_foe_sample *sample)
{
	struct airoha_flow_table_entry *e;
	struct airoha_foe_entry *hwe;
	u32 index, type;

	guard(spinlock_bh)(&ppe_lock);
	if (!ppe->hw_initialized)
		return false;
	hwe = airoha_ppe_foe_get_entry_locked(ppe, hash);
	if (!hwe)
		return false;
	*entry = *hwe;
	if (FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry->ib1) != AIROHA_FOE_STATE_BIND)
		return true;
	type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1);
	sample->wifi = airoha_foe_wifi_out(entry);
	sample->bridge = type == PPE_PKT_TYPE_BRIDGE;
	if (!ppe->cpu_init) {
		airoha_ppe_foe_entry_get_stats(ppe, hash, &sample->stats);
		sample->accounted = sample->stats.packets != 0;
		return true;
	}
	if (type != PPE_PKT_TYPE_IPV4_HNAPT && type != PPE_PKT_TYPE_IPV6_ROUTE_5T)
		return true;
	index = airoha_ppe_foe_get_entry_hash(ppe, entry);
	hlist_for_each_entry(e, &ppe->foe_flow[index], list) {
		if (e->hash != hash ||
		    ((e->data.ib1 ^ entry->ib1) & AIROHA_FOE_IB1_BIND_PACKET_TYPE) ||
		    !airoha_ppe_foe_compare_entry(e, entry))
			continue;
		sample->bind_id = e->bind_id;
		sample->rx_wlan = e->rx_wlan;
		sample->wifi |= e->rx_wlan;
		sample->wifi_peer = e->wifi_peer;
		sample->bridge = !!e->bridge_expires;
		if (sample->bridge)
			ether_addr_copy(sample->source, e->bridge_eth.h_source);
		/* TDMA may never reach IFC. Only observed deltas are usable. */
		if (ppe->ifc_enabled && !airoha_ifc_stats_locked(ppe, e, &sample->stats))
			sample->accounted = !e->rx_wlan || sample->stats.packets;
		break;
	}
	return true;
}

int airoha_ppe_stats_show(struct seq_file *m, void *unused)
{
	struct airoha_ppe *ppe = m->private;
	u32 total = airoha_ppe_get_total_num_entries(ppe);
	u32 wifi = 0, l2 = 0, peer = 0, v6 = 0, missing = 0;
	u32 states[4] = {}, used = 0, failed = 0, i;
	u32 active = 0, quarantined = 0;
	struct airoha_ppe_errors errors;
	u64 adds, dels, hw_bytes, hw_packets, total_errors;

	for (i = 0; i < total; i++) {
		struct airoha_foe_sample sample = {};
		struct airoha_foe_entry entry;
		u32 state;

		if (!airoha_ppe_sample(ppe, i, &entry, &sample)) {
			failed++;
			continue;
		}
		state = FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry.ib1);
		states[state]++;
		if (state != AIROHA_FOE_STATE_BIND)
			continue;
		wifi += sample.wifi;
		l2 += sample.bridge;
		peer += sample.wifi_peer;
		missing += sample.rx_wlan && !sample.accounted;
		v6 += FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry.ib1) >=
		      PPE_PKT_TYPE_IPV6_ROUTE_3T;
	}
	spin_lock_bh(&ppe_lock);
	for (i = 0; i < ARRAY_SIZE(ppe->ifc); i++) {
		active += ppe->ifc[i].active;
		quarantined += IS_ERR(ppe->ifc[i].owner);
		used += !IS_ERR_OR_NULL(ppe->ifc[i].owner);
		airoha_ifc_poll(ppe, i);
	}
	hw_bytes = ppe->hw_bytes;
	hw_packets = ppe->hw_packets;
	adds = ppe->offload_adds;
	dels = ppe->offload_dels;
	errors = ppe->errors;
	spin_unlock_bh(&ppe_lock);
	seq_printf(m, "l2_policy %lld\n", atomic64_read(&ppe->dev.l2.policy));
	seq_printf(m, "l2_mark %lld\n", atomic64_read(&ppe->dev.l2.mark));
	seq_printf(m, "l2_ct %lld\n", atomic64_read(&ppe->dev.l2.ct));
	seq_printf(m, "l2_multicast %lld\n", atomic64_read(&ppe->dev.l2.multicast));
	seq_printf(m, "l2_port %lld\n", atomic64_read(&ppe->dev.l2.port));
	seq_printf(m, "l2_vlan %lld\n", atomic64_read(&ppe->dev.l2.vlan));
	seq_printf(m, "l2_locked %lld\n", atomic64_read(&ppe->dev.l2.locked));
	seq_printf(m, "l2_fdb %lld\n", atomic64_read(&ppe->dev.l2.fdb));
	seq_printf(m, "l2_headers %lld\n", atomic64_read(&ppe->dev.l2.headers));
	seq_printf(m, "l2_path %lld\n", atomic64_read(&ppe->dev.l2.path));
	seq_printf(m, "l2_stale %lld\n", atomic64_read(&ppe->dev.l2.stale));
	seq_printf(m, "l2_duplicate %lld\n", atomic64_read(&ppe->dev.l2.duplicate));
	seq_printf(m, "l2_full %lld\n", atomic64_read(&ppe->dev.l2.full));
	seq_printf(m, "l2_nomem %lld\n", atomic64_read(&ppe->dev.l2.nomem));
	seq_printf(m, "l2_admitted %lld\n", atomic64_read(&ppe->dev.l2.admitted));
	seq_printf(m, "l2_bound %lld\n", atomic64_read(&ppe->dev.l2.bound));
	seq_printf(m, "l2_renewed %lld\n", atomic64_read(&ppe->dev.l2.renewed));
	seq_printf(m, "l2_reaped_early %lld\n", atomic64_read(&ppe->dev.l2.reaped_early));
	seq_printf(m, "unbind_min_pkts %u\ncold_hits %llu\n",
		   READ_ONCE(ppe->min_pkts), READ_ONCE(ppe->cold_hits));
	seq_printf(m, "wifi_ul_bind_0e %llu\nwifi_ul_bind_0f %llu\n",
		   READ_ONCE(ppe->wifi_binds[0][0]), READ_ONCE(ppe->wifi_binds[0][1]));
	seq_printf(m, "wifi_dl_bind_0e %llu\nwifi_dl_bind_0f %llu\n",
		   READ_ONCE(ppe->wifi_binds[1][0]), READ_ONCE(ppe->wifi_binds[1][1]));
	seq_printf(m, "hw_bytes %llu\nhw_packets %llu\n", hw_bytes, hw_packets);
	seq_printf(m, "bound_flows %u\nunbound_flows %u\ninvalid_flows %u\nfin_flows %u\n",
		   states[AIROHA_FOE_STATE_BIND], states[AIROHA_FOE_STATE_UNBIND],
		   states[AIROHA_FOE_STATE_INVALID], states[AIROHA_FOE_STATE_FIN]);
	seq_printf(m, "wired_flows %u\nwifi_flows %u\nl2_flows %u\nwifi_peer_flows %u\n",
		   states[AIROHA_FOE_STATE_BIND] - wifi, wifi, l2, peer);
	seq_printf(m, "ipv6_flows %u\nifc_used %u\nifc_total %zu\ntdma_uncounted %u\n",
		   v6, used, ARRAY_SIZE(ppe->ifc), missing);
	seq_printf(m, "ifc_active %u\nifc_reserved %u\nifc_free %zu\nifc_quarantined %u\n",
		   active, used - active, ARRAY_SIZE(ppe->ifc) - used - quarantined,
		   quarantined);
	seq_printf(m, "ifc_enospc %llu\n", errors.ifc_enospc);
	seq_printf(m, "ifc_unsupported %llu\n", errors.ifc_unsupported);
	seq_printf(m, "ifc_program_errors %llu\n", errors.ifc_program_errors);
	seq_printf(m, "ifc_poll_errors %llu\n", errors.ifc_poll_errors);
	seq_printf(m, "ifc_release_errors %llu\n", errors.ifc_release_errors);
	seq_printf(m, "foe_sram_commit_errors %llu\n", errors.foe_sram_commit_errors);
	seq_printf(m, "foe_sram_read_errors %llu\n", errors.foe_sram_read_errors);
	total_errors = errors.ifc_enospc + errors.ifc_unsupported +
		       errors.ifc_program_errors + errors.ifc_poll_errors +
		       errors.ifc_release_errors + errors.foe_sram_commit_errors +
		       errors.foe_sram_read_errors;
	seq_printf(m, "offload_adds %llu\noffload_dels %llu\noffload_errs %llu\nread_failures %u\n",
		   adds, dels, total_errors, failed);
	return 0;
}

#ifdef CONFIG_DEBUG_FS
int airoha_ppe_ifc_slots_show(struct seq_file *m, void *unused)
{
	struct airoha_ppe *ppe = m->private;
	struct {
		u32 hash;
		u32 bind_id;
		u32 relearn_ms;
		u8 type;
		bool rx_wlan;
		bool bridge;
		enum { IFC_FREE, IFC_QUARANTINED, IFC_RESERVED, IFC_ACTIVE } state;
	} slots[ARRAY_SIZE(ppe->ifc)] = {};
	unsigned long now;
	int i;

	/* Copy owner data under the lock without polling hardware counters. */
	spin_lock_bh(&ppe_lock);
	now = jiffies;
	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		struct airoha_flow_table_entry *e = ppe->ifc[i].owner;
		unsigned long until = ppe->ifc[i].relearn_until;

		if (!e)
			continue;
		if (IS_ERR(e)) {
			slots[i].state = IFC_QUARANTINED;
			continue;
		}

		slots[i].type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, e->data.ib1);
		slots[i].rx_wlan = e->rx_wlan;
		slots[i].bridge = !!e->bridge_expires;
		if (ppe->ifc[i].active) {
			slots[i].state = IFC_ACTIVE;
			slots[i].hash = e->hash;
			slots[i].bind_id = e->bind_id;
		} else {
			slots[i].state = IFC_RESERVED;
			if (time_before(now, until))
				slots[i].relearn_ms = jiffies_to_msecs(until - now);
		}
	}
	spin_unlock_bh(&ppe_lock);

	seq_puts(m, "slot status hash bind_id relearn_ms packet_type rx_wlan bridge\n");
	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		switch (slots[i].state) {
		case IFC_FREE:
			seq_printf(m, "%d free - - 0 - - -\n", i);
			continue;
		case IFC_QUARANTINED:
			seq_printf(m, "%d quarantined - - 0 - - -\n", i);
			continue;
		case IFC_RESERVED:
			seq_printf(m, "%d reserved - - ", i);
			break;
		case IFC_ACTIVE:
			seq_printf(m, "%d active %04x %u ", i, slots[i].hash,
				   slots[i].bind_id);
			break;
		}
		seq_printf(m, "%u %u %u %u\n", slots[i].relearn_ms, slots[i].type,
			   slots[i].rx_wlan, slots[i].bridge);
	}
	return 0;
}
#endif

/* WDMA bypasses mac80211's software counters. Charge only new IFC
 * deltas consumed by flow stats, never observational debugfs reads.
 */
static void airoha_ppe_wifi_stats(int ifindex, bool rx, u64 packets, u64 bytes)
{
#if IS_ENABLED(CONFIG_CFG80211)
	struct pcpu_sw_netstats *stats;
	struct net_device *dev;

	rcu_read_lock_bh();
	dev = dev_get_by_index_rcu(&init_net, ifindex);
	if (dev && dev->ieee80211_ptr &&
	    dev->pcpu_stat_type == NETDEV_PCPU_STAT_TSTATS) {
		stats = this_cpu_ptr(dev->tstats);
		u64_stats_update_begin(&stats->syncp);
		if (rx) {
			u64_stats_add(&stats->rx_packets, packets);
			u64_stats_add(&stats->rx_bytes, bytes);
		} else {
			u64_stats_add(&stats->tx_packets, packets);
			u64_stats_add(&stats->tx_bytes, bytes);
		}
		u64_stats_update_end(&stats->syncp);
	}
	rcu_read_unlock_bh();
#endif
}

#ifdef CONFIG_ROUTEROS_COMPAT
static void airoha_ppe_link_stats(const struct airoha_flow_table_entry *e,
				  u64 packets, u64 bytes)
{
	struct net_device *dev;

	rcu_read_lock();
	dev = dev_get_by_index_rcu(&init_net, e->ingress_ifindex);
	if (dev) {
		atomic64_add(packets, &dev->ros_fp_rx_packets);
		atomic64_add(bytes, &dev->ros_fp_rx_bytes);
	}
	dev = dev_get_by_index_rcu(&init_net, e->egress_ifindex);
	if (dev) {
		atomic64_add(packets, &dev->ros_fp_tx_packets);
		atomic64_add(bytes, &dev->ros_fp_tx_bytes);
	}
	rcu_read_unlock();
}
#endif

static int airoha_ppe_flow_offload_stats(struct airoha_eth *eth,
					 struct flow_cls_offload *f)
{
	struct airoha_ppe *ppe = eth->ppe;
	struct airoha_flow_table_entry *e;
	struct airoha_foe_stats64 delta = {};
	u32 idle;

	e = rhashtable_lookup(&eth->flow_table, &f->cookie,
			      airoha_flow_table_params);
	if (!e)
		return -ENOENT;

	spin_lock_bh(&ppe_lock);
	if (e->type == FLOW_TYPE_L2)
		airoha_ppe_foe_flow_l2_entry_update(ppe, e);
	else
		airoha_ppe_foe_update_l4(ppe, e);
	idle = airoha_ppe_get_entry_idle_time(ppe, e->data.ib1);

	if (ppe->ifc_enabled) {
		if (e->hash != 0xffff)
			airoha_ifc_stats_locked(ppe, e, NULL);
		/* Release may already have polled and detached this owner. */
		delta = e->stats;
		e->stats = (struct airoha_foe_stats64){};
	} else if (!ppe->cpu_init && e->hash != 0xffff) {
		struct airoha_foe_stats64 stats = {};

		airoha_ppe_foe_entry_get_stats(ppe, e->hash, &stats);
		/* The NPU publishes the high and low words separately. */
		if (stats.packets >= e->stats.packets && stats.bytes >= e->stats.bytes) {
			delta.packets = stats.packets - e->stats.packets;
			delta.bytes = stats.bytes - e->stats.bytes;
			e->stats = stats;
		}
	}
	spin_unlock_bh(&ppe_lock);

	/* nf_flow_table refreshes unmetered flows from lastused alone. */
	f->stats.lastused = jiffies - idle * HZ;
	if (ppe->ifc_enabled && delta.packets && e->egress_ifindex) {
		airoha_ppe_wifi_stats(e->ingress_ifindex, true, delta.packets, delta.bytes);
		airoha_ppe_wifi_stats(e->egress_ifindex, false, delta.packets, delta.bytes);
#ifdef CONFIG_ROUTEROS_COMPAT
		airoha_ppe_link_stats(e, delta.packets, delta.bytes);
#endif
	}
	f->stats.pkts += delta.packets;
	f->stats.bytes += delta.bytes;

	return 0;
}

static int airoha_ppe_flow_offload_cmd(struct airoha_eth *eth,
				       struct flow_cls_offload *f)
{
	switch (f->command) {
	case FLOW_CLS_REPLACE:
		return airoha_ppe_flow_offload_replace(eth, f);
	case FLOW_CLS_DESTROY:
		return airoha_ppe_flow_offload_destroy(eth, f);
	case FLOW_CLS_STATS:
		return airoha_ppe_flow_offload_stats(eth, f);
	default:
		break;
	}

	return -EOPNOTSUPP;
}

static int airoha_ppe_flush_sram_entries(struct airoha_ppe *ppe)
{
	u32 sram_num_entries = airoha_ppe_get_total_sram_num_entries(ppe);
	struct airoha_foe_entry *hwe = ppe->foe;
	int i;

	for (i = 0; i < sram_num_entries; i++) {
		int err;

		memset(&hwe[i], 0, sizeof(*hwe));
		err = airoha_ppe_foe_commit_sram_entry(ppe, i);
		if (err)
			return err;
	}

	return 0;
}

/* AN7581 direct PPE setup adapted from PonWrt 6.18 patch 991.
 * The MT7916 RX firmware does not own the wired flow tables.
 */
static void airoha_ppe_fe_update_bits(struct airoha_eth *eth, u32 offset,
				      u32 mask, u32 val)
{
	airoha_fe_rmw(eth, offset, mask, val & mask);
}

static void airoha_ppe_an7581_config_proto_filter(struct airoha_eth *eth)
{
	int i, f;

	for (i = 0; i < eth->soc->num_ppe; i++) {
		for (f = 0; f < 4; f++)
			airoha_fe_wr(eth, REG_PPE_IP_PROTO_FILTER(i, f), 0);

		airoha_fe_wr(eth, REG_PPE_IP_PROTO_CHK(i),
			     PPE_IP_PROTO_CHK_BLACKLIST);
		airoha_fe_set(eth, REG_PPE_PPE_FLOW_CFG(i),
			      PPE_FLOW_CFG_IP_PROTO_BLACKLIST_MASK);
		airoha_fe_wr(eth, REG_PPE_IP_PROTO_FILTER(i, 0),
			     PPE_IP_PROTO_FILTER0_BLACKLIST);
		airoha_ppe_fe_update_bits(eth, REG_PPE_IP_PROTO_FILTER(i, 1),
					  GENMASK(15, 0),
					  PPE_IP_PROTO_FILTER1_BLACKLIST);
	}
}

static void airoha_ppe_an7581_config_tpid_entry(struct airoha_eth *eth,
						u32 index, bool enable,
						u16 value)
{
	u32 enable_bit = BIT(index);
	u32 shift = (index & 1) * 16;
	u32 mask = 0xffffU << shift;
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_ppe_fe_update_bits(eth, REG_PPE_TPID_EN(i), enable_bit,
					  enable ? enable_bit : 0);
		airoha_ppe_fe_update_bits(eth, REG_PPE_TPID_VAL(i, index >> 1),
					  mask, (u32)value << shift);
	}
}

static void airoha_ppe_an7581_config_tpid(struct airoha_eth *eth)
{
	u32 ethertype = airoha_fe_rr(eth, REG_FE_DMA_GLO_CFG) >> 16;
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++)
		airoha_fe_wr(eth, REG_PPE_TPID_CFG(i), PPE_TPID_CFG_DEFAULT);

	airoha_ppe_an7581_config_tpid_entry(eth, 0, true, ETH_P_8021Q);
	airoha_ppe_an7581_config_tpid_entry(eth, 1, true, ETH_P_8021AD);
	if (ethertype != ETH_P_8021Q && ethertype != ETH_P_8021AD)
		airoha_ppe_an7581_config_tpid_entry(eth, 2, true, ethertype);

	airoha_ppe_an7581_config_tpid_entry(eth, 3, true, ETH_P_IP);
	airoha_ppe_an7581_config_tpid_entry(eth, 4, true, ETH_P_IPV6);
}

static void airoha_ppe_an7581_config_policy(struct airoha_eth *eth)
{
	static const u32 policy[] = {
		0x07d407d0,
		0x07dc07d8,
		0x07e407e0,
		0x000007e8,
	};
	int i, j;

	for (i = 0; i < eth->soc->num_ppe; i++) {
		for (j = 0; j < ARRAY_SIZE(policy); j++)
			airoha_fe_wr(eth, REG_PPE_MTU_BASE(i) + (j << 2),
				     policy[j]);
	}
}

static void airoha_ppe_an7581_config_flow_type(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++)
		airoha_ppe_fe_update_bits(
			eth, REG_PPE_PPE_FLOW_CFG(i),
			(u32)~PPE_FLOW_CFG_IP_PROTO_BLACKLIST_MASK,
			PPE_FLOW_CFG_TYPE3_INIT);
}

static void airoha_ppe_an7581_config_table_hash(struct airoha_eth *eth,
						bool ppe2_was_enabled)
{
	u32 table_count = FIELD_PREP(PPE_SRAM_TB_NUM_ENTRY_MASK,
				     ppe2_was_enabled ? 3 : 4);
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++)
		airoha_ppe_fe_update_bits(eth, REG_PPE_TB_HASH_CFG(i),
					  0x00010101, 0x00000101);

	airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(0),
				  PPE_SRAM_TB_NUM_ENTRY_MASK, table_count);
	if (ppe2_was_enabled && eth->soc->num_ppe > 1)
		airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(1),
					  PPE_SRAM_TB_NUM_ENTRY_MASK,
					  table_count);

	airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(0),
				  PPE_DRAM_TB_NUM_ENTRY_MASK, 6);

	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_fe_clear(eth, REG_PPE_TB_HASH_CFG(i),
				PPE_SRAM_HASH0_MODE_MASK);
		airoha_fe_set(eth, REG_PPE_TB_HASH_CFG(i),
			      FIELD_PREP(PPE_SRAM_HASH1_MODE_MASK, 1));
		airoha_fe_clear(eth, REG_PPE_TB_HASH_CFG(i),
				PPE_DRAM_HASH0_MODE_MASK);
		if (!i || ppe2_was_enabled)
			airoha_ppe_fe_update_bits(
				eth, REG_PPE_TB_HASH_CFG(i),
				PPE_DRAM_HASH1_MODE_MASK,
				FIELD_PREP(PPE_DRAM_HASH1_MODE_MASK, 3));

		airoha_fe_wr(eth, REG_PPE_HASH_SEED(i), PPE_HASH_SEED);
		airoha_fe_clear(eth, REG_PPE_TB_CFG(i),
				PPE_TB_ENTRY_SIZE_MASK);
		airoha_fe_set(eth, REG_PPE_TB_CFG(i),
			      FIELD_PREP(PPE_TB_CFG_SEARCH_MISS_MASK, 3));
	}
}

static void airoha_ppe_an7581_config_aging(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_fe_set(eth, REG_PPE_TB_CFG(i),
			      PPE_TB_CFG_AGE_EN_MASK |
			      PPE_TB_CFG_KEEPALIVE_MASK);
		airoha_ppe_fe_update_bits(eth, REG_PPE_UNBIND_AGE(i),
					  0xffff00ff, 0x03e80003);
		airoha_ppe_fe_update_bits(eth, REG_PPE_BND_AGE0(i),
					  0x7fff7fff, 0x000f003c);
		airoha_ppe_fe_update_bits(eth, REG_PPE_BND_AGE1(i),
					  0x7fff7fff, 0x0005003c);
		airoha_fe_wr(eth, REG_PPE_KEEPALIVE(i), 0x01010001);
		airoha_ppe_fe_update_bits(eth, REG_PPE_BIND_LIMIT0(i),
					  0x3fff3fff, 0x0fa00fa0);
		airoha_ppe_fe_update_bits(eth, REG_PPE_BIND_LIMIT1(i),
					  0x00ff3fff, 0x00011f40);
		airoha_fe_wr(eth, REG_PPE_BIND_RATE(i), 0x001e001e);
	}
}

static void airoha_ppe_an7581_config_global_enable(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_ppe_fe_update_bits(eth, REG_PPE_GLO_CFG(i),
					  PPE_GLO_CFG_FEAT_CLR_MASK |
					  PPE_GLO_CFG_INIT_FEAT_MASK,
					  PPE_GLO_CFG_INIT_FEAT_MASK);
		airoha_fe_set(eth, REG_PPE_GLO_CFG(i),
			      PPE_GLO_CFG_SRAM_EN_MASK);
		airoha_fe_set(eth, REG_PPE_GLO_CFG(i), PPE_GLO_CFG_EN_MASK);
		airoha_fe_set(eth, REG_PPE_PPE_FLOW_CFG(i),
			      PPE_FLOW_CFG_IP6_HASH_GRE_KEY_MASK |
			      (i ? PPE_FLOW_CFG_IP4_HASH_GRE_KEY_MASK : 0));
		airoha_fe_set(eth, REG_PPE_GLO_CFG(i),
			      PPE_GLO_CFG_TABLE_FEAT_MASK);
		airoha_ppe_fe_update_bits(
			eth, REG_PPE_PPE_FLOW_CFG(i),
			PPE_FLOW_CFG_FINAL_CLR_MASK |
			PPE_FLOW_CFG_IP4_HASH_GRE_KEY_MASK,
			PPE_FLOW_CFG_IP4_HASH_GRE_KEY_MASK);
	}
}

static void airoha_ppe_an7581_hw_init(struct airoha_eth *eth)
{
	bool ppe2_was_enabled;
	int i;

	airoha_fe_set(eth, REG_PPE_GLO_CFG(0), PPE_GLO_CFG_PSE_HASH_OFS_MASK);
	airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(0),
				  PPE_TB_CFG_ENTRY_CNT_CLR_MASK |
				  PPE_TB_CFG_KEEPALIVE_MASK,
				  PPE_TB_CFG_KEEPALIVE_MASK);
	if (eth->soc->num_ppe > 1) {
		airoha_fe_set(eth, REG_PPE_GLO_CFG(1),
			      PPE_GLO_CFG_PSE_HASH_OFS_MASK);
		airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(1),
					  PPE_TB_CFG_ENTRY_CNT_CLR_MASK |
					  PPE_TB_CFG_PPE2_ENTRY_CNT_MASK |
					  PPE_TB_CFG_KEEPALIVE_MASK,
					  PPE_TB_CFG_PPE2_ENTRY_CNT_MASK |
					  PPE_TB_CFG_KEEPALIVE_MASK);
	}
	ppe2_was_enabled = airoha_ppe_is_enabled(eth, 1);

	airoha_ppe_an7581_config_proto_filter(eth);
	airoha_ppe_an7581_config_tpid(eth);
	airoha_ppe_an7581_config_policy(eth);
	airoha_ppe_an7581_config_flow_type(eth);
	airoha_ppe_an7581_config_table_hash(eth, ppe2_was_enabled);
	airoha_ppe_an7581_config_aging(eth);
	airoha_ppe_an7581_config_global_enable(eth);

	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_fe_wr(eth, REG_PPE_DFT_CPORT_BASE(i), 0x00000500);
		airoha_fe_rmw(eth, REG_PPE_DFT_CPORT(i, FE_PSE_PORT_GDM2),
			      DFT_CPORT_MASK(FE_PSE_PORT_GDM2),
			      FIELD_PREP(DFT_CPORT_MASK(FE_PSE_PORT_GDM2),
					 FE_PSE_PORT_CDM2));
	}
}

static void airoha_ppe_an7581_hw_deinit(struct airoha_eth *eth)
{
	u32 flow_cfg;
	int i;

	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_fe_wr(eth, REG_PPE_DFT_CPORT_BASE(i), 0x00000500);
		airoha_fe_clear(eth, REG_PPE_GLO_CFG(i), PPE_GLO_CFG_EN_MASK);
		airoha_fe_clear(eth, REG_PPE_GLO_CFG(i),
				PPE_GLO_CFG_INIT_FEAT_MASK);
		airoha_fe_clear(eth, REG_PPE_GLO_CFG(i),
				PPE_GLO_CFG_SRAM_EN_MASK);
		airoha_fe_clear(eth, REG_PPE_GLO_CFG(i),
				PPE_GLO_CFG_TTL_DROP_MASK);
		airoha_fe_set(eth, REG_PPE_GLO_CFG(i),
			      PPE_GLO_CFG_IP4_CS_DROP_MASK |
			      PPE_GLO_CFG_IP4_L4_CS_DROP_MASK);
		airoha_fe_clear(eth, REG_PPE_GLO_CFG(i),
				PPE_GLO_CFG_TABLE_FEAT_MASK);
	}

	flow_cfg = airoha_fe_rr(eth, REG_PPE_PPE_FLOW_CFG(0)) &
		   PPE_FLOW_CFG_IP_PROTO_BLACKLIST_MASK;
	for (i = 0; i < eth->soc->num_ppe; i++) {
		airoha_fe_wr(eth, REG_PPE_PPE_FLOW_CFG(i), flow_cfg);
		airoha_fe_clear(eth, REG_PPE_TB_CFG(i),
				PPE_TB_CFG_AGE_EN_MASK);
	}
}

static struct airoha_npu *airoha_ppe_npu_get(struct airoha_eth *eth)
{
	struct airoha_npu *npu = airoha_npu_get(eth->dev);

	if (IS_ERR(npu)) {
		request_module("airoha-npu");
		npu = airoha_npu_get(eth->dev);
	}

	return npu;
}

static int airoha_ppe_wait_for_npu_init(struct airoha_eth *eth)
{
	int err;
	u32 val;

	/* PPE_FLOW_CFG default register value is 0. Since we reset FE
	 * during the device probe we can just check the configured value
	 * is not 0 here.
	 */
	err = read_poll_timeout(airoha_fe_rr, val, val, USEC_PER_MSEC,
				100 * USEC_PER_MSEC, false, eth,
				REG_PPE_PPE_FLOW_CFG(0));
	if (err)
		return err;

	if (airoha_ppe_is_enabled(eth, 1))
		err = read_poll_timeout(airoha_fe_rr, val, val, USEC_PER_MSEC,
					100 * USEC_PER_MSEC, false, eth,
					REG_PPE_PPE_FLOW_CFG(1));

	return err;
}

static int airoha_ppe_offload_setup(struct airoha_eth *eth)
{
	struct airoha_ppe *ppe = eth->ppe;
	struct airoha_npu *npu;
	int err, ppe_num_stats_entries;

	if (ppe->cpu_init) {
		airoha_ppe_an7581_hw_init(eth);
		airoha_ppe_hw_init(ppe);
		ppe->ifc_enabled = airoha_ifc_available(eth);
		if (ppe->ifc_enabled) {
			/* TDMA reinjection and both AN7581 PCIe sources bypass
			 * the wired GDM ingress classifiers.
			 */
			u32 ports = BIT(FE_PSE_PORT_CDM4) | XSI_PCIE0_VIP_PORT_MASK |
				    XSI_PCIE1_VIP_PORT_MASK;

			ppe->ifc_added_ports = ports & ~airoha_fe_rr(eth, REG_FE_IFC_PORT_EN);
			airoha_fe_set(eth, REG_FE_IFC_PORT_EN, ports);
			airoha_fe_set(eth, REG_FE_CSR_IFC_CFG, FE_IFC_EN_MASK);
		}
		smp_store_release(&ppe->hw_initialized, true);
		dev_info(eth->dev, "PPE direct setup: %u FOE entries, IFC %s\n",
			 airoha_ppe_get_total_num_entries(ppe),
			 ppe->ifc_enabled ? "enabled" : "unavailable");
		synchronize_rcu();

		return 0;
	}

	npu = airoha_ppe_npu_get(eth);
	if (IS_ERR(npu))
		return PTR_ERR(npu);

	err = npu->ops.ppe_init(npu);
	if (err)
		goto error_npu_put;

	/* Wait for NPU PPE configuration to complete */
	err = airoha_ppe_wait_for_npu_init(eth);
	if (err)
		goto error_npu_put;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries > 0) {
		err = npu->ops.ppe_init_stats(npu, ppe->foe_stats_dma,
					      ppe_num_stats_entries);
		if (err)
			goto error_npu_put;
	}

	airoha_ppe_hw_init(ppe);
	airoha_ppe_foe_flow_stats_reset(ppe, npu);

	WRITE_ONCE(ppe->hw_initialized, true);
	rcu_assign_pointer(eth->npu, npu);
	synchronize_rcu();

	return 0;

error_npu_put:
	airoha_npu_put(npu);

	return err;
}

struct airoha_ppe_dev *airoha_ppe_bridge_start(struct net_device *dev)
{
	struct airoha_gdm_dev *gdm = netdev_priv(dev);
	struct airoha_eth *eth = gdm->eth;
	struct airoha_ppe *ppe = eth->ppe;
	int err = 0;

	if (!ppe || !ppe->cpu_init || !test_bit(DEV_STATE_REGISTERED, &eth->state))
		return NULL;
	mutex_lock(&flow_offload_mutex);
	if (!ppe->hw_initialized)
		err = airoha_ppe_offload_setup(eth);
	mutex_unlock(&flow_offload_mutex);
	return err ? NULL : &ppe->dev;
}

int airoha_ppe_setup_tc_block_cb(struct airoha_ppe_dev *dev, void *type_data)
{
	struct airoha_ppe *ppe = dev->priv;
	struct airoha_eth *eth = ppe->eth;
	int err = 0;

	/* Netfilter flowtable can try to offload flower rules while not all
	 * the net_devices are registered or initialized. Delay offloading
	 * until all net_devices are registered in the system.
	 */
	if (!test_bit(DEV_STATE_REGISTERED, &eth->state))
		return -EBUSY;

	mutex_lock(&flow_offload_mutex);

	if (!eth->ppe->hw_initialized)
		err = airoha_ppe_offload_setup(eth);
	if (!err)
		err = airoha_ppe_flow_offload_cmd(eth, type_data);

	mutex_unlock(&flow_offload_mutex);

	return err;
}

static int airoha_ppe_wed_setup_tc_block_cb(enum tc_setup_type type,
					    void *type_data, void *cb_priv)
{
	struct airoha_eth *eth = cb_priv;

	if (type != TC_SETUP_CLSFLOWER)
		return -EOPNOTSUPP;

	return airoha_ppe_setup_tc_block_cb(&eth->ppe->dev, type_data);
}

int airoha_ppe_setup_tc_wed(struct airoha_eth *eth, struct net_device *dev,
			    enum tc_setup_type type, void *type_data)
{
	flow_setup_cb_t *cb = airoha_ppe_wed_setup_tc_block_cb;
	struct flow_block_offload *f = type_data;
	struct flow_block_cb *block_cb;

	if (!eth->ppe || !test_bit(DEV_STATE_REGISTERED, &eth->state))
		return -ENODEV;
	if (type != TC_SETUP_BLOCK && type != TC_SETUP_FT)
		return -EOPNOTSUPP;
	if (f->binder_type != FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		return -EOPNOTSUPP;

	f->driver_block_list = &eth->ppe->wed_block_cb_list;
	switch (f->command) {
	case FLOW_BLOCK_BIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (block_cb) {
			flow_block_cb_incref(block_cb);
			return 0;
		}
		block_cb = flow_block_cb_alloc(cb, dev, eth, NULL);
		if (IS_ERR(block_cb))
			return PTR_ERR(block_cb);

		flow_block_cb_incref(block_cb);
		flow_block_cb_add(block_cb, f);
		list_add_tail(&block_cb->driver_list,
			      &eth->ppe->wed_block_cb_list);
		return 0;
	case FLOW_BLOCK_UNBIND:
		block_cb = flow_block_cb_lookup(f->block, cb, dev);
		if (!block_cb)
			return -ENOENT;

		if (!flow_block_cb_decref(block_cb)) {
			flow_block_cb_remove(block_cb, f);
			list_del(&block_cb->driver_list);
		}
		return 0;
	default:
		return -EOPNOTSUPP;
	}
}

void airoha_ppe_check_skb(struct airoha_ppe_dev *dev, struct sk_buff *skb,
			  u16 hash, bool rx_wlan, u8 reason)
{
	bool rate = reason == PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED;
	struct airoha_ppe *ppe = dev->priv;
	u16 now = jiffies, *last;

	/* Pair with publication of the initialized FOE table. */
	if (!smp_load_acquire(&ppe->hw_initialized) ||
	    hash >= airoha_ppe_get_total_num_entries(ppe) ||
	    (!rate && (!ppe->cpu_init || reason != PPE_CPU_REASON_HIT_UNBIND)))
		return;

	/* An early UNBIND probe must never consume the rate-hit budget. */
	last = &ppe->foe_check_time[hash][rate];
	if ((u16)(now - READ_ONCE(*last)) < HZ / 10)
		return;

	spin_lock_bh(&ppe_lock);
	now = jiffies;
	if (ppe->hw_initialized && (u16)(now - *last) >= HZ / 10) {
		WRITE_ONCE(*last, now);
		airoha_ppe_foe_insert_entry(ppe, skb, hash, rx_wlan, rate);
	}
	spin_unlock_bh(&ppe_lock);
}

void airoha_ppe_init_upd_mem(struct airoha_gdm_dev *dev, const u8 *addr)
{
	spin_lock_bh(&ppe_lock);
	airoha_ppe_set_smac(dev->eth, dev->port->id, addr);
	spin_unlock_bh(&ppe_lock);
}

struct airoha_ppe_dev *airoha_ppe_get_dev(struct device *dev)
{
	struct platform_device *pdev;
	struct device_node *np;
	struct airoha_eth *eth;

	np = of_parse_phandle(dev->of_node, "airoha,eth", 0);
	if (!np)
		return ERR_PTR(-ENODEV);

	pdev = of_find_device_by_node(np);
	if (!pdev) {
		dev_err(dev, "cannot find device node %s\n", np->name);
		of_node_put(np);
		return ERR_PTR(-ENODEV);
	}
	of_node_put(np);

	if (!try_module_get(THIS_MODULE)) {
		dev_err(dev, "failed to get the device driver module\n");
		goto error_pdev_put;
	}

	eth = platform_get_drvdata(pdev);
	if (!eth)
		goto error_module_put;

	if (!device_link_add(dev, &pdev->dev, DL_FLAG_AUTOREMOVE_SUPPLIER)) {
		dev_err(&pdev->dev,
			"failed to create device link to consumer %s\n",
			dev_name(dev));
		goto error_module_put;
	}

	return &eth->ppe->dev;

error_module_put:
	module_put(THIS_MODULE);
error_pdev_put:
	platform_device_put(pdev);

	return ERR_PTR(-ENODEV);
}
EXPORT_SYMBOL_GPL(airoha_ppe_get_dev);

void airoha_ppe_put_dev(struct airoha_ppe_dev *dev)
{
	struct airoha_ppe *ppe = dev->priv;
	struct airoha_eth *eth = ppe->eth;

	module_put(THIS_MODULE);
	put_device(eth->dev);
}
EXPORT_SYMBOL_GPL(airoha_ppe_put_dev);

int airoha_ppe_init(struct airoha_eth *eth)
{
	int foe_size, err, ppe_num_stats_entries;
	u32 ppe_num_entries;
	struct airoha_ppe *ppe;

	ppe = devm_kzalloc_obj(eth->dev, *ppe);
	if (!ppe)
		return -ENOMEM;

	ppe->dev.ops.setup_tc_block_cb = airoha_ppe_setup_tc_block_cb;
	ppe->min_pkts = 8;
	ppe->dev.ops.check_skb = airoha_ppe_check_skb;
	ppe->dev.priv = ppe;
	ppe->eth = eth;
	eth->ppe = ppe;
	INIT_LIST_HEAD(&ppe->wed_block_cb_list);

	if (airoha_is_7581(eth)) {
		struct device_node *np;

		np = of_parse_phandle(eth->dev->of_node, "airoha,npu", 0);
		ppe->cpu_init = of_property_read_bool(np, "airoha,npu-mt7916-rx");
		of_node_put(np);
	}

	ppe_num_entries = airoha_ppe_get_total_num_entries(ppe);
	foe_size = ppe_num_entries * sizeof(struct airoha_foe_entry);
	ppe->foe = dmam_alloc_coherent(eth->dev, foe_size, &ppe->foe_dma,
				       GFP_KERNEL);
	if (!ppe->foe)
		return -ENOMEM;

	ppe->foe_flow = devm_kzalloc(eth->dev,
				     ppe_num_entries * sizeof(*ppe->foe_flow),
				     GFP_KERNEL);
	if (!ppe->foe_flow)
		return -ENOMEM;

	ppe_num_stats_entries = airoha_ppe_get_total_num_stats_entries(ppe);
	if (ppe_num_stats_entries > 0) {
		foe_size = ppe_num_stats_entries * sizeof(*ppe->foe_stats);
		ppe->foe_stats = dmam_alloc_coherent(eth->dev, foe_size,
						     &ppe->foe_stats_dma,
						     GFP_KERNEL);
		if (!ppe->foe_stats)
			return -ENOMEM;
	}

	ppe->foe_check_time = devm_kzalloc(eth->dev,
					   ppe_num_entries * sizeof(*ppe->foe_check_time),
					   GFP_KERNEL);
	if (!ppe->foe_check_time)
		return -ENOMEM;

	err = airoha_ppe_flush_sram_entries(ppe);
	if (err)
		return err;

	err = rhashtable_init(&eth->flow_table, &airoha_flow_table_params);
	if (err)
		return err;

	err = rhashtable_init(&ppe->l2_flows, &airoha_l2_flow_table_params);
	if (err)
		goto error_flow_table_destroy;

	ppe->ifc_free = GENMASK_U32(ARRAY_SIZE(ppe->ifc) - 1, 0);
	ppe->ifc_scan_after = jiffies;
	/* Zero identifies a flow that has never seen a full IFC table. */
	ppe->ifc_release_seq = 1;
	timer_setup(&ppe->bridge_gc, airoha_bridge_gc, 0);
	err = airoha_ppe_debugfs_init(ppe);
	if (err)
		goto error_l2_flow_table_destroy;

	return 0;

error_l2_flow_table_destroy:
	rhashtable_destroy(&ppe->l2_flows);
error_flow_table_destroy:
	rhashtable_destroy(&eth->flow_table);

	return err;
}

void airoha_ppe_deinit(struct airoha_eth *eth)
{
	struct airoha_ppe *ppe = eth->ppe;
	struct airoha_npu *npu;
	bool was_initialized;
	int i;

	debugfs_remove(ppe->debugfs_dir);
	timer_shutdown_sync(&ppe->bridge_gc);
	mutex_lock(&flow_offload_mutex);

	spin_lock_bh(&ppe_lock);
	was_initialized = ppe->hw_initialized;
	airoha_bridge_purge(ppe, BRIDGE_ALL);
	/* Drain TC reservations and retry quarantined rows before IFC stops. */
	for (i = 0; i < ARRAY_SIZE(ppe->ifc); i++)
		if (ppe->ifc[i].owner)
			airoha_ifc_disable(ppe, i);
	WRITE_ONCE(ppe->hw_initialized, false);
	spin_unlock_bh(&ppe_lock);

	npu = rcu_replace_pointer(eth->npu, NULL,
				  lockdep_is_held(&flow_offload_mutex));
	if (was_initialized || npu)
		synchronize_rcu();

	if (npu) {
		npu->ops.ppe_deinit(npu);
		airoha_npu_put(npu);
	} else if (was_initialized && ppe->cpu_init) {
		if (ppe->ifc_enabled) {
			airoha_fe_clear(eth, REG_FE_CSR_IFC_CFG, FE_IFC_EN_MASK);
			airoha_fe_clear(eth, REG_FE_IFC_PORT_EN, ppe->ifc_added_ports);
		}
		airoha_ppe_an7581_hw_deinit(eth);
	}

	mutex_unlock(&flow_offload_mutex);

	rhashtable_destroy(&eth->ppe->l2_flows);
	rhashtable_destroy(&eth->flow_table);
}
