// SPDX-License-Identifier: GPL-2.0-only

#include <linux/bitfield.h>
#include <linux/capability.h>
#include <linux/clk.h>
#include <linux/cpumask.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/firmware.h>
#include <linux/hash.h>
#include <linux/if_arp.h>
#include <linux/if_bridge.h>
#include <linux/if_vlan.h>
#include <linux/inet.h>
#include <linux/inetdevice.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/ip.h>
#include <linux/interrupt.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/jiffies.h>
#include <linux/mfd/syscon.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/ethtool.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_mdio.h>
#include <linux/of_net.h>
#include <linux/of_platform.h>
#include <linux/of_reserved_mem.h>
#include <linux/pcs/pcs-xpcs.h>
#include <linux/phy/phy.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/tcp.h>
#include <linux/rtnetlink.h>
#include <linux/sizes.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <linux/xxhash.h>

#include <net/dsa.h>
#include <net/dsa_zx279133_rtl8372n.h>
#include <net/page_pool/helpers.h>
#include <net/rtnetlink.h>

#include "zx279133.h"

static DEFINE_MUTEX(zx279133_sqm_list_lock);
static struct zx279133_eth *zx279133_sqm_primary_eth;

int zx279133_sqm_global_sync(bool enabled)
{
	struct zx279133_eth *eth;
	int ret = 0;

	mutex_lock(&zx279133_sqm_list_lock);
	eth = zx279133_sqm_primary_eth;
	if (eth) {
		mutex_lock(&eth->datapath_lock);
		if (eth->hardware_prepared)
			ret = zx279133_np_sqm_runtime_sync(eth, enabled);
		mutex_unlock(&eth->datapath_lock);
	}
	mutex_unlock(&zx279133_sqm_list_lock);
	return ret;
}

static void zx279133_sqm_primary_clear(void *data)
{
	struct zx279133_eth *eth = data;

	mutex_lock(&zx279133_sqm_list_lock);
	if (zx279133_sqm_primary_eth == eth)
		zx279133_sqm_primary_eth = NULL;
	mutex_unlock(&zx279133_sqm_list_lock);
}

static const char * const zx279133_clock_names[ZX279133_NUM_CLOCKS] = {
	"idm-aclk",
	"tm-aclk",
	"pclk",
	"smac-wclk",
	"woe1-wclk",
	"mac-wclk",
};

static const char * const zx279133_irq_names[ZX279133_NUM_IRQS] = {
	"nppt",
	"rx",
	"idm",
	"buffer-release",
	"local-test",
};

static void zx279133_probe_clocks_disable(void *data)
{
	struct zx279133_eth *eth = data;

	clk_bulk_disable_unprepare(ARRAY_SIZE(eth->clocks), eth->clocks);
}

static void zx279133_xpcs_destroy(void *data)
{
	xpcs_destroy(data);
}

static void zx279133_napi_del(void *data)
{
	netif_napi_del(data);
}

static void zx279133_rx_affinity_clear(void *data)
{
	struct zx279133_eth *eth = data;

	irq_update_affinity_hint(eth->irqs[1], NULL);
	irq_update_affinity_hint(eth->irqs[2], NULL);
	irq_update_affinity_hint(eth->irqs[3], NULL);
	irq_update_affinity_hint(eth->irqs[4], NULL);
}

static void zx279133_rx_page_pool_destroy(void *data)
{
	struct zx279133_eth *eth = data;

	WARN_ON(eth->rx_page_map_count);
	page_pool_destroy(eth->lan_rx_page_pool);
	page_pool_destroy(eth->rx_page_pool);
}

static void zx279133_xdp_rxq_unreg(void *data)
{
	struct zx279133_eth *eth = data;
	unsigned int i;

	if (xdp_rxq_info_is_reg(&eth->xsk_rxq))
		xdp_rxq_info_unreg(&eth->xsk_rxq);
	for (i = 0; i < ZX279133_CPU_RX_QUEUES; i++)
		if (xdp_rxq_info_is_reg(&eth->xdp_rxq[i]))
			xdp_rxq_info_unreg(&eth->xdp_rxq[i]);
}

static void zx279133_mdio_device_put(void *data)
{
	mdio_device_put(data);
}

static void zx279133_phylink_destroy(void *data)
{
	phylink_destroy(data);
}

static int zx279133_idm_cci_enable(struct zx279133_eth *eth)
{
	int ret;

	/*
	 * ZX279132 vendor plat_132.ko has no nppt_idm_cci_enable() and never
	 * writes 0x10e00078/0x10e0007c (CPU133-only IDM CCI syscon).
	 */
	if (eth->is_zx279132)
		return 0;

	ret = regmap_read(eth->idm_cci, 0, &eth->idm_cci_saved[0]);
	if (ret)
		return ret;

	ret = regmap_read(eth->idm_cci, 4, &eth->idm_cci_saved[1]);
	if (ret)
		return ret;

	ret = regmap_write(eth->idm_cci, 0, ZX279133_IDM_CCI_VALUE);
	if (ret)
		return ret;

	ret = regmap_write(eth->idm_cci, 4, ZX279133_IDM_CCI_VALUE);
	if (ret)
		regmap_write(eth->idm_cci, 0, eth->idm_cci_saved[0]);

	return ret;
}

static void zx279133_idm_cci_restore(struct zx279133_eth *eth)
{
	if (eth->is_zx279132)
		return;

	regmap_write(eth->idm_cci, 0, eth->idm_cci_saved[0]);
	regmap_write(eth->idm_cci, 4, eth->idm_cci_saved[1]);
}

