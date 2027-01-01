/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Include after the PHY ID and AIR_AUX_CTRL_STATUS definitions. */
#ifndef AIR_EN8811H_DIAG_H
#define AIR_EN8811H_DIAG_H

#include <linux/int_log.h>
#include <linux/phy.h>

struct en8811h_diag;
struct en8811h_pair_sample;

#ifdef CONFIG_DEBUG_FS
static int en8811h_diag_refresh_pair(struct phy_device *phydev,
				     struct en8811h_pair_sample *sample);
static void en8811h_diag_snapshot(struct en8811h_diag *diag,
				  struct phy_device *phydev, int an_status,
				  const char *event);
#endif

/* EN8811H revision 1, MD32 25062302, BUCKPBUS per-pair MSE registers. */
#define EN8811H_MSE_REG_A		0x080a58
#define EN8811H_MSE_REG_B		0x080a5c
#define EN8811H_MSE_REG_C		0x080a60
#define EN8811H_MSE_REG_D		0x080a64
#define EN8811H_MSE_REG_COUNT		4

#define EN8811H_PCS_STAT1_HI_BER	BIT(1)
#define EN8811H_IDLE_ERROR_MASK		GENMASK(7, 0)

enum en8811h_phy_stat_index {
	EN8811H_STAT_PCS_BLOCK_LOCK,
	EN8811H_STAT_PCS_HIGH_BER,
	EN8811H_STAT_PCS_ERRORED_BLOCKS,
	EN8811H_STAT_PCS_BER,
	EN8811H_STAT_PCS_RX_FAULT_EVENTS,
	EN8811H_STAT_PCS_TX_FAULT_EVENTS,
	EN8811H_STAT_PMA_RX_FAULT_EVENTS,
	EN8811H_STAT_PMA_TX_FAULT_EVENTS,
	EN8811H_STAT_IDLE_ERRORS,
	EN8811H_STAT_READ_ERRORS,
	EN8811H_STAT_PCS_RX_FAULT,
	EN8811H_STAT_PCS_TX_FAULT,
	EN8811H_STAT_PMA_RX_FAULT,
	EN8811H_STAT_PMA_TX_FAULT,
	EN8811H_STAT_MS_FAULT,
	EN8811H_STAT_RX_QUAL_TIMEOUT,
	EN8811H_STAT_ADV_WITHDRAWN,
	EN8811H_STAT_FALSE_2P5G,
	EN8811H_STAT_DOWNSHIFT_100M,
	EN8811H_STAT_DOWNSHIFT_1G,
	EN8811H_STAT_PCS_BER_TOTAL,
	EN8811H_STAT_COUNT,
};

struct en8811h_stat_sample {
	int pcs_stat1;
	int pcs_stat2;
	int pcs_fault;
	int pma_fault;
};

static void en8811h_collect_stats(struct phy_device *phydev,
				  struct en8811h_stat_sample *sample);

struct en8811h_phy_stats {
	u64 pcs_errored_blocks;
	u64 pcs_ber_total;
	u64 idle_errors;
	u64 pcs_rx_fault_events;
	u64 pcs_tx_fault_events;
	u64 pma_rx_fault_events;
	u64 pma_tx_fault_events;
	u64 read_errors;
	u64 ms_fault;
	u64 rx_qual_timeout;
	u64 adv_withdrawn;
	u64 false_2p5g;
	u64 downshift_100m;
	u64 downshift_1g;
	int idle_sample;
	u16 pcs_stat1;
	u16 pcs_fault_raw;
	u8 pcs_ber;
	bool pcs_rx_fault;
	bool pcs_tx_fault;
	bool pma_rx_fault;
	bool pma_tx_fault;
	bool pcs_valid;
	bool pma_valid;
};

static const u32 en8811h_mse_regs[EN8811H_MSE_REG_COUNT] = {
	EN8811H_MSE_REG_A, EN8811H_MSE_REG_B,
	EN8811H_MSE_REG_C, EN8811H_MSE_REG_D,
};

static int en8811h_mse_check_link(struct phy_device *phydev)
{
	int val;

	lockdep_assert_held(&phydev->lock);
	if (phydev->suspended || phydev->suspended_by_mdio_bus)
		return -EBUSY;
	if (!phydev->link || phydev->state != PHY_RUNNING ||
	    !phydev->autoneg_complete)
		return -ENOLINK;
	if (phydev->speed != SPEED_2500)
		return -EOPNOTSUPP;

	val = phy_read(phydev, MII_BMCR);
	if (val < 0)
		return val;
	if (val == U16_MAX)
		return -EIO;
	if (val & (BMCR_RESET | BMCR_ANRESTART | BMCR_PDOWN | BMCR_ISOLATE))
		return -EAGAIN;

	val = phy_read(phydev, AIR_AUX_CTRL_STATUS);
	if (val < 0)
		return val;
	if (val == U16_MAX)
		return -EIO;
	if ((val & AIR_AUX_CTRL_STATUS_SPEED_MASK) !=
	    AIR_AUX_CTRL_STATUS_SPEED_2500)
		return -EAGAIN;

	return 0;
}

static int en8811h_read_mse_regs(struct phy_device *phydev, u16 raw[EN8811H_MSE_REG_COUNT])
{
	bool all_beef = true;
	u32 value;
	int ret;

	for (unsigned int i = 0; i < EN8811H_MSE_REG_COUNT; i++) {
		ret = air_phy_buckpbus_reg_read(phydev, en8811h_mse_regs[i], &value);
		if (ret < 0)
			return ret;
		if (value == U32_MAX)
			return -EIO;
		raw[i] = lower_16_bits(value);
		if (raw[i] != 0xbeef)
			all_beef = false;
	}

	/* All four words read 0xbeef during receiver loss. Preserve the
	 * raw snapshot but never convert this pattern into four SNRs.
	 */
	return all_beef ? -ENODATA : 0;
}

static int en8811h_read_mse_raw(struct phy_device *phydev, u16 raw[EN8811H_MSE_REG_COUNT])
{
	int ret;

	ret = en8811h_mse_check_link(phydev);
	if (ret)
		return ret;

	ret = en8811h_read_mse_regs(phydev, raw);
	if (ret)
		return ret;

	return en8811h_mse_check_link(phydev);
}

#ifdef CONFIG_DEBUG_FS
#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/idr.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <linux/unaligned.h>

#include "air_phy_lib.h"

#define EN8811H_HISTORY_LEN 64
#define EN8811H_SNAPSHOT_LEN 16
#define EN8811H_FABRIC_COUNTER_COUNT 5

