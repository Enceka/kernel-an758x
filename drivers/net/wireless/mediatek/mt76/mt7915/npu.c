// SPDX-License-Identifier: GPL-2.0-only
/* Airoha legacy NPU receive transport for PCIe MT7915/MT7916 radios. */
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/if_vlan.h>
#include <linux/mm.h>
#include <linux/netfilter/x_tables.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/seq_file.h>
#include <linux/pci.h>
#include <linux/regmap.h>
#include <linux/sizes.h>
#include <linux/slab.h>

#include "mt7915.h"
#include "mac.h"

#if IS_REACHABLE(CONFIG_NET_AIROHA) && IS_REACHABLE(CONFIG_NET_AIROHA_NPU)
#define MT7915_NPU_DESC_NUM	512
#define MT7915_NPU_BUF_SIZE	4096
#define MT7915_NPU_RX_DONE	NPU_RX_DMA_DESC_DONE_MASK
#define MT7915_NPU_RX_LAST	NPU_RX_DMA_DESC_LAST_MASK
#define MT7915_NPU_RX_PART	GENMASK(28, 26)
#define MT7915_NPU_RX_PARTS	GENMASK(31, 29)
#define MT7915_NPU_STA_MAX	AIROHA_NPU_MT7916_STA_MAX
#define MT7916_NPU_98K_DRIVER_MODEL	2

/* NPU host receive descriptor, 24 bytes on the wire. */
struct mt7915_npu_queue {
	struct mt7915_dev *dev;
	struct napi_struct napi;
	struct airoha_npu_rx_dma_desc *desc;
	dma_addr_t desc_dma;
	struct airoha_npu_rx_page *pages;
	struct sk_buff *partial;
	u32 regs;
	u32 radio_regs;
	u32 radio_desc;
	u16 head;
	u16 total;
	u8 part;
	u8 band;
	int irq;
	bool napi_added;
	bool irq_added;
	bool napi_enabled;
	atomic64_t interrupts;
	atomic64_t descriptors;
	atomic64_t packets;
	/* Host-adaptor RX diagnostics. Counters are cumulative and lockless. */
	atomic64_t napi_polls;
	atomic64_t napi_budget_full;
	atomic64_t napi_max_batch;
	atomic64_t invalid_desc;
	atomic64_t alloc_fail;
	atomic64_t short_frame;
	atomic64_t reassembled;
};

struct mt7915_npu {
	struct airoha_npu *npu;
	struct airoha_ppe_dev *ppe;
	struct net_device *napi_dev;
	struct mt7915_npu_queue q[2];
	spinlock_t retry_lock; /* Serialize both PHYs with NPU stop/restart. */
	bool published;
	bool started;
	bool direct;
	bool fast_pipeline;
	u8 band_mask;
	u8 port;
	u8 model;
	u8 last_crsn;
	atomic64_t ppe_learn;
	atomic64_t ppe_reason[32];
	atomic64_t ppe_watch_reason[32];
	u32 ppe_watch_hash;
};

/* Both rings bypass zero and odd generations. Never wrap into old history. */
static void mt7915_retry_epoch(struct mt7915_npu *priv, u16 idx, bool enable)
{
	u16 __iomem *word = &priv->npu->mt7916_retry->generation[idx];
	u16 old;

	lockdep_assert_held(&priv->retry_lock);
	old = readw(word);
	if (old == U16_MAX || enable == (old && !(old & 1)))
		return;

	writew(old ? old + 1 : 2, word);
	readw(word); /* Flush before changing the key or recycling the WCID. */
}

static void mt7915_retry_sync(struct mt7915_dev *dev, struct mt7915_sta *msta)
{
	struct mt7915_npu *priv = dev->npu;
	struct mt76_wcid *owner;
	u16 idx = msta->wcid.idx;

	lockdep_assert_held(&priv->retry_lock);
	if (!priv->npu->mt7916_retry || !idx || idx > MT7915_NPU_STA_MAX)
		return;

	/* Add precedes WCID publication and removal follows RCU unlink. */
	owner = rcu_access_pointer(dev->mt76.wcid[idx]);
	if (owner && owner != &msta->wcid)
		return;

	mt7915_retry_epoch(priv, idx, priv->started && owner &&
			   READ_ONCE(msta->npu_authorized) && msta->npu_retry_key);
}

void mt7915_npu_retry_key(struct mt7915_dev *dev, struct mt7915_sta *msta,
			  bool installed)
{
	struct mt7915_npu *priv = dev->npu;

	if (!priv || !priv->npu->mt7916_retry)
		return;

	spin_lock_bh(&priv->retry_lock);
	msta->npu_retry_key = installed;
	mt7915_retry_sync(dev, msta);
	spin_unlock_bh(&priv->retry_lock);
}

