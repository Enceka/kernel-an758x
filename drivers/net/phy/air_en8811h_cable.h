/* SPDX-License-Identifier: GPL-2.0-or-later */
/* EN8811H rev 1, MD32 25062302. Command order and pair wiring from
 * MediaTek mtk-openwrt-feeds c41d66aa50c7, 999-ephy-en8811h-01/02.
 * Included after struct en8811h_priv in air_en8811h.c.
 */
#ifndef AIR_EN8811H_CABLE_H
#define AIR_EN8811H_CABLE_H

#define EN8811H_TR_CONTROL		0x148
#define EN8811H_TR_ENABLE		BIT(9)
#define EN8811H_TR_PAGE			0x52b5
#define EN8811H_TR_CMD			0x10
#define EN8811H_TR_START		BIT(15)
#define EN8811H_TR_READ			BIT(13)
#define EN8811H_TR_LO			0x11
#define EN8811H_TR_HI			0x12
#define EN8811H_TR_EC			0x0190
#define EN8811H_EC_TIME			GENMASK(15, 4)
#define EN8811H_EC_GAIN			GENMASK(3, 2)
#define EN8811H_EC_MASK			(EN8811H_EC_TIME | EN8811H_EC_GAIN)

#define EN8811H_CABLE_MODE_REG		0x11fc
#define EN8811H_CABLE_MODE_1G		2
#define EN8811H_CABLE_MODE_DOWN		4
#define EN8811H_CABLE_PAIR_REG(i)	(0x11e0 + 4 * (i))
#define EN8811H_CABLE_WIRING		0x11
#define EN8811H_CABLE_STRAIGHT		BIT(12)
#define EN8811H_CABLE_OPEN		1
#define EN8811H_CABLE_SHORT		2
#define EN8811H_CABLE_NORMAL		3

static int __en8811h_tr_read(struct phy_device *phydev, u16 addr, u32 *val)
{
	int hi, lo, ret;

	ret = __phy_write(phydev, EN8811H_TR_CMD, EN8811H_TR_START | EN8811H_TR_READ | addr);
	if (ret < 0)
		return ret;
	hi = __phy_read(phydev, EN8811H_TR_HI);
	if (hi < 0)
		return hi;
	lo = __phy_read(phydev, EN8811H_TR_LO);
	if (lo < 0)
		return lo;
	if (hi == U16_MAX && lo == U16_MAX)
		return -EIO;
	*val = ((hi & 0xff) << 16) | lo;
	return 0;
}

static int __en8811h_tr_write_ec(struct phy_device *phydev, u32 val)
{
	int ret;

	ret = __phy_write(phydev, EN8811H_TR_HI, upper_16_bits(val));
	if (ret < 0)
		return ret;
	ret = __phy_write(phydev, EN8811H_TR_LO, lower_16_bits(val));
	if (ret < 0)
		return ret;
	return __phy_write(phydev, EN8811H_TR_CMD, EN8811H_TR_START | EN8811H_TR_EC);
}

/* Keep the MDIO bus locked from the selector change through the RMW.
 * Only the training time and gain belong to the cable test.
 */
static int en8811h_cable_ec(struct phy_device *phydev, bool restore)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_cable *test = &priv->cable;
	int page, ctl, ret, err;
	u32 val, bits;

	page = phy_select_page(phydev, AIR_PHY_PAGE_STANDARD);
	if (page < 0)
		return phy_restore_page(phydev, page, 0);
	ctl = __phy_read_mmd(phydev, MDIO_MMD_VEND1, EN8811H_TR_CONTROL);
	if (ctl < 0 || ctl == U16_MAX)
		return phy_restore_page(phydev, page, ctl < 0 ? ctl : -EIO);
	ret = __phy_write_mmd(phydev, MDIO_MMD_VEND1, EN8811H_TR_CONTROL,
			      ctl | EN8811H_TR_ENABLE);
	if (!ret)
		ret = __phy_write(phydev, AIR_EXT_PAGE_ACCESS, EN8811H_TR_PAGE);
	if (!ret)
		ret = __en8811h_tr_read(phydev, EN8811H_TR_EC, &val);
	if (!ret) {
		if (!restore) {
			test->saved_ec = val & EN8811H_EC_MASK;
			test->restore_ec = true;
		}
		bits = restore ? test->saved_ec : FIELD_PREP(EN8811H_EC_TIME, 2);
		ret = __en8811h_tr_write_ec(phydev, (val & ~EN8811H_EC_MASK) | bits);
	}
	err = __phy_write(phydev, AIR_EXT_PAGE_ACCESS, AIR_PHY_PAGE_STANDARD);
	if (!err)
		err = __phy_write_mmd(phydev, MDIO_MMD_VEND1, EN8811H_TR_CONTROL, ctl);
	return phy_restore_page(phydev, page, ret ?: err);
}