/* Private DM layout of EN8811H revision 1, MD32 25062302. */
#define EN8811H_DM_FW_VERSION		0x25062302
#define EN8811H_DM_AN_STATUS		0x0930
#define EN8811H_DM_AN_VALID		BIT(31)
#define EN8811H_DM_AN_FIRST		0x0a30
#define EN8811H_DM_AN_LAST		0x0a6c
#define EN8811H_DM_LOG_CURSOR		0x3de0
#define EN8811H_DM_LOG_TAIL		0x3de4
#define EN8811H_DM_LOG_BASE		0x3de8
#define EN8811H_DM_LOG_LEN		0x3dec
#define EN8811H_DM_LOG_LIMIT		0x3df0
#define EN8811H_DM_LOG_START		0x1200
#define EN8811H_DM_LOG_BYTES		0x1600
#define EN8811H_DM_LOG_WORDS		128

static DEFINE_IDA(en8811h_diag_ids);
static const char * const en8811h_diag_fields[] = {
	"link", "speed", "an_done", "requested_cfg", "cached_cfg", "role", "cached_lp2500",
	"c22_cfg", "adv1000", "an_cfg", "adv2500", "fast_retrain_adv",
	"lp2500", "ms_res", "ms_fault", "local_ok", "remote_ok", "lp_reset_req", "aux_speed",
	"running",
};

struct en8811h_diag_reg {
	u32 reg;
	const char *name;
	u32 mask;
};

/* EN8811H v2.0.8 debugfs, mtk-openwrt-feeds 25.12 c41d66aa50c7. */
static const struct en8811h_diag_reg en8811h_serdes_regs[] = {
	{ 0x3a48, "md32_loop" },
	{ 0x3a64, "rx_sync" },
	{ 0xc0b04, "ss_link_status" },
	{ 0xe0004, "system_link_mode" },
};

static const struct en8811h_diag_reg en8811h_dm_regs[] = {
	{ 0x3a84, "dm_3a84" },
	{ 0x3a88, "dm_3a88" },
	{ 0x3a90, "dm_3a90" },
	{ EN8811H_DM_TRAINING, "dm_3a9c" },
	{ 0x3afc, "dm_3afc" },
	{ EN8811H_DM_LOG_CURSOR, "cursor_3de0" },
	{ 0x8000a0, "rx_a0", GENMASK(13, 12) },
	{ 0x3025c, "state_3025c", GENMASK(4, 0) },
	{ 0x30260, "bit8_30260", BIT(8) },
	{ 0x1020c, "state_1020c", GENMASK(3, 1) },
};

/* Raw MD32-polled system-side counters. Their field meanings are kept
 * separate until the values are calibrated against controlled traffic.
 */
static const struct en8811h_diag_reg en8811h_fabric_counters[] = {
	{ 0x0e0098, "buckpbus_0e0098" },
	{ 0x0e009c, "buckpbus_0e009c" },
	{ 0x0e00a4, "buckpbus_0e00a4" },
	{ 0x131004, "buckpbus_131004" },
	{ 0x132004, "buckpbus_132004" },
};

struct en8811h_diag_entry {
	s64 ms;
	const char *event;
	s16 value[ARRAY_SIZE(en8811h_diag_fields)];
	u8 serdes_errors;
	u16 dm_errors;
	u32 serdes[ARRAY_SIZE(en8811h_serdes_regs)];
	u32 dm[ARRAY_SIZE(en8811h_dm_regs)];
};

struct en8811h_rx_stats {
	u64 starts, invalid_start;
	u64 local_missing, remote_missing;
	u64 local_loss, remote_loss;
	u64 drops_running, drops_other;
};

struct en8811h_pair_sample {
	s64 ms;
	u16 margin[4];
	u16 mse[EN8811H_MSE_REG_COUNT];
	u16 mse_snr_db_x100[EN8811H_MSE_REG_COUNT];
	u8 role;
	bool valid;
};

struct en8811h_link_snapshot {
	s64 pair_ms;
	u16 event_margin[EN8811H_MSE_REG_COUNT];
	u16 event_mse[EN8811H_MSE_REG_COUNT];
	s64 ms;
	const char *event;
	int an_status;
	u16 margin[EN8811H_MSE_REG_COUNT];
	u16 mse[EN8811H_MSE_REG_COUNT];
	u16 mse_snr_db_x100[EN8811H_MSE_REG_COUNT];
	u16 pcs_stat1;
	u16 pcs_stat2;
	u16 pcs_fault;
	u16 pma_fault;
	u16 idle_errors;
	u32 log_cursor;
	u64 pcs_errored_blocks;
	u64 idle_errors_total;
	u64 pcs_rx_fault_events;
	u64 pcs_tx_fault_events;
	u64 pma_rx_fault_events;
	u64 pma_tx_fault_events;
	u8 errors;
	bool pair_valid;
};

struct en8811h_diag {
	struct phy_device *phydev;
	struct en8811h_phy_stats *phy_stats;
	struct dentry *dir;
	int id;
	u32 fw_version;
	u64 samples, records, read_errors, link_drops;
	struct en8811h_rx_stats master, slave, unknown;
	struct en8811h_rx_stats *active;
	int previous_rx;
	struct en8811h_pair_sample pair;
	struct en8811h_pair_sample last_pair;
	s64 last_ms;
	struct en8811h_diag_entry history[EN8811H_HISTORY_LEN];
	u64 snapshot_records;
	struct en8811h_link_snapshot snapshots[EN8811H_SNAPSHOT_LEN];
};

static bool en8811h_has_dm(const struct en8811h_diag *diag)
{
	return diag->phydev->phy_id == EN8811H_PHY_ID &&
	       diag->fw_version == EN8811H_DM_FW_VERSION;
}

static bool en8811h_log_cursor_valid(u32 cursor)
{
	return cursor < EN8811H_DM_LOG_BYTES;
}

/* Return SNR in dB * 100 without floating point. */
static u16 en8811h_mse_snr_db_x100(u16 raw)
{
	u64 log_mdb, snr_mdb;

	if (!raw)
		return 5100;

	/* 48.165 - 10 * log10(raw), in milli-dB. */
	log_mdb = div_u64((u64)intlog10(raw) * 10000 + (1U << 23),
			  1U << 24);
	if (log_mdb >= 48165)
		return 0;

	snr_mdb = 48165 - log_mdb;
	return min_t(u64, DIV_ROUND_CLOSEST(snr_mdb, 10), 5100);
}

static bool en8811h_pair_training(int status)
{
	return status >= 0 && (status & (MDIO_AN_10GBT_STAT_LPTRR |
					 MDIO_AN_10GBT_STAT_MS_FAULT));
}

/* Attribute the entire raw 2.5G interval to its initial resolved role.
 * On link loss the PHY may already report a different role or speed.
 */
