// SPDX-License-Identifier: GPL-2.0-only
/*
 * ZTE ZX279132 / ZX279133 0-CPU Hardware WOE Adapter for mt76 / mt7915e (MT7916)
 *
 * Bridges mainline mt7915e WFDMA TX18/TX19 (1-HIF 0xd4420/0xd4430 & 2-HIF
 * 0xd4420/0xd8430) and RX4/RX5 (depth 2048) to the unified kernel 428 WOE /
 * WLTBL / Reorder / IDM / Direct-Mapped Coherent RX Slab backend (D-16
 * microcode on mcode_intel.bin).
 *
 * Strictly gated to MT7916 (is_mt7916()) on CONFIG_MT7915_ZTE_WOE; non-MT7916
 * devices and boards without the ZTE WOE platform driver run unmodified mt76.
 */

#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/moduleparam.h>
#include <linux/pci.h>
#include <linux/percpu.h>
#include <linux/skbuff.h>
#include <linux/swab.h>
#include <linux/unaligned.h>
#include <linux/zte_woe.h>

#include "mt7915.h"
#include "../dma.h"
#include "mac.h"
#include "zte_woe.h"

static bool zte_woe_en = true;
module_param(zte_woe_en, bool, 0644);
MODULE_PARM_DESC(zte_woe_en,
		 "Enable ZTE ZX279132/ZX279133 0-CPU hardware WOE offload on MT7916 (default=1)");

#define MT7915_ZTE_WOE_CPU_TXD_MAX_LEN	128U
#define MT7915_ZTE_WOE_BATCH_MAX	128U
#define MT7915_ZTE_WOE_PUNT_Q_MAX	1024U
#define MT7915_ZTE_WOE_SER_READY_LOOPS		500U /* 500 x 100 us = 50 ms */
#define MT7915_ZTE_WOE_STA_POLL_JIFFIES		(HZ / 4)
#define MT7915_ZTE_WOE_RX_RATE_JIFFIES		(HZ / 4)
#define MT7915_ZTE_WOE_BA_KEEPALIVE_JIFFIES	(HZ / 4)
#define MT7915_ZTE_WOE_BA_START_JIFFIES		HZ

/*
 * WFDMA PRI_DLY_INT_CFG (20 us/tick):
 *  - Each WA TX_FREE v3 event packs 32..64+ MSDU tokens (2 tokens/dword),
 *    and WOE TX_RING_HIGH_THD backpressures at ~325 in-flight packets; using
 *    64 events / 5.10 ms (0xc0ff) stalls 5G downlink at ~179 batches/s.
 *  - Program 8 events (~256..512 tokens) / 10 ticks (200 us) on both WFDMA0
 *    +0x2f0 (R2/R3 TX_FREE) and WFDMA0_PCIE1 +0x2f0 [15:0] (R3_PCI1 TX_FREE1),
 *    while keeping RX_DATA (R4/R5 & R5_PCI1) at 48 pkts / 27 ticks (540 us).
 */
#define MT_WFDMA_PRI_DLY_ENTRY(pkts, ticks) \
	(BIT(15) | (((pkts) & 0x7fU) << 8) | ((ticks) & 0xffU))
#define MT7915_ZTE_DLY_TX_FREE		MT_WFDMA_PRI_DLY_ENTRY(8U, 10U)
#define MT7915_ZTE_DLY_RX_DATA		MT_WFDMA_PRI_DLY_ENTRY(48U, 27U)

struct mt7915_zte_woe_free_batch {
	u16 tokens[ZTE_WOE_MAX_PORTS][MT7915_ZTE_WOE_BATCH_MAX];
	u16 count[ZTE_WOE_MAX_PORTS];
	bool need_sync[ZTE_WOE_MAX_PORTS];
};

struct mt7915_woe_band {
	u32 woe_id;
	bool configured;
	bool enabled;
	bool slab_ready;
	enum mt76_rxq_id rx_qid;
	struct mt76_queue *tx_q;
	struct mt76_queue *rx_q;
	u32 token_start;
	u32 token_end;
	struct zte_woe_ring_info info;

	/* CPU-originated TX lockstep state */
	spinlock_t cpu_tx_lock;
	u32 pending_cpu_dmad_wr;
	bool cpu_dmad_pending;

	/* WFDMA RX DIDX tracker + punted 0x62/0x63 SKBs delivered inside NAPI */
	u32 rx_ring_wr;
	struct sk_buff_head punt_q;
	spinlock_t sg_lock;
	struct sk_buff *sg_skb;

	struct mt7915_zte_woe_ctx *parent;
};

struct mt7915_zte_woe_ctx {
	struct mt7915_dev *dev;
	bool active;
	bool is_zx279132;
	bool ser_in_progress;
	bool reorder_ready;
	bool red_relaxed;
	bool trap_cb_registered;
	phys_addr_t bar0_pa;
	struct mt7915_zte_woe_free_batch __percpu *pcpu_free;
	spinlock_t rx_rate_lock;
	unsigned long sta_poll_next[MT7916_WTBL_SIZE];
	unsigned long rx_rate_next[MT7916_WTBL_SIZE];
	struct rate_info rx_rate_cache[MT7916_WTBL_SIZE];
	unsigned long ba_keepalive_next[MT7916_WTBL_SIZE];
	unsigned long ba_start_next[MT7916_WTBL_SIZE];
	unsigned long sta_active_next[MT7916_WTBL_SIZE];
	struct mt7915_woe_band bands[ZTE_WOE_MAX_PORTS];
};

static struct mt7915_woe_band *
mt7915_woe_band_by_txq(struct mt7915_zte_woe_ctx *ctx, struct mt76_queue *q)
{
	u32 i;

	if (!ctx || !READ_ONCE(ctx->active))
		return NULL;
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		if (ctx->bands[i].configured && ctx->bands[i].tx_q == q)
			return &ctx->bands[i];
	}
	return NULL;
}

static struct mt7915_woe_band *
mt7915_woe_band_by_rxq(struct mt7915_zte_woe_ctx *ctx, struct mt76_queue *q)
{
	u32 i;

	if (!ctx || !READ_ONCE(ctx->active))
		return NULL;
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		if (ctx->bands[i].configured && ctx->bands[i].rx_q == q)
			return &ctx->bands[i];
	}
	return NULL;
}

/* Kernel 428 WOE wifi_ops callbacks */
static u32 mt7915_woe_cb_read_hw_didx(void *priv, u32 woe_id)
{
	struct mt7915_woe_band *b = priv;

	(void)woe_id;
	if (!b->tx_q || !b->tx_q->regs)
		return 0;
	return readl(&b->tx_q->regs->dma_idx);
}

static void mt7915_woe_cb_notify_tx_dmad_wr(void *priv, u32 woe_id, u32 wr_idx)
{
	struct mt7915_woe_band *b = priv;

	(void)woe_id;
	if (b->tx_q && b->tx_q->regs)
		writel(wr_idx, &b->tx_q->regs->cpu_idx);
}

static void mt7915_woe_flush_pending_cpu_dmad(struct mt7915_woe_band *b,
					      int max_tries)
{
	unsigned long flags;
	u32 wr = 0;
	bool pending = false;

	if (!b || max_tries <= 0)
		return;

	spin_lock_irqsave(&b->cpu_tx_lock, flags);
	if (b->cpu_dmad_pending) {
		wr = b->pending_cpu_dmad_wr;
		pending = true;
	}
	spin_unlock_irqrestore(&b->cpu_tx_lock, flags);

	if (!pending)
		return;

	if (zte_woe_submit_cpu_dmad(b->woe_id, wr) == 0) {
		spin_lock_irqsave(&b->cpu_tx_lock, flags);
		if (b->pending_cpu_dmad_wr == wr)
			b->cpu_dmad_pending = false;
		spin_unlock_irqrestore(&b->cpu_tx_lock, flags);
	}
}