void mt7915_npu_sta_auth(struct mt7915_dev *dev, struct mt7915_sta *msta,
			 bool authorized)
{
	struct mt7915_npu *priv = dev->npu;

	spin_lock_bh(&priv->retry_lock);
	WRITE_ONCE(msta->npu_authorized, authorized);
	mt7915_retry_sync(dev, msta);
	spin_unlock_bh(&priv->retry_lock);
}

static void mt7915_npu_set_started(struct mt7915_dev *dev, bool started)
{
	struct mt7915_npu *priv = dev->npu;
	int i;

	guard(spinlock_bh)(&priv->retry_lock);
	WRITE_ONCE(priv->started, started);
	if (!priv->npu->mt7916_retry)
		return;

	if (!started) {
		for (i = 1; i <= MT7915_NPU_STA_MAX; i++)
			mt7915_retry_epoch(priv, i, false);
		return;
	}

	/* A full reset discards WCIDs after the rings restart. Only a DMA
	 * restart retains the stations and their installed keys.
	 */
	rcu_read_lock();
	for (i = 1; i <= MT7915_NPU_STA_MAX; i++) {
		struct mt76_wcid *wcid;
		struct mt7915_sta *msta;

		wcid = rcu_dereference(dev->mt76.wcid[i]);
		if (!wcid || !wcid->sta)
			continue;
		msta = container_of(wcid, struct mt7915_sta, wcid);
		if (dev->recovery.hw_full_reset)
			msta->npu_retry_key = false;
		mt7915_retry_sync(dev, msta);
	}
	rcu_read_unlock();
}

static bool npu_enable;
module_param(npu_enable, bool, 0644);
MODULE_PARM_DESC(npu_enable,
		 "Enable the Airoha NPU Wi-Fi RX offload path (default: 0)");

static bool mt7915_npu_is_eapol(const struct sk_buff *skb)
{
	u16 proto;
	unsigned int offset = offsetof(struct ethhdr, h_proto);
	int i;

	if (skb->len < ETH_HLEN)
		return false;

	proto = get_unaligned_be16(skb->data + offset);
	for (i = 0; i < 2; i++) {
		if (proto == ETH_P_PAE)
			return true;
		if (proto != ETH_P_8021Q && proto != ETH_P_8021AD)
			return false;
		offset += VLAN_HLEN;
		if (skb->len < offset + sizeof(proto))
			return false;
		proto = get_unaligned_be16(skb->data + offset);
	}

	return proto == ETH_P_PAE;
}

static bool npu_fast_flag = true;
module_param(npu_fast_flag, bool, 0644);
MODULE_PARM_DESC(npu_fast_flag,
		 "Enable 98K NPU 5GHz dual-core fast pipeline (default: 1)");

static int mt7915_npu_send_data(struct mt7915_dev *dev, unsigned int band,
			       enum airoha_npu_wlan_set_cmd cmd,
			       void *data, size_t len)
{
	if (band >= ARRAY_SIZE(dev->npu->q) ||
	    !(dev->npu->band_mask & BIT(band)))
		return -EINVAL;

	return airoha_npu_wlan_send_msg(dev->npu->npu,
				      dev->npu->q[band].band, cmd,
				      data, len, GFP_KERNEL);
}

static int mt7915_npu_send(struct mt7915_dev *dev, unsigned int band,
			   enum airoha_npu_wlan_set_cmd cmd, u32 val,
			   gfp_t gfp)
{
	if (band >= ARRAY_SIZE(dev->npu->q) ||
	    !(dev->npu->band_mask & BIT(band)))
		return -EINVAL;
	return airoha_npu_wlan_send_msg(dev->npu->npu,
				      dev->npu->q[band].band, cmd,
				      &val, sizeof(val), gfp);
}

static void mt7915_npu_drop_partial(struct mt7915_npu_queue *q)
{
	dev_kfree_skb_any(q->partial);
	q->partial = NULL;
	q->part = 0;
	q->total = 0;
}

