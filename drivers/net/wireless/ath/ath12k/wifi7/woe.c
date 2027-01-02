// SPDX-License-Identifier: BSD-3-Clause-Clear
/*
 * ZTE ZX279133 Stock Direct WOE client (REO8 + TCL3/WBM4) for ath12k.
 * Activated via Device Tree property "zte,woe-offload" on the PCI endpoint.
 */
#include <linux/bitmap.h>
#include <linux/if_vlan.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/xarray.h>
#include "../core.h"
#include "../hif.h"
#include "../dp_rx.h"
#include "../dp_tx.h"
#include "../debug.h"
#include "../peer.h"
#include "../woe.h"
#include "hal.h"
#include <linux/zte_nppt_woe.h>

static_assert(ATH12K_WOE_TID_GROUPS == ZTE_NPPT_WOE_TID_GROUPS);
static_assert(ATH12K_WOE_RX_BATCH == ZTE_NPPT_WOE_RX_BATCH);
static_assert(ATH12K_WOE_TX_BATCH == ZTE_NPPT_WOE_TX_BATCH);
static_assert(DP_RX_BUFFER_SIZE == ZTE_NPPT_WOE_RX_BYTES);
static_assert(ATH12K_MAX_SPT_ENTRIES == BIT(ATH12K_CC_PPT_SHIFT));
static_assert(sizeof(struct hal_reo_dest_ring) == ZTE_NPPT_WOE_DESCRIPTOR_BYTES);
static_assert(ZTE_NPPT_WOE_API_VERSION == 27);

static bool woe_enable = true;
module_param(woe_enable, bool, 0444);
MODULE_PARM_DESC(woe_enable, "Enable ZTE NPPT WOE hardware offload on DT-marked endpoints (default: true)");

enum ath12k_woe_tid_state {
	ATH12K_WOE_TID_FREE,
	ATH12K_WOE_TID_PENDING,
	ATH12K_WOE_TID_READY,
	ATH12K_WOE_TID_RETIRING,
};

struct ath12k_woe_tid {
	enum ath12k_woe_tid_state state;
	int error;
	bool bank_held;
	struct zte_nppt_woe_peer peer;
	struct net_device *ap_dev;
	u64 rx_generation;
};

struct ath12k_woe {
	struct ath12k_base *ab;
	struct delayed_work tid_work;
	struct delayed_work reap_work;
	struct sk_buff_head direct_rx;
	struct zte_nppt_woe_rx_completions completed_rx;
	u64 generation;
	u64 key_epoch;
	u64 stock_unknown;
	u64 stock_native;
	u64 payload_completed;
	u64 payload_acked;
	dma_addr_t payload_completion_dma;
	u32 payload_completion_info[4];
	u32 stock_head;
	bool rx_stock;
	bool tids_enabled;
	bool queue_prepared;
	bool rx_prepared;
	struct ath12k_woe_tid tids[ATH12K_WOE_TID_GROUPS];
	const struct zte_nppt_woe_ops *ops;
	struct zte_nppt_woe *lease;
	struct zte_nppt_woe_resources resources;
	struct zte_nppt_woe_rx_chunk *rx_chunks;
	struct xarray rx_dma_cookies;
	u32 first_cookie;
	struct hal_srng_params original_tcl;
};

bool ath12k_woe_reo_host_requested(struct ath12k_base *ab)
{
	return woe_enable && ab && ab->dev &&
	       of_property_read_bool(ab->dev->of_node, "zte,woe-offload") &&
	       (ab->hw_rev == ATH12K_HW_QCN9274_HW20 ||
		ab->hw_rev == ATH12K_HW_QCN9274_HW10);
}

void ath12k_woe_peer_route(struct ath12k_link_vif *arvif, const u8 *addr, bool enable)
{
	struct ath12k *ar = arvif->ar;
	struct ath12k_base *ab = ar->ab;
	struct ath12k_dp_link_peer *peer;
	u32 route;
	bool eligible;
	int ret;

	lockdep_assert_wiphy(ath12k_ar_to_hw(ar)->wiphy);
	if (!ab->woe_reo_host || arvif->ahvif->vdev_type != WMI_VDEV_TYPE_AP)
		return;
	spin_lock_bh(&ab->dp->dp_lock);
	peer = ath12k_dp_link_peer_find_by_vdev_and_addr(ab->dp, arvif->vdev_id, addr);
	eligible = ath12k_woe_rx_stock(ab) && peer &&
		   peer->sta && !peer->mlo && peer->is_authorized &&
		   peer->woe_pairwise_key && peer->woe_tid_group;
	spin_unlock_bh(&ab->dp->dp_lock);
	if (!eligible)
		return;
	route = enable ? (HAL_RX_MSDU_DESC_REO_DEST_IND_SW8 << 1) :
		(DP_RX_HASH_ENABLE | ((ar->dp.mac_id + 1) << 1));
	ret = ath12k_wmi_set_peer_param(ar, addr, arvif->vdev_id,
					WMI_PEER_SET_DEFAULT_ROUTING, route);
	if (ret)
		ath12k_warn(ab, "WOE REO vdev %u route %#x failed: %d\n",
			    arvif->vdev_id, route, ret);
}

void *ath12k_woe_rx_buffer(struct ath12k_base *ab, u32 cookie, dma_addr_t *dma)
{
	struct ath12k_woe *woe = ab->woe;
	struct zte_nppt_woe_rx_chunk *chunk;
	u32 slot, offset;

	if (!woe || !woe->rx_chunks || cookie < woe->first_cookie)
		return NULL;
	slot = cookie - woe->first_cookie;
	if (WARN_ON_ONCE(slot >= ath12k_dp_rx_desc_count(&ab->profile_param->dp_params)))
		return NULL;
	chunk = &woe->rx_chunks[slot / ZTE_NPPT_WOE_RX_PER_CHUNK];
	offset = (slot % ZTE_NPPT_WOE_RX_PER_CHUNK) * DP_RX_BUFFER_SIZE;
	*dma = chunk->dma + offset;
	return chunk->cpu + offset;
}