static void mt7915_woe_cb_notify_cpu_dmad_done(void *priv, u32 woe_id)
{
	struct mt7915_woe_band *b = priv;

	(void)woe_id;
	mt7915_woe_flush_pending_cpu_dmad(b, 1);
}

static void mt7915_woe_cb_notify_rx_ready(void *priv, u32 woe_id)
{
	struct mt7915_woe_band *b = priv;
	struct mt7915_zte_woe_ctx *ctx = b->parent;

	(void)woe_id;
	if (READ_ONCE(ctx->active) && READ_ONCE(b->enabled) && b->rx_q)
		napi_schedule(&ctx->dev->mt76.napi[b->rx_qid]);
}

static const struct zte_woe_wifi_ops mt7915_zte_woe_hw_ops = {
	.read_hw_didx = mt7915_woe_cb_read_hw_didx,
	.notify_tx_dmad_wr = mt7915_woe_cb_notify_tx_dmad_wr,
	.notify_cpu_dmad_done = mt7915_woe_cb_notify_cpu_dmad_done,
	.notify_rx_ready = mt7915_woe_cb_notify_rx_ready,
};

/*
 * D-16b RX punt trap (0x62 Origin Desc, 0x63 / word1 BIT(29) Reorder Desc):
 *  - ZX279132 (G7615): IDM does not swap trap payload words -> arrives in BE32
 *    (verified against g7615-ct/mt7916.ko unconditional desc_endian_change()).
 *  - ZX279133 (G7615AV5/G7615V2/F7615UV3b): WOE 0x5010=0x3 swaps LE->BE into
 *    PPU SRAM and IDM+0x0000 BIT(13)=1 swaps BE->LE on egress to DDR -> arrives
 *    in LE32 (verified against g7615av5/mt7916.ko wlan_offload_init @ 0x13b278).
 * Copies the punted frame out of the direct-mapped coherent RX slab into a
 * fresh SKB, IMMEDIATELY recycles the slab PA back to SPSC, and wakes mt76's
 * own NAPI so rx_check() and rx_skb() always run inside mt76 NAPI context.
 */
static inline u32 mt7915_woe_trap_word(const struct mt7915_zte_woe_ctx *ctx,
				       const void *data, u32 off)
{
	const u8 *p = (const u8 *)data + off;

	if (ctx->is_zx279132)
		return get_unaligned_be32(p);
	return get_unaligned_le32(p);
}

static void mt7915_woe_desc_endian_change(u8 *buf, unsigned int words)
{
	unsigned int i;

	for (i = 0; i < words; i++) {
		u32 v = get_unaligned_le32(buf + i * 4U);

		put_unaligned_le32(swab32(v), buf + i * 4U);
	}
}

static void mt7915_woe_band_sg_reset(struct mt7915_woe_band *b)
{
	struct sk_buff *old;
	unsigned long flags;

	if (!b)
		return;
	spin_lock_irqsave(&b->sg_lock, flags);
	old = b->sg_skb;
	b->sg_skb = NULL;
	spin_unlock_irqrestore(&b->sg_lock, flags);
	if (old)
		dev_kfree_skb_any(old);
}

static void mt7915_woe_rx_trap_cb(void *priv,
				  const struct zte_wifi_rx_trap_info *info,
				  struct sk_buff *trap_skb)
{
	struct mt7915_zte_woe_ctx *ctx = priv;
	struct mt7915_woe_band *b;
	struct mt76_dev *mdev;
	struct sk_buff *skb = NULL;
	u32 woe_id = 0, buf_pa = 0, slot_pa = 0, frame_len = 0;
	bool is_origin_desc = false, ls0 = true;
	void *va;

	if (!ctx || !READ_ONCE(ctx->active) || !trap_skb) {
		if (trap_skb)
			dev_kfree_skb_any(trap_skb);
		return;
	}

	if (!info->reorder_flag &&
	    (info->low_power_flag || info->trap_type == 0x62U)) {
		u32 dw0, dw1;

		if (info->low_power_flag) {
			u8 lp_buf[12];

			if (trap_skb->len < 13U) {
				dev_kfree_skb_any(trap_skb);
				return;
			}
			memcpy(lp_buf, trap_skb->data, sizeof(lp_buf));
			if (!ctx->is_zx279132)
				mt7915_woe_desc_endian_change(lp_buf, 3U);
			dw0 = get_unaligned_be32(lp_buf + 1U);
			dw1 = get_unaligned_be32(lp_buf + 5U);
		} else {
			if (trap_skb->len < 12U) {
				dev_kfree_skb_any(trap_skb);
				return;
			}
			dw0 = mt7915_woe_trap_word(ctx, trap_skb->data, 0U);
			dw1 = mt7915_woe_trap_word(ctx, trap_skb->data, 4U);
		}
		is_origin_desc = true;
		buf_pa = dw0;
		frame_len = (dw1 >> 16) & 0x3fffU;
		ls0 = !!(dw1 & BIT(30));
		/* 132 Band 1 = port 50 (0x32), 133 Band 1 (ring 2) = port 51 (0x33) */
		woe_id = (info->source_port == 50U || info->source_port == 51U) ?
			 1U : 0U;
	} else {
		u32 dw1, dw2, dw3, pktoffset, pktlen;

		if (trap_skb->len < 20U) {
			dev_kfree_skb_any(trap_skb);
			return;
		}
		dw1 = mt7915_woe_trap_word(ctx, trap_skb->data, 4U);
		dw2 = mt7915_woe_trap_word(ctx, trap_skb->data, 8U);
		dw3 = mt7915_woe_trap_word(ctx, trap_skb->data, 12U);
		buf_pa = dw2;
		pktoffset = (dw3 >> 24) & 0xffU;
		pktlen = (dw3 >> 10) & 0x3fffU;
		frame_len = pktoffset + pktlen;
		woe_id = (info->source_port == 50U || info->source_port == 51U) ?
			 1U : ((dw1 >> 13) & 1U);
	}
	dev_kfree_skb_any(trap_skb);

	if (!buf_pa || woe_id >= ZTE_WOE_MAX_PORTS)
		return;

	va = zte_woe_rx_slab_pa_to_va(woe_id, buf_pa, &slot_pa);
	if (!va)
		return;

	b = &ctx->bands[woe_id];
	if (!READ_ONCE(b->enabled) || !b->rx_q ||
	    !frame_len || frame_len > ZTE_WOE_RX_SLAB_SLOT_SIZE ||
	    skb_queue_len(&b->punt_q) >= MT7915_ZTE_WOE_PUNT_Q_MAX) {
		zte_woe_rx_slab_recycle_any(woe_id, slot_pa);
		if (is_origin_desc)
			mt7915_woe_band_sg_reset(b);
		return;
	}

	dma_rmb();
	if (is_origin_desc && !ls0) {
		struct sk_buff *sg;
		unsigned long flags;

		spin_lock_irqsave(&b->sg_lock, flags);
		sg = b->sg_skb;
		if (!sg) {
			sg = dev_alloc_skb(ZTE_WOE_RX_SLAB_SLOT_SIZE * 4U + 64U);
			if (sg) {
				skb_reserve(sg, 64U);
				sg->zte_wifi_punted = 1;
				b->sg_skb = sg;
			}
		}
		if (sg && skb_tailroom(sg) >= frame_len) {
			memcpy(skb_put(sg, frame_len), va, frame_len);
		} else if (sg) {
			b->sg_skb = NULL;
			dev_kfree_skb_any(sg);
		}
		spin_unlock_irqrestore(&b->sg_lock, flags);
		zte_woe_rx_slab_recycle_any(woe_id, slot_pa);
		return;
	}

