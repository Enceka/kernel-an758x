// SPDX-License-Identifier: GPL-2.0+
/* Copyright (C) 2021 Maxlinear Corporation
 * Copyright (C) 2020 Intel Corporation
 */
#include <linux/bitfield.h>
#include <linux/module.h>
#include <linux/phy.h>

#define PHY_ID_GPY211C		0x67c9de10
#define VSPEC1_SGMII_CTRL	0x08
#define VSPEC1_SGMII_CTRL_ANEN	BIT(12)
#define PHY_MIISTAT		0x18
#define PHY_MIISTAT_SPD_MASK	GENMASK(2, 0)
#define PHY_MIISTAT_DPX		BIT(3)
#define PHY_MIISTAT_LS		BIT(10)

static int gpy_get_features(struct phy_device *phydev)
{
	int ret = genphy_read_abilities(phydev);

	if (!ret)
		linkmode_set_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				 phydev->supported);
	return ret;
}

static int gpy_config_aneg(struct phy_device *phydev)
{
	int changed;

	if (phydev->autoneg == AUTONEG_DISABLE)
		return genphy_setup_forced(phydev);

	/* Use C22 indirect MMD access for the additional NBASE-T advertisement. */
	changed = phy_modify_mmd_changed(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_CTRL,
					MDIO_AN_10GBT_CTRL_ADV2_5G,
					linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
							  phydev->advertising) ?
					MDIO_AN_10GBT_CTRL_ADV2_5G : 0);
	if (changed < 0)
		return changed;
	return __genphy_config_aneg(phydev, changed);
}

static int gpy_read_status(struct phy_device *phydev)
{
	int ret = genphy_read_status(phydev);

	if (ret < 0)
		return ret;
	if (phydev->autoneg == AUTONEG_ENABLE && phydev->autoneg_complete) {
		ret = genphy_c45_read_lpa(phydev);
		if (ret < 0)
			return ret;
	}

	ret = phy_read(phydev, PHY_MIISTAT);
	if (ret < 0)
		return ret;

	phydev->link = !!(ret & PHY_MIISTAT_LS);
	phydev->duplex = ret & PHY_MIISTAT_DPX ? DUPLEX_FULL : DUPLEX_HALF;
	switch (FIELD_GET(PHY_MIISTAT_SPD_MASK, ret)) {
	case 0:
		phydev->speed = SPEED_10;
		break;
	case 1:
		phydev->speed = SPEED_100;
		break;
	case 2:
		phydev->speed = SPEED_1000;
		break;
	case 4:
		phydev->speed = SPEED_2500;
		break;
	default:
		phydev->speed = SPEED_UNKNOWN;
		phydev->link = 0;
	}
	if (!phydev->link)
		return 0;

	if (phydev->speed == SPEED_2500) {
		phydev->interface = PHY_INTERFACE_MODE_2500BASEX;
		return phy_modify_mmd(phydev, MDIO_MMD_VEND1, VSPEC1_SGMII_CTRL,
				      VSPEC1_SGMII_CTRL_ANEN, 0);
	}
	phydev->interface = PHY_INTERFACE_MODE_SGMII;
	return 0;
}

static struct phy_driver gpy_driver[] = {
	{
		PHY_ID_MATCH_MODEL(PHY_ID_GPY211C),
		.name = "MaxLinear GPY211C",
		.get_features = gpy_get_features,
		.config_aneg = gpy_config_aneg,
		.read_status = gpy_read_status,
		.suspend = genphy_suspend,
		.resume = genphy_resume,
	},
};
module_phy_driver(gpy_driver);

MODULE_AUTHOR("Xu Liang");
MODULE_LICENSE("GPL");