struct ath12k_rx_desc_info *ath12k_woe_rx_desc(struct ath12k_base *ab, dma_addr_t dma)
{
	struct ath12k_woe *woe = ab->woe;
	struct ath12k_rx_desc_info *page;
	unsigned long slot;
	void *index;

	if (!woe || !woe->rx_chunks || upper_32_bits(dma) ||
	    !IS_ALIGNED(dma, DP_RX_BUFFER_SIZE))
		return NULL;
	index = xa_load(&woe->rx_dma_cookies, dma / DP_RX_BUFFER_SIZE);
	if (!xa_is_value(index) || !ab->dp->rxbaddr)
		return NULL;
	slot = xa_to_value(index);
	if (slot >= ath12k_dp_rx_desc_count(&ab->profile_param->dp_params))
		return NULL;
	page = ab->dp->rxbaddr[slot / ATH12K_MAX_SPT_ENTRIES];
	if (!page)
		return NULL;
	return &page[slot % ATH12K_MAX_SPT_ENTRIES];
}

u32 ath12k_woe_reo_entries(struct ath12k_base *ab)
{
	return ath12k_woe_reo_host_requested(ab) ?
	       ZTE_NPPT_WOE_ENTRIES : DP_REO_DST_RING_SIZE;
}

bool ath12k_woe_rx_stock(struct ath12k_base *ab)
{
	return ab->woe && READ_ONCE(ab->woe->rx_stock);
}

int ath12k_woe_rx_stock_poll(struct ath12k_base *ab, struct sk_buff_head *msdus, int budget)
{
	struct ath12k_woe *woe = ab->woe;
	struct hal_srng *ring = &ab->hal.srng_list[ab->dp->reo_dst_ring[ATH12K_WOE_REO_RING].ring_id];
	struct sk_buff *skb;
	u32 head = READ_ONCE(*ring->u.dst_ring.hp_addr);
	int delivered = 0;

	while (delivered < budget && (skb = skb_dequeue(&woe->direct_rx))) {
		__skb_queue_tail(msdus, skb);
		delivered++;
	}
	woe->stock_head = head;
	woe->ops->rx_publish(woe->lease, head);
	spin_lock_bh(&ab->dp->dp_lock);
	if (woe->tids_enabled)
		queue_delayed_work(system_dfl_wq, &woe->reap_work, 1);
	spin_unlock_bh(&ab->dp->dp_lock);
	return delivered;
}

static u64 ath12k_woe_reo_generation(struct ath12k_base *ab,
				     const struct hal_reo_dest_ring *reo)
{
	u32 meta = le32_to_cpu(reo->rx_mpdu_info.peer_meta_data);
	u16 id = FIELD_GET(RX_MPDU_DESC_META_DATA_V1B_PEER_ID, meta);
	u8 vdev = FIELD_GET(RX_MPDU_DESC_META_DATA_V1B_VDEV_ID, meta);
	u8 link = le32_get_bits(reo->info0, HAL_REO_DEST_RING_INFO0_SRC_LINK_ID);
	struct ath12k_dp_link_peer *peer;
	u64 generation = 0;

	if (!id || ab->dp->peer_metadata_ver != ATH12K_PEER_METADATA_V1B ||
	    link >= ARRAY_SIZE(ab->ag->hw_links) ||
	    ab->ag->hw_links[link].device_id != ab->device_id)
		return 0;
	spin_lock_bh(&ab->dp->dp_lock);
	peer = ath12k_dp_link_peer_search_by_id(ab->dp, id);
	if (peer && peer->vdev_id == vdev)
		generation = ath12k_woe_rx_generation(ab, peer);
	spin_unlock_bh(&ab->dp->dp_lock);
	return generation;
}

static struct sk_buff *ath12k_woe_rx_complete(struct ath12k_base *ab,
					      const struct hal_reo_dest_ring *reo,
					      struct ath12k_rx_desc_info *desc,
					      u64 generation)
{
	struct sk_buff *skb = ath12k_dp_rx_take_buffer(ab->dp, desc, true);
	struct ath12k_skb_rxcb *rxcb;

	if (!skb)
		return NULL;
	rxcb = ATH12K_SKB_RXCB(skb);
	rxcb->woe_rx_generation = generation;
	rxcb->is_first_msdu = true;
	rxcb->is_last_msdu = true;
	rxcb->is_continuation = false;
	rxcb->hw_link_id = le32_get_bits(reo->info0, HAL_REO_DEST_RING_INFO0_SRC_LINK_ID);
	rxcb->peer_id = le32_get_bits(reo->rx_mpdu_info.peer_meta_data,
				      RX_MPDU_DESC_META_DATA_V1B_PEER_ID);
	rxcb->tid = le32_get_bits(reo->rx_mpdu_info.info0, RX_MPDU_DESC_INFO0_TID);
	return skb;
}