static void en8811h_count_rx(struct en8811h_diag *diag, struct phy_device *phydev,
			     int status, bool restart)
{
	struct en8811h_rx_stats *stats = diag->active;
	int lost;

	/* Invalidate even when no debugfs reader observed the transition. */
	if (restart || !phydev->link || phydev->state != PHY_RUNNING ||
	    phydev->speed != SPEED_2500 || !phydev->autoneg_complete ||
	    phydev->master_slave_state != diag->pair.role || en8811h_pair_training(status))
		diag->pair.valid = false;

	/* A restart may finish between two polls without a sampled down. */
	if (restart) {
		diag->active = NULL;
		diag->previous_rx = -1;
		return;
	}

	if (!phydev->link || phydev->speed != SPEED_2500) {
		if (stats && !phydev->link) {
			if (phydev->state == PHY_RUNNING)
				stats->drops_running++;
			else
				stats->drops_other++;
		}
		diag->active = NULL;
		return;
	}

	if (!stats || phydev->state == PHY_UP) {
		switch (phydev->master_slave_state) {
		case MASTER_SLAVE_STATE_MASTER:
			stats = &diag->master;
			break;
		case MASTER_SLAVE_STATE_SLAVE:
			stats = &diag->slave;
			break;
		default:
			stats = &diag->unknown;
			break;
		}
		diag->active = stats;
		stats->starts++;
		if (status < 0) {
			stats->invalid_start++;
		} else {
			if (!(status & MDIO_AN_10GBT_STAT_LOCOK))
				stats->local_missing++;
			if (!(status & MDIO_AN_10GBT_STAT_REMOK))
				stats->remote_missing++;
		}
	} else if (status >= 0 && diag->previous_rx >= 0) {
		lost = diag->previous_rx & ~status;
		if (lost & MDIO_AN_10GBT_STAT_LOCOK)
			stats->local_loss++;
		if (lost & MDIO_AN_10GBT_STAT_REMOK)
			stats->remote_loss++;
	}
	diag->previous_rx = status;
}

/* Both control words encode force, master and preference in that order. */
static int en8811h_diag_cfg(int val, int force, int master, int prefer)
{
	if (val < 0)
		return -1;
	if (val & force)
		return val & master ? MASTER_SLAVE_CFG_MASTER_FORCE :
				      MASTER_SLAVE_CFG_SLAVE_FORCE;
	return val & prefer ? MASTER_SLAVE_CFG_MASTER_PREFERRED :
			      MASTER_SLAVE_CFG_SLAVE_PREFERRED;
}

static int en8811h_diag_bit(int val, int mask)
{
	return val < 0 ? -1 : !!(val & mask);
}

static int en8811h_diag_checked(struct en8811h_diag *diag, int val)
{
	if (val >= 0 && val != 0xffff)
		return val;
	diag->read_errors++;
	return -1;
}

/* Caller holds phydev->lock. Non-NULL events are static restart labels. */
static void en8811h_diag_sample(struct en8811h_diag *diag, struct phy_device *phydev,
				int lp, const char *event)
{
	static const int speeds[] = { SPEED_10, SPEED_100, SPEED_1000, SPEED_2500 };
	const struct en8811h_diag_entry *prev = NULL;
	struct en8811h_diag_entry entry;
	unsigned int idx, i;
	int ctl, adv, aux;
	bool link_loss = false;
	s64 now_ms;

	if (!diag)
		return;
	lockdep_assert_held(&phydev->lock);

	/* Leave latched link and master/slave status to phylib. */
	ctl = en8811h_diag_checked(diag, phy_read(phydev, MII_CTRL1000));
	adv = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_CTRL);
	adv = en8811h_diag_checked(diag, adv);
	lp = en8811h_diag_checked(diag, lp);
	en8811h_count_rx(diag, phydev, lp, event);
	aux = en8811h_diag_checked(diag, phy_read(phydev, AIR_AUX_CTRL_STATUS));
	idx = FIELD_GET(AIR_AUX_CTRL_STATUS_SPEED_MASK, aux);
	aux = aux >= 0 && idx < ARRAY_SIZE(speeds) ? speeds[idx] : SPEED_UNKNOWN;

	diag->samples++;
	diag->last_ms = ktime_to_ms(ktime_get_boottime());
	now_ms = diag->last_ms;
	entry = (struct en8811h_diag_entry) {
		.ms = diag->last_ms,
		.event = event ?: "sample",
		.value = {
			phydev->link, phydev->speed, phydev->autoneg_complete,
			phydev->master_slave_set, phydev->master_slave_get,
			phydev->master_slave_state,
			linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
					  phydev->lp_advertising),
			en8811h_diag_cfg(ctl, CTL1000_ENABLE_MASTER, CTL1000_AS_MASTER,
					 CTL1000_PREFER_MASTER),
			en8811h_diag_bit(ctl, ADVERTISE_1000FULL),
			en8811h_diag_cfg(adv, MDIO_AN_10GBT_CTRL_MS_ENABLE,
					 MDIO_AN_10GBT_CTRL_MS_VALUE,
					 MDIO_AN_10GBT_CTRL_MS_PORT_TYPE),
			en8811h_diag_bit(adv, MDIO_AN_10GBT_CTRL_ADV2_5G),
			en8811h_diag_bit(adv, MDIO_AN_10GBT_CTRL_ADVFSRT2_5G),
			en8811h_diag_bit(lp, MDIO_AN_10GBT_STAT_LP2_5G),
			en8811h_diag_bit(lp, MDIO_AN_10GBT_STAT_MS_RES),
			en8811h_diag_bit(lp, MDIO_AN_10GBT_STAT_MS_FAULT),
			en8811h_diag_bit(lp, MDIO_AN_10GBT_STAT_LOCOK),
			en8811h_diag_bit(lp, MDIO_AN_10GBT_STAT_REMOK),
			en8811h_diag_bit(lp, MDIO_AN_10GBT_STAT_LPTRR), aux,
			phydev->state == PHY_RUNNING,
		},
	};

	if (diag->records) {
		prev = &diag->history[(diag->records - 1) % EN8811H_HISTORY_LEN];
		if (prev->value[0] && !phydev->link)
			diag->link_drops++;
		link_loss = (prev->value[0] && !entry.value[0]) ||
			    (prev->value[15] == 1 && !entry.value[15]) ||
			    (prev->value[16] == 1 && !entry.value[16]);
		if (link_loss)
			en8811h_diag_snapshot(diag, phydev, lp, event ?: "link_loss");
	}

	/* Refresh the pre-loss sample even when the history row is unchanged. */
	if (event || !phydev->link || phydev->state != PHY_RUNNING ||
	    !phydev->autoneg_complete || phydev->speed != SPEED_2500) {
		diag->last_pair.valid = false;
	} else if (entry.value[15] == 1 && entry.value[16] == 1 &&
		   !en8811h_pair_training(lp) &&
		   (!diag->last_pair.valid || now_ms - diag->last_pair.ms >= 1000)) {
		struct en8811h_pair_sample sample = {
			.role = phydev->master_slave_state,
		};

		if (!en8811h_diag_refresh_pair(phydev, &sample))
			diag->last_pair = sample;
	}
	if (prev && !event && !memcmp(prev->value, entry.value, sizeof(entry.value)))
		return;

	/* Sample after deduplication so the MD32 loop never triggers a record. */
	for (i = 0; i < ARRAY_SIZE(en8811h_serdes_regs); i++) {
		if (air_phy_buckpbus_reg_read(phydev, en8811h_serdes_regs[i].reg,
					      &entry.serdes[i]) < 0) {
			entry.serdes_errors |= BIT(i);
			diag->read_errors++;
		}
	}
	if (en8811h_has_dm(diag)) {
		for (i = 0; i < ARRAY_SIZE(en8811h_dm_regs); i++) {
			const struct en8811h_diag_reg *reg = &en8811h_dm_regs[i];
			u32 value;

			if (air_phy_buckpbus_reg_read(phydev, reg->reg, &value) < 0 ||
			    value == U32_MAX ||
			    (reg->reg == EN8811H_DM_LOG_CURSOR &&
			     !en8811h_log_cursor_valid(value))) {
				entry.dm_errors |= BIT(i);
				diag->read_errors++;
				continue;
			}
			entry.dm[i] = reg->mask ? field_get(reg->mask, value) : value;
		}
	}
	diag->history[diag->records++ % EN8811H_HISTORY_LEN] = entry;
}

