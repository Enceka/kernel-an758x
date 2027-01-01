// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (C) 2026 Enceka <enceka@yeah.net> */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/phy.h>
#include <linux/regmap.h>
#include <linux/spi/spi.h>

#define ZX201_ID_REG 0x4c
#define ZX201_ID 0x201d

#define ZX201_INNERPORT_MAC		0x090000
#define ZX201_RJ45_MAC		0x0a0000
#define ZX201_CPU_PCS_CTRL	0x10c0000
#define ZX201_RJ45_PCS_CTRL	0x18c0000
#define ZX201_CPU_MII_CTRL	0x17c0000
#define ZX201_RJ45_MII_CTRL	0x1fc0000
#define ZX201_RJ45_PMA_CTRL	0x1840000
#define ZX201_PCS_CTRL2		0x1c
#define ZX201_PCS_TYPE_2500X	0x0e
#define ZX201_MII_AN_CTRL	0x20004
#define ZX201_MII_AN_INIT_MASK	(BIT(8) | BIT(3))

#define ZX201_MAC_TX_CTRL	0x000
#define ZX201_MAC_RX_CTRL	0x004
#define ZX201_MAC_FRAME_CFG	0x008
#define ZX201_MAC_FLOW_CTRL	0x070
#define ZX201_MAC_MODE_CFG	0x0a0
#define ZX201_MAC_DUPLEX	0x140
#define ZX201_MAC_MISC_CFG	0xd00
#define ZX201_MAC_ENABLE	BIT(0)
#define ZX201_MAC_TFE		BIT(1)
#define ZX201_MAC_TX_JABBER	BIT(16)
#define ZX201_MAC_SPEED_MASK	GENMASK(31, 29)
#define ZX201_MAC_HALF_DUPLEX	BIT(24)
#define ZX201_MAC_TX_FRAMES_LO	0x81c
#define ZX201_MAC_RX_FRAMES_LO	0x900
#define ZX201_MAC_RX_CRC_ERRORS	0x928

#define ZX201_UNI_BASE		0x070000
#define ZX201_UNI_CTRL		0x070054
#define ZX201_UNI_PLL_STATUS	0x0700d0
#define ZX201_UNI_RX_STATUS	0x0700e4
#define ZX201_UNI_PLL_LOCK	BIT(0)
#define ZX201_UNI_CDR_LOCK	BIT(1)
#define ZX201_RJ45_UNI_BASE	0x080000
#define ZX201_RJ45_UNI_CTRL	0x080054
#define ZX201_RJ45_PLL_STATUS	0x0800cc
#define ZX201_RJ45_PLL_LOCK	GENMASK(2, 0)

#define RTL8221B_LINK_STATUS	0xa402
#define RTL8221B_LINK_UP		BIT(2)
#define RTL8221B_PHY_STATUS	0xa434
#define RTL8221B_FULL_DUPLEX	BIT(3)
#define RTL8221B_SPEED_MASK	(GENMASK(10, 9) | GENMASK(5, 4))

/* The CPU-facing 10GBASE-R UNI profile occupies consecutive APB words. */
static const u32 zx201_uni_10g_profile[] = {
	0xe0000004, 0x50a840a3, 0x013e8687, 0x0210c073,
	0x00000048, 0x00000000, 0x0b016000, 0x00238020,
	0x80000400, 0x00020000, 0x0c633830, 0x00000e46,
	0x00000020, 0x00002000, 0x00000000, 0x00ff0000,
	0x05a85100, 0x00000000, 0x4f042b2a, 0x60002200,
	0x34000003, 0x00000100, 0x00000080, 0x00000000,
	0x200554a8, 0x67748091, 0x01000000, 0x40003b00,
	0xa9004000, 0x10670002, 0x000000da, 0xf20000c8,
	0x10371037, 0x01000200, 0x00020001, 0x10000000,
	0x00084008, 0x802dc000, 0x000000ff, 0x55555500,
	0x55555555, 0x00555555, 0x30000818, 0x40002000,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};