static void ath12k_woe_reap_work(struct work_struct *work)
{
	struct ath12k_woe *woe = container_of(to_delayed_work(work), struct ath12k_woe, reap_work);
	struct zte_nppt_woe_rx_completions *done = &woe->completed_rx;
	struct ath12k_base *ab = woe->ab;
	LIST_HEAD(refill);
	unsigned int i, n = 0, rounds = 0;
	bool native = false;
	int ret;

	if (!READ_ONCE(woe->rx_stock))
		return;
again:
	ret = woe->ops->rx_stock_reap(woe->lease, done);
	if (ret) {
		if (ret != -ENODEV)
			ath12k_warn(ab, "WOE stock RX reap failed: %d\n", ret);
		/* Return earlier batches to RXDMA even on a late failure. */
		goto refill;
	}
	for (i = 0; i < done->count; i++) {
		const struct hal_reo_dest_ring *reo = (const void *)done->slots[i].reo;
		u32 dma = le32_to_cpu(reo->buf_addr_info.info0);
		struct ath12k_rx_desc_info *desc = ath12k_woe_rx_desc(ab, dma);
		struct sk_buff *skb;
		u64 generation = 0;

		if (!desc || !desc->in_use || !list_empty(&desc->list) ||
		    desc->device_id != ab->device_id ||
		    desc->magic != ATH12K_DP_RX_DESC_MAGIC || !READ_ONCE(desc->skb) ||
		    ATH12K_SKB_RXCB(desc->skb)->paddr != dma) {
			if (!woe->stock_unknown++ || net_ratelimit())
				ath12k_warn(ab, "WOE stock RX return %#x has no posted buffer (%llu)\n",
					    dma, woe->stock_unknown);
			continue;
		}
		if (done->slots[i].native) {
			generation = ath12k_woe_reo_generation(ab, reo);
			woe->stock_native++;
		}
		skb = generation ? ath12k_woe_rx_complete(ab, reo, desc, generation) : NULL;
		if (skb) {
			skb_queue_tail(&woe->direct_rx, skb);
			native = true;
		}
		list_add_tail(&desc->list, &refill);
		n++;
	}
	if (done->count == ZTE_NPPT_WOE_RX_BATCH && ++rounds < 128)
		goto again;
refill:
	if (n)
		ath12k_dp_rx_bufs_replenish(ab->dp, &ab->dp->rx_refill_buf_ring, &refill, n);
	spin_lock_bh(&ab->dp->dp_lock);
	if (woe->tids_enabled) {
		if (native)
			ab->hif.ops->schedule_rx(&ab->ext_irq_grp[0]);
		if (!ret && (done->held || done->count == ZTE_NPPT_WOE_RX_BATCH))
			queue_delayed_work(system_dfl_wq, &woe->reap_work,
					   done->count == ZTE_NPPT_WOE_RX_BATCH ? 0 : 1);
	}
	spin_unlock_bh(&ab->dp->dp_lock);
}

static void ath12k_woe_rx_pool_init(struct ath12k_base *ab, struct ath12k_woe *woe)
{
	struct zte_nppt_woe_rx_chunk *chunks;
	u32 buffers = ath12k_dp_rx_desc_count(&ab->profile_param->dp_params);
	u32 count = DIV_ROUND_UP(buffers, ZTE_NPPT_WOE_RX_PER_CHUNK);
	u32 slot;
	int ret = -ENOMEM;

	chunks = kvcalloc(count, sizeof(*chunks), GFP_KERNEL);
	if (chunks) {
		ret = woe->ops->rx_pool_alloc(woe->lease, chunks, count);
		for (slot = 0; !ret && slot < buffers; slot++) {
			dma_addr_t base = chunks[slot / ZTE_NPPT_WOE_RX_PER_CHUNK].dma;
			u32 offset = slot % ZTE_NPPT_WOE_RX_PER_CHUNK;

			if (!IS_ALIGNED(base, DP_RX_BUFFER_SIZE)) {
				ret = -ERANGE;
				break;
			}
			ret = xa_insert(&woe->rx_dma_cookies,
					base / DP_RX_BUFFER_SIZE + offset,
					xa_mk_value(slot), GFP_KERNEL);
		}
		if (!ret) {
			woe->rx_chunks = chunks;
			woe->first_cookie = ab->dp->rxbaddr[0][0].cookie;
			ath12k_info(ab, "WOE RX pool ready: %u buffers of %u bytes, first DMA %pad\n",
				    buffers, DP_RX_BUFFER_SIZE, &chunks[0].dma);
			return;
		}
		xa_destroy(&woe->rx_dma_cookies);
		kvfree(chunks);
	}
	ath12k_warn(ab, "WOE RX pool setup failed: %d, using host RX buffers\n", ret);
}

void ath12k_woe_tx_key_revoke(struct ath12k_base *ab, struct ath12k_dp_link_peer *peer)
{
	struct ath12k_woe *woe = ab->woe;
	u64 epoch;

	lockdep_assert_held(&ab->dp->dp_lock);
	if (!woe)
		return;
	epoch = ++woe->key_epoch;
	if (peer->woe_tid_group)
		woe->tids[peer->woe_tid_group - 1].rx_generation = 0;
	woe->ops->rx_key_revoke(woe->lease, epoch);
}

u64 ath12k_woe_rx_generation(struct ath12k_base *ab, const struct ath12k_dp_link_peer *peer)
{
	struct ath12k_woe *woe = ab->woe;
	const struct ath12k_woe_tid *tid;

	lockdep_assert_held(&ab->dp->dp_lock);
	if (!woe || !woe->tids_enabled || !peer || !peer->sta || peer->mlo ||
	    !peer->is_authorized || !peer->woe_pairwise_key || !peer->woe_tid_group)
		return 0;
	tid = &woe->tids[peer->woe_tid_group - 1];
	return tid->state == ATH12K_WOE_TID_READY ? tid->rx_generation : 0;
}

static void ath12k_woe_tid_work(struct work_struct *work)
{
	struct ath12k_woe *woe = container_of(to_delayed_work(work), struct ath12k_woe, tid_work);
	struct ath12k_base *ab = woe->ab;
	unsigned int group;
	bool retry = false;

	spin_lock_bh(&ab->dp->dp_lock);
	for (group = 0; woe->tids_enabled && group < ARRAY_SIZE(woe->tids); group++) {
		struct ath12k_woe_tid *tid = &woe->tids[group];
		enum ath12k_woe_tid_state state = tid->state;
		struct zte_nppt_woe_peer peer = tid->peer;
		struct net_device *ap_dev = tid->ap_dev;
		int previous = tid->error, ret = 0;

		if (state != ATH12K_WOE_TID_PENDING && state != ATH12K_WOE_TID_RETIRING)
			continue;
		dev_hold(ap_dev);
		spin_unlock_bh(&ab->dp->dp_lock);
		if (state == ATH12K_WOE_TID_RETIRING || previous)
			ret = woe->ops->tid_clear(woe->lease, group);
		if (!ret && state == ATH12K_WOE_TID_PENDING)
			ret = woe->ops->tid_set(woe->lease, group, &peer, ap_dev);
		dev_put(ap_dev);
		if (ret && ret != previous)
			ath12k_warn(ab, "WOE TID group %u %s failed: %d\n", group,
				    state == ATH12K_WOE_TID_PENDING ? "set" : "clear", ret);
		spin_lock_bh(&ab->dp->dp_lock);
		if (tid->state != state)
			continue;
		tid->error = ret;
		if (ret) {
			retry = true;
		} else {
			if (state == ATH12K_WOE_TID_RETIRING && tid->bank_held) {
				ath12k_dp_tx_put_bank_profile(ab->dp, tid->peer.bank_id);
				tid->bank_held = false;
			}
			tid->state = state == ATH12K_WOE_TID_PENDING ?
				ATH12K_WOE_TID_READY : ATH12K_WOE_TID_FREE;
		}
	}
	if (retry && woe->tids_enabled)
		queue_delayed_work(system_dfl_wq, &woe->tid_work, HZ);
	spin_unlock_bh(&ab->dp->dp_lock);
}