	if (is_origin_desc) {
		struct sk_buff *sg;
		unsigned long flags;

		spin_lock_irqsave(&b->sg_lock, flags);
		sg = b->sg_skb;
		b->sg_skb = NULL;
		spin_unlock_irqrestore(&b->sg_lock, flags);
		if (sg) {
			if (skb_tailroom(sg) >= frame_len) {
				memcpy(skb_put(sg, frame_len), va, frame_len);
				skb = sg;
			} else {
				dev_kfree_skb_any(sg);
			}
		}
	}

	if (!skb) {
		skb = dev_alloc_skb(frame_len + 64U);
		if (likely(skb)) {
			skb_reserve(skb, 64U);
			memcpy(skb_put(skb, frame_len), va, frame_len);
			skb->zte_wifi_punted = 1;
		}
	}

	/* Return coherent slab slot immediately to SPSC (zero leak / double-free) */
	zte_woe_rx_slab_recycle_any(woe_id, slot_pa);

	if (likely(skb)) {
		skb_queue_tail(&b->punt_q, skb);
		mdev = &ctx->dev->mt76;
		napi_schedule(&mdev->napi[b->rx_qid]);
	}
}

/* mt76_zte_woe_ops implementations (invoked from mt76.ko dma.c) */
static bool mt7915_woe_op_tx_sync_idx(struct mt76_dev *mdev,
				      struct mt76_queue *q)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_txq(ctx, q);

	if (!b || !b->info.tx_dmad_ring_pa || !q->regs)
		return false;

	writel(lower_32_bits(b->info.tx_dmad_ring_pa), &q->regs->desc_base);
	writel(b->info.tx_ring_depth ? b->info.tx_ring_depth : q->ndesc,
	       &q->regs->ring_size);
	writel(0, &q->regs->cpu_idx);
	q->head = 0;
	q->tail = 0;
	q->queued = 0;
	return true;
}

static bool mt7915_woe_op_tx_has_space(struct mt76_dev *mdev,
				       struct mt76_queue *q)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_txq(ctx, q);

	if (!b)
		return false;
	return woe_get_num_of_ept_cpu_txd(b->woe_id) > 0U &&
	       woe_get_num_of_ept_cpu_dmad(b->woe_id) > 0U;
}

static void mt7915_woe_release_tx_token(struct mt76_dev *mdev, void *txwi)
{
	struct mt76_connac_fw_txp *txp =
		(struct mt76_connac_fw_txp *)((u8 *)txwi + MT_TXD_SIZE);
	bool wake = false;
	u16 tok = le16_to_cpu(txp->token);

	mt76_token_release(mdev, tok, &wake);
}

static void mt7915_woe_abort_txwi(struct mt76_dev *mdev, void *txwi,
				  struct mt76_txwi_cache *t,
				  struct mt76_tx_info *tx_info)
{
	if (txwi)
		mt7915_woe_release_tx_token(mdev, txwi);
	if (!t)
		return;

	mt76_connac_txp_skb_unmap(mdev, t);
	if (t->skb) {
		struct mt76_tx_cb *cb = mt76_tx_skb_cb(t->skb);
		u8 pktid = cb->pktid;

		if (pktid >= MT_PACKET_ID_FIRST) {
			struct mt76_wcid *wcid;

			rcu_read_lock();
			spin_lock_bh(&mdev->status_lock);
			if (cb->wcid < ARRAY_SIZE(mdev->wcid)) {
				wcid = rcu_dereference(mdev->wcid[cb->wcid]);
				if (wcid) {
					idr_remove(&wcid->pktid, pktid);
					if (idr_is_empty(&wcid->pktid))
						list_del_init(&wcid->list);
				}
			}
			cb->pktid = MT_PACKET_ID_NO_SKB;
			spin_unlock_bh(&mdev->status_lock);
			rcu_read_unlock();
		}
		if (tx_info)
			tx_info->skb = t->skb;
		t->skb = NULL;
	}
}

static int mt7915_woe_op_tx_add_buf(struct mt76_dev *mdev,
				    struct mt76_queue *q,
				    void *txwi,
				    struct mt76_txwi_cache *t,
				    struct mt76_tx_info *tx_info)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_txq(ctx, q);
	void *cpu_txd;
	struct mt76_desc *cpu_dmad;
	dma_addr_t cpu_txd_pa = 0;
	u32 txd_idx = 0, next_dmad_wr = 0, len0, len1, ctrl;
	unsigned long flags;

	if (!b || !txwi || !tx_info) {
		mt7915_woe_abort_txwi(mdev, txwi, t, tx_info);
		return -ENODEV;
	}

	len0 = min_t(u32, tx_info->buf[0].len, MT7915_ZTE_WOE_CPU_TXD_MAX_LEN);
	len1 = (tx_info->nbuf > 1) ? tx_info->buf[1].len : 0U;

	/*
	 * Hold b->cpu_tx_lock across CPU_TXD + CPU_DMAD allocation, descriptor
	 * write, and pending_cpu_dmad_wr update so concurrent callers or IRQ
	 * notify_cpu_dmad_done() can never observe or submit an unfilled slot.
	 * Lock hierarchy: b->cpu_tx_lock -> woe p->tx_lock (leaf).
	 */
	spin_lock_irqsave(&b->cpu_tx_lock, flags);
	cpu_txd = zte_woe_alloc_cpu_txd(b->woe_id, &txd_idx, &cpu_txd_pa);
	if (!cpu_txd) {
		spin_unlock_irqrestore(&b->cpu_tx_lock, flags);
		mt7915_woe_abort_txwi(mdev, txwi, t, tx_info);
		return -ENOMEM;
	}

	cpu_dmad = zte_woe_alloc_cpu_dmad(b->woe_id, &next_dmad_wr, NULL);
	if (!cpu_dmad) {
		zte_woe_rollback_cpu_txd(b->woe_id, txd_idx);
		spin_unlock_irqrestore(&b->cpu_tx_lock, flags);
		mt7915_woe_abort_txwi(mdev, txwi, t, tx_info);
		return -ENOMEM;
	}

	memcpy(cpu_txd, txwi, len0);
	ctrl = FIELD_PREP(MT_DMA_CTL_SD_LEN0, len0);
	if (len1)
		ctrl |= FIELD_PREP(MT_DMA_CTL_SD_LEN1, len1) |
			MT_DMA_CTL_LAST_SEC1;
	else
		ctrl |= MT_DMA_CTL_LAST_SEC0;

	cpu_dmad->buf0 = cpu_to_le32(lower_32_bits(cpu_txd_pa));
	cpu_dmad->buf1 = cpu_to_le32(len1 ? lower_32_bits(tx_info->buf[1].addr) : 0U);
	cpu_dmad->ctrl = cpu_to_le32(ctrl);
	cpu_dmad->info = cpu_to_le32(tx_info->info);
	dma_wmb();

	b->pending_cpu_dmad_wr = next_dmad_wr;
	b->cpu_dmad_pending = true;
	spin_unlock_irqrestore(&b->cpu_tx_lock, flags);

	return (int)next_dmad_wr;
}

