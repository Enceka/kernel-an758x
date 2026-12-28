/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#ifndef AIROHA_PPE_H
#define AIROHA_PPE_H

#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/hashtable.h>
#include "airoha_eth.h"

#include <linux/soc/airoha/airoha_offload.h>
#define PPE_COUNT	2
#define PPE_IFC_GROUPS	32
#define PPE_UNBIND	0x0e
#define PPE_UNBIND_RATE	0x0f
#define AIROHA_RXD4_PPE_CPU_REASON	GENMASK(20, 16)
#define AIROHA_RXD4_FOE_ENTRY		GENMASK(15, 0)
#define PPE_SRAM_NUM_ENTRIES		(8 * 1024)
#define PPE_DRAM_NUM_ENTRIES		(16 * 1024)
#define PPE_ENTRY_SIZE			80
#define PPE_RAM_NUM_ENTRIES_SHIFT(_n)	(__ffs((_n) >> 10))

#define PPE_SRAM_SIZE (PPE_COUNT * PPE_SRAM_NUM_ENTRIES)
#define PPE_ENTRIES (PPE_SRAM_SIZE + PPE_DRAM_NUM_ENTRIES)

enum {
	AIROHA_FOE_STATE_INVALID,
	AIROHA_FOE_STATE_UNBIND,
	AIROHA_FOE_STATE_BIND,
	AIROHA_FOE_STATE_FIN
};

enum {
	PPE_PKT_TYPE_IPV4_HNAPT = 0,
	PPE_PKT_TYPE_IPV4_ROUTE = 1,
	PPE_PKT_TYPE_BRIDGE = 2,
	PPE_PKT_TYPE_IPV4_DSLITE = 3,
	PPE_PKT_TYPE_IPV6_ROUTE_3T = 4,
	PPE_PKT_TYPE_IPV6_ROUTE_5T = 5,
	PPE_PKT_TYPE_IPV6_6RD = 7,
};

#define AIROHA_FOE_MAC_SMAC_ID		GENMASK(20, 16)
#define AIROHA_FOE_MAC_PPPOE_ID		GENMASK(15, 0)

#define AIROHA_FOE_MAC_WDMA_QOS		GENMASK(15, 12)
#define AIROHA_FOE_MAC_WDMA_BAND	BIT(11)
#define AIROHA_FOE_MAC_WDMA_WCID	GENMASK(10, 0)

/* AN7581 WED v1 direct WDMA (fport=3 / GDM3) l2->etype layout */
#define AIROHA_FOE_MAC_WED_WCID		GENMASK(13, 6)
#define AIROHA_FOE_MAC_WED_BSS		GENMASK(5, 0)

struct airoha_foe_mac_info_common {
	u16 vlan1;
	u16 etype;

	u32 dest_mac_hi;

	u16 vlan2;
	u16 dest_mac_lo;

	u32 src_mac_hi;
};

struct airoha_foe_mac_info {
	struct airoha_foe_mac_info_common common;

	u16 pppoe_id;
	u16 src_mac_lo;

	u32 meter;
};

#define AIROHA_FOE_IB1_UNBIND_PREBIND		BIT(24)
#define AIROHA_FOE_IB1_UNBIND_PACKETS		GENMASK(23, 8)
#define AIROHA_FOE_IB1_UNBIND_TIMESTAMP		GENMASK(7, 0)

#define AIROHA_FOE_IB1_BIND_STATIC		BIT(31)
#define AIROHA_FOE_IB1_BIND_UDP			BIT(30)
#define AIROHA_FOE_IB1_BIND_STATE		GENMASK(29, 28)
#define AIROHA_FOE_IB1_BIND_PACKET_TYPE		GENMASK(27, 25)
#define AIROHA_FOE_IB1_BIND_TTL			BIT(24)
#define AIROHA_FOE_IB1_BIND_TUNNEL_DECAP	BIT(23)
#define AIROHA_FOE_IB1_BIND_PPPOE		BIT(22)
#define AIROHA_FOE_IB1_BIND_VPM			GENMASK(21, 20)
#define AIROHA_FOE_IB1_BIND_VLAN_LAYER		GENMASK(19, 16)
#define AIROHA_FOE_IB1_BIND_KEEPALIVE		BIT(15)
#define AIROHA_FOE_IB1_BIND_TIMESTAMP		GENMASK(14, 0)