enum en8811h_diag_view {
	EN8811H_STATUS, EN8811H_HISTORY, EN8811H_DIFF, EN8811H_ERRORS,
	EN8811H_SERDES, EN8811H_RX_STATS, EN8811H_LIVE_STATUS,
	EN8811H_PAIR_QUALITY,
	EN8811H_DM_STATE, EN8811H_AN_SNAPSHOT, EN8811H_MD32_LOG,
	EN8811H_LINK_SNAPSHOTS, EN8811H_FABRIC_COUNTERS,
};

static void en8811h_show_rx_stats(struct seq_file *s, const char *role,
				  const struct en8811h_rx_stats *stats)
{
	seq_printf(s, "%s %llu %llu %llu %llu %llu %llu %llu %llu\n", role,
		   stats->starts, stats->invalid_start,
		   stats->local_missing, stats->remote_missing,
		   stats->local_loss, stats->remote_loss,
		   stats->drops_running, stats->drops_other);
}

static void en8811h_show_words(struct seq_file *s, const u32 *words, u16 errors,
			       unsigned int count)
{
	unsigned int i;

	for (i = 0; i < count; i++) {
		if (errors & BIT(i))
			seq_puts(s, " ERR");
		else
			seq_printf(s, " 0x%08x", words[i]);
	}
}

/* IRQ 30 publishes sixteen words and sets bit 31 in a separate status
 * word. Keep only an occupancy count, never the AN pages or a fingerprint.
 */
static int en8811h_an_snapshot_show(struct seq_file *s, struct phy_device *phydev)
{
	u32 before, after, addr, word;
	unsigned int nonzero = 0;
	int ret;

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_AN_STATUS, &before);
	if (ret < 0)
		return ret;
	if (before == U32_MAX)
		return -EIO;

	if (before & EN8811H_DM_AN_VALID) {
		for (addr = EN8811H_DM_AN_FIRST; addr <= EN8811H_DM_AN_LAST;
		     addr += sizeof(word)) {
			ret = air_phy_buckpbus_reg_read(phydev, addr, &word);
			if (ret < 0)
				return ret;
			if (word)
				nonzero++;
		}
	}

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_AN_STATUS, &after);
	if (ret < 0)
		return ret;
	if (before != after)
		return -EAGAIN;

	seq_printf(s, "valid %u\n", !!(before & EN8811H_DM_AN_VALID));
	if (before & EN8811H_DM_AN_VALID)
		seq_printf(s, "nonzero_words %u\n", nonzero);
	return 0;
}

/* The firmware stores an MD32 address and byte offsets. Never use an
 * address or length read from DM to select a BUCKPBUS region.
 */
static int en8811h_log_cursor(struct phy_device *phydev, u32 *cursor, u32 *tail)
{
	u32 base, len, limit;
	int ret;

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_LOG_BASE, &base);
	if (ret < 0)
		return ret;
	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_LOG_LEN, &len);
	if (ret < 0)
		return ret;
	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_LOG_LIMIT, &limit);
	if (ret < 0)
		return ret;
	if (base != 0x08000000 + EN8811H_DM_LOG_START ||
	    len != EN8811H_DM_LOG_BYTES || limit != EN8811H_DM_LOG_BYTES)
		return -EIO;

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_LOG_CURSOR, cursor);
	if (ret < 0)
		return ret;
	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_LOG_TAIL, tail);
	if (ret < 0)
		return ret;
	if (!en8811h_log_cursor_valid(*cursor) || !en8811h_log_cursor_valid(*tail))
		return -EIO;
	return 0;
}

/* MD32 writes a byte stream. Header bytes are 0xe3 + payload length,
 * event ID (high, low) and four two-bit argument types. Skip arguments.
 */
static unsigned int en8811h_record_size(const u8 *header)
{
	static const u8 widths[] = { 1, 2, 0, 4 };
	unsigned int i, len = 0;

	for (i = 0; i < 8; i += 2)
		len += widths[(header[3] >> i) & 3];

	if (header[0] != 0xe3 + len || !get_unaligned_be16(header + 1))
		return 0;
	return 4 + len;
}

static bool en8811h_log_marker(u32 code)
{
	switch (code) {
	case 0x005e00aa:
	case 0x006600aa:
	case 0x01bb00aa:
	case 0x01c8045a:
	case 0x01ca06da:
	case 0x01cb04ea:
	case 0x01cc08fa:
	case 0x01d5045a:
	case 0x01d70855:
	case 0x01d80855:
	case 0x01f500aa:
	case 0x01f800aa:
	case 0x01fa00aa:
	case 0x01fb04ea:
		return true;
	default:
		return false;
	}
}

/* A bounded window may begin inside an argument. Accept only complete
 * chains ending at the sampled cursor, then walk forward by record size.
 */
static void en8811h_log_show_records(struct seq_file *s, const u8 *data,
				     unsigned int count, u32 start)
{
	DECLARE_BITMAP(boundary, EN8811H_DM_LOG_WORDS * sizeof(u32) + 1) = {};
	unsigned int pos, size, first = count;
	u32 code;

	__set_bit(count, boundary);
	for (pos = count; pos >= 4; pos--) {
		unsigned int off = pos - 4;

		size = en8811h_record_size(data + off);
		if (size && off + size <= count && test_bit(off + size, boundary)) {
			__set_bit(off, boundary);
			first = off;
		}
	}

	seq_puts(s, "offset_bytes marker\n");
	for (pos = first; pos < count; pos += size) {
		size = en8811h_record_size(data + pos);
		code = (u32)get_unaligned_be16(data + pos + 1) << 16 |
		       (size - 4) << 8 | data[pos + 3];
		if (en8811h_log_marker(code))
			seq_printf(s, "0x%04x 0x%08x\n",
				   (start + pos) % EN8811H_DM_LOG_BYTES, code);
	}
}

