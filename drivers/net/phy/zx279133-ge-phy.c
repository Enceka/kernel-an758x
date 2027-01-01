// SPDX-License-Identifier: GPL-2.0-only
/* Integrated Clause 22 PHYs on the ZX279133 SMAC ports. */
#include <linux/module.h>
#include <linux/phy.h>

#define ZX279133_GE_PHY_ID	0x84b95032
#define ZX279133_GE_SHADOW_SEL	0x17
#define ZX279133_GE_SHADOW_DATA	0x15

static int zx279133_ge_config_init(struct phy_device *phydev)
{
	int ret;

	/* Keep the vendor shadow selection and data write together. */
	phy_lock_mdio_bus(phydev);
	ret = __phy_write(phydev, ZX279133_GE_SHADOW_SEL, 0x2448);
	if (!ret)
		ret = __phy_write(phydev, ZX279133_GE_SHADOW_DATA, 0);
	phy_unlock_mdio_bus(phydev);

	return ret;
}

static struct phy_driver zx279133_ge_drivers[] = {
	{
		PHY_ID_MATCH_EXACT(ZX279133_GE_PHY_ID),
		.name = "ZTE ZX279133 integrated GE",
		.config_init = zx279133_ge_config_init,
		.suspend = genphy_suspend,
		.resume = genphy_resume,
	},
};
module_phy_driver(zx279133_ge_drivers);

static const struct mdio_device_id zx279133_ge_ids[] = {
	{ PHY_ID_MATCH_EXACT(ZX279133_GE_PHY_ID) },
	{ }
};
MODULE_DEVICE_TABLE(mdio, zx279133_ge_ids);

MODULE_DESCRIPTION("ZTE ZX279133 integrated Gigabit PHY driver");
MODULE_LICENSE("GPL");