void ath12k_woe_peer_reserve_tids(struct ath12k_link_vif *arvif, const u8 *addr)
{
	struct ath12k_base *ab = arvif->ar->ab;
	struct ath12k_dp_link_vif *dp_vif;
	struct ath12k_dp_link_peer *peer;
	struct ath12k_woe *woe;
	unsigned int group;

	if (arvif->ahvif->vdev_type != WMI_VDEV_TYPE_AP)
		return;
	dp_vif = ath12k_dp_vif_to_dp_link_vif(&arvif->ahvif->dp_vif, arvif->link_id);
	spin_lock_bh(&ab->dp->dp_lock);
	woe = ab->woe;
	if (!woe || !woe->tids_enabled || !woe->rx_stock)
		goto out;
	peer = ath12k_dp_link_peer_find_by_vdev_and_addr(ab->dp, arvif->vdev_id, addr);
	if (!peer || peer->woe_tid_group || peer->mlo ||
	    (peer->sta && (!peer->is_authorized || !peer->woe_pairwise_key)))
		goto out;
	if (ab->dp->peer_metadata_ver != ATH12K_PEER_METADATA_V1B ||
	    peer->vdev_id < 0 || peer->vdev_id > 15 ||
	    peer->peer_id < 0 || peer->peer_id > GENMASK(13, 0))
		goto out;
	if (!peer->sta && (dp_vif->bank_id < 0 || dp_vif->bank_id > 63 ||
			   arvif->ar->pdev->pdev_id > 3 || arvif->ar->dp.mac_id > 3))
		goto out;
	for (group = 0; group < ARRAY_SIZE(woe->tids); group++) {
		struct ath12k_woe_tid *tid = &woe->tids[group];

		if (tid->state != ATH12K_WOE_TID_FREE)
			continue;
		if (woe->generation == U64_MAX)
			break;
		if (!peer->sta) {
			spin_lock(&ab->dp->tx_bank_lock);
			if (dp_vif->bank_id >= ab->dp->num_bank_profiles ||
			    !ab->dp->bank_profiles[dp_vif->bank_id].num_users) {
				spin_unlock(&ab->dp->tx_bank_lock);
				break;
			}
			ab->dp->bank_profiles[dp_vif->bank_id].num_users++;
			spin_unlock(&ab->dp->tx_bank_lock);
			tid->bank_held = true;
		}
		tid->peer.generation = ++woe->generation;
		tid->rx_generation = tid->peer.generation;
		peer->woe_tid_group = group + 1;
		tid->state = ATH12K_WOE_TID_PENDING;
		tid->peer.bssid = !peer->sta;
		tid->peer.peer_id = peer->peer_id;
		tid->peer.vdev_id = peer->vdev_id;
		tid->peer.bank_id = dp_vif->bank_id;
		tid->peer.pdev_id = arvif->ar->pdev->pdev_id;
		tid->peer.pmac_id = arvif->ar->dp.mac_id;
		ether_addr_copy(tid->peer.mac, peer->addr);
		if (tid->peer.bssid) {
			struct ieee80211_vif *vif = ath12k_ahvif_to_vif(arvif->ahvif);

			tid->ap_dev = ieee80211_vif_to_wdev(vif)->netdev;
			dev_hold(tid->ap_dev);
		}
		tid->error = 0;
		mod_delayed_work(system_dfl_wq, &woe->tid_work, 0);
		break;
	}
out:
	spin_unlock_bh(&ab->dp->dp_lock);
}

static void ath12k_woe_ap_revoke(struct ath12k_woe *woe, unsigned int group)
{
	struct ath12k_woe_tid *tid = &woe->tids[group];

	if (tid->state == ATH12K_WOE_TID_FREE)
		return;
	woe->ops->ap_revoke(woe->lease, group, tid->peer.generation);
	dev_put(tid->ap_dev);
	tid->ap_dev = NULL;
}

void ath12k_woe_peer_release_tids(struct ath12k_base *ab, struct ath12k_dp_link_peer *peer)
{
	struct ath12k_woe *woe = ab->woe;
	u8 id = peer->woe_tid_group;

	lockdep_assert_held(&ab->dp->dp_lock);
	if (!id)
		return;
	peer->woe_tid_group = 0;
	if (!woe || !woe->tids_enabled)
		return;
	ath12k_woe_ap_revoke(woe, id - 1);
	woe->tids[id - 1].state = ATH12K_WOE_TID_RETIRING;
	mod_delayed_work(system_dfl_wq, &woe->tid_work, 0);
}