static int en8811h_md32_log_show(struct seq_file *s, struct phy_device *phydev)
{
	u8 data[EN8811H_DM_LOG_WORDS * sizeof(u32)];
	u32 cursor, tail, after, tail_after, start, word, addr;
	unsigned int count, skip, i;
	int ret;

	ret = en8811h_log_cursor(phydev, &cursor, &tail);
	if (ret)
		return ret;

	/* Round the end up to a bus word, but parse only published bytes. */
	count = (cursor + EN8811H_DM_LOG_BYTES - tail) % EN8811H_DM_LOG_BYTES;
	count = min_t(unsigned int, count, sizeof(data) - (ALIGN(cursor, 4) - cursor));
	start = (cursor + EN8811H_DM_LOG_BYTES - count) % EN8811H_DM_LOG_BYTES;
	skip = count ? start % sizeof(word) : 0;
	for (i = 0; i < count + skip; i += sizeof(word)) {
		addr = (start - skip + i) % EN8811H_DM_LOG_BYTES;
		ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_LOG_START + addr,
						&word);
		if (ret < 0)
			return ret;
		put_unaligned_le32(word, data + i);
	}

	/* The PHY mutex excludes host restarts, but MD32 runs independently. */
	ret = en8811h_log_cursor(phydev, &after, &tail_after);
	if (ret)
		return ret;
	if (cursor != after || tail != tail_after)
		return -EAGAIN;

	en8811h_log_show_records(s, data + skip, count, start);
	return 0;
}

static int en8811h_live_status_show(struct seq_file *s, struct en8811h_diag *diag)
{
	struct phy_device *phydev = diag->phydev;
	u32 serdes[ARRAY_SIZE(en8811h_serdes_regs)];
	u32 ctrl, gate, polarity, training;
	bool has_dm = en8811h_has_dm(diag);
	int fw_status, ret;
	unsigned int i;

	fw_status = phy_read_mmd(phydev, MDIO_MMD_VEND1, EN8811H_PHY_FW_STATUS);
	if (fw_status < 0)
		return fw_status;
	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_TX_CTRL, &ctrl);
	if (ret < 0)
		return ret;
	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_TX_GATE, &gate);
	if (ret < 0)
		return ret;
	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_POLARITY, &polarity);
	if (ret < 0)
		return ret;
	if (has_dm) {
		ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_TRAINING, &training);
		if (ret < 0)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(serdes); i++) {
		ret = air_phy_buckpbus_reg_read(phydev, en8811h_serdes_regs[i].reg,
						&serdes[i]);
		if (ret < 0)
			return ret;
	}

	seq_printf(s, "boot_ms %lld\n", ktime_to_ms(ktime_get_boottime()));
	seq_printf(s, "requested_2500 %d\n",
		   linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				     phydev->advertising));
	seq_printf(s, "fw_status 0x%04x\n", fw_status);
	seq_printf(s, "tx_ctrl 0x%08x\ntx_gate 0x%08x\n", ctrl, gate);
	seq_printf(s, "polarity 0x%08x\n", polarity);
	if (has_dm)
		seq_printf(s, "dm_3a9c 0x%08x\n", training);
	for (i = 0; i < ARRAY_SIZE(serdes); i++)
		seq_printf(s, "%s 0x%08x\n", en8811h_serdes_regs[i].name, serdes[i]);
	return 0;
}

static int en8811h_fabric_counters_show(struct seq_file *s,
					struct en8811h_diag *diag)
{
	struct phy_device *phydev = diag->phydev;
	unsigned int i;
	u32 value;
	int ret;

	seq_printf(s, "boot_ms %lld\n", ktime_to_ms(ktime_get_boottime()));
	seq_puts(s, "name raw\n");
	for (i = 0; i < ARRAY_SIZE(en8811h_fabric_counters); i++) {
		ret = air_phy_buckpbus_reg_read(phydev, en8811h_fabric_counters[i].reg,
						&value);
		if (ret < 0 || value == U32_MAX)
			seq_printf(s, "%s ERR\n", en8811h_fabric_counters[i].name);
		else
			seq_printf(s, "%s 0x%08x\n",
				   en8811h_fabric_counters[i].name, value);
	}
	return 0;
}

/* C22 indirect MMD access. Check the address writes too: mmd_phy_indirect()
 * discards their errors and a stale data word could look like a valid margin.
 */
static int __en8811h_read_margin(struct phy_device *phydev, unsigned int channel)
{
	int ret;

	if (phydev->is_c45)
		return __phy_read_mmd(phydev, MDIO_MMD_PMAPMD,
				      133 + channel);

	ret = __phy_write(phydev, MII_MMD_CTRL, MDIO_MMD_PMAPMD);
	if (ret < 0)
		return ret;
	ret = __phy_write(phydev, MII_MMD_DATA, 133 + channel);
	if (ret < 0)
		return ret;
	ret = __phy_write(phydev, MII_MMD_CTRL, MDIO_MMD_PMAPMD | MII_MMD_CTRL_NOINCR);
	if (ret < 0)
		return ret;
	return __phy_read(phydev, MII_MMD_DATA);
}

/* Leave the latched BMSR and master/slave fault bits to the status poll. */
static int __en8811h_check_pair_link(struct phy_device *phydev)
{
	int val;

	val = __phy_read(phydev, MII_BMCR);
	if (val < 0 || val == U16_MAX)
		return val < 0 ? val : -EIO;
	if (val & (BMCR_RESET | BMCR_ANRESTART | BMCR_PDOWN | BMCR_ISOLATE))
		return -ENOLINK;
	val = __phy_read(phydev, AIR_AUX_CTRL_STATUS);
	if (val < 0 || val == U16_MAX)
		return val < 0 ? val : -EIO;
	if ((val & AIR_AUX_CTRL_STATUS_SPEED_MASK) != AIR_AUX_CTRL_STATUS_SPEED_2500)
		return -ENOLINK;
	return 0;
}

/* Clause 45 PMA/PMD 1.133..136: SNR operating margin, logical A..D.
 * Keep the raw codes. The EN8811H SDK does not define per-pair MSE here.
 */