#define AIROHA_FOE_IB2_DSCP			GENMASK(31, 24)
#define AIROHA_FOE_IB2_PORT_AG			GENMASK(23, 13)
#define AIROHA_FOE_IB2_PCP			BIT(12)
#define AIROHA_FOE_IB2_MULTICAST		BIT(11)
#define AIROHA_FOE_IB2_FAST_PATH		BIT(10)
#define AIROHA_FOE_IB2_PSE_QOS			BIT(9)
#define AIROHA_FOE_IB2_PSE_PORT			GENMASK(8, 5)
#define AIROHA_FOE_IB2_NBQ			GENMASK(4, 0)

#define AIROHA_FOE_ACTDP			GENMASK(31, 24)
#define AIROHA_FOE_SHAPER_ID			GENMASK(23, 16)
#define AIROHA_FOE_CHANNEL			GENMASK(15, 11)
#define AIROHA_FOE_QID				GENMASK(10, 8)
#define AIROHA_FOE_DPI				BIT(7)
#define AIROHA_FOE_TUNNEL			BIT(6)
#define AIROHA_FOE_TUNNEL_ID			GENMASK(5, 0)

#define AIROHA_FOE_TUNNEL_MTU			GENMASK(31, 16)
#define AIROHA_FOE_ACNT_GRP3			GENMASK(15, 9)
#define AIROHA_FOE_METER_GRP3			GENMASK(8, 5)
#define AIROHA_FOE_METER_GRP2			GENMASK(4, 0)

struct airoha_foe_bridge {
	u32 dest_mac_hi;

	u16 src_mac_hi;
	u16 dest_mac_lo;

	u32 src_mac_lo;

	u32 ib2;

	u32 rsv[5];

	u32 data;

	struct airoha_foe_mac_info l2;
};

/* AN7581 native L2B hardware entry. Keep bridge as the software template. */
struct airoha_foe_l2b {
	u32 dest_mac_hi;
	u16 ingress_vlan;
	u16 dest_mac_lo;
	u32 key;
	u32 src_mac_hi;
	u16 reserved0;
	u16 src_mac_lo;
	u32 reserved1[4];
	u32 data;
	u32 ib2;
	u16 vlan1;
	u16 etype;
	u32 reserved2;
	u16 vlan2;
	u16 reserved3;
	u32 reserved4;
};

struct airoha_foe_ipv4_tuple {
	u32 src_ip;
	u32 dest_ip;
	union {
		struct {
			u16 dest_port;
			u16 src_port;
		};
		struct {
			u8 protocol;
			u8 _pad[3]; /* fill with 0xa5a5a5 */
		};
		u32 ports;
	};
};

struct airoha_foe_ipv4 {
	struct airoha_foe_ipv4_tuple orig_tuple;

	u32 ib2;

	struct airoha_foe_ipv4_tuple new_tuple;

	u32 rsv[2];

	u32 data;

	struct airoha_foe_mac_info l2;
};

struct airoha_foe_ipv4_dslite {
	struct airoha_foe_ipv4_tuple ip4;

	u32 ib2;

	u8 flow_label[3];
	u8 priority;

	u32 rsv[4];

	u32 data;

	struct airoha_foe_mac_info l2;
};

struct airoha_foe_ipv6 {
	u32 src_ip[4];
	u32 dest_ip[4];

	union {
		struct {
			u16 dest_port;
			u16 src_port;
		};
		struct {
			u8 protocol;
			u8 pad[3];
		};
		u32 ports;
	};

	u32 data;

	u32 ib2;

	struct airoha_foe_mac_info_common l2;

	u32 meter;
};

