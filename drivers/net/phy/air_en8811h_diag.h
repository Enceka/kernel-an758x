/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Include after the PHY ID and AIR_AUX_CTRL_STATUS definitions. */
#ifndef AIR_EN8811H_DIAG_H
#define AIR_EN8811H_DIAG_H

#include <linux/phy.h>

struct en8811h_diag;

#ifdef CONFIG_DEBUG_FS
#include <linux/bitfield.h>
#include <linux/debugfs.h>
#include <linux/idr.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>

#include "air_phy_lib.h"

#define EN8811H_HISTORY_LEN 64

static DEFINE_IDA(en8811h_diag_ids);
static const char * const en8811h_diag_fields[] = {
	"link", "speed", "an_done", "requested_cfg", "cached_cfg", "role", "cached_lp2500",
	"c22_cfg", "adv1000", "an_cfg", "adv2500", "fast_retrain_adv",
	"lp2500", "ms_res", "ms_fault", "local_ok", "remote_ok", "lp_reset_req", "aux_speed",
	"running",
};

/* EN8811H v2.0.8 debugfs, mtk-openwrt-feeds 25.12 c41d66aa50c7. */
static const struct {
	u32 reg;
	const char *name;
} en8811h_serdes_regs[] = {
	{ 0x3a48, "md32_loop" },
	{ 0x3a64, "rx_sync" },
	{ 0xc0b04, "ss_link_status" },
	{ 0xe0004, "system_link_mode" },
};

struct en8811h_diag_entry {
	s64 ms;
	const char *event;
	s16 value[ARRAY_SIZE(en8811h_diag_fields)];
	u8 serdes_errors;
	u32 serdes[ARRAY_SIZE(en8811h_serdes_regs)];
};

struct en8811h_rx_stats {
	u64 starts, invalid_start;
	u64 local_missing, remote_missing;
	u64 local_loss, remote_loss;
	u64 drops_running, drops_other;
};

struct en8811h_diag {
	struct phy_device *phydev;
	struct dentry *dir;
	int id;
	u32 fw_version;
	u64 samples, records, read_errors, link_drops;
	struct en8811h_rx_stats master, slave, unknown;
	struct en8811h_rx_stats *active;
	int previous_rx;
	s64 last_ms;
	struct en8811h_diag_entry history[EN8811H_HISTORY_LEN];
};

/* Attribute the entire raw 2.5G interval to its initial resolved role.
 * On link loss the PHY may already report a different role or speed.
 */
static void en8811h_count_rx(struct en8811h_diag *diag, struct phy_device *phydev,
			     int status, bool restart)
{
	struct en8811h_rx_stats *stats = diag->active;
	int lost;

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
	const struct en8811h_diag_entry *prev;
	struct en8811h_diag_entry entry;
	unsigned int idx, i;
	int ctl, adv, aux;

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
		if (!event && !memcmp(prev->value, entry.value, sizeof(entry.value)))
			return;
	}

	/* Sample after deduplication so the MD32 loop never triggers a record. */
	for (i = 0; i < ARRAY_SIZE(en8811h_serdes_regs); i++) {
		if (air_phy_buckpbus_reg_read(phydev, en8811h_serdes_regs[i].reg,
					      &entry.serdes[i]) < 0) {
			entry.serdes_errors |= BIT(i);
			diag->read_errors++;
		}
	}
	diag->history[diag->records++ % EN8811H_HISTORY_LEN] = entry;
}

enum en8811h_diag_view {
	EN8811H_STATUS, EN8811H_HISTORY, EN8811H_DIFF, EN8811H_ERRORS,
	EN8811H_SERDES, EN8811H_RX_STATS,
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

static void en8811h_serdes_show(struct seq_file *s, const struct en8811h_diag_entry *entry)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(en8811h_serdes_regs); i++) {
		if (entry->serdes_errors & BIT(i))
			seq_puts(s, " ERR");
		else
			seq_printf(s, " 0x%08x", entry->serdes[i]);
	}
}

static int en8811h_diag_show(struct seq_file *s, void *unused)
{
	struct en8811h_diag *diag = s->private;
	const struct en8811h_diag_entry *entry, *prev;
	unsigned long view = debugfs_get_aux_num(s->file);
	u64 count, n;
	unsigned int i;

	guard(mutex)(&diag->phydev->lock);
	if (view == EN8811H_RX_STATS) {
		seq_puts(s, "role starts invalid_start local_missing remote_missing local_loss remote_loss drops_running drops_other\n");
		en8811h_show_rx_stats(s, "master", &diag->master);
		en8811h_show_rx_stats(s, "slave", &diag->slave);
		en8811h_show_rx_stats(s, "unknown", &diag->unknown);
		return 0;
	}
	count = min_t(u64, diag->records, EN8811H_HISTORY_LEN);
	if (view == EN8811H_ERRORS) {
		seq_printf(s, "samples %llu\nread_errors %llu\nlink_drops %llu\noverwritten %llu\n",
			   diag->samples, diag->read_errors, diag->link_drops,
			   diag->records - count);
		return 0;
	}
	if (view == EN8811H_HISTORY || view == EN8811H_SERDES) {
		seq_puts(s, "boot_ms event");
		if (view == EN8811H_SERDES) {
			for (i = 0; i < ARRAY_SIZE(en8811h_serdes_regs); i++)
				seq_printf(s, " %s", en8811h_serdes_regs[i].name);
		} else {
			for (i = 0; i < ARRAY_SIZE(en8811h_diag_fields); i++)
				seq_printf(s, " %s", en8811h_diag_fields[i]);
		}
		seq_putc(s, '\n');
		for (n = diag->records - count; n < diag->records; n++) {
			entry = &diag->history[n % EN8811H_HISTORY_LEN];
			seq_printf(s, "%lld %s", entry->ms, entry->event);
			if (view == EN8811H_SERDES) {
				en8811h_serdes_show(s, entry);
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

static struct en8811h_diag *en8811h_diag_init(struct phy_device *phydev, u32 fw_version)
{
	static const char * const files[] = {
		[EN8811H_STATUS] = "status", [EN8811H_HISTORY] = "link_history",
		[EN8811H_DIFF] = "register_diff", [EN8811H_ERRORS] = "error_counters",
		[EN8811H_SERDES] = "serdes",
		[EN8811H_RX_STATS] = "rx_stats",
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
	diag->fw_version = fw_version;
	snprintf(name, sizeof(name), "en8811h-%d", diag->id);
	diag->dir = debugfs_create_dir(name, NULL);
	if (IS_ERR_OR_NULL(diag->dir))
		goto fail;
	for (i = 0; i < ARRAY_SIZE(files); i++) {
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
static inline struct en8811h_diag *en8811h_diag_init(struct phy_device *phydev, u32 fw_version)
{
	return NULL;
}

static inline void en8811h_diag_remove(struct en8811h_diag *diag) {}
static inline void en8811h_diag_sample(struct en8811h_diag *diag, struct phy_device *phydev,
				       int lp, const char *event) {}
#endif
#endif
