// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Christian Marangi <ansuelsmth@gmail.com>
 */

#include <linux/device.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pcs-airoha.h>
#include <linux/phy/phy.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include "pcs-airoha.h"

static void airoha_pcs_init_hsgmii(struct airoha_pcs_priv *priv, int index)
{
	struct airoha_pcs_maps *maps = &priv->maps[index];

	regmap_clear_bits(maps->multi_sgmii, AIROHA_PCS_MULTI_SGMII_MSG_RX_CTRL_0,
			  AIROHA_PCS_HSGMII_XFI_SEL);

	regmap_update_bits(maps->hsgmii_pcs, AIROHA_PCS_HSGMII_PCS_CTROL_1,
			   AIROHA_PCS_TBI_10B_MODE,
			   AIROHA_PCS_TBI_10B_MODE);
}

static void airoha_pcs_interrupt_init_sgmii(struct airoha_pcs_priv *priv,
					    int index)
{
	struct airoha_pcs_maps *maps = &priv->maps[index];

	/* Disable every interrupt */
	regmap_clear_bits(maps->hsgmii_pcs, AIROHA_PCS_HSGMII_PCS_HSGMII_MODE_INTERRUPT,
			  AIROHA_PCS_HSGMII_MODE2_REMOVE_FAULT_OCCUR_INT |
			  AIROHA_PCS_HSGMII_MODE2_AN_CL37_TIMERDONE_INT |
			  AIROHA_PCS_HSGMII_MODE2_AN_MIS_INT |
			  AIROHA_PCS_HSGMII_MODE2_RX_SYN_DONE_INT |
			  AIROHA_PCS_HSGMII_MODE2_AN_DONE_INT);

	/* Clear interrupt */
	regmap_set_bits(maps->hsgmii_pcs, AIROHA_PCS_HSGMII_PCS_HSGMII_MODE_INTERRUPT,
			AIROHA_PCS_HSGMII_MODE2_REMOVE_FAULT_OCCUR_INT_CLEAR |
			AIROHA_PCS_HSGMII_MODE2_AN_CL37_TIMERDONE_INT_CLEAR |
			AIROHA_PCS_HSGMII_MODE2_AN_MIS_INT_CLEAR |
			AIROHA_PCS_HSGMII_MODE2_RX_SYN_DONE_INT_CLEAR |
			AIROHA_PCS_HSGMII_MODE2_AN_DONE_INT_CLEAR);

	regmap_clear_bits(maps->hsgmii_pcs, AIROHA_PCS_HSGMII_PCS_HSGMII_MODE_INTERRUPT,
			  AIROHA_PCS_HSGMII_MODE2_REMOVE_FAULT_OCCUR_INT_CLEAR |
			  AIROHA_PCS_HSGMII_MODE2_AN_CL37_TIMERDONE_INT_CLEAR |
			  AIROHA_PCS_HSGMII_MODE2_AN_MIS_INT_CLEAR |
			  AIROHA_PCS_HSGMII_MODE2_RX_SYN_DONE_INT_CLEAR |
			  AIROHA_PCS_HSGMII_MODE2_AN_DONE_INT_CLEAR);
}

static void airoha_pcs_get_state_hsgmii(struct airoha_pcs_priv *priv, int index,
					struct phylink_link_state *state)
{
	struct airoha_pcs_maps *maps = &priv->maps[index];
	u32 bmsr = 0;

	regmap_read(maps->hsgmii_an, AIROHA_PCS_HSGMII_AN_SGMII_REG_AN_1,
		    &bmsr);

	bmsr = (AIROHA_PCS_HSGMII_AN_SGMII_AN_COMPLETE |
		AIROHA_PCS_HSGMII_AN_SGMII_REMOTE_FAULT |
		AIROHA_PCS_HSGMII_AN_SGMII_AN_ABILITY |
		AIROHA_PCS_HSGMII_AN_SGMII_LINK_STATUS) & bmsr;

	state->link = !!(bmsr & BMSR_LSTATUS);
	state->an_complete = !!(bmsr & BMSR_ANEGCOMPLETE);
	state->speed = priv->speed;
	state->duplex = DUPLEX_FULL;
}


void airoha_pcs_get_state(struct airoha_pcs_priv *priv,
			  struct phylink_link_state *state)
{
	airoha_pcs_get_state_hsgmii(priv, 0, state);
}

void airoha_pcs_link_down(struct airoha_pcs_priv *priv)
{
	struct airoha_pcs_maps *maps = &priv->maps[0];

	/* MPI MBI disable */
	regmap_set_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_GIB_CFG,
			AIROHA_PCS_XFI_RXMPI_STOP |
			AIROHA_PCS_XFI_RXMBI_STOP |
			AIROHA_PCS_XFI_TXMPI_STOP |
			AIROHA_PCS_XFI_TXMBI_STOP);
}