static void mt7915_woe_op_tx_kick(struct mt76_dev *mdev, struct mt76_queue *q)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_txq(ctx, q);

	mt7915_woe_flush_pending_cpu_dmad(b, 4);
}

static void mt7915_woe_op_tx_cleanup(struct mt76_dev *mdev,
				     struct mt76_queue *q, bool flush)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_txq(ctx, q);

	if (!b || !q->regs)
		return;
	/*
	 * Defer routine WFDMA TX DMA_IDX MMIO reads to once per NAPI poll in
	 * mt7915_woe_op_rx_poll_complete() (matching OEM mt7916.ko
	 * pci_rx_event_dma_done_handle @ 0x19789c..0x1978f8).
	 */
	if (flush || READ_ONCE(b->cpu_dmad_pending)) {
		zte_woe_sync_tx_done(b->woe_id);
		if (READ_ONCE(b->cpu_dmad_pending))
			mt7915_woe_flush_pending_cpu_dmad(b, 1);
	}
}

/*
 * Invoked under q->lock from mt76_dma_rx_fill(). Fills MT7916 RXQ4/RXQ5
 * directly with coherent 2 KiB slab PAs from 428's lockless SPSC ring,
 * keeping q->entry[].buf == NULL (zero page_pool involvement).
 */
static int mt7915_woe_op_rx_fill(struct mt76_dev *mdev, struct mt76_queue *q)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_rxq(ctx, q);
	bool polled = false;
	u32 pas[64];
	int frames = 0;

	if (!b || !b->slab_ready || !q->ndesc)
		return 0;

	while (q->queued < q->ndesc - 1) {
		u32 want = min_t(u32, (u32)(q->ndesc - 1 - q->queued),
				 ARRAY_SIZE(pas));
		u32 got, i;

		if (unlikely(!polled &&
			     zte_woe_rx_slab_avail(b->woe_id) < want)) {
			zte_woe_rx_slab_poll_recycle(b->woe_id);
			polled = true;
		}
		got = zte_woe_rx_slab_pop_batch(b->woe_id, pas, want);
		if (unlikely(!got)) {
			if (!polled) {
				zte_woe_rx_slab_poll_recycle(b->woe_id);
				polled = true;
				got = zte_woe_rx_slab_pop_batch(b->woe_id,
								pas, want);
			}
			if (!got)
				break;
		}

		for (i = 0; i < got; i++) {
			u32 idx = q->head;
			struct mt76_desc *desc = &q->desc[idx];
			u32 pa = pas[i];

			desc->buf0 = cpu_to_le32(pa);
			desc->buf1 = 0;
			desc->ctrl = cpu_to_le32(FIELD_PREP(MT_DMA_CTL_SD_LEN0,
							    ZTE_WOE_RX_SLAB_SLOT_SIZE));
			desc->info = 0;

			q->entry[idx].buf = NULL;
			q->entry[idx].dma_addr[0] = pa;
			if (++idx >= (u32)q->ndesc)
				idx = 0;
			q->head = idx;
			q->queued++;
			frames++;
		}
	}

	if (frames && q->regs) {
		dma_wmb();
		writel(q->head, &q->regs->cpu_idx);
	}
	return frames;
}

static int mt7915_woe_op_rx_process(struct mt76_dev *mdev,
				    struct mt76_queue *q, int budget)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_rxq(ctx, q);
	int qid = q - mdev->q_rx;
	int done = 0;
	bool wr_advanced = false, rd_reaped = false;
	u32 didx, wr, hw_rd, ring_size;

	if (!b || !q->ndesc)
		return 0;

	ring_size = q->ndesc;
	zte_woe_rx_slab_poll_recycle(b->woe_id);

	/*
	 * 1. Reap descriptors already consumed by WOE HW first so q->tail
	 * advances before forwarding new WFDMA RX DIDX entries.
	 */
	hw_rd = zte_woe_get_rx_rd_idx(b->woe_id) % ring_size;
	spin_lock_bh(&q->lock);
	while (q->queued > 0 && q->tail != hw_rd) {
		q->entry[q->tail].buf = NULL;
		q->entry[q->tail].dma_addr[0] = 0;
		q->tail = (q->tail + 1U) % ring_size;
		q->queued--;
		rd_reaped = true;
	}
	spin_unlock_bh(&q->lock);

	/*
	 * 2. Forward MT7916 WFDMA RX DIDX advance to WOE HW (428 atomically
	 * syncs live RX_CPU_RD_SOFT under p->tx_lock before writing RX_WR).
	 */
	didx = readl(&q->regs->dma_idx) % ring_size;
	wr = b->rx_ring_wr % ring_size;
	while (wr != didx) {
		if (!zte_woe_ddone_wait(&q->desc[wr].ctrl))
			break;
		if (++wr >= ring_size)
			wr = 0;
	}
	if (wr != b->rx_ring_wr) {
		b->rx_ring_wr = wr;
		woe_set_rx_wr_index(b->woe_id, b->woe_id ? 2U : 0U, wr);
		wr_advanced = true;
	}

	/* 3. Drain IDM FREE_RING2/3/4 straight into coherent RX slab SPSC */
	zte_woe_rx_slab_poll_recycle(b->woe_id);

	/* 4. Deliver punted 0x62/0x63 SKBs cleanly inside mt76 NAPI context */
	while (done < budget) {
		struct sk_buff *skb = skb_dequeue(&b->punt_q);
		u32 info = 0;

		if (!skb)
			break;

		/* skb->data already points at byte 0 of MT7916 80B RXD */
		if (mdev->drv->rx_check &&
		    !mdev->drv->rx_check(mdev, skb->data, skb->len)) {
			dev_kfree_skb_any(skb);
			done++;
			continue;
		}

		*(u32 *)skb->cb = info;
		mdev->drv->rx_skb(mdev, qid, skb, &info);
		done++;
	}

	/* 5. Reap any additional descriptors WOE HW drained during this poll */
	hw_rd = zte_woe_get_rx_rd_idx(b->woe_id) % ring_size;
	spin_lock_bh(&q->lock);
	while (q->queued > 0 && q->tail != hw_rd) {
		q->entry[q->tail].buf = NULL;
		q->entry[q->tail].dma_addr[0] = 0;
		q->tail = (q->tail + 1U) % ring_size;
		q->queued--;
		rd_reaped = true;
	}
	spin_unlock_bh(&q->lock);

	if (rd_reaped && !wr_advanced && !READ_ONCE(ctx->ser_in_progress))
		woe_update_rx_rd_index(b->woe_id, b->woe_id ? 2U : 0U, hw_rd);

	return done;
}

static void mt7915_woe_op_rx_cleanup(struct mt76_dev *mdev,
				     struct mt76_queue *q)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_woe_band *b = mt7915_woe_band_by_rxq(ctx, q);

	if (!b)
		return;

	mt7915_woe_band_sg_reset(b);
	skb_queue_purge(&b->punt_q);
	zte_woe_rx_slab_poll_recycle(b->woe_id);

	spin_lock_bh(&q->lock);
	q->head = 0;
	q->tail = 0;
	q->queued = 0;
	if (q->rx_head) {
		dev_kfree_skb(q->rx_head);
		q->rx_head = NULL;
	}
	spin_unlock_bh(&q->lock);
	b->rx_ring_wr = 0;
}

static void mt7915_woe_op_rx_poll_complete(struct mt76_dev *mdev,
					   enum mt76_rxq_id qid)
{
	struct mt7915_zte_woe_ctx *ctx = mdev->woe;
	struct mt7915_zte_woe_free_batch *batch;
	u32 i;