static bool ath12k_woe_rx_copy(void *private, struct sk_buff *skb,
			       struct napi_struct *napi,
			       const struct zte_nppt_woe_rx_info *info)
{
	struct ath12k_woe *woe = private;
	struct ath12k_base *ab = woe->ab;
	struct ieee80211_rx_status status = {};
	struct ieee80211_link_sta *link_sta;
	struct ath12k_woe_tid *sta_tid, *ap_tid;
	struct ieee80211_channel *channel;
	struct ath12k_pdev *pdev;
	struct ath12k_dp_link_peer *peer;
	struct ath12k *ar;
	bool valid = false;

	lockdep_assert_in_rcu_read_lock();
	if (info->sta_group >= ARRAY_SIZE(woe->tids) ||
	    info->ap_group >= ARRAY_SIZE(woe->tids) || skb_headlen(skb) < ETH_HLEN)
		return false;
	spin_lock_bh(&ab->dp->dp_lock);
	sta_tid = &woe->tids[info->sta_group];
	ap_tid = &woe->tids[info->ap_group];
	peer = ath12k_dp_link_peer_search_by_id(ab->dp, info->peer_id);
	if (!ath12k_woe_rx_generation(ab, peer) ||
	    peer->vdev_id != info->vdev_id || peer->woe_tid_group != info->sta_group + 1 ||
	    !ether_addr_equal(skb->data + ETH_ALEN, peer->addr) ||
	    sta_tid->peer.generation != info->sta_generation ||
	    ap_tid->state != ATH12K_WOE_TID_READY || !ap_tid->peer.bssid ||
	    ap_tid->peer.vdev_id != info->vdev_id ||
	    ap_tid->peer.generation != info->ap_generation || woe->key_epoch != info->key_epoch ||
	    peer->pdev_idx >= ab->num_radios)
		goto unlock;
	pdev = rcu_dereference(ab->pdevs_active[peer->pdev_idx]);
	if (!pdev)
		goto unlock;
	ar = pdev->ar;
	if (test_bit(ATH12K_FLAG_CAC_RUNNING, &ar->dev_flags))
		goto unlock;
	/* The WOE TID allocator admits only single-link peers. */
	link_sta = &peer->sta->deflink;
	valid = true;
unlock:
	spin_unlock_bh(&ab->dp->dp_lock);
	if (!valid)
		return false;

	spin_lock_bh(&ar->data_lock);
	channel = ar->rx_channel;
	if (channel) {
		status.band = channel->band;
		status.freq = channel->center_freq;
	}
	spin_unlock_bh(&ar->data_lock);
	if (!channel)
		return false;
	status.flag = RX_FLAG_8023 | RX_FLAG_SKIP_MONITOR | RX_FLAG_NO_SIGNAL_VAL |
		      RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED | RX_FLAG_MMIC_STRIPPED |
		      RX_FLAG_PN_VALIDATED | RX_FLAG_DUP_VALIDATED;
	memset(skb->cb, 0, sizeof(skb->cb));
	*IEEE80211_SKB_RXCB(skb) = status;
	skb->ip_summed = CHECKSUM_NONE;
	/* WOE runs from the IDM poll. Do not feed that poll's GRO list from
	 * mac80211's synchronous forwarding and local-delivery paths.
	 */
	ieee80211_rx_napi(ath12k_ar_to_hw(ar), link_sta, skb, NULL);
	return true;
}

void ath12k_woe_rx_prepare(struct ath12k_base *ab)
{
	struct ath12k_woe *woe = ab->woe;
	struct dp_srng *reo = &ab->dp->reo_dst_ring[ATH12K_WOE_REO_RING];
	struct hal_srng *ring = &ab->hal.srng_list[reo->ring_id];
	struct zte_nppt_woe_rx_ring config;
	phys_addr_t doorbell;
	u32 reg;
	int ret;

	if (!woe || !woe->queue_prepared)
		return;
	if (ab->woe_reo_host && !(ring->flags & HAL_SRNG_FLAGS_MSI_INTR)) {
		ath12k_warn(ab, "WOE REO8 host route unavailable: no ring MSI\n");
		return;
	}
	if (ring->entry_size * sizeof(u32) != ZTE_NPPT_WOE_DESCRIPTOR_BYTES ||
	    !ring->initialized || ring->ring_dir != HAL_SRNG_DIR_DST ||
	    (ring->flags & HAL_SRNG_FLAGS_LMAC_RING))
		return;
	reg = (unsigned long)ring->u.dst_ring.tp_addr - (unsigned long)ab->mem;
	ret = ab->hif.ops->doorbell_resource(ab, reg, &doorbell);
	if (ret) {
		ath12k_warn(ab, "WOE REO8 doorbell register %#x unavailable: %d\n", reg, ret);
		return;
	}
	config = (struct zte_nppt_woe_rx_ring) {
		.allocation = reo->vaddr_unaligned,
		.allocation_dma = reo->paddr_unaligned,
		.allocation_bytes = reo->size,
		.offset = reo->paddr - reo->paddr_unaligned,
		.entries = ring->num_entries,
		.doorbell = doorbell,
		.stock = ab->woe_reo_host && woe->rx_chunks &&
			 !test_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags) &&
			 !READ_ONCE(*ring->u.dst_ring.hp_addr) && !ring->u.dst_ring.tp,
	};
	ret = woe->ops->rx_prepare(woe->lease, &config);
	if (ret) {
		ath12k_warn(ab, "WOE stopped RX preparation failed: %d\n", ret);
		return;
	}
	woe->rx_prepared = true;
	ret = woe->ops->rx_set_receiver(woe->lease, ath12k_woe_rx_copy, woe);
	if (ret) {
		woe->ops->rx_unprepare(woe->lease);
		woe->rx_prepared = false;
		ath12k_warn(ab, "WOE RX copy registration failed: %d\n", ret);
		return;
	}
	if (config.stock) {
		ret = woe->ops->rx_start(woe->lease, 0, false);
		if (ret) {
			ath12k_warn(ab, "WOE stock REO8 start failed: %d\n", ret);
		} else {
			WRITE_ONCE(woe->rx_stock, true);
			ret = woe->ops->tx_start(woe->lease);
			if (ret)
				ath12k_warn(ab, "WOE stock TX start failed: %d\n", ret);
		}
	}
	spin_lock_bh(&ab->dp->dp_lock);
	woe->tids_enabled = woe->rx_stock && !ret;
	spin_unlock_bh(&ab->dp->dp_lock);
	if (!woe->tids_enabled)
		return;
	ath12k_info(ab,
		    "WOE stock RX/TX ready: REO8 DMA %pad entries %u doorbell %pa\n",
		    &reo->paddr, ring->num_entries, &doorbell);
}