static int en8811h_cable_restore(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_cable *test = &priv->cable;
	int ret, err = 0;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, AIR_PHY_MCU_CMD_2, 0);
	if (test->restore_ec) {
		err = en8811h_cable_ec(phydev, true);
		if (!err)
			test->restore_ec = false;
	}
	if (!ret && !err)
		test->stage = EN8811H_CABLE_IDLE;
	return ret ?: err;
}

static void en8811h_cable_wait(struct en8811h_cable *test, enum en8811h_cable_stage stage)
{
	test->stage = stage;
	test->next = jiffies + HZ;
	test->deadline = jiffies + 60 * HZ;
}

static int en8811h_cable_command(struct phy_device *phydev, u16 cmd,
				 enum en8811h_cable_stage stage)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, AIR_PHY_MCU_CMD_3,
			    AIR_PHY_MCU_CMD_3_DOCMD);
	if (ret)
		return ret;
	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, AIR_PHY_MCU_CMD_4, cmd);
	if (!ret)
		en8811h_cable_wait(&priv->cable, stage);
	return ret;
}

static int en8811h_cable_start(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_cable *test = &priv->cable;

	if (phydev->phy_id != EN8811H_PHY_ID || priv->firmware_version != 0x25062302 ||
	    (phydev->link && phydev->speed != SPEED_1000))
		return -EOPNOTSUPP;
	if (test->stage != EN8811H_CABLE_IDLE || test->restore_ec)
		return -EBUSY;

	/* Begin the disruptive sequence in the PHY state machine. Abort on
	 * interface stop, command failure or timeout goes via config_init.
	 */
	test->error = 0;
	test->timeout_stage = EN8811H_CABLE_IDLE;
	test->boot_ms = 0;
	test->stage = EN8811H_CABLE_SELECT;
	test->next = jiffies;
	return 0;
}

static int en8811h_cable_mode(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret, bmcr;
	u32 mode;

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_CABLE_MODE_REG, &mode);
	if (ret)
		return ret;
	if (mode != EN8811H_CABLE_MODE_1G && mode != EN8811H_CABLE_MODE_DOWN)
		return -EOPNOTSUPP;
	ret = phy_read(phydev, EN8811H_CABLE_WIRING);
	if (ret < 0 || ret == U16_MAX)
		return ret < 0 ? ret : -EIO;
	if (ret & EN8811H_CABLE_STRAIGHT)
		return en8811h_cable_command(phydev, AIR_PHY_MCU_CMD_4_CABLE_PREPARE,
					     EN8811H_CABLE_PREPARE);

	bmcr = phy_read(phydev, MII_BMCR);
	if (bmcr < 0 || bmcr == U16_MAX)
		return bmcr < 0 ? bmcr : -EIO;
	ret = phy_write(phydev, MII_BMCR, bmcr | BMCR_PDOWN);
	if (ret)
		return ret;
	ret = phy_write(phydev, MII_BMCR, bmcr & ~BMCR_PDOWN);
	if (!ret)
		en8811h_cable_wait(&priv->cable, EN8811H_CABLE_POWER_UP);
	return ret;
}

static int en8811h_cable_results(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_cable *test = &priv->cable;
	int wiring, ret, i;

	wiring = phy_read(phydev, EN8811H_CABLE_WIRING);
	if (wiring < 0 || wiring == U16_MAX)
		return wiring < 0 ? wiring : -EIO;
	for (i = 0; i < ARRAY_SIZE(test->pair); i++) {
		int pair = wiring & EN8811H_CABLE_STRAIGHT ? i : i ^ 1;

		ret = air_phy_buckpbus_reg_read(phydev, EN8811H_CABLE_PAIR_REG(i),
						&test->pair[pair]);
		if (ret)
			return ret;
		if (test->pair[pair] == U32_MAX)
			return -EIO;
	}
	return 0;
}