struct airoha_foe_entry {
	union {
		struct {
			u32 ib1;
			union {
				struct airoha_foe_bridge bridge;
				struct airoha_foe_l2b l2b;
				struct airoha_foe_ipv4 ipv4;
				struct airoha_foe_ipv4_dslite dslite;
				struct airoha_foe_ipv6 ipv6;
				u32 d[19];
			};
		};
		u8 data[PPE_ENTRY_SIZE];
	};
};

static_assert(offsetof(struct airoha_foe_entry, l2b.src_mac_hi) == 16);
static_assert(offsetof(struct airoha_foe_entry, l2b.data) == 40);
static_assert(offsetof(struct airoha_foe_entry, l2b.ib2) == 44);
static_assert(offsetof(struct airoha_foe_entry, l2b.vlan1) == 48);
static_assert(sizeof(struct airoha_foe_entry) == PPE_ENTRY_SIZE);

struct airoha_foe_stats {
	u32 bytes;
	u32 packets;
};

struct airoha_foe_stats64 {
	u64 bytes;
	u64 packets;
};

struct airoha_ppe_stats {
	u32 l2_flows, wifi_peer_flows;
	u32 wifi_flows, bound_flows, ipv4_flows, ipv6_flows;
	u64 offload_adds, offload_dels, offload_errs;
	u64 aging_refreshes, aging_evicts, hw_packets, hw_bytes;
};

struct airoha_flow {
	struct airoha_mac *egress;
	struct hlist_node node;
	struct nf_conn *ct;
	struct airoha_foe_stats64 baseline, last;
	unsigned long expires;
	u32 hash;
	u16 slot, timestamp;
	u8 dir;
	int group;
	bool bound, wifi, wifi_peer;
};

struct airoha_l2_host {
	u64 addr;
	u64 location;
	unsigned long seen;
	struct hlist_head bindings;
};

struct airoha_ppe {
	struct airoha_eth *eth;
	struct airoha_npu *npu;
	struct dentry *debugfs_dir;
	void *foe;
	dma_addr_t foe_dma;
	spinlock_t lock; /* serializes FOE, IFC and owner changes */
	struct delayed_work aging;
	DECLARE_HASHTABLE(flows, 10);
	DECLARE_HASHTABLE(l2_flows, 10);
	struct airoha_l2_host hosts[4096];
	struct notifier_block policy;
	struct airoha_flow *owners[PPE_ENTRIES];
	unsigned long groups;
	struct airoha_ppe_stats stats;
	u32 min_pkts, generation;
	bool wifi_peer_enabled, l2_enabled, bridge_hooks;
	bool enabled, wifi_enabled, ready, ifc;
};

int airoha_ppe_attach(struct airoha_npu *npu);
void airoha_ppe_detach(struct airoha_npu *npu);
void airoha_ppe_update_ports(struct airoha_ppe *ppe);
void airoha_ppe_enable(struct airoha_ppe *ppe, bool enable);
void airoha_ppe_flush_l2(struct airoha_ppe *ppe);
void airoha_ppe_flush_peers(struct airoha_ppe *ppe);
void airoha_ppe_flush_wifi(struct airoha_ppe *ppe);
void airoha_ppe_flush(struct airoha_ppe *ppe);
int airoha_ppe_debugfs_init(struct airoha_ppe *ppe);
int airoha_ppe_nf_start(struct airoha_ppe *ppe);
void airoha_ppe_nf_stop(struct airoha_ppe *ppe);
u32 airoha_ppe_foe_get_entry_hash(struct airoha_foe_entry *entry);
struct airoha_foe_entry *airoha_ppe_read(struct airoha_ppe *ppe, u32 slot);
int airoha_ppe_write(struct airoha_ppe *ppe, u32 slot, struct airoha_foe_entry *entry);
int airoha_ppe_counter_start(struct airoha_ppe *ppe, struct airoha_foe_entry *entry);
void airoha_ppe_counter_stop(struct airoha_ppe *ppe, int group);
int airoha_ppe_foe_entry_get_stats(struct airoha_ppe *ppe, struct airoha_flow *flow,
				   struct airoha_foe_stats64 *stats);
void airoha_ppe_set_smac(struct airoha_eth *eth, int id, const u8 *addr);
#endif