bool ath12k_woe_rx_ring_owned(struct ath12k_base *ab)
{
	struct ath12k_woe *woe = ab->woe;

	return woe && READ_ONCE(woe->rx_stock);
}

void ath12k_woe_rx_unprepare(struct ath12k_base *ab)
{
	struct ath12k_woe *woe = ab->woe;
	struct ath12k_dp_link_peer *peer;
	unsigned int group;

	if (!woe || !woe->rx_prepared)
		return;
	ath12k_woe_tx_stop(ab, true);
	ath12k_hif_irq_disable(ab);
	WARN_ON(test_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags));
	spin_lock_bh(&ab->dp->dp_lock);
	woe->tids_enabled = false;
	for (group = 0; group < ARRAY_SIZE(woe->tids); group++)
		ath12k_woe_ap_revoke(woe, group);
	list_for_each_entry(peer, &ab->dp->peers, list)
		peer->woe_tid_group = 0;
	spin_unlock_bh(&ab->dp->dp_lock);
	cancel_delayed_work_sync(&woe->reap_work);
	(void)woe->ops->rx_set_receiver(woe->lease, NULL, NULL);
	skb_queue_purge(&woe->direct_rx);
	cancel_delayed_work_sync(&woe->tid_work);
	for (group = 0; group < ARRAY_SIZE(woe->tids); group++) {
		struct ath12k_woe_tid *tid = &woe->tids[group];

		if (tid->bank_held && !woe->ops->tid_clear(woe->lease, group)) {
			ath12k_dp_tx_put_bank_profile(ab->dp, tid->peer.bank_id);
			tid->bank_held = false;
		}
	}
	if (woe->rx_stock) {
		int ret = woe->ops->rx_stop(woe->lease);

		if (ret) {
			ath12k_warn(ab, "WOE stock REO8 stop failed: %d\n", ret);
			return;
		}
		WRITE_ONCE(woe->rx_stock, false);
	}
	woe->ops->rx_unprepare(woe->lease);
	for (group = 0; group < ARRAY_SIZE(woe->tids); group++)
		if (!woe->tids[group].bank_held)
			memset(&woe->tids[group], 0, sizeof(woe->tids[group]));
	woe->rx_prepared = false;
}

static int ath12k_woe_queue_prepare(struct ath12k_base *ab, struct ath12k_woe *woe)
{
	struct hal_srng *ring;
	struct hal_srng_params params;
	dma_addr_t tail;
	phys_addr_t doorbell;
	u32 reg_base, value;
	int ret;

	if (ab->hw_params->max_tx_ring != 4 ||
	    ab->hal.tcl_to_wbm_rbm_map[3].wbm_ring_num != 4 ||
	    !ab->hif.ops->doorbell_resource)
		return -EOPNOTSUPP;
	ring = &ab->hal.srng_list[ab->dp->tx_ring[3].tcl_data_ring.ring_id];
	reg_base = (unsigned long)ring->u.src_ring.hp_addr - (unsigned long)ab->mem;
	ret = ab->hif.ops->doorbell_resource(ab, reg_base, &doorbell);
	if (ret)
		return ret;
	ath12k_hal_srng_get_params(ab, ring, &woe->original_tcl);
	ret = woe->ops->tx_prepare(woe->lease, doorbell, &tail);
	if (ret)
		return ret;

	reg_base = ring->hwreg_base[HAL_SRNG_REG_GRP_R0];
	value = ath12k_hif_read32(ab, reg_base + HAL_TCL1_RING_MISC_OFFSET(&ab->hal));
	ath12k_hif_write32(ab, reg_base + HAL_TCL1_RING_MISC_OFFSET(&ab->hal),
			   value & ~HAL_TCL1_RING_MISC_SRNG_ENABLE);
	params = woe->original_tcl;
	params.ring_base_vaddr = woe->resources.tx_descriptors;
	params.ring_base_paddr = woe->resources.tx_dma;
	params.num_entries = woe->resources.entries;
	ret = ath12k_hal_srng_setup(ab, HAL_TCL_DATA, 3, 0, &params);
	if (ret < 0) {
		ath12k_hal_srng_setup(ab, HAL_TCL_DATA, 3, 0, &woe->original_tcl);
		woe->ops->tx_unprepare(woe->lease);
		return ret;
	}
	ath12k_hif_write32(ab, reg_base + HAL_TCL1_RING_TP_ADDR_LSB_OFFSET(&ab->hal),
			   lower_32_bits(tail));
	ath12k_hif_write32(ab, reg_base + HAL_TCL1_RING_TP_ADDR_MSB_OFFSET(&ab->hal),
			   upper_32_bits(tail));
	woe->queue_prepared = true;
	return 0;
}

u8 ath12k_woe_host_tx_rings(struct ath12k_base *ab)
{
	return ab->hw_params->max_tx_ring -
		(ab->woe && ab->woe->queue_prepared ? 1 : 0);
}

u32 ath12k_woe_wbm_cc_mask(struct ath12k_base *ab, u32 mask)
{
	if (ab->woe && ab->woe->queue_prepared)
		mask &= ~HAL_WBM_SW_COOKIE_CONV_CFG_WBM2SW4_EN;
	return mask;
}