/* The RJ45 SerDes uses the 2500BASE-X profile in a separate UNI window. */
static const u32 zx201_uni_2500x_profile[] = {
	0x00000004, 0x000040a0, 0x00008009, 0x1f500000,
	0x00000004, 0x00194000, 0x00000000, 0x00000220,
	0x80000000, 0x00000000, 0x00000010, 0x00000421,
	0x00000000, 0x00000000, 0x00000000, 0x00000000,
	0x04a85100, 0x00000000, 0x04040b2a, 0x80002200,
	0x00000604, 0x00000100, 0x00000080, 0x00000000,
	0x200554a8, 0x3de49092, 0x01000000, 0xc0003700,
	0xa9004000, 0x10108000, 0x000000da, 0xf20000c8,
	0x10371037, 0x01000200, 0x00020001, 0x10000000,
	0x00002000, 0x00000000, 0x000000ff, 0x33333300,
	0x33333333, 0x00333333, 0x20000818, 0x0000201c,
	0x0000000c, 0x01000000, 0x00000080, 0x00010000,
	0x00000000,
};

static int zx201_prepare_pcs(struct regmap *map, unsigned int pcs_ctrl,
			     unsigned int mii_ctrl)
{
	unsigned int val;
	int ret;

	ret = regmap_read_poll_timeout(map, pcs_ctrl, val,
				       !(val & MDIO_CTRL1_RESET), 1000, 400000);
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(map, mii_ctrl, val,
				       !(val & MDIO_CTRL1_RESET), 1000, 400000);
	if (ret)
		return ret;
	return regmap_clear_bits(map, mii_ctrl + ZX201_MII_AN_CTRL,
				 ZX201_MII_AN_INIT_MASK);
}

static int zx201_pcs_restart(struct regmap *map, unsigned int ctrl)
{
	unsigned int control;
	int ret;

	ret = regmap_read(map, ctrl, &control);
	if (ret)
		return ret;
	ret = regmap_write(map, ctrl, control | MDIO_CTRL1_LPOWER);
	if (ret)
		return ret;
	usleep_range(1000, 1200);
	return regmap_write(map, ctrl, control & ~MDIO_CTRL1_LPOWER);
}

static int zx201_mac_configure(struct regmap *map, unsigned int base,
			       unsigned int speed)
{
	const struct reg_sequence regs[] = {
		{ base + ZX201_MAC_TX_CTRL, ZX201_MAC_TX_JABBER |
			FIELD_PREP(ZX201_MAC_SPEED_MASK, speed) },
		{ base + ZX201_MAC_RX_CTRL, 0x3e8000c6 },
		{ base + ZX201_MAC_FRAME_CFG,
			base == ZX201_RJ45_MAC ? 1 : 0x80000001 },
		{ base + ZX201_MAC_MODE_CFG, 2 },
	};
	int ret;

	ret = regmap_multi_reg_write(map, regs, ARRAY_SIZE(regs));
	if (ret)
		return ret;
	ret = regmap_clear_bits(map, base + ZX201_MAC_DUPLEX, ZX201_MAC_HALF_DUPLEX);
	if (ret)
		return ret;
	ret = regmap_set_bits(map, base + ZX201_MAC_MISC_CFG, BIT(9));
	if (ret)
		return ret;
	if (base == ZX201_RJ45_MAC) {
		ret = regmap_set_bits(map, base + ZX201_MAC_FLOW_CTRL,
				      ZX201_MAC_TFE);
		if (ret)
			return ret;
	}
	ret = regmap_set_bits(map, base + ZX201_MAC_RX_CTRL, ZX201_MAC_ENABLE);
	if (ret)
		return ret;
	return regmap_set_bits(map, base + ZX201_MAC_TX_CTRL, ZX201_MAC_ENABLE);
}

