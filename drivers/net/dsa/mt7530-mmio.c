// SPDX-License-Identifier: GPL-2.0-only
/* Airoha EN7581 integrated MT7531 switch, DSA bridge offload. */
#include <linux/etherdevice.h>
#include <linux/iopoll.h>
#include <linux/if_bridge.h>
#include <linux/netfilter_bridge_offload.h>
#include <asm/unaligned.h>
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
	struct mutex lock; /* ATC transactions and matrix updates */
	struct notifier_block policy;
	struct net_device *bridge[MT7530_NUM_PORTS];
	unsigned long enabled, filtered;
	bool firewall;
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

static int mt7531_atc(struct mt7531_mmio *sw, enum mt7530_fdb_cmd cmd, u32 *rsp)
{
	void __iomem *atc = sw->base + MT7530_ATC;
	u32 val;
	int err;

	lockdep_assert_held(&sw->lock);
	writel(ATC_BUSY | ATC_MAT_MACTAB | cmd, atc);
	err = readl_poll_timeout(atc, val, !(val & ATC_BUSY), 20, 20000);
	if (err)
		return err;
	if (rsp)
		*rsp = val;
	return val & ATC_INVALID ? -EINVAL : 0;
}

static int mt7531_fdb_update(struct dsa_switch *ds, int port,
			     const unsigned char *addr, u16 vid, bool add)
{
	struct mt7531_mmio *sw = ds->priv;
	u32 data = ((u32)AGE_TIMER_MASK << AGE_TIMER) | (BIT(port) << PORT_MAP);
	int err;

	mutex_lock(&sw->lock);
	writel(get_unaligned_be32(addr), sw->base + MT7530_ATA1);
	writel(((u32)get_unaligned_be16(addr + 4) << MAC_BYTE_5) |
	       (vid & CVID_MASK), sw->base + MT7530_ATA2);
	writel(data | ((add ? STATIC_ENT : STATIC_EMP) << ENT_STATUS),
	       sw->base + MT7530_ATWD);
	err = mt7531_atc(sw, MT7530_FDB_WRITE, NULL);
	mutex_unlock(&sw->lock);
	return err;
}

static int mt7531_fdb_add(struct dsa_switch *ds, int port,
			  const unsigned char *addr, u16 vid)
{
	return mt7531_fdb_update(ds, port, addr, vid, true);
}

static int mt7531_fdb_del(struct dsa_switch *ds, int port,
			  const unsigned char *addr, u16 vid)
{
	return mt7531_fdb_update(ds, port, addr, vid, false);
}

static int mt7531_fdb_dump(struct dsa_switch *ds, int port,
			   dsa_fdb_dump_cb_t *cb, void *data)
{
	struct mt7531_mmio *sw = ds->priv;
	u32 rsp, attr, key;
	u8 addr[ETH_ALEN];
	int i, err = 0;

	mutex_lock(&sw->lock);
	for (i = 0; i < MT7530_NUM_FDB_RECORDS; i++) {
		err = mt7531_atc(sw, i ? MT7530_FDB_NEXT : MT7530_FDB_START, &rsp);
		if (err) {
			if (err == -EINVAL)
				err = 0;
			break;
		}
		attr = readl(sw->base + MT7530_ATRD);
		if ((rsp & ATC_SRCH_HIT) && (attr & (BIT(port) << PORT_MAP))) {
			key = readl(sw->base + MT7530_TSRA2);
			put_unaligned_be32(readl(sw->base + MT7530_TSRA1), addr);
			put_unaligned_be16(key >> MAC_BYTE_5, addr + 4);
			err = cb(addr, key & CVID_MASK,
				 ((attr >> ENT_STATUS) & ENT_STATUS_MASK) == STATIC_ENT,
				 data);
			if (err)
				break;
		}
		if (rsp & ATC_SRCH_END)
			break;
	}
	mutex_unlock(&sw->lock);
	return err;
}

static void mt7531_flush(struct mt7531_mmio *sw)
{
	if (mt7531_atc(sw, MT7530_FDB_FLUSH, NULL))
		dev_warn_ratelimited(sw->ds.dev, "FDB flush failed\n");
}

/* DSA 5.6 calls this when leaving LEARNING or FORWARDING. */
static void mt7531_fast_age(struct dsa_switch *ds, int port)
{
	struct mt7531_mmio *sw = ds->priv;

	mutex_lock(&sw->lock);
	mt7531_flush(sw);
	mutex_unlock(&sw->lock);
}

static void mt7531_stp(struct dsa_switch *ds, int port, u8 state)
{
	struct mt7531_mmio *sw = ds->priv;
	void __iomem *ssp = sw->base + MT7530_SSP_P(port);
	static const u8 states[] = {
		[BR_STATE_DISABLED] = MT7530_STP_DISABLED,
		[BR_STATE_BLOCKING] = MT7530_STP_BLOCKING,
		[BR_STATE_LISTENING] = MT7530_STP_LISTENING,
		[BR_STATE_LEARNING] = MT7530_STP_LEARNING,
		[BR_STATE_FORWARDING] = MT7530_STP_FORWARDING,
	};

	if (state < ARRAY_SIZE(states))
		writel((readl(ssp) & ~FID_PST_MASK) | states[state], ssp);
}

/* Leave broadcast, multicast and unknown unicast flooding to the CPU.
 * A single VLAN-aware member makes its entire bridge software-only.
 */