void ath12k_woe_tx_flush(struct ath12k_base *ab, struct ath12k_woe_tx_batch *batch)
{
	struct ath12k_woe *woe = ab->woe;
	const struct hal_wbm_completion_ring_tx *last = batch->last;
	int ret;

	if (!batch->count)
		return;
	spin_lock_bh(&ab->dp->dp_lock);
	woe->payload_completed += batch->count;
	woe->payload_acked += batch->acked;
	woe->payload_completion_dma = batch->address[batch->count - 1];
	woe->payload_completion_info[0] = le32_to_cpu(last->info0);
	woe->payload_completion_info[1] = le32_to_cpu(last->info1);
	woe->payload_completion_info[2] = le32_to_cpu(last->info2);
	woe->payload_completion_info[3] = le32_to_cpu(last->info3);
	spin_unlock_bh(&ab->dp->dp_lock);
	ret = woe->ops->tx_reclaim_batch(woe->lease, batch->address, batch->count);
	if (ret)
		dev_warn_ratelimited(ab->dev, "WOE payload batch reclaim (%u) failed: %d\n",
				     batch->count, ret);
	batch->count = 0;
	batch->acked = 0;
}

bool ath12k_woe_tx_complete(struct ath12k_base *ab, int ring_id,
			    struct hal_wbm_completion_ring_tx *status,
			    struct ath12k_woe_tx_batch *batch)
{
	struct ath12k_woe *woe = ab->woe;
	u32 info0 = le32_to_cpu(status->info0);
	dma_addr_t address;
	bool trusted;

	if (!woe || !woe->queue_prepared || ring_id != 3)
		return false;
	if (info0 & HAL_WBM_COMPL_TX_INFO0_CC_DONE)
		goto fault;
	trusted = !(info0 & HAL_WBM_COMPL_TX_INFO0_WBM_INTERNAL_ERROR) &&
		  FIELD_GET(HAL_WBM_COMPL_TX_INFO0_REL_SRC_MODULE, info0) == HAL_WBM_REL_SRC_MODULE_TQM &&
		  FIELD_GET(HAL_WBM_COMPL_TX_INFO0_DESC_TYPE, info0) == HAL_WBM_REL_DESC_TYPE_REL_MSDU;
	if (!trusted)
		goto fault;
	address = le32_to_cpu(status->buf_va_lo) |
		  ((u64)le32_get_bits(status->buf_va_hi, BUFFER_ADDR_INFO1_ADDR) << 32);
	batch->address[batch->count++] = address;
	batch->last = status;
	if (FIELD_GET(HAL_WBM_COMPL_TX_INFO0_TQM_RELEASE_REASON, info0) ==
	    HAL_WBM_TQM_REL_REASON_FRAME_ACKED)
		batch->acked++;
	if (batch->count == ARRAY_SIZE(batch->address))
		ath12k_woe_tx_flush(ab, batch);
	return true;
fault:
	woe->ops->tx_reclaim_fault(woe->lease);
	dev_warn_ratelimited(ab->dev, "WOE WBM4 invalid completion: info0 %#x\n", info0);
	return true;
}

void ath12k_woe_pool_init(struct ath12k_base *ab)
{
	struct ath12k_woe *woe;
	const char *stage = "ops";
	int ret;

	if (!ath12k_woe_reo_host_requested(ab) || WARN_ON(ab->woe))
		return;
	woe = kzalloc(sizeof(*woe), GFP_KERNEL);
	if (!woe)
		return;
	xa_init(&woe->rx_dma_cookies);
	woe->ops = zte_nppt_woe_get_ops();
	if (!woe->ops || woe->ops->version != ZTE_NPPT_WOE_API_VERSION ||
	    !woe->ops->claim || !woe->ops->release || !woe->ops->rx_pool_alloc ||
	    !woe->ops->tx_prepare || !woe->ops->tx_start || !woe->ops->tx_stop ||
	    !woe->ops->tx_unprepare || !woe->ops->tx_reclaim ||
	    !woe->ops->tx_reclaim_batch || !woe->ops->tx_reclaim_fault ||
	    !woe->ops->rx_prepare || !woe->ops->rx_unprepare ||
	    !woe->ops->rx_set_receiver || !woe->ops->rx_start ||
	    !woe->ops->rx_stop || !woe->ops->rx_publish ||
	    !woe->ops->rx_stock_reap || !woe->ops->rx_key_revoke ||
	    !woe->ops->tid_set || !woe->ops->ap_revoke ||
	    !woe->ops->tid_clear || !woe->ops->ser_prepare) {
		ret = -EOPNOTSUPP;
		goto free;
	}
	stage = "pool claim";
	ret = woe->ops->claim(ab->dev, &woe->lease, &woe->resources);
	if (ret)
		goto free;
	stage = "TX queue preparation";
	ret = ath12k_woe_queue_prepare(ab, woe);
	if (ret) {
		woe->ops->release(woe->lease);
		goto free;
	}
	ath12k_woe_rx_pool_init(ab, woe);
	woe->ab = ab;
	INIT_DELAYED_WORK(&woe->tid_work, ath12k_woe_tid_work);
	INIT_DELAYED_WORK(&woe->reap_work, ath12k_woe_reap_work);
	skb_queue_head_init(&woe->direct_rx);
	spin_lock_bh(&ab->dp->dp_lock);
	ab->woe = woe;
	spin_unlock_bh(&ab->dp->dp_lock);
	ath12k_info(ab, "WOE Stock Direct pool claimed: entries %u TX %pad free %pad\n",
		    woe->resources.entries, &woe->resources.tx_dma, &woe->resources.free_dma);
	return;
free:
	kfree(woe);
	ath12k_warn(ab, "WOE %s failed: %d\n", stage, ret);
}

struct ath12k_woe_ser_collect {
	struct ath12k_base *ab;
	unsigned long *seen;
	struct ath12k_rx_desc_info **descs;
	unsigned int count, duplicates;
};