/* Normal packets may be interleaved between the fragments of a large packet. */
static struct sk_buff *mt7915_npu_rx(struct mt7915_npu_queue *q, u32 ctrl,
				      u32 info, void *data)
{
	unsigned int len = FIELD_GET(NPU_RX_DMA_DESC_LEN_MASK, ctrl);
	unsigned int cur = FIELD_GET(NPU_RX_DMA_DESC_CUR_LEN_MASK, ctrl);
	unsigned int part = FIELD_GET(MT7915_NPU_RX_PART, info);
	unsigned int parts = FIELD_GET(MT7915_NPU_RX_PARTS, info);
	struct sk_buff *skb;

	if (!cur || cur > MT7915_NPU_BUF_SIZE || cur > len)
		goto invalid;

	if (cur == len) {
		skb = napi_alloc_skb(&q->napi, len);
		if (skb)
			skb_put_data(skb, data, len);
		else
			atomic64_inc(&q->alloc_fail);
		return skb;
	}

	if (part == 1) {
		mt7915_npu_drop_partial(q);
		q->partial = napi_alloc_skb(&q->napi, len);
		if (!q->partial)
			atomic64_inc(&q->alloc_fail);
		q->total = len;
	}

	if (!q->partial || part != q->part + 1U || q->total != len ||
	    cur > len - q->partial->len || cur > skb_tailroom(q->partial))
		goto invalid;

	skb_put_data(q->partial, data, cur);
	q->part = part;
	if (!(ctrl & MT7915_NPU_RX_LAST))
		return NULL;

	if (q->partial->len != len || part != parts)
		goto invalid;

	skb = q->partial;
	q->partial = NULL;
	q->part = 0;
	q->total = 0;
	atomic64_inc(&q->reassembled);
	return skb;

invalid:
	atomic64_inc(&q->invalid_desc);
	mt7915_npu_drop_partial(q);
	return NULL;
}

static int mt7915_npu_poll(struct napi_struct *napi, int budget)
{
	struct mt7915_npu_queue *q = container_of(napi, typeof(*q), napi);
	struct mt7915_dev *dev = q->dev;
	struct airoha_npu *npu = dev->npu->npu;
	/* Use the NPU queue IDs so mt76 skips software BA reordering. */
	enum mt76_rxq_id qid = q->band ? MT_RXQ_NPU1 : MT_RXQ_NPU0;
	int done = 0;
	s64 max;

	atomic64_inc(&q->napi_polls);
	rcu_read_lock();
	while (done < budget) {
		struct airoha_npu_rx_dma_desc *desc = &q->desc[q->head];
		struct sk_buff *skb;
		u32 ctrl = READ_ONCE(desc->ctrl);
		u32 info;

		if (!(ctrl & MT7915_NPU_RX_DONE))
			break;

		dma_rmb();
		{
			unsigned int cur = FIELD_GET(NPU_RX_DMA_DESC_CUR_LEN_MASK, ctrl);
			unsigned int sync_len = min_t(unsigned int, cur,
						      MT7915_NPU_BUF_SIZE);

			info = READ_ONCE(desc->info);
			if (sync_len)
				dma_sync_single_for_cpu(npu->dev,
							q->pages[q->head].dma,
							sync_len,
							DMA_FROM_DEVICE);
			skb = mt7915_npu_rx(q, ctrl, info,
					    page_address(q->pages[q->head].page));
			if (skb && skb->len >= MT_TXD_SIZE) {
				memset(skb->cb, 0, sizeof(skb->cb));
				atomic64_inc(&q->packets);
				mt7915_npu_receive(dev, qid, skb, info);
			} else {
				if (skb)
					atomic64_inc(&q->short_frame);
				dev_kfree_skb_any(skb);
			}

			if (sync_len)
				dma_sync_single_for_device(npu->dev,
							   q->pages[q->head].dma,
							   sync_len,
							   DMA_FROM_DEVICE);
		}
		desc->info = 0;
		desc->data = 0;
		dma_wmb();
		WRITE_ONCE(desc->ctrl, 0);
		q->head = (q->head + 1) % MT7915_NPU_DESC_NUM;
		atomic64_inc(&q->descriptors);
		done++;
	}

	if (done == budget)
		atomic64_inc(&q->napi_budget_full);
	max = atomic64_read(&q->napi_max_batch);
	while (done > max) {
		s64 prev = atomic64_cmpxchg(&q->napi_max_batch, max, done);

		if (prev == max)
			break;
		max = prev;
	}

	/* Return descriptors only after all packet bytes have been copied. */
	dma_wmb();
	regmap_write(npu->regmap, q->regs + 0xc, q->head);
	mt76_rx_poll_complete(&dev->mt76, qid, napi);
	if (done < budget && napi_complete_done(napi, done))
		airoha_npu_wlan_enable_irq(npu, q->band);
	rcu_read_unlock();

	return done;
}

static irqreturn_t mt7915_npu_irq(int irq, void *data)
{
	struct mt7915_npu_queue *q = data;
	struct airoha_npu *npu = q->dev->npu->npu;
	u32 status = airoha_npu_wlan_get_irq_status(npu, q->band);
	u32 mask = BIT(16 + q->band);

	if (!(status & mask))
		return IRQ_NONE;

	atomic64_inc(&q->interrupts);
	airoha_npu_wlan_disable_irq(npu, q->band);
	airoha_npu_wlan_set_irq_status(npu, mask);
	napi_schedule_irqoff(&q->napi);
	return IRQ_HANDLED;
}

