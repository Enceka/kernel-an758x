/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */

#ifndef AIROHA_ETH_H
#define AIROHA_ETH_H

#include <linux/airoha-eth.h>
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/reset.h>
#include <net/dsa.h>

#define AIROHA_MAX_NUM_GDM_PORTS	4
#define AIROHA_MAX_NUM_QDMA		2
#define AIROHA_MAX_NUM_IRQ_BANKS	4
#define AIROHA_MAX_RX_SIZE		2048
#define AIROHA_MAX_PACKET_SIZE		2048
#define AIROHA_NUM_TX_RING		1
#define AIROHA_NUM_RX_RING		32
#define AIROHA_FE_MC_MAX_VLAN_TABLE	64
#define AIROHA_FE_MC_MAX_VLAN_PORT	16
#define AIROHA_NUM_TX_IRQ		2
#define AIROHA_RX_HEADROOM		(NET_SKB_PAD + NET_IP_ALIGN)
#define AIROHA_RX_LEN(_n)		((_n) - AIROHA_RX_HEADROOM)
#define HW_DSCP_NUM			2048
#define IRQ_QUEUE_LEN(_n)		((_n) ? 1024 : 2048)
#define TX_DSCP_NUM			2048
#define RX_DSCP_NUM(_n)			\
	((_n) ==  2 ? 128 :		\
	 (_n) ==  4 ? 128 :		\
	 (_n) == 11 ? 128 :		\
	 (_n) == 15 ? 128 :		\
	 (_n) ==  0 ? 2048 : 32)

#define PSE_RSV_PAGES			128
#define PSE_QUEUE_RSV_PAGES		64
#define MTK_HDR_LEN			4
#define MTK_HDR_XMIT_TAGGED_TPID_8100	1
#define MTK_HDR_XMIT_TAGGED_TPID_88A8	2

enum {
	QDMA_INT_REG_IDX0,
	QDMA_INT_REG_IDX1,
	QDMA_INT_REG_IDX2,
	QDMA_INT_REG_IDX3,
	QDMA_INT_REG_IDX4,
	QDMA_INT_REG_MAX
};

enum {
	HSGMII_LAN_7581_PCIE0_SRCPORT	= 0x16,
	HSGMII_LAN_7581_PCIE1_SRCPORT,
	HSGMII_LAN_7581_ETH_SRCPORT,
	HSGMII_LAN_7581_USB_SRCPORT,
};

enum {
	HSGMII_LAN_7583_ETH_SRCPORT	= 0x16,
	HSGMII_LAN_7583_PCIE_SRCPORT	= 0x18,
	HSGMII_LAN_7583_USB_SRCPORT,
};

enum {
	XSI_PCIE0_VIP_PORT_MASK	= BIT(22),
	XSI_PCIE1_VIP_PORT_MASK	= BIT(23),
	XSI_USB_VIP_PORT_MASK	= BIT(25),
	XSI_ETH_VIP_PORT_MASK	= BIT(24),
};

enum {
	DEV_STATE_INITIALIZED,
	DEV_STATE_REGISTERED,
};

enum {
	CDM_CRSN_QSEL_Q1 = 1,
	CDM_CRSN_QSEL_Q5 = 5,
	CDM_CRSN_QSEL_Q6 = 6,
	CDM_CRSN_QSEL_Q15 = 15,
};

enum {
	CRSN_08 = 0x8,
	CRSN_21 = 0x15, /* KA */
	CRSN_22 = 0x16, /* hit bind and force route to CPU */
	CRSN_24 = 0x18,
	CRSN_25 = 0x19,
};

enum airoha_gdm_index {
	AIROHA_GDM1_IDX = 1,
	AIROHA_GDM2_IDX = 2,
	AIROHA_GDM3_IDX = 3,
	AIROHA_GDM4_IDX = 4,
};

enum {
	FE_PSE_PORT_CDM1,
	FE_PSE_PORT_GDM1,
	FE_PSE_PORT_GDM2,
	FE_PSE_PORT_GDM3,
	FE_PSE_PORT_PPE1,
	FE_PSE_PORT_CDM2,
	FE_PSE_PORT_CDM3,
	FE_PSE_PORT_CDM4,
	FE_PSE_PORT_PPE2,
	FE_PSE_PORT_GDM4,
	FE_PSE_PORT_CDM5,
	FE_PSE_PORT_DROP = 0xf,
};

