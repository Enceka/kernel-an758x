// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2025 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

/* Linux 7.3.7 FOE layout and ponwrt 991 AN7581 direct programming. */
#include <linux/dma-mapping.h>
#include <linux/if_vlan.h>
#include <linux/rtnetlink.h>
#include <linux/vmalloc.h>
#include "airoha_regs.h"
#include "airoha_ppe.h"

/* This SoC has one FE shared by both PPEs. The Ethernet driver is built-in. */
static struct airoha_eth *frame_engine;

static u32 airoha_ppe_get_timestamp(struct airoha_ppe *ppe)
{
	return airoha_fe_get(ppe->eth, REG_FE_FOE_TS,
			     AIROHA_FOE_IB1_BIND_TIMESTAMP);
}

static void airoha_ppe_fe_update_bits(struct airoha_eth *eth, u32 offset,
				      u32 mask, u32 val)
{
	airoha_fe_rmw(eth, offset, mask, val & mask);
}

static void airoha_ppe_an7581_config_proto_filter(struct airoha_eth *eth)
{
	int i, f;

	for (i = 0; i < PPE_COUNT; i++) {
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

	for (i = 0; i < PPE_COUNT; i++) {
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

	for (i = 0; i < PPE_COUNT; i++)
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

	for (i = 0; i < PPE_COUNT; i++) {
		for (j = 0; j < ARRAY_SIZE(policy); j++)
			airoha_fe_wr(eth, REG_PPE_MTU_BASE(i) + (j << 2),
				     policy[j]);
	}
}

static void airoha_ppe_an7581_config_flow_type(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < PPE_COUNT; i++)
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

	for (i = 0; i < PPE_COUNT; i++)
		airoha_ppe_fe_update_bits(eth, REG_PPE_TB_HASH_CFG(i),
					  0x00010101, 0x00000101);

	airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(0),
				  PPE_SRAM_TB_NUM_ENTRY_MASK, table_count);
	if (ppe2_was_enabled && PPE_COUNT > 1)
		airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(1),
					  PPE_SRAM_TB_NUM_ENTRY_MASK,
					  table_count);

	airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(0),
				  PPE_DRAM_TB_NUM_ENTRY_MASK, 6);

	for (i = 0; i < PPE_COUNT; i++) {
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

	for (i = 0; i < PPE_COUNT; i++) {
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

	for (i = 0; i < PPE_COUNT; i++) {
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
	if (PPE_COUNT > 1) {
		airoha_fe_set(eth, REG_PPE_GLO_CFG(1),
			      PPE_GLO_CFG_PSE_HASH_OFS_MASK);
		airoha_ppe_fe_update_bits(eth, REG_PPE_TB_CFG(1),
					  PPE_TB_CFG_ENTRY_CNT_CLR_MASK |
					  PPE_TB_CFG_PPE2_ENTRY_CNT_MASK |
					  PPE_TB_CFG_KEEPALIVE_MASK,
					  PPE_TB_CFG_PPE2_ENTRY_CNT_MASK |
					  PPE_TB_CFG_KEEPALIVE_MASK);
	}
	ppe2_was_enabled = !!(airoha_fe_rr(eth, REG_PPE_GLO_CFG(1)) & PPE_GLO_CFG_EN_MASK);

	airoha_ppe_an7581_config_proto_filter(eth);
	airoha_ppe_an7581_config_tpid(eth);
	airoha_ppe_an7581_config_policy(eth);
	airoha_ppe_an7581_config_flow_type(eth);
	airoha_ppe_an7581_config_table_hash(eth, ppe2_was_enabled);
	airoha_ppe_an7581_config_aging(eth);
	airoha_ppe_an7581_config_global_enable(eth);

	for (i = 0; i < PPE_COUNT; i++)
		airoha_fe_wr(eth, REG_PPE_DFT_CPORT_BASE(i), 0x00000500);
}

static void airoha_ppe_an7581_hw_deinit(struct airoha_eth *eth)
{
	u32 flow_cfg;
	int i;

	for (i = 0; i < PPE_COUNT; i++) {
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
	for (i = 0; i < PPE_COUNT; i++) {
		airoha_fe_wr(eth, REG_PPE_PPE_FLOW_CFG(i), flow_cfg);
		airoha_fe_clear(eth, REG_PPE_TB_CFG(i),
				PPE_TB_CFG_AGE_EN_MASK);
	}
}

static void airoha_ppe_hw_init(struct airoha_ppe *ppe)
{
	struct airoha_eth *eth = ppe->eth;
	u32 sram_tb_size = PPE_SRAM_SIZE * PPE_ENTRY_SIZE;
	/* ponwrt 931: include stacked VLAN and PPPoE overhead. */
	u32 frame = ETH_DATA_LEN + VLAN_ETH_HLEN + 16;
	int i;

	airoha_fe_rmw(eth, REG_WAN_MTU0, WAN_MTU0_MASK | WAN_MTU1_MASK,
		      FIELD_PREP(WAN_MTU0_MASK, frame) |
		      FIELD_PREP(WAN_MTU1_MASK, frame));

	for (i = 0; i < PPE_COUNT; i++) {
		airoha_fe_wr(eth, REG_PPE_TB_BASE(i), ppe->foe_dma + sram_tb_size);
		airoha_fe_rmw(eth, REG_PPE_MTU(i, 1), FP_EGRESS_MTU_MASK(1),
			      FIELD_PREP(FP_EGRESS_MTU_MASK(1), frame));
		airoha_fe_rmw(eth, REG_PPE_MTU(i, 3), FP_EGRESS_MTU_MASK(3),
			      FIELD_PREP(FP_EGRESS_MTU_MASK(3), frame));
		airoha_fe_rmw(eth, REG_PPE_MTU(i, 7), FP_EGRESS_MTU_MASK(7),
			      FIELD_PREP(FP_EGRESS_MTU_MASK(7), frame));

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
			      PPE_DRAM_TABLE_EN_MASK |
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
					 PPE_RAM_NUM_ENTRIES_SHIFT(PPE_SRAM_NUM_ENTRIES)) |
			      FIELD_PREP(PPE_DRAM_TB_NUM_ENTRY_MASK,
					 PPE_RAM_NUM_ENTRIES_SHIFT(PPE_DRAM_NUM_ENTRIES)));

		airoha_fe_rmw(eth, REG_PPE_BIND_RATE(i),
			      PPE_BIND_RATE_L2B_BIND_MASK |
			      PPE_BIND_RATE_BIND_MASK,
			      FIELD_PREP(PPE_BIND_RATE_L2B_BIND_MASK, 0x1e) |
			      FIELD_PREP(PPE_BIND_RATE_BIND_MASK, 0x1e));

		airoha_fe_wr(eth, REG_PPE_HASH_SEED(i), PPE_HASH_SEED);
		airoha_fe_clear(eth, REG_PPE_PPE_FLOW_CFG(i),
				PPE_FLOW_CFG_IP6_6RD_MASK);
		airoha_fe_rmw(eth, REG_PPE_DFT_CPORT(i, FE_PSE_PORT_GDM1),
			      DFT_CPORT_MASK(FE_PSE_PORT_GDM1),
			      FIELD_PREP(DFT_CPORT_MASK(FE_PSE_PORT_GDM1), FE_PSE_PORT_CDM1));
		airoha_fe_rmw(eth, REG_PPE_DFT_CPORT(i, FE_PSE_PORT_GDM2),
			      DFT_CPORT_MASK(FE_PSE_PORT_GDM2),
			      FIELD_PREP(DFT_CPORT_MASK(FE_PSE_PORT_GDM2), FE_PSE_PORT_CDM2));
		airoha_fe_rmw(eth, REG_PPE_DFT_CPORT(i, FE_PSE_PORT_GDM4),
			      DFT_CPORT_MASK(FE_PSE_PORT_GDM4),
			      FIELD_PREP(DFT_CPORT_MASK(FE_PSE_PORT_GDM4), FE_PSE_PORT_CDM2));
	}
}

u32 airoha_ppe_foe_get_entry_hash(struct airoha_foe_entry *hwe)
{
	int type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hwe->ib1);
	u32 ppe_hash_mask = PPE_ENTRIES - 1;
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

struct airoha_foe_entry *
airoha_ppe_read(struct airoha_ppe *ppe, u32 hash)
{
	u32 sram_num_entries = PPE_SRAM_SIZE;

	lockdep_assert_held(&ppe->lock);

	if (hash < sram_num_entries) {
		u32 *hwe = ppe->foe + hash * sizeof(struct airoha_foe_entry);
		bool ppe2 = hash >= PPE_SRAM_NUM_ENTRIES;
		struct airoha_eth *eth = ppe->eth;
		u32 val;
		int i;

		airoha_fe_wr(ppe->eth, REG_PPE_RAM_CTRL(ppe2),
			     FIELD_PREP(PPE_SRAM_CTRL_ENTRY_MASK, hash) |
			     PPE_SRAM_CTRL_REQ_MASK);
		if (readl_poll_timeout_atomic(ppe->eth->fe_regs + REG_PPE_RAM_CTRL(ppe2),
					 val, val & PPE_SRAM_CTRL_ACK_MASK, 1, 100))
			return NULL;

		for (i = 0; i < sizeof(struct airoha_foe_entry) / sizeof(*hwe);
		     i++)
			hwe[i] = airoha_fe_rr(eth,
					      REG_PPE_RAM_ENTRY(ppe2, i));
	}

	return ppe->foe + hash * sizeof(struct airoha_foe_entry);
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

	return readl_poll_timeout_atomic(ppe->eth->fe_regs + REG_PPE_RAM_CTRL(ppe2),
					 val, val & PPE_SRAM_CTRL_ACK_MASK, 1, 100);
}

int airoha_ppe_write(struct airoha_ppe *ppe, u32 slot, struct airoha_foe_entry *entry)
{
	struct airoha_foe_entry *table = ppe->foe;
	struct airoha_foe_entry *hw = &table[slot];

	if (entry) {
		memcpy(hw->d, entry->d, sizeof(hw->d));
		dma_wmb();
		entry->ib1 |= FIELD_PREP(AIROHA_FOE_IB1_BIND_TIMESTAMP,
					airoha_ppe_get_timestamp(ppe));
		WRITE_ONCE(hw->ib1, entry->ib1);
	} else {
		WRITE_ONCE(hw->ib1, 0);
	}
	dma_wmb();
	if (slot < PPE_SRAM_SIZE)
		return airoha_ppe_foe_commit_sram_entry(ppe, slot);
	return 0;
}

void airoha_ppe_set_smac(struct airoha_eth *eth, int id, const u8 *addr)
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

/* The MT7916 RX firmware has no upstream PPE statistics service.
 * Use the FE ingress classifier counters (ponwrt CT IFC layout). Adding
 * a rule changes the hardware hash, so learn its slot on a later RX.
 */
static int ifc_page(struct airoha_eth *eth, u32 bank, int id, int page,
		    bool write, u32 *data, int count)
{
	u32 val;
	int i, err;

	if (write)
		for (i = 0; i < count; i++)
			airoha_fe_wr(eth, 0x210 + i * 4, data[i]);
	airoha_fe_wr(eth, 0x204, 1 | (write << 1) | (bank << 4) |
		     (page << 8) | (id << 16));
	err = readl_poll_timeout_atomic(eth->fe_regs + 0x204, val,
					val & BIT(31), 1, 100);
	if (!err && !write)
		for (i = 0; i < count; i++)
			data[i] = airoha_fe_rr(eth, 0x210 + i * 4);
	return err;
}

static bool ifc_available(struct airoha_eth *eth)
{
	u32 action;
	int i;

	if (airoha_fe_rr(eth, REG_FE_CSR_IFC_CFG) & FE_IFC_EN_MASK)
		return false;
	for (i = 0; i < 64; i++)
		if (ifc_page(eth, 2, i, 2, false, &action, 1) ||
		    (action & BIT(31)))
			return false;
	return true;
}

void airoha_ppe_counter_stop(struct airoha_ppe *ppe, int group)
{
	u32 zero = 0;

	if (group < 0)
		return;
	if (ifc_page(ppe->eth, 2, group, 2, true, &zero, 1)) {
		ppe->stats.offload_errs++;
		return;
	}
	__clear_bit(group, &ppe->groups);
}

int airoha_ppe_counter_start(struct airoha_ppe *ppe, struct airoha_foe_entry *entry)
{
	struct airoha_foe_ipv4_tuple *t = &entry->ipv4.orig_tuple;
	u32 key[9][2] = {
		[1] = { entry->ib1 & AIROHA_FOE_IB1_BIND_UDP ? IPPROTO_UDP : IPPROTO_TCP, 0xff },
		[2] = { t->dest_ip, U32_MAX },
		[3] = { t->src_ip, U32_MAX },
		[6] = { t->ports, U32_MAX },
		[8] = { 0x42, 0xc2 },
	};
	u32 zero[3] = {}, action;
	int i, group;

	if (!ppe->ifc || FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1) !=
	    PPE_PKT_TYPE_IPV4_HNAPT)
		return -1;
	group = find_first_zero_bit(&ppe->groups, PPE_IFC_GROUPS);
	if (group == PPE_IFC_GROUPS)
		return -1;
	__set_bit(group, &ppe->groups);
	for (i = 0; i < ARRAY_SIZE(key); i++)
		if (ifc_page(ppe->eth, 0, group, i, true, key[i], 2))
			goto fail;
	action = 0xc8000000 | (group << 16);
	if (ifc_page(ppe->eth, 2, group, 0, true, zero, 2) ||
	    ifc_page(ppe->eth, 2, group, 1, true, zero, 3) ||
	    ifc_page(ppe->eth, 2, group, 2, true, &action, 1))
		goto fail;
	return group;
fail:
	ppe->stats.offload_errs++;
	airoha_ppe_counter_stop(ppe, group);
	return -1;
}