int mt7915_npu_stop(struct mt7915_dev *dev)
{
	struct mt7915_npu *priv = dev->npu;
	int i, err = 0;

	if (!priv)
		return 0;

	mt7915_npu_set_started(dev, false);
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		struct mt7915_npu_queue *q = &priv->q[i];
		int ret;

		if (!q->dev)
			continue;
		airoha_npu_wlan_disable_irq(priv->npu, q->band);
		if (q->irq_added)
			synchronize_irq(q->irq);
		if (q->napi_enabled) {
			napi_disable(&q->napi);
			q->napi_enabled = false;
		}
		/* A poll completing concurrently with stop must leave IRQs masked. */
		airoha_npu_wlan_disable_irq(priv->npu, q->band);
		if (!priv->published)
			continue;
		ret = mt7915_npu_send(dev, i, WLAN_FUNC_SET_WAIT_IS_FORCE_TO_CPU,
				      1, GFP_KERNEL);
		if (ret && !err)
			err = ret;
	}
	/* Recovery already drained redirects before taking the device mutex. */
	if (priv->published && !READ_ONCE(dev->mt76.mmio.wed.quiescing))
		ros_flow_filter_changed(&init_net);
	priv->published = false;
	priv->direct = false;
	return err;
}

void mt7915_npu_cleanup(struct mt7915_dev *dev)
{
	struct mt7915_npu *priv = dev->npu;
	int i;

	if (!priv)
		return;
	if (mt7915_npu_stop(dev))
		dev_warn(dev->mt76.dev, "NPU stop failed\n");
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		struct mt7915_npu_queue *q = &priv->q[i];

		if (q->irq_added)
			free_irq(q->irq, q);
		if (q->napi_added)
			netif_napi_del(&q->napi);
		mt7915_npu_drop_partial(q);
	}
	if (priv->napi_dev)
		free_netdev(priv->napi_dev);
	if (priv->ppe)
		airoha_ppe_put_dev(priv->ppe);
	airoha_npu_put(priv->npu);
	dev->npu = NULL;
	kfree(priv);
}

int mt7915_npu_init(struct mt7915_dev *dev)
{
	struct device *device = dev->mt76.dev;
	struct mt7915_npu *priv;
	struct airoha_npu *npu;
	struct pci_bus *bus = to_pci_dev(device)->bus;
	struct resource res;
	int i, j, err;

	if (!npu_enable || !dev_is_pci(device) ||
	    !of_machine_is_compatible("airoha,en7581") || !is_mt7916(&dev->mt76) || !dev->dbdc_support)
		return 0;

	while (bus->parent)
		bus = bus->parent;
	if (!bus->bridge || !bus->bridge->parent)
		return -ENODEV;
	err = of_address_to_resource(bus->bridge->parent->of_node, 0, &res);
	if (err)
		return err;
	/* The two PCIe address maps use the same mailbox port numbering. */
	if (res.start != 0x1fa91000 && res.start != 0x1fa92000 &&
	    res.start != 0x1fc00000 && res.start != 0x1fc20000)
		return -EOPNOTSUPP;

	npu = airoha_npu_get(device);
	if (IS_ERR(npu))
		return PTR_ERR(npu);
	if (!npu->rx_pages) {
		airoha_npu_put(npu);
		return -EOPNOTSUPP;
	}

	priv = kzalloc(sizeof(*priv), GFP_KERNEL);
	if (!priv) {
		airoha_npu_put(npu);
		return -ENOMEM;
	}
	spin_lock_init(&priv->retry_lock);
	priv->npu = npu;
	dev->npu = priv;
	priv->ppe = airoha_ppe_get_dev(device);
	if (IS_ERR(priv->ppe)) {
		err = PTR_ERR(priv->ppe);
		priv->ppe = NULL;
		goto cleanup;
	}
	priv->model = MT7916_NPU_98K_DRIVER_MODEL;
	priv->ppe_watch_hash = 0xffff;
	priv->port = res.start == 0x1fa92000 || res.start == 0x1fc20000;
	if (dev->hif2)
		priv->port += 2;
	priv->band_mask = GENMASK(1, 0);
	priv->napi_dev = alloc_netdev_dummy(0);
	if (!priv->napi_dev) {
		err = -ENOMEM;
		goto cleanup;
	}
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		struct mt7915_npu_queue *q = &priv->q[i];

		q->dev = dev;
		q->band = i;
		q->regs = airoha_npu_wlan_get_queue_addr(npu, i, false);
		q->irq = npu->irqs[i];
		q->desc = npu->hostadpt_desc + i * AIROHA_NPU_HOSTADPT_RING_BYTES;
		q->desc_dma = npu->hostadpt_desc_dma + i * AIROHA_NPU_HOSTADPT_RING_BYTES;
		q->pages = npu->rx_pages + i * MT7915_NPU_DESC_NUM;
		airoha_npu_wlan_disable_irq(npu, i);
		for (j = 0; j < MT7915_NPU_DESC_NUM; j++)
			q->desc[j].addr = lower_32_bits(q->pages[j].dma);

		netif_napi_add(priv->napi_dev, &q->napi, mt7915_npu_poll);
		q->napi_added = true;
		err = request_irq(q->irq, mt7915_npu_irq, IRQF_SHARED,
				  "mt7915-npu-rx", q);
		if (err)
			goto cleanup;
		q->irq_added = true;
	}

	err = airoha_npu_wlan_init_reserved_memory(npu);
	if (err)
		goto cleanup;
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		err = mt7915_npu_send(dev, i, WLAN_FUNC_SET_WAIT_PCIE_PORT_TYPE,
				      priv->port, GFP_KERNEL);
		if (err)
			goto cleanup;
		err = mt7915_npu_send(dev, i, WLAN_FUNC_SET_WAIT_DRIVER_MODEL,
				      priv->model, GFP_KERNEL);
		if (err)
			goto cleanup;
	}
	err = mt7915_npu_send(dev, 0, WLAN_FUNC_SET_WAIT_FAST_FLAG,
			      npu_fast_flag, GFP_KERNEL);
	if (err)
		goto cleanup;
	priv->fast_pipeline = npu_fast_flag;
	dev_info(device, "98K NPU RX: port %u model %u fast_pipeline=%u\n",
		 priv->port, priv->model, priv->fast_pipeline);
	return 0;