static void zx201_disable_ports(void *context)
{
	struct regmap *map = context;

	regmap_clear_bits(map, ZX201_RJ45_MAC + ZX201_MAC_TX_CTRL, ZX201_MAC_ENABLE);
	regmap_clear_bits(map, ZX201_RJ45_MAC + ZX201_MAC_RX_CTRL, ZX201_MAC_ENABLE);
	regmap_clear_bits(map, ZX201_INNERPORT_MAC + ZX201_MAC_TX_CTRL, ZX201_MAC_ENABLE);
	regmap_clear_bits(map, ZX201_INNERPORT_MAC + ZX201_MAC_RX_CTRL, ZX201_MAC_ENABLE);
}

static int zx201_configure_cpu_port(struct regmap *map)
{
	unsigned int i, val;
	int ret;

	ret = zx201_prepare_pcs(map, ZX201_CPU_PCS_CTRL, ZX201_CPU_MII_CTRL);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(zx201_uni_10g_profile); i++) {
		ret = regmap_write(map, ZX201_UNI_BASE + 4 * i, zx201_uni_10g_profile[i]);
		if (ret)
			return ret;
	}
	ret = regmap_set_bits(map, ZX201_UNI_CTRL, BIT(0));
	if (ret)
		return ret;
	ret = regmap_read_poll_timeout(map, ZX201_UNI_PLL_STATUS, val,
				       val & ZX201_UNI_PLL_LOCK, 10000, 1000000);
	if (ret)
		return ret;

	/* Signal and CDR can arrive after the SoC's NPPT driver opens XMAC0. */
	ret = regmap_write(map, ZX201_CPU_PCS_CTRL + ZX201_PCS_CTRL2,
			   MDIO_PCS_CTRL2_10GBR);
	if (ret)
		return ret;
	ret = zx201_pcs_restart(map, ZX201_CPU_PCS_CTRL);
	if (ret)
		return ret;
	return zx201_mac_configure(map, ZX201_INNERPORT_MAC, 0);
}

static int zx201_configure_rj45_phy(struct device *dev)
{
	struct device_node *node;
	struct phy_device *phydev;
	int ret;

	node = of_parse_phandle(dev->of_node, "phy-handle", 0);
	if (!node)
		return -ENODEV;
	phydev = of_phy_find_device(node);
	of_node_put(node);
	if (!phydev)
		return -EPROBE_DEFER;
	mutex_lock(&phydev->lock);
	if (!phydev->drv) {
		ret = -EPROBE_DEFER;
		goto out;
	}
	if (phydev->attached_dev) {
		ret = 0; /* netdev owns PHY init once attached */
		goto out;
	}
	phydev->interface = PHY_INTERFACE_MODE_2500BASEX;
	ret = phy_init_hw(phydev);
	if (ret)
		goto out;
	ret = phy_suspend(phydev);
	if (ret)
		goto out;
	usleep_range(20000, 25000);
	ret = __phy_resume(phydev);
out:
	mutex_unlock(&phydev->lock);
	put_device(&phydev->mdio.dev);
	return ret;
}

static int zx201_configure_rj45_port(struct regmap *map)
{
	unsigned int i, val;
	int ret;

	ret = zx201_prepare_pcs(map, ZX201_RJ45_PCS_CTRL, ZX201_RJ45_MII_CTRL);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(zx201_uni_2500x_profile); i++) {
		ret = regmap_write(map, ZX201_RJ45_UNI_BASE + 4 * i,
				   zx201_uni_2500x_profile[i]);
		if (ret)
			return ret;
	}
	ret = regmap_set_bits(map, ZX201_RJ45_UNI_CTRL, BIT(0));
	if (ret)
		return ret;
	/* The RTL8221B may start sending after this port is configured. */
	ret = regmap_read_poll_timeout(map, ZX201_RJ45_PLL_STATUS, val,
				       (val & ZX201_RJ45_PLL_LOCK) == ZX201_RJ45_PLL_LOCK,
				       200, 250000);
	if (ret)
		return ret;
	usleep_range(200, 250);

	ret = regmap_write(map, ZX201_RJ45_PCS_CTRL + ZX201_PCS_CTRL2,
			   ZX201_PCS_TYPE_2500X);
	if (ret)
		return ret;
	ret = regmap_clear_bits(map, ZX201_RJ45_PMA_CTRL, BMCR_SPEED100);
	if (ret)
		return ret;
	ret = zx201_pcs_restart(map, ZX201_RJ45_PMA_CTRL);
	if (ret)
		return ret;
	return zx201_mac_configure(map, ZX201_RJ45_MAC, 6);
}