enum airoha_dma_map_type {
	AIROHA_DMA_UNMAPPED,
	AIROHA_DMA_MAP_SINGLE,
	AIROHA_DMA_MAP_PAGE,
};

struct airoha_queue_entry {
	union {
		void *buf;
		struct {
			struct list_head list;
			struct sk_buff *skb;
			struct airoha_mac *pon_owner;
			enum airoha_dma_map_type dma_type;
		};
	};
	dma_addr_t dma_addr;
	u16 dma_len;
};

struct airoha_queue {
	struct airoha_qdma *qdma;

	/* protect concurrent queue accesses */
	spinlock_t lock;
	struct airoha_queue_entry *entry;
	struct airoha_qdma_desc *desc;
	u16 head;
	u16 tail;

	int queued;
	int ndesc;
	int free_thr;
	int buf_size;
	bool txq_stopped;

	struct napi_struct napi;
	struct page_pool *page_pool;

	struct list_head tx_list;
};

struct airoha_tx_irq_queue {
	struct airoha_qdma *qdma;

	struct napi_struct napi;

	int size;
	u32 *q;
};

/* Each bit identifies an RX ring on the corresponding IRQ bank. */
#define RX_IRQ_BANK_PIN_MASK(n) \
	((n) == 3 ? 0x40U : (n) == 2 ? 0x20U : (n) == 1 ? 0xffe00000U : 0x839fU)

struct airoha_irq_bank {
	struct airoha_qdma *qdma;

	/* protect concurrent irqmask accesses */
	spinlock_t irq_lock;
	u32 irqmask[QDMA_INT_REG_MAX];
	int irq;
};

struct airoha_qdma {
	struct airoha_eth *eth;
	void __iomem *regs;

	struct airoha_irq_bank irq_banks[AIROHA_MAX_NUM_IRQ_BANKS];

	struct airoha_tx_irq_queue q_tx_irq[AIROHA_NUM_TX_IRQ];

	struct airoha_queue q_tx[AIROHA_NUM_TX_RING];
	struct airoha_queue q_rx[AIROHA_NUM_RX_RING];

};

struct airoha_eth {
	struct notifier_block netdev_nb;
	struct airoha_ppe *ppe;
	struct device *dev;
	void __iomem *fe_regs;
	unsigned long state;
	struct net_device *napi_dev;
	struct airoha_qdma qdma[AIROHA_MAX_NUM_QDMA];
	struct net_device *ports[AIROHA_MAX_NUM_GDM_PORTS];
};

#define AIROHA_PON_QDMA_GEM_MASK	GENMASK(15, 0)
#define AIROHA_PON_QDMA_TCONT_MASK	GENMASK(20, 16)
#define AIROHA_PON_QDMA_PBIT_MASK	GENMASK(28, 21)
#define AIROHA_PON_QDMA_EPON		BIT(30)
#define AIROHA_PON_QDMA_VALID		BIT(31)

struct airoha_pon_flow_entry {
	u32 tag;
	u16 vlan_id;
	u8 pbit_mask;
};

struct airoha_pon_flow_table {
	struct rcu_head rcu;
	unsigned int count;
	struct airoha_pon_flow_entry entries[];
};

/* NAPI completes descriptors; atomic counters span the TX and RX queues. */
struct airoha_pon_datapath_counters {
	atomic64_t tx_packets_submitted;
	atomic64_t tx_bytes_submitted;
	atomic64_t tx_packets_completed;
	atomic64_t tx_bytes_completed;
	atomic64_t tx_packets_hw_dropped;
	atomic64_t tx_busy;
	atomic64_t tx_dropped;
	atomic64_t tx_no_mapping;
	atomic64_t rx_data_packets;
	atomic64_t rx_control_packets;
	atomic64_t rx_control_fallback;
	atomic64_t rx_packets_delivered;
	atomic64_t rx_descriptors_dropped;
	atomic64_t rx_crc_errors;
	atomic64_t rx_runt_frames;
	atomic64_t rx_long_frames;
	atomic64_t tx_channel_packets[AIROHA_PON_MAX_QDMA_CHANNELS];
	atomic64_t rx_channel_packets[AIROHA_PON_MAX_QDMA_CHANNELS];
	u32 last_tx_msg0;
	u32 last_tx_msg1;
	u32 last_rx_msg0;
	u32 last_rx_msg1;
};