static void mt7531_matrix(struct mt7531_mmio *sw)
{
	struct dsa_switch *ds = &sw->ds;
	int p, q;

	lockdep_assert_held(&sw->lock);
	for (p = 0; p < ds->num_ports; p++) {
		void __iomem *psc = sw->base + MT7530_PSC_P(p);
		void __iomem *pcr = sw->base + MT7530_PCR_P(p);
		u32 mask = BIT(MT7530_CPU_PORT);
		bool learn;

		if (!dsa_is_user_port(ds, p))
			continue;
		learn = sw->bridge[p] && !sw->firewall && (sw->enabled & BIT(p));
		for (q = 0; learn && q < ds->num_ports; q++) {
			if (sw->bridge[q] != sw->bridge[p])
				continue;
			if (sw->filtered & BIT(q))
				learn = false;
			if (q != p && (sw->enabled & BIT(q)))
				mask |= BIT(q);
		}
		if (!learn)
			mask = BIT(MT7530_CPU_PORT);
		if (!(sw->enabled & BIT(p)))
			mask = 0;
		writel((readl(pcr) & ~PCR_MATRIX_MASK) | PCR_MATRIX(mask), pcr);
		writel((readl(psc) & ~SA_DIS) | (learn ? 0 : SA_DIS), psc);
	}
}

static int mt7531_policy(struct notifier_block *nb, unsigned long active, void *ptr)
{
	struct mt7531_mmio *sw = container_of(nb, struct mt7531_mmio, policy);

	mutex_lock(&sw->lock);
	sw->firewall = active;
	mt7531_matrix(sw);
	if (active)
		mt7531_flush(sw);
	mutex_unlock(&sw->lock);
	return NOTIFY_OK;
}

static int mt7531_enable(struct dsa_switch *ds, int port, struct phy_device *phy)
{
	struct mt7531_mmio *sw = ds->priv;

	mutex_lock(&sw->lock);
	sw->enabled |= BIT(port);
	mt7531_matrix(sw);
	mutex_unlock(&sw->lock);
	return 0;
}

static void mt7531_disable(struct dsa_switch *ds, int port)
{
	struct mt7531_mmio *sw = ds->priv;

	mutex_lock(&sw->lock);
	sw->enabled &= ~BIT(port);
	mt7531_matrix(sw);
	mutex_unlock(&sw->lock);
}

static int mt7531_join(struct dsa_switch *ds, int port, struct net_device *br)
{
	struct mt7531_mmio *sw = ds->priv;

	mutex_lock(&sw->lock);
	sw->bridge[port] = br;
	if (bridge_offload_vlan_enabled(br)) {
		sw->filtered |= BIT(port);
		dsa_to_port(ds, port)->vlan_filtering = true;
	}
	mt7531_matrix(sw);
	mutex_unlock(&sw->lock);
	return 0;
}

static void mt7531_leave(struct dsa_switch *ds, int port, struct net_device *br)
{
	struct mt7531_mmio *sw = ds->priv;

	mutex_lock(&sw->lock);
	sw->bridge[port] = NULL;
	dsa_to_port(ds, port)->vlan_filtering = false;
	sw->filtered &= ~BIT(port);
	mt7531_matrix(sw);
	mt7531_flush(sw);
	mutex_unlock(&sw->lock);
}

static int mt7531_vlan_filtering(struct dsa_switch *ds, int port, bool enable)
{
	struct mt7531_mmio *sw = ds->priv;

	mutex_lock(&sw->lock);
	/* DSA skips the reverse transition if the flag stays false on
	 * -EOPNOTSUPP. Remember the request even in software fallback.
	 */
	dsa_to_port(ds, port)->vlan_filtering = enable;
	if (enable)
		sw->filtered |= BIT(port);
	else
		sw->filtered &= ~BIT(port);
	mt7531_matrix(sw);
	if (enable)
		mt7531_flush(sw);
	mutex_unlock(&sw->lock);
	return enable ? -EOPNOTSUPP : 0;
}

static const struct dsa_switch_ops mt7531_ops = {
	.get_tag_protocol = mtk_get_tag_protocol,
	.setup = mt7531_setup,
	.port_bridge_join = mt7531_join,
	.port_bridge_leave = mt7531_leave,
	/* Missing VLAN table ops make DSA reject prepare/del with -EOPNOTSUPP. */
	.port_vlan_filtering = mt7531_vlan_filtering,
	.port_stp_state_set = mt7531_stp,
	.port_fast_age = mt7531_fast_age,
	.port_fdb_add = mt7531_fdb_add,
	.port_fdb_del = mt7531_fdb_del,
	.port_fdb_dump = mt7531_fdb_dump,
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

	mutex_init(&sw->lock);
	sw->policy.notifier_call = mt7531_policy;
	sw->ds.dev = dev;
	sw->ds.priv = sw;
	sw->ds.num_ports = MT7530_NUM_PORTS;
	sw->ds.ops = &mt7531_ops;
	ret = dsa_register_switch(&sw->ds);
	if (ret)
		goto unregister_bus;

	nf_bridge_offload_register(&sw->policy);
	/* Linux 5.6 requires an up master before any slave can open. */
	rtnl_lock();
	ret = dev_open(dsa_to_port(&sw->ds, MT7530_CPU_PORT)->master, NULL);
	rtnl_unlock();
	if (!ret)
		return 0;
	nf_bridge_offload_unregister(&sw->policy);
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