static int zx201_rj45_phy_status(struct device *dev, unsigned int *speed,
				bool *full_duplex)
{
	struct device_node *np;
	struct phy_device *phydev;
	bool link;
	int ret;

	/* Port 3 belongs to the UNI57 netdev. Older trees put the PHY on
	 * the switch itself and have no per-port Ethernet driver.
	 */
	np = of_parse_phandle(dev->of_node, "phy-handle", 0);
	if (!np) {
		struct device_node *ports __free(device_node) =
			of_get_child_by_name(dev->of_node, "ports");
		u32 reg;

		for_each_available_child_of_node_scoped(ports, port) {
			if (!of_property_read_u32(port, "reg", &reg) && reg == 3) {
				np = of_parse_phandle(port, "phy-handle", 0);
				break;
			}
		}
		if (!np)
			return -ENODEV;
	}
	phydev = of_phy_find_device(np);
	of_node_put(np);
	if (!phydev)
		return -ENODEV;

	/* The Realtek copper link bit is latched low. */
	mutex_lock(&phydev->lock);
	if (phydev->attached_dev) {
		link = phydev->link;
		if (link) {
			*speed = phydev->speed;
			*full_duplex = phydev->duplex == DUPLEX_FULL;
		}
		mutex_unlock(&phydev->lock);
		put_device(&phydev->mdio.dev);
		return link;
	}
	ret = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL8221B_LINK_STATUS);
	if (ret >= 0 && !(ret & RTL8221B_LINK_UP))
		ret = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL8221B_LINK_STATUS);
	link = ret >= 0 && (ret & RTL8221B_LINK_UP);
	if (link)
		ret = phy_read_mmd(phydev, MDIO_MMD_VEND2, RTL8221B_PHY_STATUS);
	mutex_unlock(&phydev->lock);
	put_device(&phydev->mdio.dev);
	if (ret < 0)
		return ret;
	if (!link)
		return 0;

	*full_duplex = ret & RTL8221B_FULL_DUPLEX;
	switch (ret & RTL8221B_SPEED_MASK) {
	case 0x0000:
		*speed = SPEED_10;
		break;
	case 0x0010:
		*speed = SPEED_100;
		break;
	case 0x0020:
		*speed = SPEED_1000;
		break;
	case 0x0210:
		*speed = SPEED_2500;
		break;
	}

	return 1;
}

static ssize_t ethernet_links_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct regmap *map = dev_get_drvdata(dev);
	unsigned int cpu_pll, cpu_rx, rj45_pll, speed = 0;
	bool full_duplex = false;
	ssize_t len;
	int ret;

	ret = regmap_read(map, ZX201_UNI_PLL_STATUS, &cpu_pll);
	if (!ret)
		ret = regmap_read(map, ZX201_UNI_RX_STATUS, &cpu_rx);
	if (!ret)
		ret = regmap_read(map, ZX201_RJ45_PLL_STATUS, &rj45_pll);
	if (ret)
		return ret;

	len = sysfs_emit(buf, "cpu_10g_pll_locked=%u cpu_10g_cdr_locked=%u rj45_2500basex_pll_locked=%u\n",
			 !!(cpu_pll & ZX201_UNI_PLL_LOCK), !!(cpu_rx & ZX201_UNI_CDR_LOCK),
			 (rj45_pll & ZX201_RJ45_PLL_LOCK) == ZX201_RJ45_PLL_LOCK);
	ret = regmap_read(map, 0x0b0021, &cpu_pll);
	if (ret)
		return ret;
	len += sysfs_emit_at(buf, len,
		"innerport_status=%#x innerport_xmac0_link=%u rj45_xmac3_link=%u\n",
		cpu_pll, !!(cpu_pll & BIT(0)), !!(cpu_pll & BIT(1)));

	ret = zx201_rj45_phy_status(dev, &speed, &full_duplex);
	if (ret < 0)
		return len + sysfs_emit_at(buf, len, "rj45_phy_error=%d\n", ret);
	return len + sysfs_emit_at(buf, len, "rj45_link=%u rj45_speed_mbps=%u rj45_duplex=%s\n",
				   !!ret, speed, ret ? (full_duplex ? "full" : "half") : "unknown");
}
static DEVICE_ATTR_RO(ethernet_links);

