// SPDX-License-Identifier: GPL-2.0-only
/* Airoha EN7581 integrated MT7531 switch, standalone DSA ports. */
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of_mdio.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/reset.h>
#include <linux/rtnetlink.h>
#include <net/dsa.h>

#include "mt7530.h"

struct mt7531_mmio {
	void __iomem *base;
	struct dsa_switch ds;
	struct mii_bus *bus;
};

/* mdiobus serializes both phases, including C22 indirect MMD accesses. */
static int mt7531_access(struct mii_bus *bus, int addr, int reg, u32 cmd)
{
	struct mt7531_mmio *sw = bus->priv;
	void __iomem *iac = sw->base + MT7531_PHY_IAC;
	u32 val;
	int ret;

	if (reg & MII_ADDR_C45)
		return -EOPNOTSUPP;
	ret = readl_poll_timeout(iac, val, !(val & MT7531_PHY_ACS_ST), 20, 100000);
	if (ret)
		return ret;
	writel(MT7531_PHY_ACS_ST | MT7531_MDIO_PHY_ADDR(addr) |
	       MT7531_MDIO_REG_ADDR(reg) | cmd, iac);
	ret = readl_poll_timeout(iac, val, !(val & MT7531_PHY_ACS_ST), 20, 100000);
	if (ret)
		return ret;
	return cmd == MT7531_MDIO_CL22_READ ? val & 0xffff : 0;
}

static int mt7531_read(struct mii_bus *bus, int addr, int reg)
{
	return mt7531_access(bus, addr, reg, MT7531_MDIO_CL22_READ);
}

static int mt7531_write(struct mii_bus *bus, int addr, int reg, u16 val)
{
	return mt7531_access(bus, addr, reg, MT7531_MDIO_CL22_WRITE | val);
}

static void mt7531_link_down(struct dsa_switch *ds, int port, unsigned int mode,
			      phy_interface_t interface)
{
	struct mt7531_mmio *sw = ds->priv;

	writel(PMCR_FORCE_MODE, sw->base + MT7530_PMCR_P(port));
}

static void mt7531_link_up(struct dsa_switch *ds, int port, unsigned int mode,
			    phy_interface_t interface, struct phy_device *phy)
{
	struct mt7531_mmio *sw = ds->priv;
	u32 val = PMCR_FORCE_MODE | PMCR_IFG_XMIT(1) | PMCR_MAC_MODE |
		  PMCR_TX_EN | PMCR_RX_EN | PMCR_BACKOFF_EN | PMCR_BACKPR_EN |
		  PMCR_FORCE_LNK;

	if (port == MT7530_CPU_PORT || (phy && phy->speed == SPEED_1000))
		val |= PMCR_FORCE_SPEED_1000;
	else if (phy && phy->speed == SPEED_100)
		val |= PMCR_FORCE_SPEED_100;
	if (!phy || phy->duplex == DUPLEX_FULL)
		val |= PMCR_FORCE_FDX;
	if (!phy || phy->pause)
		val |= PMCR_TX_FC_EN | PMCR_RX_FC_EN;
	writel(val, sw->base + MT7530_PMCR_P(port));
}

static void mt7531_validate(struct dsa_switch *ds, int port,
			     unsigned long *supported,
			     struct phylink_link_state *state)
{
	__ETHTOOL_DECLARE_LINK_MODE_MASK(mask) = { 0, };

	phylink_set_port_modes(mask);
	phylink_set(mask, Pause);
	phylink_set(mask, Asym_Pause);
	if (port == MT7530_CPU_PORT) {
		phylink_set(mask, 10000baseT_Full);
	} else {
		phylink_set(mask, Autoneg);
		phylink_set(mask, 10baseT_Half);
		phylink_set(mask, 10baseT_Full);
		phylink_set(mask, 100baseT_Half);
		phylink_set(mask, 100baseT_Full);
		phylink_set(mask, 1000baseT_Full);
	}
	linkmode_and(supported, supported, mask);
	linkmode_and(state->advertising, state->advertising, mask);
}