cleanup:
	mt7915_npu_cleanup(dev);
	return err;
}

int mt7915_npu_rx_ring(struct mt7915_dev *dev, enum mt76_rxq_id qid,
			unsigned int count, u32 regs)
{
	struct mt7915_npu_queue *q;
	unsigned int band = qid == MT_RXQ_BAND1;
	struct pci_dev *pdev = to_pci_dev(dev->mt76.dev);
	phys_addr_t pcie_addr = pci_resource_start(pdev, 0) + regs;
	u32 desc;
	int err;

	if (band == 1 && dev->hif2) {
		struct pci_dev *hif2_pdev = to_pci_dev(dev->hif2->dev);

		pcie_addr = pci_resource_start(hif2_pdev, 0) + regs;
	}

	if (upper_32_bits(pcie_addr))
		return -EOVERFLOW;
	q = &dev->npu->q[band];
	if (!(dev->npu->band_mask & BIT(band)))
		return -EINVAL;
	q->radio_regs = regs;
	err = mt7915_npu_send(dev, band, WLAN_FUNC_SET_WAIT_PCIE_ADDR,
			      lower_32_bits(pcie_addr), GFP_KERNEL);
	if (err)
		return err;
	err = mt7915_npu_send(dev, band, WLAN_FUNC_SET_WAIT_DESC, count, GFP_KERNEL);
	if (err)
		return err;
	err = airoha_npu_wlan_get_msg(dev->npu->npu, q->band,
				     WLAN_FUNC_GET_WAIT_RXDESC_BASE,
				     &desc, sizeof(desc), GFP_KERNEL);
	if (err)
		return err;
	if (!desc || !IS_ALIGNED(desc, 16))
		return -EINVAL;

	q->radio_desc = desc;
	mt76_wr(dev, regs, desc);
	mt76_wr(dev, regs + 4, count);
	mt76_wr(dev, regs + 8, count - 1);
	mt76_wr(dev, regs + 0xc, 0);
	dev_info(dev->mt76.dev,
		 "NPU band%u RX ring programmed (reg=0x%08x, rxd=0x%08x, ndesc=%u)\n",
		 band, lower_32_bits(pcie_addr), desc, count);
	return 0;
}

void mt7915_npu_restore_rings(struct mt7915_dev *dev)
{
	struct mt7915_npu *priv = dev->npu;
	int i;

	if (!priv)
		return;
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		struct mt7915_npu_queue *q = &priv->q[i];

		/* WFDMA reset clears the radio side, even if host rings persist. */
		mt76_wr(dev, q->radio_regs, q->radio_desc);
		mt76_wr(dev, q->radio_regs + 4, MT7915_NPU_RX_RING_SIZE);
		mt76_wr(dev, q->radio_regs + 8, MT7915_NPU_RX_RING_SIZE - 1);
		mt76_wr(dev, q->radio_regs + 0xc, 0);
	}
}