static ssize_t ethernet_counters_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	static const struct {
		const char *name;
		unsigned int base;
	} ports[] = {
		{ "innerport_xmac0", ZX201_INNERPORT_MAC },
		{ "rj45_xmac3", ZX201_RJ45_MAC },
	};
	struct regmap *map = dev_get_drvdata(dev);
	unsigned int i, rx, tx, crc;
	ssize_t len = 0;
	int ret;

	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		ret = regmap_read(map, ports[i].base + ZX201_MAC_RX_FRAMES_LO, &rx);
		if (!ret)
			ret = regmap_read(map, ports[i].base + ZX201_MAC_TX_FRAMES_LO, &tx);
		if (!ret)
			ret = regmap_read(map, ports[i].base + ZX201_MAC_RX_CRC_ERRORS, &crc);
		if (ret)
			return ret;
		len += sysfs_emit_at(buf, len, "%s rx_frames_lo=%u tx_frames_lo=%u rx_crc_errors=%u\n",
				     ports[i].name, rx, tx, crc);
	}
	return len;
}
static DEVICE_ATTR_RO(ethernet_counters);

static struct attribute *zx201_status_attrs[] = {
	&dev_attr_ethernet_links.attr,
	&dev_attr_ethernet_counters.attr,
	NULL,
};

static const struct attribute_group zx201_status_group = {
	.attrs = zx201_status_attrs,
};

/* Regmap serializes use of the transfer buffers. SSP releases CS per message. */
struct zx201_bus {
	struct spi_device *spi;
	__be32 tx[2];
	__be32 rx;
};

static int zx201_reg_read(void *context, unsigned int reg, unsigned int *value)
{
	struct zx201_bus *bus = context;
	struct spi_device *spi = bus->spi;
	struct spi_transfer addr = { .tx_buf = bus->tx, .len = sizeof(bus->tx[0]) };
	struct spi_transfer data = { .rx_buf = &bus->rx, .len = sizeof(bus->rx) };
	struct spi_message message;
	int ret;

	bus->tx[0] = cpu_to_be32(reg << 7);
	ret = spi_bus_lock(spi->controller);
	if (ret)
		return ret;
	spi_message_init_with_transfers(&message, &addr, 1);
	ret = spi_sync_locked(spi, &message);
	if (!ret) {
		spi_message_init_with_transfers(&message, &data, 1);
		ret = spi_sync_locked(spi, &message);
	}
	spi_bus_unlock(spi->controller);
	if (!ret)
		*value = be32_to_cpu(bus->rx);
	return ret;
}

static int zx201_reg_write(void *context, unsigned int reg, unsigned int value)
{
	struct zx201_bus *bus = context;

	bus->tx[0] = cpu_to_be32((reg << 7) | BIT(6));
	bus->tx[1] = cpu_to_be32(value);
	return spi_write(bus->spi, bus->tx, sizeof(bus->tx));
}

static const unsigned int zx201_probe_regs[] = {
	0x00000000U, 0x00000038U, 0x000a0000U, 0x000700e4U,
};

/*
 * Some ZX279201 companion revisions return a stable non-0x201d value from
 * ZX201_ID_REG. Validate the read path with repeated read-only probes before
 * allowing any register writes so an unresponsive bus still fails cleanly.
 */