static int mt7531_setup(struct dsa_switch *ds)
{
	struct mt7531_mmio *sw = ds->priv;
	struct device_node *np;
	struct mii_bus *bus;
	unsigned int cpu = BIT(MT7530_CPU_PORT);
	unsigned int users = 0;
	int i, ret;

	for (i = 0; i < ds->num_ports; i++) {
		if (dsa_is_user_port(ds, i))
			users |= BIT(i);
		mt7531_link_down(ds, i, 0, PHY_INTERFACE_MODE_INTERNAL);
		writel(0, sw->base + MT7530_PCR_P(i));
		writel(readl(sw->base + MT7530_PSC_P(i)) | SA_DIS,
		       sw->base + MT7530_PSC_P(i));
		writel(0x0000ffff, sw->base + MT7530_SSP_P(i));
	}
	writel(BC_FFP(cpu) | UNM_FFP(cpu) | UNU_FFP(cpu) |
	       CPU_EN | CPU_PORT(MT7530_CPU_PORT), sw->base + MT7530_MFC);
	writel((readl(sw->base + MT7531_CFC) & ~0xffU) | cpu,
	       sw->base + MT7531_CFC);
	writel(PORT_SPEC_TAG, sw->base + MT7530_PVC_P(MT7530_CPU_PORT));
	writel(CCR_MIB_ACTIVATE, sw->base + MT7530_MIB_CCR);
	writel(PCR_MATRIX(users), sw->base + MT7530_PCR_P(MT7530_CPU_PORT));
	writel(CPORT_SW2FE_STAG_EN | CPORT_FE2SW_STAG_EN,
	       sw->base + MT753X_CPORT_SPTAG_CFG);
	mt7531_link_up(ds, MT7530_CPU_PORT, 0, PHY_INTERFACE_MODE_INTERNAL, NULL);

	np = of_get_child_by_name(ds->dev->of_node, "mdio");
	if (!np)
		return -EINVAL;
	bus = devm_mdiobus_alloc(ds->dev);
	if (!bus) {
		of_node_put(np);
		return -ENOMEM;
	}
	bus->priv = sw;
	bus->name = "MT7531 MDIO";
	bus->parent = ds->dev;
	bus->read = mt7531_read;
	bus->write = mt7531_write;
	strscpy(bus->id, dev_name(ds->dev), MII_BUS_ID_SIZE);
	ret = of_mdiobus_register(bus, np);
	of_node_put(np);
	if (ret)
		return ret;
	sw->bus = bus;
	return 0;
}

static int mt7531_enable(struct dsa_switch *ds, int port, struct phy_device *phy)
{
	struct mt7531_mmio *sw = ds->priv;

	if (dsa_is_user_port(ds, port))
		writel(PCR_MATRIX(BIT(MT7530_CPU_PORT)), sw->base + MT7530_PCR_P(port));
	return 0;
}

static void mt7531_disable(struct dsa_switch *ds, int port)
{
	struct mt7531_mmio *sw = ds->priv;

	writel(0, sw->base + MT7530_PCR_P(port));
}

static const struct dsa_switch_ops mt7531_ops = {
	.get_tag_protocol = mtk_get_tag_protocol,
	.setup = mt7531_setup,
	.port_enable = mt7531_enable,
	.port_disable = mt7531_disable,
	.phylink_validate = mt7531_validate,
	.phylink_mac_link_up = mt7531_link_up,
	.phylink_mac_link_down = mt7531_link_down,
};

static int mt7531_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt7531_mmio *sw;
	struct reset_control *rst;
	int ret;

	sw = devm_kzalloc(dev, sizeof(*sw), GFP_KERNEL);
	if (!sw)
		return -ENOMEM;
	sw->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sw->base))
		return PTR_ERR(sw->base);
	rst = devm_reset_control_get_exclusive(dev, NULL);
	if (IS_ERR(rst))
		return PTR_ERR(rst);
	ret = reset_control_assert(rst);
	if (ret)
		return ret;
	usleep_range(20, 50);
	ret = reset_control_deassert(rst);
	if (ret)
		return ret;
	usleep_range(20, 50);
	writel(SYS_CTRL_PHY_RST, sw->base + MT7530_SYS_CTRL);
	usleep_range(1000, 2000);

	sw->ds.dev = dev;
	sw->ds.priv = sw;
	sw->ds.num_ports = MT7530_NUM_PORTS;
	sw->ds.ops = &mt7531_ops;
	ret = dsa_register_switch(&sw->ds);
	if (ret)
		goto unregister_bus;

	/* Linux 5.6 requires an up master before any slave can open. */
	rtnl_lock();
	ret = dev_open(dsa_to_port(&sw->ds, MT7530_CPU_PORT)->master, NULL);
	rtnl_unlock();
	if (!ret)
		return 0;
	dsa_unregister_switch(&sw->ds);
unregister_bus:
	if (sw->bus)
		mdiobus_unregister(sw->bus);
	return ret;
}

static const struct of_device_id mt7531_match[] = {
	{ .compatible = "airoha,en7581-switch" },
	{}
};

static struct platform_driver mt7531_driver = {
	.probe = mt7531_probe,
	.driver = {
		.name = "mt7530-mmio",
		.of_match_table = mt7531_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(mt7531_driver);

MODULE_AUTHOR("Daniel Golle <daniel@makrotopia.org>");
MODULE_LICENSE("GPL");