int zx279133_hardware_prepare(struct zx279133_eth *eth)
{
	int ret;

	/* Do not reuse hardware after an incomplete flow/host invalidation. */
	if (zx279133_flow_offload_active(eth))
		return dev_err_probe(eth->dev, -EBUSY,
				     "uncleared flow resources require hardware recovery\n");
	if (zx279133_qos_uncertain(eth))
		return dev_err_probe(eth->dev, -EUCLEAN,
				     "unverified SSCH restoration requires recovery\n");

	ret = zx279133_idm_cci_enable(eth);
	if (ret)
		return ret;

	ret = clk_bulk_prepare_enable(ARRAY_SIZE(eth->clocks), eth->clocks);
	if (ret)
		goto err_cci_restore;

	ret = zx279133_tm_prepare(eth);
	if (ret)
		goto err_clk_disable;
	ret = zx279133_np_prepare(eth);
	if (ret)
		goto err_tm_restore;
	if (zx279133_qos_enabled()) {
		ret = zx279133_qos_resume(eth);
		if (ret)
			goto err_route_off;
	}
	ret = zx279133_vlan_runtime_prepare(eth);
	if (ret)
		goto err_route_off;
	ret = zx279133_vlan_config_replay(eth);
	if (ret)
		goto err_route_off;
	/* Admit configured VLANs before reopening the packet path. */
	zx279133_route_set(eth, true);
	zx279133_xmac_set_enabled(eth, false);

	/* A failed stop may leave the generic PHY power reference held. Retry
	 * the power-off before programming a new mode so the provider callback
	 * cannot be skipped by the following power-on.
	 */
	if (eth->serdes_powered) {
		ret = phy_power_off(eth->serdes);
		if (ret)
			goto err_route_off;
		eth->serdes_powered = false;
	}

	ret = phy_set_mode_ext(eth->serdes, PHY_MODE_ETHERNET,
			       eth->host_interface);
	if (ret)
		goto err_route_off;

	ret = phy_power_on(eth->serdes);
	if (ret)
		goto err_route_off;
	eth->serdes_powered = true;
	eth->serdes_interface = eth->host_interface;
	eth->serdes_rearm_needed = false;
	usleep_range(2000, 2500);
	eth->hardware_prepared = true;
	zx279133_wifi_hw_reprogram_locked(eth);
	if (eth->multi_port_mode) {
		int p;
		u32 val;

		mutex_lock(&eth->xmac_lock);
		val = readl(eth->base + ZX279133_GEPHY_REFCLK_REG);
		writel(val | ZX279133_GEPHY_REFCLK_25M,
		       eth->base + ZX279133_GEPHY_REFCLK_REG);
		for (p = 0; p < ARRAY_SIZE(eth->phys_ports); p++) {
			u8 mac_idx = eth->phys_ports[p].mac_index;

			if (!READ_ONCE(eth->phys_ports[p].ndev))
				continue;
			if (eth->phys_ports[p].link_up)
				zx279133_smac_link_up(eth, mac_idx,
						      eth->phys_ports[p].speed,
						      eth->phys_ports[p].duplex);
			else
				zx279133_smac_init(eth, mac_idx);
		}
		mutex_unlock(&eth->xmac_lock);
	}
	zx279133_xmac_stats_start(eth);
	zx279133_ptp_start(eth);
	ret = zx279133_usb_on_hw_prepare_locked(eth);
	if (ret)
		dev_warn(eth->dev, "USB SMAC0 resume failed: %d\n", ret);
	if (eth->multi_port_mode)
		zx279133_wan_port_schedule_sync(eth);

	return 0;

err_route_off:
	zx279133_qos_stop(eth);
	zx279133_route_set(eth, false);
	zx279133_np_restore(eth);
err_tm_restore:
	zx279133_tm_restore(eth);
err_clk_disable:
	clk_bulk_disable_unprepare(ARRAY_SIZE(eth->clocks), eth->clocks);
err_cci_restore:
	zx279133_idm_cci_restore(eth);
	return ret;
}

void zx279133_hardware_unprepare(struct zx279133_eth *eth)
{
	int ret;

	if (!eth->hardware_prepared)
		return;

	zx279133_xmac_stats_stop(eth);
	zx279133_ptp_stop(eth);
	zx279133_xmac_set_enabled(eth, false);
	zx279133_flow_offload_flush(eth);
	zx279133_usb_on_hw_unprepare_locked(eth);
	if (READ_ONCE(eth->ppu_sqm_ext_active))
		(void)zx279133_ppu_sqm_hooks_set(eth, false);
	zx279133_qos_stop(eth);
	if (eth->xpcs_runtime_held)
		zx279133_xpcs_set_bypass(eth, false);
	ret = phy_power_off(eth->serdes);
	if (ret) {
		dev_err(eth->dev, "failed to power off SerDes: %d\n", ret);
	} else {
		eth->serdes_powered = false;
		eth->serdes_interface = PHY_INTERFACE_MODE_NA;
		eth->serdes_rearm_needed = false;
	}
	zx279133_wifi_hw_quiesce_locked(eth);
	zx279133_route_set(eth, false);
	zx279133_np_restore(eth);
	zx279133_tm_restore(eth);
	clk_bulk_disable_unprepare(ARRAY_SIZE(eth->clocks), eth->clocks);
	zx279133_idm_cci_restore(eth);
	eth->hardware_prepared = false;
}

static void zx279133_wan_port_work_fn(struct work_struct *work)
{
	struct zx279133_eth *eth = container_of(work, struct zx279133_eth,
						wan_port_work);

	if (eth->flow_offload) {
		zx279133_nppt_wan_port_sync(eth);
		return;
	}
	mutex_lock(&eth->datapath_lock);
	if (eth->multi_port_mode && eth->hardware_prepared) {
		u8 target = zx279133_multi_active_wan_port(eth);

		if (target != READ_ONCE(eth->active_global_wan_port)) {
			if (!zx279133_flow_offload_reset(eth) &&
			    !zx279133_multi_sync_port_modes(eth, target))
				zx279133_np_set_global_wan_port(eth, target);
		}
		zx279133_program_spa_uc_macs(eth);
	}
	mutex_unlock(&eth->datapath_lock);
}

void zx279133_wan_port_schedule_sync(struct zx279133_eth *eth)
{
	if (eth && eth->multi_port_mode)
		schedule_work(&eth->wan_port_work);
}
EXPORT_SYMBOL_GPL(zx279133_wan_port_schedule_sync);

static void zx279133_rx_mode_work_cancel(void *data)
{
	struct zx279133_eth *eth = data;

	cancel_work_sync(&eth->rx_mode_work);
}

static void zx279133_xmac_stats_work_cancel(void *data)
{
	struct zx279133_eth *eth = data;

	cancel_delayed_work_sync(&eth->xmac_stats_work);
}

static void zx279133_idm_works_cancel(void *data)
{
	struct zx279133_eth *eth = data;

	cancel_delayed_work_sync(&eth->tx_reclaim_work);
	cancel_delayed_work_sync(&eth->rx_refill_work);
}

static struct zx279133_eth *zx279133_eth_from_dev(struct device *dev)
{
	struct zx279133_lan_service *service = dev_get_drvdata(dev);

	return service ? container_of(service, struct zx279133_eth,
				      lan_service) : NULL;
}

static bool zx279133_netdev_is_owned_port_or_bridge(const struct zx279133_eth *eth,
						    struct net_device *dev)
{
	struct net_device *base = dev;
	unsigned int i, depth;