void airoha_pcs_link_up(struct airoha_pcs_priv *priv)
{
	struct airoha_pcs_maps *maps = &priv->maps[0];
	u32 speed_mode;

	switch (priv->speed) {
	case SPEED_2500:
		speed_mode = AIROHA_PCS_LINK_MODE_P0_2_5G;
		break;
	case SPEED_1000:
		speed_mode = AIROHA_PCS_LINK_MODE_P0_1G;
		break;
	case SPEED_100:
		speed_mode = AIROHA_PCS_LINK_MODE_P0_100M;
		break;
	case SPEED_10:
		speed_mode = AIROHA_PCS_LINK_MODE_P0_10M;
		break;
	default:
		return;
	}

	regmap_update_bits(maps->multi_sgmii, AIROHA_PCS_MULTI_SGMII_SGMII_STS_CTRL_0,
			   AIROHA_PCS_LINK_MODE_P0 | AIROHA_PCS_FORCE_SPD_MODE_P0,
			   speed_mode | AIROHA_PCS_FORCE_SPD_MODE_P0);
	an7581_pcs_phya_link_up(priv, 0);
	/* BPI BMI enable */
	regmap_clear_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_GIB_CFG,
			  AIROHA_PCS_XFI_RXMPI_STOP |
			  AIROHA_PCS_XFI_RXMBI_STOP |
			  AIROHA_PCS_XFI_TXMPI_STOP |
			  AIROHA_PCS_XFI_TXMBI_STOP);
}