static int en8811h_read_margins(struct phy_device *phydev, u16 *margin, bool check_link)
{
	int page, ret;

	page = phy_save_page(phydev);
	if (page == U16_MAX)
		page = -EIO;
	if (page < 0)
		return phy_restore_page(phydev, page, 0);
	if (page != AIR_PHY_PAGE_STANDARD) {
		ret = __phy_write(phydev, AIR_EXT_PAGE_ACCESS, AIR_PHY_PAGE_STANDARD);
		if (ret < 0)
			goto out;
	}
	if (check_link) {
		ret = __en8811h_check_pair_link(phydev);
		if (ret)
			goto out;
	}
	for (unsigned int i = 0; i < EN8811H_MSE_REG_COUNT; i++) {
		ret = __en8811h_read_margin(phydev, i);
		if (ret < 0)
			goto out;
		if (ret == U16_MAX) {
			ret = -EIO;
			goto out;
		}
		margin[i] = ret;
	}
	ret = check_link ? __en8811h_check_pair_link(phydev) : 0;
out:
	return phy_restore_page(phydev, page, ret);
}

static int en8811h_diag_refresh_pair(struct phy_device *phydev,
				     struct en8811h_pair_sample *sample)
{
	int ret;

	if (!phydev->link || phydev->state != PHY_RUNNING ||
	    !phydev->autoneg_complete || phydev->speed != SPEED_2500)
		return -ENOLINK;

	ret = en8811h_read_margins(phydev, sample->margin, true);
	if (ret)
		return ret;
	ret = en8811h_read_mse_raw(phydev, sample->mse);
	if (ret)
		return ret;
	for (unsigned int i = 0; i < EN8811H_MSE_REG_COUNT; i++)
		sample->mse_snr_db_x100[i] = en8811h_mse_snr_db_x100(sample->mse[i]);
	sample->ms = ktime_to_ms(ktime_get_boottime());
	sample->valid = true;
	return 0;
}

static void en8811h_diag_snapshot(struct en8811h_diag *diag,
				  struct phy_device *phydev, int an_status,
				  const char *event)
{
	struct en8811h_link_snapshot *snapshot;
	struct en8811h_stat_sample raw;
	int ret;

	snapshot = &diag->snapshots[diag->snapshot_records++ % EN8811H_SNAPSHOT_LEN];
	memset(snapshot, 0, sizeof(*snapshot));
	snapshot->ms = ktime_to_ms(ktime_get_boottime());
	snapshot->event = event;
	snapshot->an_status = an_status;
	if (diag->last_pair.valid) {
		memcpy(snapshot->margin, diag->last_pair.margin,
		       sizeof(snapshot->margin));
		memcpy(snapshot->mse, diag->last_pair.mse, sizeof(snapshot->mse));
		memcpy(snapshot->mse_snr_db_x100, diag->last_pair.mse_snr_db_x100,
		       sizeof(snapshot->mse_snr_db_x100));
		snapshot->pair_ms = diag->last_pair.ms;
		snapshot->pair_valid = true;
	}

	/* Snapshot and accumulate the same clear-on-read register values. */
	en8811h_collect_stats(phydev, &raw);
	if (raw.pcs_stat1 < 0)
		snapshot->errors |= BIT(0);
	else
		snapshot->pcs_stat1 = raw.pcs_stat1;
	if (raw.pcs_stat2 < 0)
		snapshot->errors |= BIT(1);
	else
		snapshot->pcs_stat2 = raw.pcs_stat2;
	snapshot->pcs_fault = raw.pcs_fault < 0 ? U16_MAX : raw.pcs_fault;
	snapshot->pma_fault = raw.pma_fault < 0 ? U16_MAX : raw.pma_fault;
	if (diag->phy_stats->idle_sample < 0)
		snapshot->errors |= BIT(2);
	else
		snapshot->idle_errors = diag->phy_stats->idle_sample;

	if (en8811h_has_dm(diag)) {
		ret = air_phy_buckpbus_reg_read(phydev, EN8811H_DM_LOG_CURSOR,
						&snapshot->log_cursor);
		if (ret < 0 || !en8811h_log_cursor_valid(snapshot->log_cursor))
			snapshot->errors |= BIT(3);
		/* The link can already be down. Keep these raw values separate
		 * from the last qualified measurement.
		 */
		if (en8811h_read_margins(phydev, snapshot->event_margin, false))
			snapshot->errors |= BIT(4);
		if (en8811h_read_mse_regs(phydev, snapshot->event_mse))
			snapshot->errors |= BIT(5);
	}
	if (diag->phy_stats) {
		snapshot->pcs_errored_blocks = diag->phy_stats->pcs_errored_blocks;
		snapshot->idle_errors_total = diag->phy_stats->idle_errors;
		snapshot->pcs_rx_fault_events = diag->phy_stats->pcs_rx_fault_events;
		snapshot->pcs_tx_fault_events = diag->phy_stats->pcs_tx_fault_events;
		snapshot->pma_rx_fault_events = diag->phy_stats->pma_rx_fault_events;
		snapshot->pma_tx_fault_events = diag->phy_stats->pma_tx_fault_events;
	}
}

static int en8811h_pair_quality_show(struct seq_file *s, struct en8811h_diag *diag)
{
	struct phy_device *phydev = diag->phydev;
	struct en8811h_pair_sample *prev = &diag->pair;
	struct en8811h_pair_sample sample = { .role = phydev->master_slave_state };
	int ret;

	lockdep_assert_held(&phydev->lock);
	if (!phydev->link || phydev->state != PHY_RUNNING || !phydev->autoneg_complete) {
		prev->valid = false;
		return -ENOLINK;
	}
	if (phydev->speed != SPEED_2500) {
		prev->valid = false;
		return -EOPNOTSUPP;
	}
	if (!diag->active || diag->previous_rx < 0 || en8811h_pair_training(diag->previous_rx))
		return -EAGAIN;

	ret = en8811h_diag_refresh_pair(phydev, &sample);
	if (ret) {
		if (ret == -ENOLINK)
			prev->valid = false;
		else
			diag->read_errors++;
		return ret;
	}
	seq_printf(s, "boot_ms %lld\nrx_poll_ms %lld\n", sample.ms, diag->last_ms);
	seq_printf(s, "local_ok %u\nremote_ok %u\n",
		   !!(diag->previous_rx & MDIO_AN_10GBT_STAT_LOCOK),
		   !!(diag->previous_rx & MDIO_AN_10GBT_STAT_REMOK));
	seq_printf(s, "role %u\nrole_local_loss %llu\nrole_remote_loss %llu\n", sample.role,
		   diag->active->local_loss, diag->active->remote_loss);
	if (prev->valid)
		seq_printf(s, "previous_ms %lld\nelapsed_ms %lld\n",
			   prev->ms, sample.ms - prev->ms);
	else
		seq_puts(s, "previous_ms NA\nelapsed_ms NA\n");
	seq_puts(s, "channel snr_margin_raw mse_raw mse_snr_db delta_raw\n");
	for (unsigned int i = 0; i < ARRAY_SIZE(sample.margin); i++) {
		seq_printf(s, "%c 0x%04x 0x%04x %u.%02u ", 'A' + i,
			   sample.margin[i], sample.mse[i],
			   sample.mse_snr_db_x100[i] / 100,
			   sample.mse_snr_db_x100[i] % 100);
		if (prev->valid)
			seq_printf(s, "%+d\n", sample.margin[i] - prev->margin[i]);
		else
			seq_puts(s, "NA\n");
	}
	sample.valid = true;
	*prev = sample;
	return 0;
}