	if (!eth || !dev)
		return false;
	if (netif_is_bridge_master(dev))
		return true;
	for (depth = 0; base && is_vlan_dev(base) && depth < 4; depth++)
		base = vlan_dev_real_dev(base);
	if (!base)
		return false;
	if (netif_is_bridge_master(base))
		return true;
	if (base == eth->ndev || base == eth->lan_ndev ||
	    base == rcu_access_pointer(eth->companion_lan_ndev) ||
	    base == READ_ONCE(eth->pon_ndev) ||
	    zx279133_usb_dev_owned(eth, base))
		return true;
	for (i = 0; i < ARRAY_SIZE(eth->phys_ports); i++) {
		if (READ_ONCE(eth->phys_ports[i].ndev) == base)
			return true;
	}
	if (zx279133_wifi_dev_owned(eth, base))
		return true;
#if IS_REACHABLE(CONFIG_NET_DSA)
	if (!eth->multi_port_mode && eth->lan_ndev) {
		struct dsa_port *dp = dsa_port_from_netdev(base);

		if (!IS_ERR(dp) && dsa_port_to_conduit(dp) == eth->lan_ndev)
			return true;
	}
#endif
	return false;
}

static int zx279133_port_event(struct notifier_block *nb, unsigned long event,
			       void *ptr)
{
	struct zx279133_eth *eth = container_of(nb, struct zx279133_eth, port_nb);
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;

	switch (event) {
	case NETDEV_UP:
	case NETDEV_DOWN:
	case NETDEV_CHANGE:
	case NETDEV_CHANGEADDR:
	case NETDEV_CHANGEUPPER:
	case NETDEV_UNREGISTER:
		if (event == NETDEV_CHANGEUPPER ||
		    zx279133_netdev_is_owned_port_or_bridge(eth, dev))
			zx279133_wan_port_schedule_sync(eth);
		break;
	}
	return NOTIFY_DONE;
}

static void zx279133_port_cleanup(void *data)
{
	struct zx279133_eth *eth = data;

	unregister_netdevice_notifier(&eth->port_nb);
	cancel_work_sync(&eth->wan_port_work);
}

static ssize_t npu_esp_rss_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct zx279133_eth *eth = zx279133_eth_from_dev(dev);

	if (!eth)
		return -ENODEV;

	return sysfs_emit(buf,
			  "enabled=%u active=%u ipv6=%u zfp_esp_pc=%u..%u zfp_tnl_4in6=%u zfp_tnl_rss=%u ppu_pc=%u..%u rx_esp_hash_packets=%lld\n",
			  !eth->is_zx279132 && zx279133_np_esp_rss_enabled(),
			  READ_ONCE(eth->rx_hash_esp_active),
			  READ_ONCE(eth->rx_hash_ipv6_active),
			  ZFP_ESP_PC, ZFP_ESP_PC + ZFP_ESP_WORDS - 1U,
			  READ_ONCE(eth->zfp_tnl_4in6_active) ? 1U : 0U,
			  READ_ONCE(eth->zfp_tnl_rss_active) ? 1U : 0U,
			  ZFP_ESP_PC, ZFP_ESP_PC + ZFP_ESP_WORDS - 1U,
			  (long long)atomic64_read(&eth->rx_esp_hash_packets));
}
static DEVICE_ATTR_RO(npu_esp_rss);

static struct attribute *zx279133_accel_attrs[] = {
	&dev_attr_npu_esp_rss.attr,
	NULL,
};

static const struct attribute_group zx279133_accel_group = {
	.attrs = zx279133_accel_attrs,
};

/* The SPI companion owns both PCS blocks. The port PHY is owned by
 * phylib and must only be attached after the 2500BASE-X PCS is running.
 */
static int zx279133_link_companion(struct device *dev)
{
	struct device_node *port __free(device_node) =
		of_parse_phandle(dev->of_node, "zte,companion-lan", 0);
	struct device_node *ports __free(device_node) = of_get_parent(port);
	struct device_node *sw __free(device_node) = of_get_parent(ports);
	struct device *supplier __free(put_device) = NULL;
	struct device_node *phy_np __free(device_node) = NULL;
	struct phy_device *phydev;
	bool ready;

	if (!port)
		return 0;
	if (!of_device_is_available(port) || !of_device_is_available(sw))
		return -ENODEV;
	supplier = bus_find_device_by_of_node(&spi_bus_type, sw);
	if (!supplier)
		return -EPROBE_DEFER;
	if (!device_link_add(dev, supplier, DL_FLAG_AUTOREMOVE_CONSUMER))
		return -EINVAL;
	if (!device_is_bound(supplier))
		return -EPROBE_DEFER;

	/* Wait for the C45 driver before registering any child devices. */
	phy_np = of_parse_phandle(port, "phy-handle", 0);
	if (!of_device_is_available(phy_np))
		return -ENODEV;
	phydev = of_phy_find_device(phy_np);
	if (!phydev)
		return -EPROBE_DEFER;
	ready = device_is_bound(&phydev->mdio.dev);
	put_device(&phydev->mdio.dev);
	return ready ? 0 : -EPROBE_DEFER;
}

static int zx279133_init_address(struct zx279133_eth *eth)
{
	struct device *dev = eth->dev;
	u8 addr[ETH_ALEN];
	int ret;

	ret = of_get_mac_address(dev->of_node, addr);
	if (ret == -EPROBE_DEFER)
		return ret;
	if (ret && of_property_match_string(dev->of_node, "nvmem-cell-names",
					     "mac-seed") >= 0) {
		struct nvmem_cell *cell;
		void *seed;
		size_t len;

		cell = nvmem_cell_get(dev, "mac-seed");
		if (IS_ERR(cell))
			return PTR_ERR(cell);
		seed = nvmem_cell_read(cell, &len);
		nvmem_cell_put(cell);
		if (IS_ERR(seed))
			return PTR_ERR(seed);
		u64_to_ether_addr(xxh64(seed, len, 0x279133), addr);
		kfree_sensitive(seed);
		addr[0] = (addr[0] & 0xfe) | 0x02;
	} else if (ret) {
		eth_random_addr(addr);
	}

	/* Keep the base address on the physical WAN. Give the internal
	 * conduit its own local address outside the SMAC and PON range.
	 */
	ether_addr_copy(eth->base_mac, addr);
	if (of_property_present(dev->of_node, "zte,companion-lan")) {
		addr[0] |= 0x02;
		addr[5] ^= 0x80;
	}
	eth_hw_addr_set(eth->ndev, addr);
	return 0;
}