struct airoha_mac {
	struct airoha_eth *eth;
	struct airoha_qdma *qdma;
	struct airoha_pcs_priv *pcs;
	struct phylink_config config;
	struct phylink *phylink;
	bool pon_data_path;
	bool pon_update_blocked;
	bool pon_update_ready;
	u32 pon_update_channels;
	atomic_t pon_tx_pending;
	wait_queue_head_t pon_tx_wait;
	struct mutex pon_config_lock;
	struct airoha_pon_retirement *pon_retirement;
	u32 pon_qdma_tag;
	struct airoha_pon_flow_table __rcu *pon_flow_table;
	const struct airoha_pon_link_ops *pon_link_ops;
	void *pon_link_priv;
	struct airoha_pon_datapath_counters pon_stats;
	u32 id;
};

static inline u32 airoha_pon_select_flow(struct airoha_mac *dev,
					 u16 vlan_id, u8 pbit)
{
	const struct airoha_pon_flow_table *table;
	const struct airoha_pon_flow_entry *fallback = NULL;
	u32 tag = READ_ONCE(dev->pon_qdma_tag);
	unsigned int i;

	if (tag & AIROHA_PON_QDMA_VALID)
		return tag;
	table = rcu_dereference(dev->pon_flow_table);
	if (!table)
		return 0;
	for (i = 0; i < table->count; i++) {
		const struct airoha_pon_flow_entry *entry = &table->entries[i];

		if (!(entry->pbit_mask & BIT(pbit)))
			continue;
		if (entry->vlan_id == vlan_id)
			return entry->tag;
		if (entry->vlan_id == AIROHA_PON_VID_ANY && !fallback)
			fallback = entry;
	}

	return fallback ? fallback->tag : 0;
}

#ifdef CONFIG_NET_AIROHA_PPE
int airoha_ppe_remove_egress_flows(struct airoha_mac *mac);
#else
static inline int airoha_ppe_remove_egress_flows(struct airoha_mac *mac)
{
	return 0;
}
#endif

#ifdef CONFIG_NET_AIROHA_PPE
void airoha_ppe_register(struct airoha_eth *eth);
void airoha_ppe_rx(struct airoha_ppe *ppe, struct sk_buff *skb, u32 msg, int port);
void airoha_ppe_nf_xmit(struct airoha_mac *mac, struct sk_buff *skb, int tag);
void airoha_ppe_port(struct airoha_mac *mac);
void airoha_ppe_flush(struct airoha_ppe *ppe);
#endif

void airoha_eth_sync_fe_macs(struct airoha_eth *eth);
u32 airoha_rr(void __iomem *base, u32 offset);
void airoha_wr(void __iomem *base, u32 offset, u32 val);
u32 airoha_rmw(void __iomem *base, u32 offset, u32 mask, u32 val);

#define airoha_fe_rr(eth, offset)				\
	airoha_rr((eth)->fe_regs, (offset))
#define airoha_fe_wr(eth, offset, val)				\
	airoha_wr((eth)->fe_regs, (offset), (val))
#define airoha_fe_rmw(eth, offset, mask, val)			\
	airoha_rmw((eth)->fe_regs, (offset), (mask), (val))
#define airoha_fe_set(eth, offset, val)				\
	airoha_rmw((eth)->fe_regs, (offset), 0, (val))
#define airoha_fe_clear(eth, offset, val)			\
	airoha_rmw((eth)->fe_regs, (offset), (val), 0)
#define airoha_fe_get(eth, offset, mask)			\
	FIELD_GET((mask), airoha_fe_rr((eth), (offset)))

#define airoha_qdma_rr(qdma, offset)				\
	airoha_rr((qdma)->regs, (offset))
#define airoha_qdma_wr(qdma, offset, val)			\
	airoha_wr((qdma)->regs, (offset), (val))
#define airoha_qdma_rmw(qdma, offset, mask, val)		\
	airoha_rmw((qdma)->regs, (offset), (mask), (val))
#define airoha_qdma_set(qdma, offset, val)			\
	airoha_rmw((qdma)->regs, (offset), 0, (val))

#define airoha_qdma_clear(qdma, offset, val) \
	airoha_rmw((qdma)->regs, (offset), (val), 0)

#endif