static int ath12k_woe_ser_collect(void *private, u32 dma)
{
	struct ath12k_woe_ser_collect *collect = private;
	struct ath12k_base *ab = collect->ab;
	struct ath12k_woe *woe = ab->woe;
	struct ath12k_rx_desc_info *desc = ath12k_woe_rx_desc(ab, dma);
	void *index = xa_load(&woe->rx_dma_cookies, dma / DP_RX_BUFFER_SIZE);
	unsigned long slot;

	if (!desc || !xa_is_value(index))
		return -ERANGE;
	slot = xa_to_value(index);
	if (slot >= ath12k_dp_rx_desc_count(&ab->profile_param->dp_params) || !desc->in_use ||
	    desc->device_id != ab->device_id || desc->magic != ATH12K_DP_RX_DESC_MAGIC ||
	    !READ_ONCE(desc->skb) || ATH12K_SKB_RXCB(desc->skb)->paddr != dma)
		return -ESTALE;
	if (test_and_set_bit(slot, collect->seen)) {
		collect->duplicates++;
		return 0;
	}
	collect->descs[collect->count++] = desc;
	return 0;
}

int ath12k_woe_ser_prepare(struct ath12k_base *ab)
{
	struct ath12k_woe *woe = ab->woe;
	struct ath12k_woe_ser_collect collect = { .ab = ab };
	unsigned int group, index;
	int ret = -ENOMEM;

	if (!woe || !woe->queue_prepared)
		return 0;
	if (!woe->rx_stock || !woe->ops->ser_prepare) {
		ath12k_woe_tx_stop(ab, false);
		return -EOPNOTSUPP;
	}
	collect.seen = bitmap_zalloc(ath12k_dp_rx_desc_count(&ab->profile_param->dp_params), GFP_KERNEL);
	collect.descs = kvcalloc(ath12k_dp_rx_desc_count(&ab->profile_param->dp_params), sizeof(*collect.descs), GFP_KERNEL);
	spin_lock_bh(&ab->dp->dp_lock);
	woe->tids_enabled = false;
	for (group = 0; group < ARRAY_SIZE(woe->tids); group++)
		ath12k_woe_ap_revoke(woe, group);
	spin_unlock_bh(&ab->dp->dp_lock);
	ath12k_hif_irq_disable(ab);
	cancel_delayed_work_sync(&woe->reap_work);
	cancel_delayed_work_sync(&woe->tid_work);
	if (!collect.seen || !collect.descs) {
		ath12k_woe_tx_stop(ab, false);
		goto out;
	}
	ret = woe->ops->ser_prepare(woe->lease, ath12k_woe_ser_collect, &collect);
	if (ret)
		goto out;
	for (index = 0; index < collect.count; index++) {
		struct ath12k_rx_desc_info *desc = collect.descs[index];

		dev_kfree_skb_any(ath12k_dp_rx_take_buffer(ab->dp, desc, false));
	}
	ath12k_info(ab, "WOE SER part1 ready: RX reclaimed=%u duplicates=%u pool=%u\n",
		    collect.count, collect.duplicates, ath12k_dp_rx_desc_count(&ab->profile_param->dp_params));
out:
	bitmap_free(collect.seen);
	kvfree(collect.descs);
	if (ret)
		ath12k_err(ab, "WOE SER DMA quarantine (%d), radio reset withheld\n", ret);
	return ret;
}

void ath12k_woe_tx_stop(struct ath12k_base *ab, bool can_wait)
{
	struct ath12k_woe *woe = ab->woe;

	if (woe && woe->queue_prepared)
		woe->ops->tx_stop(woe->lease, can_wait &&
				  test_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags));
}

void ath12k_woe_pool_free(struct ath12k_base *ab)
{
	struct ath12k_woe *woe = ab->woe;

	if (!woe)
		return;
	if (woe->queue_prepared) {
		struct hal_srng *ring = &ab->hal.srng_list[ab->dp->tx_ring[3].tcl_data_ring.ring_id];
		u32 base = ring->hwreg_base[HAL_SRNG_REG_GRP_R0];
		u32 value = ath12k_hif_read32(ab, base + HAL_TCL1_RING_MISC_OFFSET(&ab->hal));

		ath12k_woe_tx_stop(ab, false);
		ath12k_hif_irq_disable(ab);
		WARN_ON(test_bit(ATH12K_FLAG_EXT_IRQ_ENABLED, &ab->dev_flags));
		ath12k_hif_write32(ab, base + HAL_TCL1_RING_MISC_OFFSET(&ab->hal),
				   value & ~HAL_TCL1_RING_MISC_SRNG_ENABLE);
		ath12k_hif_read32(ab, base + HAL_TCL1_RING_MISC_OFFSET(&ab->hal));
		ath12k_woe_rx_unprepare(ab);
		woe->ops->tx_unprepare(woe->lease);
	}
	spin_lock_bh(&ab->dp->dp_lock);
	ab->woe = NULL;
	spin_unlock_bh(&ab->dp->dp_lock);
	woe->ops->release(woe->lease);
	xa_destroy(&woe->rx_dma_cookies);
	kvfree(woe->rx_chunks);
	kfree(woe);
}

EXPORT_SYMBOL_GPL(ath12k_woe_reo_host_requested);
EXPORT_SYMBOL_GPL(ath12k_woe_peer_route);
EXPORT_SYMBOL_GPL(ath12k_woe_peer_reserve_tids);
EXPORT_SYMBOL_GPL(ath12k_woe_peer_release_tids);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_prepare);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_unprepare);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_ring_owned);
EXPORT_SYMBOL_GPL(ath12k_woe_reo_entries);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_stock);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_stock_poll);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_buffer);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_desc);
EXPORT_SYMBOL_GPL(ath12k_woe_rx_generation);
EXPORT_SYMBOL_GPL(ath12k_woe_host_tx_rings);
EXPORT_SYMBOL_GPL(ath12k_woe_wbm_cc_mask);
EXPORT_SYMBOL_GPL(ath12k_woe_tx_key_revoke);
EXPORT_SYMBOL_GPL(ath12k_woe_tx_flush);
EXPORT_SYMBOL_GPL(ath12k_woe_tx_complete);
EXPORT_SYMBOL_GPL(ath12k_woe_pool_init);
EXPORT_SYMBOL_GPL(ath12k_woe_tx_stop);
EXPORT_SYMBOL_GPL(ath12k_woe_ser_prepare);
EXPORT_SYMBOL_GPL(ath12k_woe_pool_free);