static int en8811h_cable_report(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_cable *test = &priv->cable;
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(test->pair); i++) {
		u16 dm = lower_16_bits(test->pair[i]);
		u8 code;

		switch (upper_16_bits(test->pair[i])) {
		case EN8811H_CABLE_OPEN:
			code = ETHTOOL_A_CABLE_RESULT_CODE_OPEN;
			break;
		case EN8811H_CABLE_SHORT:
			code = ETHTOOL_A_CABLE_RESULT_CODE_SAME_SHORT;
			break;
		case EN8811H_CABLE_NORMAL:
			code = ETHTOOL_A_CABLE_RESULT_CODE_OK;
			break;
		default:
			code = ETHTOOL_A_CABLE_RESULT_CODE_UNSPEC;
		}
		ret = ethnl_cable_test_result(phydev, i, code);
		if (ret)
			return ret;
		if ((code == ETHTOOL_A_CABLE_RESULT_CODE_OPEN ||
		     code == ETHTOOL_A_CABLE_RESULT_CODE_SAME_SHORT) && dm != U16_MAX) {
			ret = ethnl_cable_test_fault_length(phydev, i, dm * 10);
			if (ret)
				return ret;
		}
	}
	return 0;
}

static int en8811h_cable_step(struct phy_device *phydev, bool *finished)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_cable *test = &priv->cable;
	int ret;

	if (time_before(jiffies, test->next))
		return 0;
	if (test->stage == EN8811H_CABLE_SELECT) {
		ret = en8811h_cable_ec(phydev, false);
		if (ret)
			return ret;
		return en8811h_cable_command(phydev, AIR_PHY_MCU_CMD_4_CABLE_MODE,
					     EN8811H_CABLE_MODE);
	}
	if (test->stage == EN8811H_CABLE_POWER_UP) {
		ret = phy_write_paged(phydev, AIR_PHY_PAGE_EXTENDED_1, 0x18, BIT(15));
		if (!ret)
			en8811h_cable_wait(test, EN8811H_CABLE_RESET);
		return ret;
	}
	if (test->stage == EN8811H_CABLE_SETTLE)
		return en8811h_cable_command(phydev, AIR_PHY_MCU_CMD_4_CABLE_MEASURE,
					     EN8811H_CABLE_MEASURE);

	ret = phy_read_mmd(phydev, MDIO_MMD_VEND1, EN8811H_PHY_FW_STATUS);
	if (ret < 0 || ret == U16_MAX)
		return ret < 0 ? ret : -EIO;
	if (ret != EN8811H_PHY_READY) {
		if (time_before(jiffies, test->deadline))
			return 0;
		test->timeout_stage = test->stage;
		return -ETIMEDOUT;
	}

	switch (test->stage) {
	case EN8811H_CABLE_MODE:
		return en8811h_cable_mode(phydev);
	case EN8811H_CABLE_RESET:
		return en8811h_cable_command(phydev, AIR_PHY_MCU_CMD_4_CABLE_PREPARE,
					     EN8811H_CABLE_PREPARE);
	case EN8811H_CABLE_PREPARE:
		en8811h_cable_wait(test, EN8811H_CABLE_SETTLE);
		return 0;
	case EN8811H_CABLE_MEASURE:
		ret = en8811h_cable_results(phydev);
		if (ret)
			return ret;
		ret = en8811h_cable_restore(phydev);
		if (ret)
			return ret;
		ret = genphy_restart_aneg(phydev);
		if (ret < 0)
			return ret;
		ret = en8811h_cable_report(phydev);
		if (ret)
			return ret;
		test->boot_ms = ktime_to_ms(ktime_get_boottime());
		*finished = true;
		return 0;
	default:
		return -EINVAL;
	}
}

static int en8811h_cable_status(struct phy_device *phydev, bool *finished)
{
	struct en8811h_priv *priv = phydev->priv;

	*finished = false;
	priv->cable.error = en8811h_cable_step(phydev, finished);
	return priv->cable.error;
}