	(void)qid;
	if (!ctx || !READ_ONCE(ctx->active) || !ctx->pcpu_free)
		return;

	local_bh_disable();
	batch = this_cpu_ptr(ctx->pcpu_free);
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];
		u16 cnt;

		if (!b->configured) {
			batch->count[i] = 0;
			batch->need_sync[i] = false;
			continue;
		}
		cnt = min_t(u16, batch->count[i], MT7915_ZTE_WOE_BATCH_MAX);
		if (cnt) {
			zte_woe_tx_free_batch(i, batch->tokens[i], cnt, 0U);
			batch->count[i] = 0;
			batch->need_sync[i] = false;
		} else if (batch->need_sync[i] ||
			   READ_ONCE(b->cpu_dmad_pending)) {
			batch->need_sync[i] = false;
			zte_woe_sync_tx_done(i);
		}
		if (READ_ONCE(b->cpu_dmad_pending))
			mt7915_woe_flush_pending_cpu_dmad(b, 1);

		if (b->enabled && b->slab_ready && b->rx_q &&
		    !READ_ONCE(ctx->ser_in_progress) &&
		    b->rx_q->ndesc > 1 &&
		    READ_ONCE(b->rx_q->queued) < b->rx_q->ndesc - 1) {
			zte_woe_rx_slab_poll_recycle(i);
			spin_lock_bh(&b->rx_q->lock);
			if (b->enabled && b->slab_ready && b->rx_q->ndesc > 1)
				mt7915_woe_op_rx_fill(mdev, b->rx_q);
			spin_unlock_bh(&b->rx_q->lock);
		}
	}
	local_bh_enable();
}

static const struct mt76_zte_woe_ops mt7915_mt76_woe_ops = {
	.tx_sync_idx = mt7915_woe_op_tx_sync_idx,
	.tx_has_space = mt7915_woe_op_tx_has_space,
	.tx_add_buf = mt7915_woe_op_tx_add_buf,
	.tx_kick = mt7915_woe_op_tx_kick,
	.tx_cleanup = mt7915_woe_op_tx_cleanup,
	.rx_fill = mt7915_woe_op_rx_fill,
	.rx_process = mt7915_woe_op_rx_process,
	.rx_cleanup = mt7915_woe_op_rx_cleanup,
	.rx_poll_complete = mt7915_woe_op_rx_poll_complete,
};

void mt7915_zte_woe_watchdog(struct mt7915_phy *phy)
{
	struct mt7915_dev *dev;
	struct mt7915_zte_woe_ctx *ctx;
	struct mt7915_woe_band *b;
	u32 band;

	if (!phy || !phy->dev || !phy->mt76)
		return;
	dev = phy->dev;
	ctx = dev->mt76.woe;
	if (!ctx || !READ_ONCE(ctx->active) || READ_ONCE(ctx->ser_in_progress))
		return;
	band = phy->mt76->band_idx;
	if (band >= ZTE_WOE_MAX_PORTS)
		return;
	b = &ctx->bands[band];
	if (!b->configured || !READ_ONCE(b->enabled) || !b->slab_ready ||
	    !b->rx_q || b->rx_q->ndesc <= 1)
		return;
	if (READ_ONCE(b->cpu_dmad_pending) ||
	    (READ_ONCE(b->rx_q->queued) < (b->rx_q->ndesc >> 2) &&
	     zte_woe_rx_slab_avail(band) > 0))
		napi_schedule(&dev->mt76.napi[b->rx_qid]);
}

bool mt7915_zte_woe_is_active(struct mt7915_dev *dev)
{
	struct mt7915_zte_woe_ctx *ctx;

	if (!dev)
		return false;
	ctx = dev->mt76.woe;
	return ctx && READ_ONCE(ctx->active);
}

void mt7915_zte_woe_cfg_delay_int(struct mt7915_dev *dev, u32 hif1_ofs)
{
	/*
	 * MT7916 WFDMA0 PRI_DLY_INT:
	 *  - CFG0: PRI0=R2 (TX_FREE Band0), PRI1=R3 (TX_FREE Band1 on 1-HIF)
	 *  - CFG1: PRI0=R4 (RX_DATA Band0), PRI1=R5 (RX_DATA Band1 on 1-HIF)
	 *  - PCIE1+CFG0 (2-HIF): PRI0=R3_PCI1 (TX_FREE Band1), PRI1=R5_PCI1 (RX_DATA Band1)
	 */
	mt76_wr(dev, MT_WFDMA0_PRI_DLY_INT_CFG0,
		(MT7915_ZTE_DLY_TX_FREE << 16) | MT7915_ZTE_DLY_TX_FREE);
	mt76_wr(dev, MT_WFDMA0_PRI_DLY_INT_CFG1,
		(MT7915_ZTE_DLY_RX_DATA << 16) | MT7915_ZTE_DLY_RX_DATA);
	mt76_wr(dev, MT_WFDMA0_PRI_DLY_INT_CFG2, 0);

	if (dev->hif2) {
		mt76_wr(dev, MT_WFDMA0_PRI_DLY_INT_CFG0 + hif1_ofs,
			(MT7915_ZTE_DLY_RX_DATA << 16) | MT7915_ZTE_DLY_TX_FREE);
		mt76_wr(dev, MT_WFDMA0_PRI_DLY_INT_CFG1 + hif1_ofs, 0);
		mt76_wr(dev, MT_WFDMA0_PRI_DLY_INT_CFG2 + hif1_ofs, 0);
	}
}

void mt7915_zte_woe_init(struct mt7915_dev *dev)
{
	struct mt76_dev *mdev = &dev->mt76;
	struct mt7915_zte_woe_ctx *ctx;
	u32 num_bands, i;

	if (!zte_woe_en || !is_mt7916(mdev) || !zte_woe_available())
		return;
	if (!dev_is_pci(mdev->dev))
		return;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return;

	ctx->pcpu_free = alloc_percpu(struct mt7915_zte_woe_free_batch);
	if (!ctx->pcpu_free) {
		kfree(ctx);
		return;
	}

	ctx->dev = dev;
	spin_lock_init(&ctx->rx_rate_lock);
	ctx->bar0_pa = pci_resource_start(to_pci_dev(mdev->dev), 0);
	mdev->mmio.phy_addr = ctx->bar0_pa;

	num_bands = dev->dbdc_support ? ZTE_WOE_MAX_PORTS : 1U;
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		b->parent = ctx;
		b->woe_id = i;
		b->rx_qid = i ? MT_RXQ_BAND1 : MT_RXQ_MAIN;
		spin_lock_init(&b->cpu_tx_lock);
		spin_lock_init(&b->sg_lock);
		skb_queue_head_init(&b->punt_q);

		if (i >= num_bands || !woe_init_all(i, 0x7916U, 0U))
			continue;
		if (zte_woe_get_ring_info(i, &b->info))
			continue;

		ctx->is_zx279132 = b->info.is_zx279132;
		b->token_start = b->info.token_start;
		b->token_end = b->info.token_start + b->info.token_count - 1U;
		if (zte_woe_register_wifi_ops(i, &mt7915_zte_woe_hw_ops, b))
			continue;
		b->configured = true;
	}

	if (!ctx->bands[0].configured && !ctx->bands[1].configured) {
		free_percpu(ctx->pcpu_free);
		kfree(ctx);
		return;
	}

	if (!zte_wifi_register_rx_trap_cb(mt7915_woe_rx_trap_cb, ctx))
		ctx->trap_cb_registered = true;
	if (!zte_woe_tm_red_relax(true))
		ctx->red_relaxed = true;
	if (!zte_woe_reorder_init(true, ZTE_WOE_REORDER_DEFAULT_BAIDS))
		ctx->reorder_ready = true;

	/* Reserve CPU tokens [0..1023]; WOE owns Band0 [1024..3071] + Band1 [4096..8191] */
	mdev->token_start = 0;
	mdev->token_size = 1024;
	WRITE_ONCE(ctx->active, true);
	mdev->woe = ctx;
	mdev->woe_ops = &mt7915_mt76_woe_ops;

	dev_info(mdev->dev,
		 "mt7915e ZTE WOE 0-CPU offload armed (bar0=%pa, hif2=%u, band0=%u[%u..%u], band1=%u[%u..%u], reorder=%u)\n",
		 &ctx->bar0_pa, !!dev->hif2,
		 ctx->bands[0].configured, ctx->bands[0].token_start,
		 ctx->bands[0].token_end,
		 ctx->bands[1].configured, ctx->bands[1].token_start,
		 ctx->bands[1].token_end, ctx->reorder_ready);
}