int airoha_ppe_foe_entry_get_stats(struct airoha_ppe *ppe, struct airoha_flow *flow,
				   struct airoha_foe_stats64 *stats)
{
	u32 words[4];

	lockdep_assert_held(&ppe->lock);
	if (flow->group < 0)
		return -EOPNOTSUPP;
	if (ifc_page(ppe->eth, 3, flow->group, 0, false, words, 4))
		return -ETIMEDOUT;
	stats->bytes = (((u64)words[1] << 32) | words[0]) - flow->baseline.bytes;
	stats->packets = ((((u64)words[3] << 32) | words[2]) -
			  flow->baseline.packets) & GENMASK_ULL(55, 0);
	return 0;
}

void airoha_ppe_port(struct airoha_mac *mac)
{
	struct airoha_eth *eth = mac->eth;
	struct airoha_ppe *ppe = eth->ppe;
	struct net_device *ndev = eth->ports[mac->id - 1];
	bool wan = mac->pon_data_path ||
		   (mac->pcs && !(ndev && (ndev->flags & IFF_PROMISC)));
	u32 port = wan ? FE_PSE_PORT_CDM2 : FE_PSE_PORT_CDM1;
	u32 other = port;

	if (ppe && ppe->ready && ppe->enabled) {
		port = wan ? FE_PSE_PORT_PPE2 : FE_PSE_PORT_PPE1;
		if (!wan && READ_ONCE(ppe->l2_enabled))
			other = FE_PSE_PORT_PPE1;
	}
	airoha_fe_rmw(eth, REG_GDM_FWD_CFG(mac->id), GDM_UCFQ_MASK | GDM_OCFQ_MASK,
		      FIELD_PREP(GDM_UCFQ_MASK, port) | FIELD_PREP(GDM_OCFQ_MASK, other));
}