int mt7915_npu_start(struct mt7915_dev *dev)
{
	struct mt7915_npu *priv = dev->npu;
	int i, j, err;

	if (!priv)
		return 0;
	if (READ_ONCE(priv->started))
		return 0;

	mt7915_npu_set_started(dev, false);
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		struct mt7915_npu_queue *q = &priv->q[i];
		u32 producer = 0;

		if (!(priv->band_mask & BIT(i)))
			continue;
		if (!q->radio_desc)
			return -EINVAL;

		regmap_read(priv->npu->regmap, q->regs + 8, &producer);
		q->head = producer % MT7915_NPU_DESC_NUM;
		mt7915_npu_drop_partial(q);
		for (j = 0; j < MT7915_NPU_DESC_NUM; j++) {
			q->desc[j].ctrl = 0;
			q->desc[j].info = 0;
			q->desc[j].data = 0;
		}
		{
			u32 base = 0;

			regmap_read(priv->npu->regmap, q->regs, &base);
			if (!base) {
				regmap_write(priv->npu->regmap, q->regs + 4, MT7915_NPU_DESC_NUM);
				regmap_write(priv->npu->regmap, q->regs + 8, 0);
				regmap_write(priv->npu->regmap, q->regs + 0xc, 0);
				dma_wmb();
				regmap_write(priv->npu->regmap, q->regs, lower_32_bits(q->desc_dma));
			} else {
				regmap_write(priv->npu->regmap, q->regs + 0xc, q->head);
			}
		}
	}

	/* Publish both hostadpt ring bases before sending NPU_INIT_DONE so
	 * 98K core0 exits its REG_RX_BASE(1) barrier cleanly first.
	 */
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		struct mt7915_npu_queue *q = &priv->q[i];

		if (!(priv->band_mask & BIT(i)))
			continue;
		priv->published = true;
		napi_enable(&q->napi);
		q->napi_enabled = true;
		if (priv->npu->rx_pages) {
			err = mt7915_npu_send(dev, i,
					      WLAN_FUNC_SET_WAIT_IS_FORCE_TO_CPU,
					      0, GFP_KERNEL);
			if (err) {
				mt7915_npu_stop(dev);
				return err;
			}
		}
		err = mt7915_npu_send(dev, i, WLAN_FUNC_SET_WAIT_NPU_INIT_DONE, 1, GFP_KERNEL);
		if (err) {
			mt7915_npu_stop(dev);
			return err;
		}
		airoha_npu_wlan_enable_irq(priv->npu, q->band);
	}
	priv->direct = true;
	mt7915_npu_set_started(dev, true);
	return 0;
}

int mt7915_npu_ba(struct mt7915_dev *dev, unsigned int band, u16 wcid,
		  u8 tid, u16 ssn, u16 size)
{
	u32 packed;

	if (!dev->npu)
		return 0;
	if (!wcid || wcid > MT7915_NPU_STA_MAX || tid > 7)
		return 0;
	if (size > 256)
		return -EOPNOTSUPP;

	/* BA window mailbox word:
	 * [31:20] SSN, [19:11] BA window, [10:3] WCID, [2:0] TID.
	 */
	packed = ((u32)(ssn & 0xfff) << 20) |
		 ((u32)size << 11) | ((u32)wcid << 3) | tid;

	return mt7915_npu_send_data(dev, band, WLAN_FUNC_SET_WAIT_BA_WIN_SIZE,
				    &packed, sizeof(packed));
}

int mt7915_npu_bar(struct mt7915_dev *dev, unsigned int band, u16 wcid,
		   u8 tid, u16 ssn)
{
	u32 packed;

	if (!dev->npu)
		return 0;
	if (!wcid || wcid > MT7915_NPU_STA_MAX || tid > 7)
		return 0;

	packed = (tid & 0x7) | ((wcid & 0xff) << 3) | ((u32)(ssn & 0xfff) << 11);

	return mt7915_npu_send(dev, band, WLAN_FUNC_SET_WAIT_BAR_INFO,
			       packed, GFP_ATOMIC);
}

int mt7915_npu_sta_clear(struct mt7915_dev *dev, unsigned int band, u16 wcid)
{
	if (!dev->npu || !wcid || wcid > MT7915_NPU_STA_MAX)
		return 0;

	return mt7915_npu_send(dev, band, WLAN_FUNC_SET_WAIT_DEL_STA,
			      wcid, GFP_KERNEL);
}

/* The 802.3 fast path requires an authorized STA and skips the 802.11
 * duplicate and monitor filters. Restore the RXD group 4 header so even
 * translated EAPOL reaches the control port through the normal RX path.
 */