static void mt7915_zte_woe_bind_band_queues(struct mt7915_zte_woe_ctx *ctx,
					    u32 band,
					    struct mt76_queue *tx_q,
					    struct mt76_queue *rx_q)
{
	struct mt76_dev *mdev = &ctx->dev->mt76;
	struct mt7915_woe_band *b = &ctx->bands[band];

	if (!b->configured)
		return;

	if (rx_q && rx_q->ndesc) {
		u32 want_slots = (b->woe_id == 0U) ? 3072U : 8192U;
		int ret;

		ret = zte_woe_rx_slab_init(b->woe_id, want_slots);
		if (ret) {
			dev_err(mdev->dev,
				"WOE%u coherent RX slab init (%u slots) failed: %d\n",
				b->woe_id, want_slots, ret);
			zte_woe_unregister_wifi_ops(b->woe_id);
			b->configured = false;
			return;
		}
		ret = zte_woe_bind_rx_ring(b->woe_id, rx_q->desc_dma,
					   rx_q->ndesc, ZTE_WOE_RX_SLAB_SLOT_SIZE);
		if (ret) {
			zte_woe_rx_slab_exit(b->woe_id);
			zte_woe_unregister_wifi_ops(b->woe_id);
			b->configured = false;
			return;
		}
		b->slab_ready = true;
		b->rx_q = rx_q;
		rx_q->flags |= MT_QFLAG_ZTE_WOE_RX;
		b->rx_ring_wr = 0;
	}

	if (tx_q) {
		b->tx_q = tx_q;
		tx_q->flags |= MT_QFLAG_ZTE_WOE_TX;
		mt7915_woe_op_tx_sync_idx(mdev, tx_q);

		if (ctx->bar0_pa && !upper_32_bits(ctx->bar0_pa) && tx_q->regs) {
			u32 reg_off = (u32)((u8 __iomem *)tx_q->regs -
					    (u8 __iomem *)mdev->mmio.regs);
			u32 cidx_pa = lower_32_bits(ctx->bar0_pa) + reg_off +
				      offsetof(struct mt76_queue_regs, cpu_idx);

			zte_woe_set_tx_wr_ptr_addr(b->woe_id, cidx_pa);
		}
	}
}

void mt7915_zte_woe_attach_queues(struct mt7915_dev *dev,
				  struct mt7915_phy *phy2)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;

	if (!ctx || !READ_ONCE(ctx->active))
		return;

	mt7915_zte_woe_bind_band_queues(ctx, 0,
					dev->mphy.q_tx[0],
					&dev->mt76.q_rx[MT_RXQ_MAIN]);
	if (phy2)
		mt7915_zte_woe_bind_band_queues(ctx, 1,
						phy2->mt76->q_tx[0],
						&dev->mt76.q_rx[MT_RXQ_BAND1]);
}

void mt7915_zte_woe_enable(struct mt7915_dev *dev)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;
	u32 i;

	if (!ctx || !READ_ONCE(ctx->active))
		return;

	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		if (!b->configured || !b->slab_ready || !b->tx_q || !b->rx_q)
			continue;
		if (!woe_enable(i, 1U))
			WRITE_ONCE(b->enabled, true);
	}
}

void mt7915_zte_woe_exit(struct mt7915_dev *dev)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;
	u32 i;

	if (!ctx)
		return;

	WRITE_ONCE(ctx->active, false);
	WRITE_ONCE(dev->mt76.woe, NULL);
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		if (!b->configured)
			continue;
		WRITE_ONCE(b->enabled, false);
		woe_enable(i, 0U);
		zte_woe_unregister_wifi_ops(i);
	}

	if (ctx->trap_cb_registered) {
		zte_wifi_unregister_rx_trap_cb();
		ctx->trap_cb_registered = false;
	}

	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		mt7915_woe_band_sg_reset(b);
		skb_queue_purge(&b->punt_q);
		if (b->tx_q)
			b->tx_q->flags &= ~MT_QFLAG_ZTE_WOE_TX;
		if (b->rx_q)
			b->rx_q->flags &= ~MT_QFLAG_ZTE_WOE_RX;
		if (b->slab_ready) {
			zte_woe_rx_slab_exit(i);
			b->slab_ready = false;
		}
		b->configured = false;
	}

	if (ctx->reorder_ready) {
		zte_woe_reorder_init(false, 0U);
		ctx->reorder_ready = false;
	}
	if (ctx->red_relaxed) {
		zte_woe_tm_red_relax(false);
		ctx->red_relaxed = false;
	}

	dev->mt76.woe_ops = NULL;
	dev->mt76.woe = NULL;
	free_percpu(ctx->pcpu_free);
	kfree(ctx);
}

bool mt7915_zte_woe_tx_free_collect(struct mt7915_dev *dev, u16 token_id)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;
	struct mt7915_zte_woe_free_batch *batch;
	u32 i;

	if (!ctx || !READ_ONCE(ctx->active) || !ctx->pcpu_free)
		return false;

	local_bh_disable();
	batch = this_cpu_ptr(ctx->pcpu_free);
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		if (!b->configured)
			continue;
		if (token_id >= b->token_start && token_id <= b->token_end) {
			if (unlikely(batch->count[i] >= MT7915_ZTE_WOE_BATCH_MAX)) {
				zte_woe_tx_free_batch(i, batch->tokens[i],
						      MT7915_ZTE_WOE_BATCH_MAX, 1U);
				batch->count[i] = 0;
			}
			batch->tokens[i][batch->count[i]++] = token_id;
			batch->need_sync[i] = true;
			if (batch->count[i] >= MT7915_ZTE_WOE_BATCH_MAX) {
				/* Defer PCIe DMA_IDX read to rx_poll_complete */
				zte_woe_tx_free_batch(i, batch->tokens[i],
						      batch->count[i], 1U);
				batch->count[i] = 0;
			}
			local_bh_enable();
			return true;
		}
	}

	if (token_id < (u16)dev->mt76.token_size) {
		for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
			if (ctx->bands[i].configured)
				batch->need_sync[i] = true;
		}
	}
	local_bh_enable();
	return false;
}

void mt7915_zte_woe_check_tx_ba(struct mt7915_dev *dev,
				struct mt76_wcid *wcid, u8 tid)
{
	struct mt7915_zte_woe_ctx *ctx;
	struct ieee80211_sta *sta;
	unsigned long now, next;
	u16 idx;