static int en8811h_live_show(struct seq_file *s, unsigned long view)
{
	struct en8811h_diag *diag = s->private;
	struct phy_device *phydev = diag->phydev;
	int ret;

	/* Unbind drains debugfs readers under the device lock. Never wait
	 * for that lock inside the debugfs proxy.
	 */
	ACQUIRE(device_try, devlock)(&phydev->mdio.dev);
	ret = ACQUIRE_ERR(device_try, &devlock);
	if (ret)
		return ret;

	guard(mutex)(&phydev->lock);
	if (!phydev->drv || (view >= EN8811H_DM_STATE && !en8811h_has_dm(diag)))
		return -ENODEV;
	if (phydev->suspended || phydev->suspended_by_mdio_bus ||
	    (phydev->state != PHY_RUNNING && phydev->state != PHY_NOLINK))
		return -EBUSY;

	if (view == EN8811H_LIVE_STATUS)
		return en8811h_live_status_show(s, diag);
	if (view == EN8811H_FABRIC_COUNTERS)
		return en8811h_fabric_counters_show(s, diag);
	if (view == EN8811H_PAIR_QUALITY)
		return en8811h_pair_quality_show(s, diag);
	if (view == EN8811H_AN_SNAPSHOT)
		return en8811h_an_snapshot_show(s, phydev);
	return en8811h_md32_log_show(s, phydev);
}