void airoha_ppe_update_ports(struct airoha_ppe *ppe)
{
	struct airoha_eth *eth = ppe->eth;
	int i;

	ASSERT_RTNL();
	for (i = 0; i < ARRAY_SIZE(eth->ports); i++)
		if (eth->ports[i] && netif_running(eth->ports[i]))
			airoha_ppe_port(netdev_priv(eth->ports[i]));
}

void airoha_ppe_enable(struct airoha_ppe *ppe, bool enable)
{
	ASSERT_RTNL();
	spin_lock_bh(&ppe->lock);
	WRITE_ONCE(ppe->enabled, enable && ppe->ready);
	spin_unlock_bh(&ppe->lock);
	airoha_ppe_update_ports(ppe);
	if (!enable)
		airoha_ppe_flush(ppe);
}

void airoha_ppe_register(struct airoha_eth *eth)
{
	WRITE_ONCE(frame_engine, eth);
}

int airoha_ppe_attach(struct airoha_npu *npu)
{
	struct airoha_eth *eth = READ_ONCE(frame_engine);
	struct airoha_ppe *ppe;
	int err, i;

	BUILD_BUG_ON(sizeof(struct airoha_foe_entry) != PPE_ENTRY_SIZE);
	if (!eth)
		return -EPROBE_DEFER;
	rtnl_lock();
	ppe = eth->ppe;
	if (!ppe) {
		ppe = vzalloc(sizeof(*ppe));
		if (!ppe) {
			err = -ENOMEM;
			goto out;
		}
		ppe->eth = eth;
		spin_lock_init(&ppe->lock);
		ppe->foe = dmam_alloc_coherent(eth->dev, PPE_ENTRIES * PPE_ENTRY_SIZE,
					       &ppe->foe_dma, GFP_KERNEL);
		if (!ppe->foe) {
			vfree(ppe);
			err = -ENOMEM;
			goto out;
		}
		/* Lifetime matches the built-in FE, including NPU reloads. */
		smp_store_release(&eth->ppe, ppe);
	}
	if (ppe->npu) {
		err = -EBUSY;
		goto out;
	}
	ppe->npu = npu;
	ppe->min_pkts = 8;
	ppe->wifi_enabled = true;
	ppe->wifi_peer_enabled = true;
	ppe->l2_enabled = true;
	memset(ppe->foe, 0, PPE_ENTRIES * PPE_ENTRY_SIZE);
	dma_wmb();
	airoha_ppe_an7581_hw_init(eth);
	airoha_ppe_hw_init(ppe);
	for (i = 0; i < PPE_SRAM_SIZE; i++) {
		err = airoha_ppe_foe_commit_sram_entry(ppe, i);
		if (err)
			goto disable;
		cond_resched();
	}
	err = airoha_ppe_nf_start(ppe);
	if (err)
		goto disable;
	ppe->ifc = ifc_available(eth);
	if (ppe->ifc) {
		ppe->groups = 0;
		/* Cover TDMA reinjection and both AN7581 PCIe source IDs. */
		airoha_fe_set(eth, REG_FE_IFC_PORT_EN,
			      BIT(FE_PSE_PORT_CDM4) | XSI_PCIE0_VIP_PORT_MASK |
			      XSI_PCIE1_VIP_PORT_MASK);
		airoha_fe_set(eth, REG_FE_CSR_IFC_CFG, FE_IFC_EN_MASK);
	}
	airoha_eth_sync_fe_macs(eth);
	ppe->ready = true;
	airoha_ppe_enable(ppe, true);
	airoha_ppe_debugfs_init(ppe);
	dev_info(eth->dev, "PPE1/PPE2 ready, %u entries, IFC counters %s\n",
		 PPE_ENTRIES, ppe->ifc ? "enabled" : "unavailable");
	goto out;
disable:
	airoha_ppe_an7581_hw_deinit(eth);
	ppe->npu = NULL;
out:
	rtnl_unlock();
	return err;
}
EXPORT_SYMBOL_GPL(airoha_ppe_attach);

void airoha_ppe_detach(struct airoha_npu *npu)
{
	struct airoha_ppe *ppe = frame_engine->ppe;

	if (ppe->npu != npu)
		return;
	debugfs_remove_recursive(ppe->debugfs_dir);
	rtnl_lock();
	airoha_ppe_enable(ppe, false);
	ppe->ready = false;
	airoha_ppe_nf_stop(ppe);
	if (ppe->ifc)
		airoha_fe_clear(ppe->eth, REG_FE_CSR_IFC_CFG, FE_IFC_EN_MASK);
	airoha_ppe_an7581_hw_deinit(ppe->eth);
	ppe->npu = NULL;
	rtnl_unlock();
}
EXPORT_SYMBOL_GPL(airoha_ppe_detach);