static int zx279133_eth_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct net_device *ndev;
	struct zx279133_eth *eth;
	struct device_node *pcs_np;
	struct device_node *bmu_np;
	struct device_node *se_hash_np;
	struct device_node *idm_np;
	struct reserved_mem *bmu_rmem;
	struct reserved_mem *se_hash_rmem;
	struct reserved_mem *idm_rmem;
	unsigned int i;
	int ret;

	ret = zx279133_link_companion(dev);
	if (ret)
		return dev_err_probe(dev, ret, "waiting for companion PCS\n");

	ndev = devm_alloc_etherdev_mqs(dev, sizeof(*eth),
				       ZX279133_CPU_TX_QUEUES, ZX279133_CPU_RX_QUEUES);
	if (!ndev)
		return -ENOMEM;

	SET_NETDEV_DEV(ndev, dev);
	ndev->dev.of_node = dev->of_node;
	{
		const char *nppt_label = NULL;

		if (dev->of_node &&
		    !of_property_read_string(dev->of_node, "label", &nppt_label) &&
		    nppt_label && nppt_label[0] && dev_valid_name(nppt_label) &&
		    !strchr(nppt_label, '%'))
			strscpy(ndev->name, nppt_label, IFNAMSIZ);
	}
	/* Normal completion is interrupt/NAPI driven; one second keeps a lost
	 * completion interrupt below common protocol retry timeouts.
	 */
	ndev->watchdog_timeo = HZ;
	eth = netdev_priv(ndev);
	eth->dev = dev;
	eth->ndev = ndev;
	eth->is_zx279132 = of_device_is_compatible(dev->of_node,
						    "zte,zx279132-nppt");
	eth->active_global_wan_port = ZX279133_WAN_PORT_NONE;
	eth->pon_mode = 7;
	{
		struct device_node *pon_np =
			of_get_child_by_name(dev->of_node, "pon");

		eth->has_pon_port = pon_np && of_device_is_available(pon_np);
		of_node_put(pon_np);
	}

	{
		struct device_node *ge_np =
			of_get_child_by_name(dev->of_node, "ge-ports");

		if (!ge_np)
			ge_np = of_get_child_by_name(dev->of_node,
						     "sg351-ge-ports");
		if (ge_np ||
		    of_property_read_bool(dev->of_node, "zte,direct-multi-port")) {
			u32 prop_val;

			of_node_put(ge_np);
			eth->multi_port_mode = true;
			eth->primary_xmac_index = 0;
			eth->primary_hw_port = 5;
			if (!of_property_read_u32(dev->of_node,
						  "zte,primary-xmac", &prop_val))
				eth->primary_xmac_index = prop_val;
			if (!of_property_read_u32(dev->of_node,
						  "zte,primary-hw-port", &prop_val))
				eth->primary_hw_port = prop_val;
		} else {
			eth->primary_xmac_index = 1;
			eth->primary_hw_port = 6;
		}
	}
	{
		const char *woe_compat = eth->is_zx279132 ?
					 "zte,zx279132-woe" : "zte,zx279133-woe";
		const char *pcie_compat = eth->is_zx279132 ?
					  "zte,zx279132-pcie" : "zte,zx279133-pcie";
		struct device_node *woe_np =
			of_find_compatible_node(NULL, NULL, woe_compat);
		struct device_node *pcie_np;
		bool pcie_avail = false;

		for_each_compatible_node(pcie_np, NULL, pcie_compat) {
			if (of_device_is_available(pcie_np)) {
				pcie_avail = true;
				of_node_put(pcie_np);
				break;
			}
		}
		eth->has_hw_woe = woe_np && of_device_is_available(woe_np) &&
				  pcie_avail;
		of_node_put(woe_np);
	}
	eth->woe_ext_desc_32b = eth->has_hw_woe && !eth->is_zx279132 &&
		of_property_read_bool(dev->of_node, "zte,woe-ext-desc-32b");
	eth->zx201_tagging = !eth->is_zx279132 && eth->multi_port_mode &&
		eth->primary_hw_port == 5 &&
		of_property_read_bool(dev->of_node, "zte,companion-port");
	eth->companion_miniolt = eth->zx201_tagging &&
		of_property_read_bool(dev->of_node, "zte,companion-miniolt");
	for (i = 0; i < ARRAY_SIZE(eth->phys_ports); i++)
		zx279133_netdev_stats_init(&eth->phys_ports[i].stats);
	zx279133_netdev_stats_init(&eth->pon_stats);

	dev_info(dev, "NPU probe: begin\n");
	ndev->tstats = devm_netdev_alloc_pcpu_stats(dev,
						    struct pcpu_sw_netstats);
	if (!ndev->tstats)
		return -ENOMEM;
	zx279133_netdev_stats_init(&eth->stats);
	spin_lock_init(&eth->xmac_stats_lock);
	INIT_DELAYED_WORK(&eth->xmac_stats_work, zx279133_xmac_stats_work);
	atomic64_set(&eth->rx_irq_count, 0);
	atomic64_set(&eth->idm_local_irq_count, 0);
	atomic64_set(&eth->rx_refill_retry_work_runs, 0);
	atomic64_set(&eth->rx_esp_hash_packets, 0);
	u64_stats_init(&eth->rx_stats[0].syncp);
	u64_stats_init(&eth->rx_stats[1].syncp);
	spin_lock_init(&eth->rx_buffer_lock);
	atomic_set(&eth->rx_poll_active, 0);
	spin_lock_init(&eth->tx_lock);
	spin_lock_init(&eth->irq_lock);
	spin_lock_init(&eth->ptp_lock);
	mutex_init(&eth->ptp_cmd_lock);
	INIT_DELAYED_WORK(&eth->tx_reclaim_work,
			  zx279133_idm_tx_reclaim_work);
	INIT_DELAYED_WORK(&eth->rx_refill_work,
			  zx279133_idm_rx_refill_work);
	INIT_WORK(&eth->rx_mode_work, zx279133_rx_mode_work);
	INIT_WORK(&eth->wan_port_work, zx279133_wan_port_work_fn);
	seqcount_init(&eth->l2br_seq);
	mutex_init(&eth->xmac_lock);
	mutex_init(&eth->datapath_lock);
	mutex_init(&eth->np_ind_lock);
	spin_lock_init(&eth->gate_lock);
	mutex_init(&eth->wanid_lock);
	for (i = 0; i < ARRAY_SIZE(eth->clocks); i++)
		eth->clocks[i].id = zx279133_clock_names[i];

	ret = devm_clk_bulk_get(dev, ARRAY_SIZE(eth->clocks), eth->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get clocks\n");

	/*
	 * Module probes run after clk_disable_unused(). XPCS identification
	 * accesses the hardware before the first netdev open, so take a probe
	 * reference instead of relying on clocks left enabled by firmware.
	 * Register this before dependent resources so failed probes tear them
	 * down with the bus clocks still enabled.
	 */
	ret = clk_bulk_prepare_enable(ARRAY_SIZE(eth->clocks), eth->clocks);
	if (ret)
		return dev_err_probe(dev, ret, "failed to enable probe clocks\n");
	ret = devm_add_action_or_reset(dev, zx279133_probe_clocks_disable, eth);
	if (ret)
		return ret;

	for (i = 0; i < ZX279133_CPU_TX_QUEUES; i++) {
		eth->tx[i].slots = devm_kcalloc(dev, ZX279133_IDM_TX_DEPTH,
						sizeof(*eth->tx[i].slots),
					      GFP_KERNEL);
		if (!eth->tx[i].slots)
			return -ENOMEM;
	}

	eth->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(eth->base))
		return PTR_ERR(eth->base);
	eth->pps_base = devm_platform_ioremap_resource_byname(pdev, "pps");
	if (IS_ERR(eth->pps_base))
		return PTR_ERR(eth->pps_base);

	bmu_np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!bmu_np)
		return dev_err_probe(dev, -EINVAL,
				     "missing BMU reserved memory\n");
	bmu_rmem = of_reserved_mem_lookup(bmu_np);
	of_node_put(bmu_np);
	if (!bmu_rmem)
		return dev_err_probe(dev, -EINVAL,
				     "invalid BMU reserved memory\n");
	if (bmu_rmem->size < ZX279133_BMU_REQUIRED_SIZE)
		return dev_err_probe(dev, -EINVAL,
				     "BMU reserved memory is too small\n");
	{
		phys_addr_t bmu_used_size;

		if (bmu_rmem->size >= ZX279133_BMU_ONU_REQUIRED_SIZE) {
			eth->bmu_normal_count = ZX279133_BMU_ONU_NORMAL_COUNT;
			bmu_used_size = ZX279133_BMU_ONU_REQUIRED_SIZE;
		} else {
			eth->bmu_normal_count = ZX279133_BMU_NORMAL_COUNT;
			bmu_used_size = ZX279133_BMU_REQUIRED_SIZE;
		}
		if (bmu_rmem->base > U32_MAX ||
		    bmu_used_size - 1 > U32_MAX - bmu_rmem->base)
			return dev_err_probe(dev, -ERANGE,
					     "BMU reserved memory exceeds 32-bit DMA range\n");
		eth->bmu_base = bmu_rmem->base;
		eth->bmu_size = bmu_rmem->size;
		eth->bmu_mem = devm_ioremap_wc(dev, eth->bmu_base,
					       bmu_used_size);
		if (!eth->bmu_mem)
			return dev_err_probe(dev, -ENOMEM,
					     "failed to map BMU reserved memory\n");
		dev_info(dev, "BMU normal buffers: %u (reserved %pa bytes)\n",
			 eth->bmu_normal_count, &eth->bmu_size);
	}

	se_hash_np = of_parse_phandle(dev->of_node, "memory-region", 1);
	if (!se_hash_np)
		return dev_err_probe(dev, -EINVAL,
				     "missing SE hash reserved memory\n");
	se_hash_rmem = of_reserved_mem_lookup(se_hash_np);
	of_node_put(se_hash_np);
	if (!se_hash_rmem)
		return dev_err_probe(dev, -EINVAL,
				     "invalid SE hash reserved memory\n");
	if (se_hash_rmem->size < ZX279133_SE_HASH_REQUIRED_SIZE)
		return dev_err_probe(dev, -EINVAL,
				     "SE hash reserved memory is too small\n");
	if (!IS_ALIGNED(se_hash_rmem->base, SZ_4K) ||
	    upper_32_bits((se_hash_rmem->base +
			   ZX279133_SE_HASH_REQUIRED_SIZE - 1) >> 12))
		return dev_err_probe(dev, -ERANGE,
				     "SE hash reserved memory is not representable\n");
	eth->se_hash_base = se_hash_rmem->base;
	eth->se_hash_size = se_hash_rmem->size;
	eth->se_hash_mem = devm_ioremap_wc(dev, eth->se_hash_base,
					   ZX279133_SE_HASH_REQUIRED_SIZE);
	if (!eth->se_hash_mem)
		return dev_err_probe(dev, -ENOMEM,
				     "failed to map SE hash reserved memory\n");

	idm_np = of_parse_phandle(dev->of_node, "memory-region", 2);
	if (!idm_np)
		return dev_err_probe(dev, -EINVAL,
				     "missing IDM reserved memory\n");
	idm_rmem = of_reserved_mem_lookup(idm_np);
	of_node_put(idm_np);
	if (!idm_rmem)
		return dev_err_probe(dev, -EINVAL,
				     "invalid IDM reserved memory\n");
	eth->idm_base = idm_rmem->base;
	eth->idm_size = idm_rmem->size;
	if (eth->idm_size < ZX279133_IDM_REQUIRED_SIZE)
		return dev_err_probe(dev, -EINVAL,
				     "IDM reserved memory is too small\n");
	if (eth->idm_base > U32_MAX ||
	    eth->idm_size - 1 > U32_MAX - eth->idm_base)
		return dev_err_probe(dev, -ERANGE,
				     "IDM reserved memory exceeds 32-bit DMA range\n");
	eth->idm_mem = devm_ioremap_wc(dev, eth->idm_base, eth->idm_size);
	if (!eth->idm_mem)
		return dev_err_probe(dev, -ENOMEM,
				     "failed to map IDM reserved memory\n");
	dev_info(dev, "NPU probe: MMIO and reserved-memory resources mapped\n");
	{
		struct device_node *seddr_np;
		struct reserved_mem *seddr_rmem;
		int seddr_idx;

		seddr_idx = of_property_match_string(dev->of_node,
						     "memory-region-names",
						     "se-ddr");
		if (seddr_idx < 0)
			seddr_idx = 3;
		seddr_np = of_parse_phandle(dev->of_node, "memory-region",
					    seddr_idx);
		if (seddr_np) {
			seddr_rmem = of_reserved_mem_lookup(seddr_np);
			of_node_put(seddr_np);
			if (!seddr_rmem ||
			    seddr_rmem->size < ZTE_SEDDR_REQUIRED_SIZE ||
			    !IS_ALIGNED(seddr_rmem->base, SZ_4K) ||
			    !IS_ALIGNED(seddr_rmem->size, SZ_4K) ||
			    seddr_rmem->base > U32_MAX ||
			    ZTE_SEDDR_REQUIRED_SIZE - 1 > U32_MAX - seddr_rmem->base) {
				dev_warn(dev, "ignoring invalid se-ddr region; using 0-extra-RAM SRAM SQM\n");
			} else {
				eth->se_ddr_base = seddr_rmem->base;
				eth->se_ddr_size = ZTE_SEDDR_REQUIRED_SIZE;
				eth->se_ddr_mem = devm_ioremap_wc(dev, eth->se_ddr_base,
								  eth->se_ddr_size);
				if (!eth->se_ddr_mem) {
					eth->se_ddr_base = 0;
					eth->se_ddr_size = 0;
					dev_warn(dev, "se-ddr ioremap_wc failed; using 0-extra-RAM SRAM SQM\n");
				} else {
					ret = zx279133_seddr_init_once(eth);
					if (ret)
						return ret;
					dev_info(dev, "SE-DDR 32 MiB accelerator mapped at %pa\n",
						 &eth->se_ddr_base);
				}
			}
		} else {
			dev_info(dev, "no se-ddr memory-region in DTB; running in 0-extra-RAM SRAM SQM mode\n");
		}
	}
	eth->pon_route = syscon_regmap_lookup_by_phandle(dev->of_node,
							 "zte,pon-route");
	if (IS_ERR(eth->pon_route))
		return dev_err_probe(dev, PTR_ERR(eth->pon_route),
				     "failed to get PON route syscon\n");

	eth->idm_cci = syscon_regmap_lookup_by_phandle(dev->of_node,
						       "zte,idm-cci");
	if (IS_ERR(eth->idm_cci))
		return dev_err_probe(dev, PTR_ERR(eth->idm_cci),
				     "failed to get IDM CCI syscon\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "32-bit DMA is unavailable\n");
	{
		size_t rx_descs_size = sizeof(*eth->rx_descs) *
			ZX279133_IDM_RX_QUEUES * ZX279133_IDM_RX_RING_SIZE;
		size_t rx_normal_bp_size = ZX279133_IDM_FREE_RING_SIZE;
		size_t tx_descs_size = sizeof(*eth->tx_descs) *
			ZX279133_IDM_TX_QUEUES * ZX279133_IDM_TX_DEPTH;
		size_t omci_tx_size = ZX279133_OMCI_TX_SLOTS *
			ZX279133_OMCI_TX_BUF_SIZE;

		eth->rx_descs = dmam_alloc_coherent(dev, rx_descs_size,
						    &eth->rx_descs_dma,
						 GFP_KERNEL);
		if (!eth->rx_descs)
			return -ENOMEM;
		if (upper_32_bits(eth->rx_descs_dma + rx_descs_size - 1))
			return dev_err_probe(dev, -ERANGE,
					     "RX coherent descriptor rings are above 4GiB\n");

		eth->rx_normal_bp = dmam_alloc_coherent(dev, rx_normal_bp_size,
							&eth->rx_normal_bp_dma,
						      GFP_KERNEL);
		if (!eth->rx_normal_bp)
			return -ENOMEM;
		if (upper_32_bits(eth->rx_normal_bp_dma +
				  rx_normal_bp_size - 1))
			return dev_err_probe(dev, -ERANGE,
					     "RX coherent free ring is above 4GiB\n");

		eth->tx_descs = dmam_alloc_coherent(dev, tx_descs_size,
						    &eth->tx_descs_dma,
						 GFP_KERNEL);
		if (!eth->tx_descs)
			return -ENOMEM;
		if (upper_32_bits(eth->tx_descs_dma + tx_descs_size - 1))
			return dev_err_probe(dev, -ERANGE,
					     "TX coherent descriptor ring is above 4GiB\n");

		if (eth->has_pon_port) {
			eth->omci_tx_buf = dmam_alloc_coherent(dev,
							       omci_tx_size,
							       &eth->omci_tx_dma,
							       GFP_KERNEL);
			if (!eth->omci_tx_buf)
				return -ENOMEM;
			if (upper_32_bits(eth->omci_tx_dma + omci_tx_size - 1))
				return dev_err_probe(dev, -ERANGE,
						     "OMCI coherent TX buffer is above 4GiB\n");
		}
	}
	for (i = 0; i < ARRAY_SIZE(eth->irqs); i++) {
		eth->irqs[i] = platform_get_irq_byname(pdev, zx279133_irq_names[i]);
		if (eth->irqs[i] < 0)
			return dev_err_probe(dev, eth->irqs[i],
					     "failed to get %s IRQ\n",
					     zx279133_irq_names[i]);
	}

	eth->serdes = devm_phy_get(dev, "serdes");
	if (IS_ERR(eth->serdes))
		return dev_err_probe(dev, PTR_ERR(eth->serdes),
				     "failed to get SerDes PHY\n");

	pcs_np = of_parse_phandle(dev->of_node, "pcs-handle", 0);
	if (!pcs_np)
		return dev_err_probe(dev, -ENODEV, "PCS phandle is missing\n");

	eth->xpcs_mdiodev = fwnode_mdio_find_device(of_fwnode_handle(pcs_np));
	if (!eth->xpcs_mdiodev) {
		of_node_put(pcs_np);
		return dev_err_probe(dev, -EPROBE_DEFER,
				     "XPCS MDIO device is unavailable\n");
	}

	ret = devm_add_action_or_reset(dev, zx279133_mdio_device_put,
				       eth->xpcs_mdiodev);
	if (ret) {
		of_node_put(pcs_np);
		return ret;
	}

	eth->xpcs = xpcs_create_fwnode(of_fwnode_handle(pcs_np));
	of_node_put(pcs_np);
	if (IS_ERR(eth->xpcs))
		return dev_err_probe(dev, PTR_ERR(eth->xpcs),
				     "failed to create XPCS handle\n");

	ret = devm_add_action_or_reset(dev, zx279133_xpcs_destroy, eth->xpcs);
	if (ret)
		return ret;

	ret = device_get_phy_mode(dev);
	if (ret < 0)
		return dev_err_probe(dev, ret,
				     "failed to get initial PHY interface mode\n");
	eth->host_interface = ret;

	eth->phylink_config.dev = &ndev->dev;
	eth->phylink_config.type = PHYLINK_NETDEV;
	/*
	 * The factory XMAC1 path leaves 802.3x pause disabled. Advertising it
	 * enables RX_FLOW, which throttles WAN transmit under forwarding load.
	 */
	eth->phylink_config.mac_capabilities =
		MAC_2500FD | MAC_1000FD |
		MAC_100 | MAC_10;
	if (eth->host_interface == PHY_INTERFACE_MODE_10GBASER) {
		eth->phylink_config.mac_capabilities |= MAC_10000FD;
		__set_bit(PHY_INTERFACE_MODE_10GBASER,
			  eth->phylink_config.supported_interfaces);
	}
	__set_bit(PHY_INTERFACE_MODE_2500BASEX,
		  eth->phylink_config.supported_interfaces);
	__set_bit(PHY_INTERFACE_MODE_SGMII,
		  eth->phylink_config.supported_interfaces);
	__set_bit(PHY_INTERFACE_MODE_2500BASEX,
		  eth->phylink_config.lpi_interfaces);
	__set_bit(PHY_INTERFACE_MODE_SGMII,
		  eth->phylink_config.lpi_interfaces);
	eth->phylink_config.lpi_capabilities =
		MAC_2500FD | MAC_1000FD | MAC_100FD;
	eth->phylink_config.lpi_timer_default = 1000;
	xpcs_config_eee_mult_fact(eth->xpcs, 1);

	eth->phylink = phylink_create(&eth->phylink_config, dev_fwnode(dev),
				      eth->host_interface,
				      &zx279133_phylink_ops);
	if (IS_ERR(eth->phylink))
		return dev_err_probe(dev, PTR_ERR(eth->phylink),
				     "failed to create phylink\n");

	ret = devm_add_action_or_reset(dev, zx279133_phylink_destroy,
				       eth->phylink);
	if (ret)
		return ret;
	ret = zx279133_flow_offload_init(eth);
	if (ret)
		return ret;
	eth->lan_service.ops = &zx279133_lan_service_ops;
	platform_set_drvdata(pdev, &eth->lan_service);
	for (i = 0; zx279133_qos_groups[i]; i++) {
		ret = devm_device_add_group(dev, zx279133_qos_groups[i]);
		if (ret)
			return ret;
	}
	ret = devm_device_add_group(dev, &zx279133_accel_group);
	if (ret)
		return ret;
	eth->port_nb.notifier_call = zx279133_port_event;
	ret = register_netdevice_notifier(&eth->port_nb);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, zx279133_port_cleanup, eth);
	if (ret)
		return ret;
	mutex_lock(&zx279133_sqm_list_lock);
	zx279133_sqm_primary_eth = eth;
	mutex_unlock(&zx279133_sqm_list_lock);
	ret = devm_add_action_or_reset(dev, zx279133_sqm_primary_clear, eth);
	if (ret)
		return ret;
	dev_info(dev, "NPU probe: shared NP resource manager ready\n");
	ret = zx279133_wanid_debugfs_init(eth);
	if (ret)
		return ret;
	ret = zx279133_qca_woe_init(eth);
	if (ret)
		return ret;
	ret = zx279133_wifi_init(eth);
	if (ret)
		return ret;
	ret = zx279133_ptp_init(eth);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register PHC\n");

	ndev->netdev_ops = &zx279133_netdev_ops;
	ndev->ethtool_ops = &zx279133_ethtool_ops;
	ndev->priv_flags |= IFF_LIVE_ADDR_CHANGE;
	if (zx279133_tx_hw_csum && !eth->is_zx279132) {
		/* IDM checksum generation is IPv4/TCP-only and absent on ZX279132. */
		ndev->hw_features |= NETIF_F_HW_CSUM;
		ndev->features |= NETIF_F_HW_CSUM;
		ndev->vlan_features |= NETIF_F_HW_CSUM;
	}
	ndev->hw_features |= NETIF_F_HW_TC;
	ndev->features |= NETIF_F_HW_TC;
	/* SDT0 admission must exist before the first tagged WAN/LAN packet. */
	if (eth->multi_port_mode && eth->has_pon_port)
		set_bit(zx279133_pon_hw_port(eth), &eth->configured_wan_ports);
	if (eth->zx201_tagging && IS_ENABLED(CONFIG_ROUTEROS_COMPAT))
		set_bit(eth->primary_hw_port, &eth->configured_wan_ports);
	ndev->hw_features |= NETIF_F_HW_VLAN_CTAG_FILTER;
	ndev->features |= NETIF_F_HW_VLAN_CTAG_FILTER;
	if (!eth->is_zx279132) {
		/* XMAC1 RX_IPC is disabled on ZX279132; do not mark RX CSUM unnecessary. */
		ndev->hw_features |= NETIF_F_RXCSUM;
		ndev->features |= NETIF_F_RXCSUM;
		ndev->vlan_features |= NETIF_F_RXCSUM;
	}
	ndev->hw_features |= NETIF_F_RXHASH;
	ndev->features |= NETIF_F_RXHASH;
	if (eth->zx201_tagging)
		ndev->xdp_features = 0;
	else
		ndev->xdp_features = NETDEV_XDP_ACT_BASIC |
				     NETDEV_XDP_ACT_REDIRECT |
				     NETDEV_XDP_ACT_NDO_XMIT |
				     NETDEV_XDP_ACT_XSK_ZEROCOPY;
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = ZX279133_MAX_MTU;
	ret = zx279133_init_address(eth);
	if (ret)
		return dev_err_probe(dev, ret, "failed to derive port addresses\n");
	netif_carrier_off(ndev);

	netif_napi_add(ndev, &eth->napi, zx279133_idm_rx_poll);
	ret = devm_add_action_or_reset(dev, zx279133_napi_del, &eth->napi);
	if (ret)
		return ret;

	netif_napi_add(ndev, &eth->lan_napi, zx279133_idm_lan_rx_poll);
	ret = devm_add_action_or_reset(dev, zx279133_napi_del, &eth->lan_napi);
	if (ret)
		return ret;

	netif_napi_add(ndev, &eth->rls_napi, zx279133_idm_rls_poll);
	ret = devm_add_action_or_reset(dev, zx279133_napi_del, &eth->rls_napi);
	if (ret)
		return ret;

	{
		struct page_pool_params params = {
			.order = ZX279133_RX_PAGE_ORDER,
			.pool_size = ZX279133_IDM_RX_BUFFER_COUNT,
			.nid = NUMA_NO_NODE,
			.dev = dev,
			.napi = &eth->napi,
			.dma_dir = DMA_BIDIRECTIONAL,
			.max_len = zx279133_idm_rx_max_len(eth),
			.offset = ZX279133_IDM_RX_PAYLOAD_OFFSET,
			.netdev = ndev,
			.queue_idx = 0,
			.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		};

		eth->rx_page_map = devm_kcalloc(dev,
						ZX279133_IDM_RX_PAGE_MAP_SIZE,
					       sizeof(*eth->rx_page_map),
					       GFP_KERNEL);
		if (!eth->rx_page_map)
			return -ENOMEM;
		eth->rx_page_pool = page_pool_create(&params);
		if (IS_ERR(eth->rx_page_pool)) {
			ret = PTR_ERR(eth->rx_page_pool);
			return dev_err_probe(dev, ret,
					     "failed to create RX page pool\n");
		}
		params.napi = &eth->lan_napi;
		eth->lan_rx_page_pool = page_pool_create(&params);
		if (IS_ERR(eth->lan_rx_page_pool)) {
			ret = PTR_ERR(eth->lan_rx_page_pool);
			page_pool_destroy(eth->rx_page_pool);
			return dev_err_probe(dev, ret, "failed to create LAN RX pool\n");
		}
		ret = devm_add_action_or_reset(dev,
					       zx279133_rx_page_pool_destroy, eth);
		if (ret)
			return ret;
	}
	for (i = 0; i < ZX279133_CPU_RX_QUEUES; i++) {
		struct napi_struct *napi = i ? &eth->lan_napi : &eth->napi;
		struct page_pool *pool = i ? eth->lan_rx_page_pool : eth->rx_page_pool;

		ret = xdp_rxq_info_reg(&eth->xdp_rxq[i], ndev, i, napi->napi_id);
		if (!ret)
			ret = xdp_rxq_info_reg_mem_model(&eth->xdp_rxq[i],
							 MEM_TYPE_PAGE_POOL, pool);
		if (ret) {
			zx279133_xdp_rxq_unreg(eth);
			return dev_err_probe(dev, ret, "failed to register XDP RX queue\n");
		}
	}
	ret = xdp_rxq_info_reg(&eth->xsk_rxq, ndev, 0, eth->napi.napi_id);
	if (ret) {
		zx279133_xdp_rxq_unreg(eth);
		return dev_err_probe(dev, ret,
				     "failed to register AF_XDP RX queue\n");
	}
	ret = xdp_rxq_info_reg_mem_model(&eth->xsk_rxq,
					 MEM_TYPE_XSK_BUFF_POOL, NULL);
	if (ret) {
		zx279133_xdp_rxq_unreg(eth);
		return dev_err_probe(dev, ret,
				     "failed to register AF_XDP buffer pool\n");
	}
	ret = devm_add_action_or_reset(dev, zx279133_xdp_rxq_unreg, eth);
	if (ret)
		return ret;

	/*
	 * Source 0 and source 2 (vendor "localtest") each serve half of WAN/LAN
	 * through separate NAPI instances. The NPPT aggregate source has no
	 * recovered acknowledge contract, source 1 belongs to the unused
	 * companion/Wi-Fi path, and source 3 belongs to the vendor buffer
	 * release callback, so those three DT IRQs remain masked/unrequested.
	 */
	ret = devm_request_irq(dev, eth->irqs[1], zx279133_idm_rx_irq,
			       IRQF_NO_AUTOEN, dev_name(dev), eth);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request RX IRQ\n");

	ret = devm_request_irq(dev, eth->irqs[2], zx279133_idm_wifi_irq,
			       IRQF_NO_AUTOEN, "zx279133-idm-wifi", eth);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to request IDM Wi-Fi RX IRQ\n");

	ret = devm_request_irq(dev, eth->irqs[3], zx279133_idm_rls_irq,
			       IRQF_NO_AUTOEN, "zx279133-idm-rls", eth);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to request IDM buffer-release IRQ\n");

	ret = devm_request_irq(dev, eth->irqs[4], zx279133_idm_local_irq,
			       IRQF_NO_AUTOEN, "zx279133-idm-local", eth);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to request IDM local-test IRQ\n");

	/* Start the independent RX workers on separate online CPUs, and pin
	 * IDM buffer-release (irqs[3]) to CPU0 matching OEM plat_132.ko
	 * idm_cfg_int @ 0x118ec so FREE_RING2..4 recycle never contends with
	 * PCIe/WFDMA NAPI on CPU1. Userspace may override these later.
	 */
	irq_set_affinity_and_hint(eth->irqs[1],
				  cpumask_of(cpumask_local_spread(0, dev_to_node(dev))));
	irq_set_affinity_and_hint(eth->irqs[2],
				  cpumask_of(cpumask_local_spread(1, dev_to_node(dev))));
	irq_set_affinity_and_hint(eth->irqs[3],
				  cpumask_of(cpumask_local_spread(0, dev_to_node(dev))));
	irq_set_affinity_and_hint(eth->irqs[4],
				  cpumask_of(cpumask_local_spread(1, dev_to_node(dev))));
	ret = devm_add_action_or_reset(dev, zx279133_rx_affinity_clear, eth);
	if (ret)
		return ret;

	eth->rx_rss_map[0] = 0xf0;
	eth->rx_rss_map[1] = 0xf0;
	/* Runs after the netdev is unregistered, when nothing queues it. */
	ret = devm_add_action_or_reset(dev, zx279133_rx_mode_work_cancel, eth);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, zx279133_xmac_stats_work_cancel,
				       eth);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, zx279133_idm_works_cancel, eth);
	if (ret)
		return ret;
	ret = devm_register_netdev(dev, ndev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register netdev\n");
	dev_info(dev, "NPU probe: WAN netdev registered\n");

	ret = zx279133_companion_lan_register(eth);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register companion LAN netdev\n");

	ret = devm_of_platform_populate(dev);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to populate LAN child devices\n");

	ret = zx279133_miniolt_register(eth);
	if (ret)
		return dev_err_probe(dev, ret,
				     "failed to register companion mini-OLT netdev\n");

	/* The companion LAN netdev carries the user traffic; the SoC XMAC0
	 * conduit must stay up to keep the shared datapath rings alive.
	 */
	if (rcu_access_pointer(eth->companion_lan_ndev)) {
		rtnl_lock();
		ret = dev_open(eth->ndev, NULL);
		rtnl_unlock();
		if (ret)
			return dev_err_probe(dev, ret, "failed to open LAN conduit\n");
	}

	ret = zx279133_usb_init(eth);
	if (ret)
		dev_warn(dev, "USB WAN offload init skipped: %d\n", ret);

	/* An active child datapath owns its own independent clock reference. */
	devm_release_action(dev, zx279133_probe_clocks_disable, eth);
	dev_info(dev, "WAN netdev and LAN child devices registered\n");

	return 0;
}