	if (!dev || !wcid || !wcid->sta || wcid->sta_disabled || tid >= 6U)
		return;
	ctx = dev->mt76.woe;
	idx = wcid->idx;
	if (!ctx || !READ_ONCE(ctx->active) || idx >= MT7916_WTBL_SIZE)
		return;
	if (test_bit(tid, &wcid->ampdu_state))
		return;

	sta = wcid_to_sta(wcid);
	if (!sta ||
	    !(sta->deflink.ht_cap.ht_supported || sta->deflink.he_cap.has_he))
		return;

	now = jiffies;
	next = READ_ONCE(ctx->ba_start_next[idx]);
	if (next && time_before(now, next))
		return;

	WRITE_ONCE(ctx->ba_start_next[idx],
		   (now + MT7915_ZTE_WOE_BA_START_JIFFIES) ?: 1UL);
	rcu_read_lock();
	if (!test_and_set_bit(tid, &wcid->ampdu_state)) {
		if (ieee80211_start_tx_ba_session(sta, tid, 0))
			clear_bit(tid, &wcid->ampdu_state);
	}
	rcu_read_unlock();
}

void mt7915_zte_woe_tx_free_sta(struct mt7915_dev *dev,
				struct ieee80211_sta *sta,
				struct mt76_wcid *wcid, u32 pkts)
{
	struct mt7915_zte_woe_ctx *ctx;
	unsigned long now, next;
	u16 idx;
	u8 tid;

	if (!dev || !sta || !wcid || !pkts)
		return;
	wcid->stats.tx_packets += pkts;
	if (!wcid->sta || wcid->sta_disabled)
		return;

	ctx = dev->mt76.woe;
	idx = wcid->idx;
	if (!ctx || !READ_ONCE(ctx->active) || idx >= MT7916_WTBL_SIZE)
		return;

	now = jiffies;
	next = READ_ONCE(ctx->ba_keepalive_next[idx]);
	if (!next || time_after_eq(now, next)) {
		struct ieee80211_tx_info info = {
			.flags = IEEE80211_TX_STAT_ACK,
		};
		struct ieee80211_tx_status status = {
			.sta = sta,
			.info = &info,
		};
		struct ieee80211_hw *hw =
			mt76_phy_hw(&dev->mt76, wcid->phy_idx);

		WRITE_ONCE(ctx->ba_keepalive_next[idx],
			   (now + MT7915_ZTE_WOE_BA_KEEPALIVE_JIFFIES) ?: 1UL);
		info.status.rates[0].idx = -1;
		rcu_read_lock();
		if (READ_ONCE(wcid->ampdu_state)) {
			for (tid = 0; tid < 8U; tid++) {
				if (test_bit(tid, &wcid->ampdu_state))
					ieee80211_refresh_tx_agg_session_timer(
						sta, tid);
			}
		}
		/*
		 * Refresh mac80211 sta->deflink.status_stats.last_ack (zero skb
		 * alloc) so bidirectional 0-CPU WOE + D-21 offload never lets
		 * sinfo->inactive_time climb to ~5s and trigger periodic
		 * hostapd NullFunc probes over high-priority CPU_DMAD.
		 */
		if (hw) {
			spin_lock_bh(&dev->mt76.rx_lock);
			ieee80211_tx_status_ext(hw, &status);
			spin_unlock_bh(&dev->mt76.rx_lock);
		}
		rcu_read_unlock();
	}

	if (!test_bit(0, &wcid->ampdu_state))
		mt7915_zte_woe_check_tx_ba(dev, wcid, 0);
}

void mt7915_zte_woe_refresh_sta_active(struct mt7915_phy *phy,
				       struct ieee80211_sta *sta,
				       struct mt76_wcid *wcid)
{
	struct mt7915_dev *dev;
	struct mt7915_zte_woe_ctx *ctx;
	unsigned long now, next;
	u16 idx;

	if (!phy || !phy->dev || !sta || !wcid ||
	    !wcid->sta || wcid->sta_disabled)
		return;

	dev = phy->dev;
	ctx = dev->mt76.woe;
	idx = wcid->idx;
	if (!ctx || !READ_ONCE(ctx->active) || idx >= MT7916_WTBL_SIZE)
		return;

	now = jiffies;
	next = READ_ONCE(ctx->sta_active_next[idx]);
	if (next && time_before(now, next))
		return;
	WRITE_ONCE(ctx->sta_active_next[idx], (now + HZ) ?: 1UL);

	if (!zte_wifi_sta_is_hw_active(sta->addr, 90UL * HZ))
		return;

	{
		struct ieee80211_tx_info info = {
			.flags = IEEE80211_TX_STAT_ACK,
		};
		struct ieee80211_tx_status status = {
			.sta = sta,
			.info = &info,
		};
		struct ieee80211_hw *hw = phy->mt76->hw;

		info.status.rates[0].idx = -1;
		if (hw) {
			spin_lock_bh(&dev->mt76.rx_lock);
			ieee80211_tx_status_ext(hw, &status);
			spin_unlock_bh(&dev->mt76.rx_lock);
		}
	}
}

bool mt7915_zte_woe_should_poll_sta(struct mt7915_dev *dev, u16 wcid)
{
	struct mt7915_zte_woe_ctx *ctx;
	unsigned long now, next;

	if (!dev)
		return true;
	ctx = dev->mt76.woe;
	if (!ctx || !READ_ONCE(ctx->active) || wcid >= MT7916_WTBL_SIZE)
		return true;

	now = jiffies;
	next = READ_ONCE(ctx->sta_poll_next[wcid]);
	if (!next || time_after_eq(now, next)) {
		WRITE_ONCE(ctx->sta_poll_next[wcid],
			   (now + MT7915_ZTE_WOE_STA_POLL_JIFFIES) ?: 1UL);
		return true;
	}
	return false;
}

bool mt7915_zte_woe_rx_rate_cached(struct mt7915_dev *dev, u16 wcid,
				   struct rate_info *rate, bool store)
{
	struct mt7915_zte_woe_ctx *ctx;
	unsigned long flags, now, exp;
	bool hit = false;

	if (!dev || !rate || wcid >= MT7916_WTBL_SIZE)
		return false;
	ctx = dev->mt76.woe;
	if (!ctx || !READ_ONCE(ctx->active))
		return false;

	now = jiffies;
	spin_lock_irqsave(&ctx->rx_rate_lock, flags);
	if (store) {
		ctx->rx_rate_cache[wcid] = *rate;
		WRITE_ONCE(ctx->rx_rate_next[wcid],
			   (now + MT7915_ZTE_WOE_RX_RATE_JIFFIES) ?: 1UL);
		hit = true;
	} else {
		exp = READ_ONCE(ctx->rx_rate_next[wcid]);
		if (exp && time_before(now, exp)) {
			*rate = ctx->rx_rate_cache[wcid];
			hit = true;
		}
	}
	spin_unlock_irqrestore(&ctx->rx_rate_lock, flags);
	return hit;
}

/* mac80211 VIF / STA / BA control-plane hooks */
static struct net_device *mt7915_woe_vif_ndev(struct ieee80211_vif *vif)
{
	struct wireless_dev *wdev;

	if (!vif)
		return NULL;
	wdev = ieee80211_vif_to_wdev(vif);
	return wdev ? wdev->netdev : NULL;
}

void mt7915_zte_woe_vif_update(struct mt7915_dev *dev,
			       struct ieee80211_vif *vif,
			       u8 bss_idx, u8 band_idx,
			       const u8 *bssid, bool valid)
{
	struct net_device *ndev = mt7915_woe_vif_ndev(vif);
	int vport;

	if (!dev || !mt7915_zte_woe_is_active(dev) || !ndev)
		return;
	vport = zte_wifi_vport_register(ndev, bss_idx, band_idx);
	if (dev->mt76.woe && vport >= 16)
		zte_wltbl_bssid_update((u8)vport, bssid ? bssid : vif->addr,
				       band_idx, valid);
}