static int mt7915_npu_restore_eapol(struct mt7915_sta *msta, struct sk_buff *skb,
				    u16 hdr_gap)
{
	struct mt76_rx_status *status = (void *)skb->cb;
	struct ieee80211_vif *vif;
	struct ieee80211_hdr *hdr;
	int err;

	if (!msta->vif)
		return -EINVAL;

	vif = container_of((void *)msta->vif, struct ieee80211_vif, drv_priv);
	skb_push(skb, hdr_gap);
	err = mt76_connac2_reverse_frag0_hdr_trans(vif, skb, hdr_gap);
	if (err)
		return err;

	hdr = (void *)skb->data;
	if (!ieee80211_is_data_present(hdr->frame_control))
		return -EINVAL;
	status->flag &= ~RX_FLAG_8023;
	if (status->amsdu) {
		if (!ieee80211_is_data_qos(hdr->frame_control))
			return -EINVAL;
		/* A split subframe already has its own LLC/SNAP header. */
		*ieee80211_get_qos_ctl(hdr) &= ~IEEE80211_QOS_CTL_A_MSDU_PRESENT;
	}
	return 0;
}

int mt7915_npu_rx_status(struct mt7915_dev *dev, struct sk_buff *skb, u32 info,
			 u16 hdr_gap)
{
	struct mt76_rx_status *status = (void *)skb->cb;
	struct mt7915_npu *priv = dev->npu;
	struct mt76_wcid *wcid = status->wcid;
	struct mt7915_sta *msta;
	u16 hash = FIELD_GET(NPU_RX_DMA_FOE_ID_MASK, info);
	u8 reason = FIELD_GET(NPU_RX_DMA_CRSN_MASK, info);

	if (status->flag & (RX_FLAG_ONLY_MONITOR | RX_FLAG_FAILED_FCS_CRC |
			    RX_FLAG_MMIC_ERROR))
		return -EINVAL;

	/* 98K delivers reordered 802.3 frames, including split A-MSDUs. */
	status->aggr = false;
	priv->last_crsn = reason;
	atomic64_inc(&priv->ppe_reason[reason]);
	if (hash == READ_ONCE(priv->ppe_watch_hash))
		atomic64_inc(&priv->ppe_watch_reason[reason]);
	if (!wcid || !wcid->sta || !wcid->idx || mt76_wcid_ptr(dev, wcid->idx) != wcid)
		return -EINVAL;

	msta = container_of(wcid, struct mt7915_sta, wcid);
	if (unlikely(mt7915_npu_is_eapol(skb)))
		return mt7915_npu_restore_eapol(msta, skb, hdr_gap);

	if (wcid->idx > MT7915_NPU_STA_MAX ||
	    READ_ONCE(dev->mt76.mmio.wed.quiescing) ||
	    !READ_ONCE(msta->npu_authorized))
		return 0;

	status->flag |= RX_FLAG_DUP_VALIDATED;
	if (status->flag & RX_FLAG_DECRYPTED)
		status->flag |= RX_FLAG_PN_VALIDATED;
	if (reason == PPE_CPU_REASON_HIT_UNBIND ||
	    reason == PPE_CPU_REASON_HIT_UNBIND_RATE_REACHED) {
		atomic64_inc(&priv->ppe_learn);
		skb_set_mac_header(skb, 0);
		airoha_ppe_dev_check_skb(priv->ppe, skb, hash, true, reason);
	}
	return 0;
}