int airoha_pcs_config(struct airoha_pcs_priv *priv, int speed)
{
	struct airoha_pcs_maps *maps = &priv->maps[0];
	phy_interface_t interface = speed == SPEED_2500 ?
				    PHY_INTERFACE_MODE_2500BASEX : PHY_INTERFACE_MODE_SGMII;
	u32 rate_adapt;
	int ret;

	if (priv->speed == speed)
		return 0;
	priv->speed = SPEED_UNKNOWN;

	ret = regmap_update_bits(priv->scu, AIROHA_SCU_SSR3,
				 AIROHA_SCU_ETH_XSI_SEL, AIROHA_SCU_ETH_XSI_HSGMII);
	if (ret)
		return ret;
	ret = reset_control_assert(priv->mac_rst);
	if (ret)
		return ret;
	ret = reset_control_assert(priv->phy_rst);
	if (ret)
		return ret;
	ret = reset_control_deassert(priv->mac_rst);
	if (ret)
		return ret;
	ret = reset_control_deassert(priv->phy_rst);
	if (ret)
		return ret;

	airoha_pcs_link_down(priv);
	/* Write 1 to trigger reset and clear */
	regmap_clear_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_LOGIC_RST,
			  AIROHA_PCS_XFI_MAC_LOGIC_RST);
	regmap_set_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_LOGIC_RST,
			AIROHA_PCS_XFI_MAC_LOGIC_RST);

	usleep_range(1000, 2000);

	/* Clear XFI MAC counter */
	regmap_set_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_CNT_CLR,
			AIROHA_PCS_XFI_GLB_CNT_CLR);

	ret = an7581_pcs_bringup(priv, 0, interface);
	if (ret)
		return ret;
	airoha_pcs_init_hsgmii(priv, 0);
	airoha_pcs_interrupt_init_sgmii(priv, 0);
	rate_adapt = AIROHA_PCS_HSGMII_RATE_ADAPT_RX_EN |
		     AIROHA_PCS_HSGMII_RATE_ADAPT_TX_EN;
	if (interface == PHY_INTERFACE_MODE_SGMII)
		rate_adapt |= AIROHA_PCS_HSGMII_RATE_ADAPT_RX_BYPASS |
			      AIROHA_PCS_HSGMII_RATE_ADAPT_TX_BYPASS;
	regmap_update_bits(maps->hsgmii_rate_adp, AIROHA_PCS_HSGMII_RATE_ADAPT_CTRL_0,
			   AIROHA_PCS_HSGMII_RATE_ADAPT_RX_BYPASS |
			   AIROHA_PCS_HSGMII_RATE_ADAPT_TX_BYPASS |
			   AIROHA_PCS_HSGMII_RATE_ADAPT_RX_EN |
			   AIROHA_PCS_HSGMII_RATE_ADAPT_TX_EN,
			   rate_adapt);
	regmap_set_bits(maps->hsgmii_rate_adp, AIROHA_PCS_HSGMII_RATE_ADP_P0_CTRL_0,
			AIROHA_PCS_HSGMII_P0_DIS_MII_MODE);
	regmap_clear_bits(maps->multi_sgmii, AIROHA_PCS_MULTI_SGMII_SGMII_STS_CTRL_0,
			  AIROHA_PCS_LINK_MODE_P0 |
			  AIROHA_PCS_FORCE_SPD_MODE_P0 |
			  AIROHA_PCS_FORCE_LINKDOWN_P0 |
			  AIROHA_PCS_FORCE_LINKUP_P0);
	regmap_clear_bits(maps->hsgmii_an, AIROHA_PCS_HSGMII_AN_SGMII_REG_AN_0,
			  AIROHA_PCS_HSGMII_AN_SGMII_RA_ENABLE);

	regmap_set_bits(maps->hsgmii_pcs, AIROHA_PCS_HSGMII_PCS_CTROL_6,
			AIROHA_PCS_HSGMII_PCS_TX_ENABLE);
	if (interface == PHY_INTERFACE_MODE_2500BASEX) {
		regmap_set_bits(maps->hsgmii_an, AIROHA_PCS_HSGMII_AN_SGMII_REG_AN_0,
				AIROHA_PCS_HSGMII_AN_SGMII_RESET_PHY);
	} else {
		/* GPY211C resolves the copper speed. Force the matching host rate. */
		u32 mode, clock;

		switch (speed) {
		case SPEED_1000:
			mode = AIROHA_PCS_HSGMII_AN_SPEED_FORCE_MODE_1000;
			clock = AIROHA_PCS_HSGMII_PCS_FORCE_CUR_SGMII_MODE_1000;
			break;
		case SPEED_100:
			mode = AIROHA_PCS_HSGMII_AN_SPEED_FORCE_MODE_100;
			clock = AIROHA_PCS_HSGMII_PCS_FORCE_CUR_SGMII_MODE_100;
			break;
		default:
			mode = AIROHA_PCS_HSGMII_AN_SPEED_FORCE_MODE_10;
			clock = AIROHA_PCS_HSGMII_PCS_FORCE_CUR_SGMII_MODE_10;
		}
		regmap_update_bits(maps->hsgmii_rate_adp, AIROHA_PCS_HSGMII_RATE_ADAPT_CTRL_6,
				   AIROHA_PCS_HSGMII_RATE_ADAPT_RX_AFIFO_DOUT_L,
				   FIELD_PREP(AIROHA_PCS_HSGMII_RATE_ADAPT_RX_AFIFO_DOUT_L,
					      0x07070707));
		regmap_set_bits(maps->hsgmii_rate_adp, AIROHA_PCS_HSGMII_RATE_ADAPT_CTRL_8,
				AIROHA_PCS_HSGMII_RATE_ADAPT_RX_AFIFO_DOUT_C);
		regmap_update_bits(maps->hsgmii_an, AIROHA_PCS_HSGMII_AN_SGMII_REG_AN_13,
				   AIROHA_PCS_HSGMII_AN_SGMII_IF_MODE_5_0,
				   AIROHA_PCS_HSGMII_AN_SIDEBAND_EN |
				   AIROHA_PCS_HSGMII_AN_SGMII_EN |
				   AIROHA_PCS_HSGMII_AN_SGMII_COMPAT_EN | mode);
		regmap_set_bits(maps->hsgmii_pcs, AIROHA_PCS_HSGMII_PCS_CTROL_6,
				AIROHA_PCS_HSGMII_PCS_MAC_MODE |
				AIROHA_PCS_HSGMII_PCS_FORCE_RATEADAPT |
				AIROHA_PCS_HSGMII_PCS_MODE2_EN);
		regmap_update_bits(maps->hsgmii_pcs, AIROHA_PCS_HSGMII_PCS_AN_SGMII_MODE_FORCE,
				   AIROHA_PCS_HSGMII_PCS_FORCE_CUR_SGMII_MODE |
				   AIROHA_PCS_HSGMII_PCS_FORCE_CUR_SGMII_MODE_SEL,
				   clock | AIROHA_PCS_HSGMII_PCS_FORCE_CUR_SGMII_MODE_SEL);
	}
	priv->speed = speed;
	/* Frag disable */
	regmap_update_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_GIB_CFG,
			   AIROHA_PCS_XFI_RX_FRAG_LEN,
			   FIELD_PREP(AIROHA_PCS_XFI_RX_FRAG_LEN, 31));
	regmap_update_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_GIB_CFG,
			   AIROHA_PCS_XFI_TX_FRAG_LEN,
			   FIELD_PREP(AIROHA_PCS_XFI_TX_FRAG_LEN, 31));

	/* IPG NUM */
	regmap_update_bits(maps->pcs_mac, AIROHA_PCS_XFI_MAC_XFI_GIB_CFG,
			   AIROHA_PCS_XFI_IPG_NUM,
			   FIELD_PREP(AIROHA_PCS_XFI_IPG_NUM, 10));

	return 0;
}