static int en8811h_diag_show(struct seq_file *s, void *unused)
{
	struct en8811h_diag *diag = s->private;
	const struct en8811h_diag_entry *entry, *prev;
	unsigned long view = debugfs_get_aux_num(s->file);
	u64 count, n;
	unsigned int i;

	if (view == EN8811H_LIVE_STATUS || view == EN8811H_PAIR_QUALITY ||
	    view == EN8811H_AN_SNAPSHOT || view == EN8811H_MD32_LOG ||
	    view == EN8811H_FABRIC_COUNTERS)
		return en8811h_live_show(s, view);

	guard(mutex)(&diag->phydev->lock);
	if (view == EN8811H_RX_STATS) {
		seq_puts(s, "role starts invalid_start local_missing remote_missing local_loss remote_loss drops_running drops_other\n");
		en8811h_show_rx_stats(s, "master", &diag->master);
		en8811h_show_rx_stats(s, "slave", &diag->slave);
		en8811h_show_rx_stats(s, "unknown", &diag->unknown);
		return 0;
	}
	if (view == EN8811H_LINK_SNAPSHOTS) {
		seq_puts(s, "boot_ms event an_status pcs_stat1 pcs_stat2 pcs_fault pma_fault ");
		seq_puts(s, "idle_raw cursor_3de0 pair_valid ");
		seq_puts(s, "A_margin A_mse A_snr B_margin B_mse B_snr ");
		seq_puts(s, "C_margin C_mse C_snr D_margin D_mse D_snr ");
		seq_puts(s, "pcs_errored_blocks idle_errors pcs_rx_fault_events ");
		seq_puts(s, "pcs_tx_fault_events pma_rx_fault_events pma_tx_fault_events errors ");
		seq_puts(s, "pair_ms A_event_margin A_event_mse B_event_margin B_event_mse ");
		seq_puts(s, "C_event_margin C_event_mse D_event_margin D_event_mse\n");
		count = min_t(u64, diag->snapshot_records, EN8811H_SNAPSHOT_LEN);
		for (n = diag->snapshot_records - count; n < diag->snapshot_records; n++) {
			const struct en8811h_link_snapshot *snapshot =
				&diag->snapshots[n % EN8811H_SNAPSHOT_LEN];

			seq_printf(s, "%lld %s %d 0x%04x 0x%04x 0x%04x 0x%04x %u 0x%04x %u",
				   snapshot->ms, snapshot->event ?: "snapshot",
				   snapshot->an_status, snapshot->pcs_stat1,
				   snapshot->pcs_stat2, snapshot->pcs_fault,
				   snapshot->pma_fault, snapshot->idle_errors,
				   snapshot->log_cursor, snapshot->pair_valid);
			for (i = 0; i < EN8811H_MSE_REG_COUNT; i++)
				seq_printf(s, " 0x%04x 0x%04x %u.%02u",
					   snapshot->margin[i], snapshot->mse[i],
					   snapshot->mse_snr_db_x100[i] / 100,
					   snapshot->mse_snr_db_x100[i] % 100);
			seq_printf(s, " %llu %llu %llu %llu %llu %llu 0x%02x %lld",
				   snapshot->pcs_errored_blocks,
				   snapshot->idle_errors_total,
				   snapshot->pcs_rx_fault_events,
				   snapshot->pcs_tx_fault_events,
				   snapshot->pma_rx_fault_events,
				   snapshot->pma_tx_fault_events,
				   snapshot->errors, snapshot->pair_ms);
			for (i = 0; i < EN8811H_MSE_REG_COUNT; i++)
				seq_printf(s, " 0x%04x 0x%04x", snapshot->event_margin[i],
					   snapshot->event_mse[i]);
			seq_putc(s, '\n');
		}
		return 0;
	}
	count = min_t(u64, diag->records, EN8811H_HISTORY_LEN);
	if (view == EN8811H_ERRORS) {
		if (diag->phy_stats) {
			(void)en8811h_update_stats(diag->phydev);
			seq_printf(s,
				   "pcs_block_lock %u\npcs_high_ber %u\n"
				   "pcs_errored_blocks %llu\npcs_ber %u\npcs_ber_total %llu\n"
				   "pcs_rx_fault %u\npcs_tx_fault %u\n"
				   "pma_rx_fault %u\npma_tx_fault %u\n"
				   "pcs_rx_fault_events %llu\n"
				   "pcs_tx_fault_events %llu\n"
				   "pma_rx_fault_events %llu\n"
				   "pma_tx_fault_events %llu\n"
				   "idle_errors %llu\nphy_stats_read_errors %llu\n",
				   !!(diag->phy_stats->pcs_stat1 & MDIO_PCS_10GBRT_STAT1_BLKLK),
				   !!(diag->phy_stats->pcs_stat1 & EN8811H_PCS_STAT1_HI_BER),
				   diag->phy_stats->pcs_errored_blocks,
				   diag->phy_stats->pcs_ber,
				   diag->phy_stats->pcs_ber_total,
				   diag->phy_stats->pcs_rx_fault,
				   diag->phy_stats->pcs_tx_fault,
				   diag->phy_stats->pma_rx_fault,
				   diag->phy_stats->pma_tx_fault,
				   diag->phy_stats->pcs_rx_fault_events,
				   diag->phy_stats->pcs_tx_fault_events,
				   diag->phy_stats->pma_rx_fault_events,
				   diag->phy_stats->pma_tx_fault_events,
				   diag->phy_stats->idle_errors,
				   diag->phy_stats->read_errors);
			if (diag->phy_stats->pcs_valid)
				seq_printf(s, "pcs_fault_raw 0x%04x\n",
					   diag->phy_stats->pcs_fault_raw);
			seq_printf(s, "ms_fault %llu\nrx_qual_timeout %llu\n"
				   "adv_withdrawn %llu\nfalse_2p5g %llu\n"
				   "downshift_100m %llu\ndownshift_1g %llu\n",
				   diag->phy_stats->ms_fault,
				   diag->phy_stats->rx_qual_timeout,
				   diag->phy_stats->adv_withdrawn,
				   diag->phy_stats->false_2p5g,
				   diag->phy_stats->downshift_100m,
				   diag->phy_stats->downshift_1g);
		}
		seq_printf(s, "samples %llu\nread_errors %llu\nlink_drops %llu\noverwritten %llu\n",
			   diag->samples, diag->read_errors, diag->link_drops,
			   diag->records - count);
		return 0;
	}
	if (view == EN8811H_HISTORY || view == EN8811H_SERDES || view == EN8811H_DM_STATE) {
		seq_puts(s, "boot_ms event");
		if (view == EN8811H_SERDES) {
			for (i = 0; i < ARRAY_SIZE(en8811h_serdes_regs); i++)
				seq_printf(s, " %s", en8811h_serdes_regs[i].name);
		} else if (view == EN8811H_DM_STATE) {
			for (i = 0; i < ARRAY_SIZE(en8811h_dm_regs); i++)
				seq_printf(s, " %s", en8811h_dm_regs[i].name);
		} else {
			for (i = 0; i < ARRAY_SIZE(en8811h_diag_fields); i++)
				seq_printf(s, " %s", en8811h_diag_fields[i]);
		}
		seq_putc(s, '\n');
		for (n = diag->records - count; n < diag->records; n++) {
			entry = &diag->history[n % EN8811H_HISTORY_LEN];
			seq_printf(s, "%lld %s", entry->ms, entry->event);
			if (view == EN8811H_SERDES) {
				en8811h_show_words(s, entry->serdes, entry->serdes_errors,
						   ARRAY_SIZE(entry->serdes));
			} else if (view == EN8811H_DM_STATE) {
				en8811h_show_words(s, entry->dm, entry->dm_errors,
						   ARRAY_SIZE(entry->dm));
			} else {
				for (i = 0; i < ARRAY_SIZE(entry->value); i++)
					seq_printf(s, " %d", entry->value[i]);
			}
			seq_putc(s, '\n');
		}
		return 0;
	}
	if (view == EN8811H_STATUS)
		seq_printf(s, "firmware %08x\nlast_sample_ms %lld\n",
			   diag->fw_version, diag->last_ms);
	if (!count)
		return 0;
	entry = &diag->history[(diag->records - 1) % EN8811H_HISTORY_LEN];
	if (view == EN8811H_STATUS) {
		for (i = 0; i < ARRAY_SIZE(entry->value); i++)
			seq_printf(s, "%s %d\n", en8811h_diag_fields[i], entry->value[i]);
		return 0;
	}
	/* Explicit events can repeat the latest values. */
	for (n = 2; n <= count; n++) {
		prev = &diag->history[(diag->records - n) % EN8811H_HISTORY_LEN];
		if (!memcmp(prev->value, entry->value, sizeof(entry->value)))
			continue;
		for (i = 0; i < ARRAY_SIZE(entry->value); i++)
			if (prev->value[i] != entry->value[i])
				seq_printf(s, "%s %d -> %d\n", en8811h_diag_fields[i],
					   prev->value[i], entry->value[i]);
		break;
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(en8811h_diag);

/* Quiesce sampling first. Remove outside phydev->lock to drain readers. */
static void en8811h_diag_remove(struct en8811h_diag *diag)
{
	if (!diag)
		return;
	debugfs_remove(diag->dir);
	ida_free(&en8811h_diag_ids, diag->id);
	kfree(diag);
}

static struct en8811h_diag *
en8811h_diag_init(struct phy_device *phydev, u32 fw_version,
		  struct en8811h_phy_stats *stats)
{
	static const char * const files[] = {
		[EN8811H_STATUS] = "status", [EN8811H_HISTORY] = "link_history",
		[EN8811H_DIFF] = "register_diff", [EN8811H_ERRORS] = "error_counters",
		[EN8811H_SERDES] = "serdes",
		[EN8811H_RX_STATS] = "rx_stats",
		[EN8811H_LIVE_STATUS] = "live_status",
		[EN8811H_PAIR_QUALITY] = "pair_quality",
		[EN8811H_DM_STATE] = "dm_state",
		[EN8811H_AN_SNAPSHOT] = "an_snapshot",
		[EN8811H_MD32_LOG] = "md32_log",
		[EN8811H_LINK_SNAPSHOTS] = "link_snapshots",
		[EN8811H_FABRIC_COUNTERS] = "fabric_counters",
	};
	struct en8811h_diag *diag;
	struct dentry *file;
	char name[24];
	unsigned int i;

	if (!phy_id_compare_model(phydev->phy_id, EN8811H_PHY_ID))
		return NULL;
	diag = kzalloc_obj(*diag);
	if (!diag)
		return NULL;
	diag->id = ida_alloc(&en8811h_diag_ids, GFP_KERNEL);
	if (diag->id < 0) {
		kfree(diag);
		return NULL;
	}
	diag->phydev = phydev;
	diag->phy_stats = stats;
	diag->fw_version = fw_version;
	snprintf(name, sizeof(name), "en8811h-%d", diag->id);
	diag->dir = debugfs_create_dir(name, NULL);
	if (IS_ERR_OR_NULL(diag->dir))
		goto fail;
	for (i = 0; i < ARRAY_SIZE(files); i++) {
		if (i >= EN8811H_DM_STATE && !en8811h_has_dm(diag))
			break;
		file = debugfs_create_file_aux_num(files[i], 0400, diag->dir, diag, i,
						   &en8811h_diag_fops);
		if (IS_ERR_OR_NULL(file))
			goto fail;
	}
	return diag;
fail:
	en8811h_diag_remove(diag);
	return NULL;
}
#else
static inline struct en8811h_diag *
en8811h_diag_init(struct phy_device *phydev, u32 fw_version,
		  struct en8811h_phy_stats *stats)
{
	return NULL;
}

static inline void en8811h_diag_remove(struct en8811h_diag *diag) {}
static inline void en8811h_diag_sample(struct en8811h_diag *diag, struct phy_device *phydev,
				       int lp, const char *event) {}
#endif
#endif