static void zx279133_eth_shutdown(struct platform_device *pdev)
{
	struct zx279133_lan_service *service = platform_get_drvdata(pdev);

	zx279133_shutdown(container_of(service, struct zx279133_eth,
				       lan_service));
}

static const struct of_device_id zx279133_eth_of_match[] = {
	{ .compatible = "zte,zx279132-nppt" },
	{ .compatible = "zte,zx279133-nppt" },
	{ }
};
MODULE_DEVICE_TABLE(of, zx279133_eth_of_match);

static struct platform_driver zx279133_eth_driver = {
	.probe = zx279133_eth_probe,
	.shutdown = zx279133_eth_shutdown,
	.driver = {
		.name = "zx279133-eth",
		.of_match_table = zx279133_eth_of_match,
	},
};
static struct platform_driver * const zx279133_npu_drivers[] = {
	&zx279133_woe_driver,
	&zx279133_eth_driver,
};

static int __init zx279133_npu_module_init(void)
{
	return platform_register_drivers(zx279133_npu_drivers,
					 ARRAY_SIZE(zx279133_npu_drivers));
}

static void __exit zx279133_npu_module_exit(void)
{
	platform_unregister_drivers(zx279133_npu_drivers,
				    ARRAY_SIZE(zx279133_npu_drivers));
}

module_init(zx279133_npu_module_init);
module_exit(zx279133_npu_module_exit);

MODULE_FIRMWARE("zte/zx279133-npu.bin");
MODULE_DESCRIPTION("ZTE ZX279133 NPPT Ethernet driver");
MODULE_LICENSE("GPL");