static int mt7915_npu_status_show(struct seq_file *s, void *data)
{
	struct mt7915_dev *dev = s->private;
	struct mt7915_npu *priv = dev->npu;
	struct airoha_npu_pool pool;
	unsigned int authorized = 0, sleeping = 0;
	unsigned int ba64[ARRAY_SIZE(priv->q)] = {};
	unsigned int ba256[ARRAY_SIZE(priv->q)] = {};
	int i;

	if (!priv) {
		seq_puts(s, "inactive\n");
		return 0;
	}

	if (!airoha_npu_read_pool(priv->npu, &pool))
		seq_printf(s, "pool: alloc=%u free=%u in_use=%u tail=%u head=%u\n",
			   pool.alloc, pool.free, pool.alloc - pool.free,
			   pool.tail, pool.head);

	if (mtk_wed_device_active(&dev->mt76.mmio.wed))
		seq_printf(s, "wed_tx ctxd_2bc=0x%08x ext1_2b4=0x%08x\n",
			   mt76_rr(dev, MT_WFDMA0_CTXD_CFG),
			   mt76_rr(dev, MT_WFDMA0_GLO_CFG_EXT1));

	rcu_read_lock();
	for (i = 1; i <= MT7915_NPU_STA_MAX; i++) {
		struct mt76_wcid *wcid = rcu_dereference(dev->mt76.wcid[i]);
		struct mt7915_sta *msta;
		unsigned int band, tid;

		if (!wcid || !wcid->sta)
			continue;
		msta = container_of(wcid, struct mt7915_sta, wcid);
		if (!READ_ONCE(msta->npu_authorized))
			continue;
		authorized++;
		if (test_bit(MT_WCID_FLAG_PS, &wcid->flags))
			sleeping++;
		band = wcid->phy_idx;
		if (band >= ARRAY_SIZE(priv->q))
			continue;
		for (tid = 0; tid < ARRAY_SIZE(wcid->aggr); tid++) {
			struct mt76_rx_tid *rx = rcu_dereference(wcid->aggr[tid]);

			if (!rx)
				continue;
			if (rx->size == 64)
				ba64[band]++;
			else if (rx->size == 256)
				ba256[band]++;
		}
	}
	rcu_read_unlock();
	seq_printf(s, "authorized: %u sleeping: %u\n", authorized, sleeping);
	seq_printf(s, "model: %u\nport: %u\nstarted: %u\ndirect: %u\nfast_pipeline: %u\nppe_learn: %lld\nlast_crsn: 0x%02x\n",
		   priv->model, priv->port, READ_ONCE(priv->started), priv->direct,
		   priv->fast_pipeline,
		   atomic64_read(&priv->ppe_learn), priv->last_crsn);
	for (i = 0; i < ARRAY_SIZE(priv->q); i++) {
		struct mt7915_npu_queue *q = &priv->q[i];

		u32 producer, consumer;

		if (!(priv->band_mask & BIT(i)))
			continue;
		seq_printf(s, "band%d: rx_ba64=%u rx_ba256=%u\n",
			   i, ba64[i], ba256[i]);
		seq_printf(s, "band%d: channel=%u irq=%d interrupts=%lld descriptors=%lld packets=%lld\n",
			   i, q->band, q->irq, atomic64_read(&q->interrupts),
			   atomic64_read(&q->descriptors), atomic64_read(&q->packets));
		seq_printf(s, "band%d: napi_polls=%lld budget_full=%lld max_batch=%lld invalid_desc=%lld alloc_fail=%lld short_frame=%lld reassembled=%lld\n",
			   i, atomic64_read(&q->napi_polls),
			   atomic64_read(&q->napi_budget_full),
			   atomic64_read(&q->napi_max_batch),
			   atomic64_read(&q->invalid_desc),
			   atomic64_read(&q->alloc_fail),
			   atomic64_read(&q->short_frame),
			   atomic64_read(&q->reassembled));
		/* Read-only: the NPU owns producer; Linux returns the consumer. */
		if (!regmap_read(priv->npu->regmap, q->regs + 8, &producer) &&
		    !regmap_read(priv->npu->regmap, q->regs + 0xc, &consumer))
			seq_printf(s, "band%d: host_ring_head=%u producer=%u consumer=%u size=%u\n",
				   i, READ_ONCE(q->head), producer, consumer,
				   MT7915_NPU_DESC_NUM);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt7915_npu_status);

static int mt7915_npu_retry_show(struct seq_file *s, void *data)
{
	struct airoha_npu *npu = s->private;
	struct airoha_npu_mt7916_retry __iomem *retry = npu->mt7916_retry;

	seq_printf(s, "inspected=%u\n", readl(&retry->inspected));
	seq_printf(s, "eligible=%u\n", readl(&retry->eligible));
	seq_printf(s, "matches=%u\n", readl(&retry->matches));
	seq_printf(s, "drops=%u\n", readl(&retry->drops));
	seq_printf(s, "failures=%u\n", readl(&retry->failures));
	seq_printf(s, "probes=%u\n", readl(&retry->probes));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt7915_npu_retry);

static int mt7915_npu_ppe_show(struct seq_file *s, void *data)
{
	struct mt7915_dev *dev = s->private;
	struct mt7915_npu *priv = dev->npu;
	unsigned int reason;

	if (!priv) {
		seq_puts(s, "inactive\n");
		return 0;
	}
	for (reason = 0; reason < ARRAY_SIZE(priv->ppe_reason); reason++)
		seq_printf(s, "reason_%02x=%lld\n", reason,
			   atomic64_read(&priv->ppe_reason[reason]));
	seq_printf(s, "watch_hash=0x%x\n", READ_ONCE(priv->ppe_watch_hash));
	for (reason = 0; reason < ARRAY_SIZE(priv->ppe_watch_reason); reason++)
		seq_printf(s, "watch_reason_%02x=%lld\n", reason,
			   atomic64_read(&priv->ppe_watch_reason[reason]));
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(mt7915_npu_ppe);

void mt7915_npu_debugfs(struct mt7915_dev *dev, struct dentry *dir)
{
	if (dev->npu) {
		if (dev->npu->npu->mt7916_retry)
			debugfs_create_file("npu_retry", 0400, dir, dev->npu->npu,
					    &mt7915_npu_retry_fops);
		debugfs_create_file("npu_rx", 0400, dir, dev, &mt7915_npu_status_fops);
		debugfs_create_file("npu_ppe", 0400, dir, dev, &mt7915_npu_ppe_fops);
		debugfs_create_u32("npu_ppe_watch_hash", 0600, dir,
				   &dev->npu->ppe_watch_hash);
	}
}
#endif