void mt7915_zte_woe_vif_remove(struct mt7915_dev *dev,
			       struct ieee80211_vif *vif, u8 band_idx)
{
	struct net_device *ndev = mt7915_woe_vif_ndev(vif);
	int vport;

	if (!dev || !mt7915_zte_woe_is_active(dev) || !ndev)
		return;
	if (dev->mt76.woe) {
		vport = zte_wifi_get_vport(ndev);
		if (vport >= 16)
			zte_wltbl_bssid_update((u8)vport, vif->addr, band_idx,
					       false);
	}
	zte_wifi_vport_unregister(ndev);
}

void mt7915_zte_woe_sta_update(struct mt7915_dev *dev,
			       struct ieee80211_vif *vif,
			       u16 wcid, const u8 *addr, bool valid)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;
	struct net_device *ndev = mt7915_woe_vif_ndev(vif);
	int vport;

	if (!ctx || !ndev)
		return;
	if (wcid < MT7916_WTBL_SIZE) {
		WRITE_ONCE(ctx->sta_poll_next[wcid], 0UL);
		WRITE_ONCE(ctx->rx_rate_next[wcid], 0UL);
		WRITE_ONCE(ctx->ba_keepalive_next[wcid], 0UL);
		WRITE_ONCE(ctx->ba_start_next[wcid], 0UL);
	}
	vport = zte_wifi_get_vport(ndev);
	if (vport >= 16)
		zte_wltbl_sta_update(wcid, (u8)vport, addr, valid);
}

void mt7915_zte_woe_ba_start(struct mt7915_dev *dev,
			     struct ieee80211_vif *vif,
			     u16 wcid, u8 tid, u16 buf_size, u16 ssn)
{
	struct net_device *ndev = mt7915_woe_vif_ndev(vif);
	int vport;

	if (!dev->mt76.woe || !ndev)
		return;
	vport = zte_wifi_get_vport(ndev);
	if (vport >= 16)
		zte_woe_ba_alloc_and_setup(wcid, (u8)vport, tid, buf_size,
					   ssn, 0xb1U);
}

void mt7915_zte_woe_ba_stop(struct mt7915_dev *dev,
			    struct ieee80211_vif *vif,
			    u16 wcid, u8 tid)
{
	struct net_device *ndev = mt7915_woe_vif_ndev(vif);
	int vport;

	if (!dev->mt76.woe || !ndev)
		return;
	vport = zte_wifi_get_vport(ndev);
	if (vport >= 16)
		zte_woe_ba_delete(wcid, (u8)vport, tid);
}

void mt7915_zte_woe_ba_bar(struct mt7915_dev *dev,
			   struct mt7915_sta *msta,
			   u16 wcid, u8 tid, u16 ssn)
{
	struct ieee80211_vif *vif;
	struct net_device *ndev;
	int vport;

	if (!dev->mt76.woe || !msta || !msta->vif)
		return;
	vif = container_of((void *)msta->vif, struct ieee80211_vif, drv_priv);
	ndev = mt7915_woe_vif_ndev(vif);
	if (!ndev)
		return;
	vport = zte_wifi_get_vport(ndev);
	if (vport >= 16)
		zte_woe_ba_bar_ssn_update(wcid, (u8)vport, tid, ssn);
}

/* SER L0/L1 recovery hooks with bounded HW idle readiness poll */
void mt7915_zte_woe_ser_enter(struct mt7915_dev *dev)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;
	u32 i;

	if (!ctx || !READ_ONCE(ctx->active))
		return;
	WRITE_ONCE(ctx->ser_in_progress, true);
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		u32 loop;

		if (!ctx->bands[i].configured)
			continue;
		WRITE_ONCE(ctx->bands[i].enabled, false);
		woe_set_ser_mode(i, 1U);
		for (loop = 0; loop < MT7915_ZTE_WOE_SER_READY_LOOPS; loop++) {
			if (woe_get_ser_tx_ready(i) && woe_get_ser_rx_ready(i))
				break;
			udelay(100);
		}
		if (loop == MT7915_ZTE_WOE_SER_READY_LOOPS)
			dev_warn(dev->mt76.dev,
				 "mt7915-woe: SER idle timeout on WOE%u (tx=%u rx=%u)\n",
				 i, woe_get_ser_tx_ready(i), woe_get_ser_rx_ready(i));
	}
}

void mt7915_zte_woe_ser_reset(struct mt7915_dev *dev)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;
	int cpu;
	u32 i;

	if (!ctx || !READ_ONCE(ctx->active))
		return;
	if (ctx->pcpu_free) {
		for_each_possible_cpu(cpu)
			memset(per_cpu_ptr(ctx->pcpu_free, cpu), 0,
			       sizeof(struct mt7915_zte_woe_free_batch));
	}
	memset(ctx->sta_poll_next, 0, sizeof(ctx->sta_poll_next));
	memset(ctx->rx_rate_next, 0, sizeof(ctx->rx_rate_next));
	memset(ctx->ba_keepalive_next, 0, sizeof(ctx->ba_keepalive_next));
	memset(ctx->ba_start_next, 0, sizeof(ctx->ba_start_next));
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		if (!b->configured)
			continue;
		mt7915_woe_band_sg_reset(b);
		skb_queue_purge(&b->punt_q);
		zte_woe_rx_slab_poll_recycle(i);
		woe_ser_reset_tx(i);
		woe_ser_reset_rx(i);
		if (b->slab_ready)
			zte_woe_rx_slab_reset(i);
		b->rx_ring_wr = 0;
		b->cpu_dmad_pending = false;
		if (b->rx_q && b->rx_q->ndesc)
			zte_woe_bind_rx_ring(i, b->rx_q->desc_dma,
					     b->rx_q->ndesc,
					     ZTE_WOE_RX_SLAB_SLOT_SIZE);
	}
}

void mt7915_zte_woe_ser_exit(struct mt7915_dev *dev)
{
	struct mt7915_zte_woe_ctx *ctx = dev->mt76.woe;
	struct mt76_dev *mdev = &dev->mt76;
	u32 i;

	if (!ctx || !READ_ONCE(ctx->active))
		return;
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		if (!b->configured)
			continue;
		if (ctx->bar0_pa && !upper_32_bits(ctx->bar0_pa) &&
		    b->tx_q && b->tx_q->regs) {
			u32 reg_off = (u32)((u8 __iomem *)b->tx_q->regs -
					    (u8 __iomem *)mdev->mmio.regs);
			u32 cidx_pa = lower_32_bits(ctx->bar0_pa) + reg_off +
				      offsetof(struct mt76_queue_regs, cpu_idx);

			zte_woe_set_tx_wr_ptr_addr(b->woe_id, cidx_pa);
		}
		if (b->tx_q)
			mt7915_woe_op_tx_sync_idx(mdev, b->tx_q);
		woe_set_ser_mode(i, 0U);
	}
	WRITE_ONCE(ctx->ser_in_progress, false);
	mt7915_zte_woe_enable(dev);
	for (i = 0; i < ZTE_WOE_MAX_PORTS; i++) {
		struct mt7915_woe_band *b = &ctx->bands[i];

		if (b->configured && b->rx_q)
			woe_update_rx_rd_index(b->woe_id, b->woe_id ? 2U : 0U,
					       0U);
	}
}