static int airoha_pcs_init_named_regmap(struct platform_device *pdev,
					const char *name, struct regmap **regmap)
{
	struct regmap_config config = {
		.reg_bits = 32,
		.val_bits = 32,
		.reg_stride = 4,
	};
	void __iomem *base;

	base = devm_platform_ioremap_resource_byname(pdev, name);
	if (IS_ERR(base))
		return PTR_ERR(base);

	config.name = name;
	*regmap = devm_regmap_init_mmio(&pdev->dev, base, &config);

	return PTR_ERR_OR_ZERO(*regmap);
}

static int airoha_pcs_alloc_maps(struct platform_device *pdev,
				 struct airoha_pcs_priv *priv)
{
	struct airoha_pcs_maps *maps = &priv->maps[0];
	int ret;

	ret = airoha_pcs_init_named_regmap(pdev, "pcs_mac", &maps->pcs_mac);
	if (ret)
		return ret;

	ret = airoha_pcs_init_named_regmap(pdev, "hsgmii_an", &maps->hsgmii_an);
	if (ret)
		return ret;

	ret = airoha_pcs_init_named_regmap(pdev, "hsgmii_pcs", &maps->hsgmii_pcs);
	if (ret)
		return ret;

	ret = airoha_pcs_init_named_regmap(pdev, "hsgmii_rate_adp", &maps->hsgmii_rate_adp);
	if (ret)
		return ret;

	ret = airoha_pcs_init_named_regmap(pdev, "multi_sgmii", &maps->multi_sgmii);
	if (ret)
		return ret;

	ret = airoha_pcs_init_named_regmap(pdev, "usxgmii", &maps->usxgmii_pcs);
	if (ret)
		return ret;

	ret = airoha_pcs_init_named_regmap(pdev, "pcs_pma", &priv->pcs_pma[0]);
	if (ret)
		return ret;

	return airoha_pcs_init_named_regmap(pdev, "pcs_ana", &priv->pcs_ana);
}


static const struct airoha_pcs_match_data an7581_eth = {
	.port_type = AIROHA_PCS_ETH,
};

static int airoha_pcs_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct airoha_pcs_priv *priv;
	u32 val;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;
	priv->dev = dev;
	priv->data = &an7581_eth;
	ret = airoha_pcs_alloc_maps(pdev, priv);
	if (ret)
		return ret;
	ret = an7581_pcs_alloc_regmap_fields(priv);
	if (ret)
		return ret;
	priv->scu = syscon_regmap_lookup_by_phandle(dev->of_node, "airoha,scu");
	if (IS_ERR(priv->scu))
		return PTR_ERR(priv->scu);
	priv->mac_rst = devm_reset_control_get_exclusive(dev, "mac");
	if (IS_ERR(priv->mac_rst))
		return PTR_ERR(priv->mac_rst);
	priv->phy_rst = devm_reset_control_get_exclusive(dev, "phy");
	if (IS_ERR(priv->phy_rst))
		return PTR_ERR(priv->phy_rst);
	ret = regmap_read(priv->scu, AIROHA_SCU_PDIDR, &val);
	if (ret)
		return ret;
	priv->manual_rx_calib = FIELD_GET(AIROHA_SCU_PRODUCT_ID, val) < 2;
	platform_set_drvdata(pdev, priv);
	return 0;
}

struct airoha_pcs_priv *airoha_pcs_get(struct device_node *mac)
{
	struct device_node *np = of_parse_phandle(mac, "pcs-handle", 0);
	struct platform_device *pdev;
	struct airoha_pcs_priv *priv;

	if (!np)
		return ERR_PTR(-EINVAL);
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return ERR_PTR(-EPROBE_DEFER);
	priv = platform_get_drvdata(pdev);
	put_device(&pdev->dev);
	return priv ?: ERR_PTR(-EPROBE_DEFER);
}

static const struct of_device_id airoha_pcs_match[] = {
	{ .compatible = "airoha,an7581-pcs-eth" },
	{}
};

static struct platform_driver airoha_pcs_driver = {
	.probe = airoha_pcs_probe,
	.driver = {
		.name = "an7581-pcs",
		.of_match_table = airoha_pcs_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(airoha_pcs_driver);