#if defined(CONFIG_DEBUG_FS) && defined(CONFIG_ETHTOOL_NETLINK)
static int en8811h_cable_show(struct seq_file *s, void *unused)
{
	static const char * const stages[] = {
		[EN8811H_CABLE_MODE] = "mode",
		[EN8811H_CABLE_RESET] = "reset",
		[EN8811H_CABLE_PREPARE] = "prepare",
		[EN8811H_CABLE_MEASURE] = "measure",
	};
	static const char * const names[] = { "unknown", "open", "short", "normal" };
	struct en8811h_priv *priv = s->private;
	struct en8811h_cable *test = &priv->cable;
	int i;

	guard(mutex)(&priv->phydev->lock);
	if (test->error) {
		seq_printf(s, "error %d\n", test->error);
		if (test->timeout_stage != EN8811H_CABLE_IDLE)
			seq_printf(s, "timeout_stage %s\n", stages[test->timeout_stage]);
		return 0;
	}
	if (!test->boot_ms) {
		seq_puts(s, test->stage == EN8811H_CABLE_IDLE ? "idle\n" : "running\n");
		return 0;
	}
	seq_printf(s, "boot_ms %llu\npair status distance_dm\n", test->boot_ms);
	for (i = 0; i < ARRAY_SIZE(test->pair); i++) {
		u16 status = upper_16_bits(test->pair[i]);
		u16 dm = lower_16_bits(test->pair[i]);

		if (status >= ARRAY_SIZE(names))
			status = 0;
		seq_printf(s, "%c %s %d\n", 'A' + i, names[status],
			   status && dm != U16_MAX ? (int)dm : -1);
	}
	return 0;
}

static int en8811h_cable_open(struct inode *inode, struct file *file)
{
	return single_open(file, en8811h_cable_show, inode->i_private);
}

/* ONUTik images without ethtool use the same phylib test and lifecycle.
 * Unbind can hold RTNL or the device lock while draining debugfs users.
 */
static ssize_t en8811h_cable_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *pos)
{
	struct en8811h_priv *priv = file_inode(file)->i_private;
	struct phy_device *phydev = priv->phydev;
	struct net_device *dev;
	char cmd[6];
	int ret;

	if (!capable(CAP_NET_ADMIN))
		return -EPERM;
	if (count != 5 && count != 6)
		return -EINVAL;
	if (copy_from_user(cmd, buf, count))
		return -EFAULT;
	if (memcmp(cmd, "start", 5) || (count == 6 && cmd[5] != '\n'))
		return -EINVAL;

	ACQUIRE(device_try, devlock)(&phydev->mdio.dev);
	ret = ACQUIRE_ERR(device_try, &devlock);
	if (ret)
		return ret;
	if (!rtnl_trylock())
		return -EBUSY;
	dev = phydev->attached_dev;
	if (!dev || !netif_running(dev)) {
		ret = -ENETDOWN;
	} else if (netdev_need_ops_lock(dev) && !netdev_trylock(dev)) {
		ret = -EBUSY;
	} else {
		/* Reject unsupported live speeds before phylib drops carrier. */
		if (READ_ONCE(phydev->state) == PHY_RUNNING &&
		    READ_ONCE(phydev->speed) != SPEED_1000)
			ret = -EOPNOTSUPP;
		else
			ret = phy_start_cable_test(phydev, NULL);
		netdev_unlock_ops(dev);
	}
	rtnl_unlock();
	return ret ?: count;
}

static const struct file_operations en8811h_cable_fops = {
	.owner = THIS_MODULE,
	.open = en8811h_cable_open,
	.read = seq_read,
	.write = en8811h_cable_write,
	.llseek = seq_lseek,
	.release = single_release,
};

static void en8811h_cable_debugfs(struct en8811h_priv *priv)
{
	if (priv->diag && en8811h_has_dm(priv->diag))
		debugfs_create_file("cable_test", 0600, priv->diag->dir, priv,
				    &en8811h_cable_fops);
}
#else
static void en8811h_cable_debugfs(struct en8811h_priv *priv) {}
#endif
#endif
