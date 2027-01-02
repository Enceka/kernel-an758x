/* SPDX-License-Identifier: BSD-3-Clause-Clear */
#ifndef ATH12K_WOE_H
#define ATH12K_WOE_H

#include <linux/types.h>

struct ath12k_base;
struct ath12k_link_vif;
struct ath12k_dp_link_peer;
struct ath12k_rx_desc_info;
struct hal_reo_dest_ring;
struct hal_wbm_completion_ring_tx;
struct sk_buff;
struct sk_buff_head;

#define ATH12K_WOE_TID_GROUPS 150
#define ATH12K_WOE_TIDS_PER_GROUP 8
#define ATH12K_WOE_REO_RING (HAL_SRNG_RING_ID_REO2SW8 - HAL_SRNG_RING_ID_REO2SW1)
#define ATH12K_WOE_RX_BATCH 32
#define ATH12K_WOE_TX_BATCH 64

struct ath12k_woe_tx_batch {
	dma_addr_t address[ATH12K_WOE_TX_BATCH];
	const struct hal_wbm_completion_ring_tx *last;
	unsigned int count;
	unsigned int acked;
};

#ifdef CONFIG_ATH12K_ZTE_WOE
bool ath12k_woe_reo_host_requested(struct ath12k_base *ab);
void ath12k_woe_peer_route(struct ath12k_link_vif *arvif, const u8 *addr, bool enable);
void ath12k_woe_peer_reserve_tids(struct ath12k_link_vif *arvif, const u8 *addr);
void ath12k_woe_peer_release_tids(struct ath12k_base *ab, struct ath12k_dp_link_peer *peer);

void ath12k_woe_rx_prepare(struct ath12k_base *ab);
void ath12k_woe_rx_unprepare(struct ath12k_base *ab);
bool ath12k_woe_rx_ring_owned(struct ath12k_base *ab);
u32 ath12k_woe_reo_entries(struct ath12k_base *ab);
bool ath12k_woe_rx_stock(struct ath12k_base *ab);
int ath12k_woe_rx_stock_poll(struct ath12k_base *ab, struct sk_buff_head *msdus, int budget);
void *ath12k_woe_rx_buffer(struct ath12k_base *ab, u32 cookie, dma_addr_t *dma);
struct ath12k_rx_desc_info *ath12k_woe_rx_desc(struct ath12k_base *ab, dma_addr_t dma);
u64 ath12k_woe_rx_generation(struct ath12k_base *ab, const struct ath12k_dp_link_peer *peer);

u8 ath12k_woe_host_tx_rings(struct ath12k_base *ab);
u32 ath12k_woe_wbm_cc_mask(struct ath12k_base *ab, u32 mask);
void ath12k_woe_tx_key_revoke(struct ath12k_base *ab, struct ath12k_dp_link_peer *peer);
void ath12k_woe_tx_flush(struct ath12k_base *ab, struct ath12k_woe_tx_batch *batch);
bool ath12k_woe_tx_complete(struct ath12k_base *ab, int ring_id,
			    struct hal_wbm_completion_ring_tx *status,
			    struct ath12k_woe_tx_batch *batch);

void ath12k_woe_pool_init(struct ath12k_base *ab);
void ath12k_woe_tx_stop(struct ath12k_base *ab, bool can_wait);
int ath12k_woe_ser_prepare(struct ath12k_base *ab);
void ath12k_woe_pool_free(struct ath12k_base *ab);

#else
static inline bool ath12k_woe_reo_host_requested(struct ath12k_base *ab)
{
	return false;
}

static inline void ath12k_woe_peer_route(struct ath12k_link_vif *arvif,
					 const u8 *addr, bool enable) {}
static inline void ath12k_woe_peer_reserve_tids(struct ath12k_link_vif *arvif,
						const u8 *addr) {}
static inline void ath12k_woe_peer_release_tids(struct ath12k_base *ab,
						struct ath12k_dp_link_peer *peer) {}
static inline void ath12k_woe_rx_prepare(struct ath12k_base *ab) {}
static inline void ath12k_woe_rx_unprepare(struct ath12k_base *ab) {}
static inline bool ath12k_woe_rx_ring_owned(struct ath12k_base *ab)
{
	return false;
}

static inline u32 ath12k_woe_reo_entries(struct ath12k_base *ab)
{
	return DP_REO_DST_RING_SIZE;
}

static inline bool ath12k_woe_rx_stock(struct ath12k_base *ab)
{
	return false;
}

static inline int ath12k_woe_rx_stock_poll(struct ath12k_base *ab,
					   struct sk_buff_head *msdus, int budget)
{
	return 0;
}

static inline void *ath12k_woe_rx_buffer(struct ath12k_base *ab, u32 cookie,
					 dma_addr_t *dma)
{
	return NULL;
}

static inline u8 ath12k_woe_host_tx_rings(struct ath12k_base *ab)
{
	return ab->hw_params->max_tx_ring;
}

static inline u32 ath12k_woe_wbm_cc_mask(struct ath12k_base *ab, u32 mask)
{
	return mask;
}

static inline void ath12k_woe_tx_key_revoke(struct ath12k_base *ab,
					    struct ath12k_dp_link_peer *peer) {}
static inline void ath12k_woe_tx_flush(struct ath12k_base *ab,
				       struct ath12k_woe_tx_batch *batch) {}
static inline bool ath12k_woe_tx_complete(struct ath12k_base *ab, int ring_id,
					   struct hal_wbm_completion_ring_tx *status,
					   struct ath12k_woe_tx_batch *batch)
{
	return false;
}

static inline void ath12k_woe_pool_init(struct ath12k_base *ab) {}
static inline void ath12k_woe_tx_stop(struct ath12k_base *ab, bool can_wait) {}
static inline int ath12k_woe_ser_prepare(struct ath12k_base *ab)
{
	return 0;
}

static inline void ath12k_woe_pool_free(struct ath12k_base *ab) {}
#endif
#endif /* ATH12K_WOE_H */