static bool zx201_verify_read_path(struct regmap *regmap, unsigned int first_id)
{
	unsigned int i, id1 = 0, id2 = 0;

	if (regmap_read(regmap, ZX201_ID_REG, &id1) ||
	    regmap_read(regmap, ZX201_ID_REG, &id2))
		return false;
	if (first_id == id1 && id1 == id2 &&
	    ((first_id >> 16) == ZX201_ID || (first_id & 0xffffU) == ZX201_ID))
		return true;

	for (i = 0; i < ARRAY_SIZE(zx201_probe_regs); i++) {
		unsigned int v1 = 0, v2 = 0;

		if (regmap_read(regmap, zx201_probe_regs[i], &v1) ||
		    regmap_read(regmap, zx201_probe_regs[i], &v2))
			continue;
		if (v1 != 0 && v1 != U32_MAX && v1 == v2)
			return true;
	}

	return false;
}

static const struct regmap_config zx201_regmap_config = {
	.reg_bits = 25,
	.val_bits = 32,
	.max_register = 0x1ffffff,
	.reg_read = zx201_reg_read,
	.reg_write = zx201_reg_write,
	.cache_type = REGCACHE_NONE,
};

static int zx201_probe(struct spi_device *spi)
{
	struct zx201_bus *bus;
	struct regmap *regmap;
	unsigned int id;
	int ret;

	bus = devm_kzalloc_obj(&spi->dev, *bus);
	if (!bus)
		return -ENOMEM;
	bus->spi = spi;

	regmap = devm_regmap_init(&spi->dev, NULL, bus, &zx201_regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(&spi->dev, PTR_ERR(regmap), "regmap setup failed\n");
	ret = regmap_read(regmap, ZX201_ID_REG, &id);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "chip ID read failed\n");
	if ((id >> 16) != ZX201_ID) {
		if (!zx201_verify_read_path(regmap, id))
			return dev_err_probe(&spi->dev, -ENODEV,
					     "unexpected chip ID %08x\n", id);
		dev_info(&spi->dev,
			 "ZX279201 management interface, chip ID %08x (unrecognised ID, read-path verified)\n",
			 id);
	} else {
		dev_info(&spi->dev, "ZX279201 management interface, chip ID %08x\n", id);
	}

	/* With a PHY on port 3, phylib starts it once both XMACs are ready.
	 * Keep the standalone setup for switches without a port netdev.
	 */
	if (of_property_present(spi->dev.of_node, "phy-handle")) {
		ret = zx201_configure_rj45_phy(&spi->dev);
		if (ret)
			return dev_err_probe(&spi->dev, ret, "RJ45 PHY setup failed\n");
	}
	ret = devm_add_action_or_reset(&spi->dev, zx201_disable_ports, regmap);
	if (ret)
		return ret;
	zx201_disable_ports(regmap);
	ret = zx201_configure_cpu_port(regmap);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "XMAC0 innerport 10GBASE-R setup failed\n");
	ret = zx201_configure_rj45_port(regmap);
	if (ret)
		return dev_err_probe(&spi->dev, ret, "XMAC3 2500BASE-X setup failed\n");
	if (!regmap_read(regmap, ZX201_UNI_RX_STATUS, &id))
		dev_info(&spi->dev, "XMAC0 innerport 10GBASE-R and XMAC3 2500BASE-X configured, CPU CDR %s\n",
			 id & ZX201_UNI_CDR_LOCK ? "locked" : "unlocked");

	spi_set_drvdata(spi, regmap);
	ret = devm_device_add_group(&spi->dev, &zx201_status_group);
	if (ret)
		dev_warn(&spi->dev, "failed to expose companion status: %d\n", ret);

	return 0;
}

static const struct of_device_id zx201_of_match[] = {
	{ .compatible = "zte,zx279201" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx201_of_match);
static const struct spi_device_id zx201_spi_ids[] = {
	{ "zx279201" },
	{ }
};
MODULE_DEVICE_TABLE(spi, zx201_spi_ids);
static struct spi_driver zx201_driver = {
	.driver = {
		.name = "zx279201",
		.of_match_table = zx201_of_match,
	},
	.probe = zx201_probe,
	.id_table = zx201_spi_ids,
};
module_spi_driver(zx201_driver);
MODULE_DESCRIPTION("ZTE ZX279201 companion management interface");
MODULE_AUTHOR("Enceka <enceka@yeah.net>");
MODULE_LICENSE("GPL");
