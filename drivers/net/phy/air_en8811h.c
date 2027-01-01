// SPDX-License-Identifier: GPL-2.0+
/*
 * Driver for the Airoha EN8811H and AN8811HB 2.5 Gigabit PHYs.
 *
 * Limitations:
 * - Only full duplex supported
 * - Forced speed (AN off) is not supported by hardware (100Mbps)
 *
 * Source originated from airoha's en8811h.c and en8811h.h v1.2.1
 * with AN8811HB bits from air_an8811hb.c v0.0.4
 *
 * Copyright (C) 2023, 2026 Airoha Technology Corp.
 */

#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/ethtool_netlink.h>
#include <linux/phy.h>
#include <linux/phy/phy-common-props.h>
#include <linux/firmware.h>
#include <linux/bitfield.h>
#include <linux/jiffies.h>
#include <linux/property.h>
#include <linux/wordpart.h>
#include <linux/unaligned.h>
#include <net/netdev_lock.h>

#include "air_phy_lib.h"

static int en8811h_update_stats(struct phy_device *phydev);

#define EN8811H_PHY_ID		0x03a2a411
#define AN8811HB_PHY_ID		0xc0ff04a0

#define EN8811H_MD32_DM		"airoha/EthMD32.dm.bin"
#define EN8811H_MD32_DSP	"airoha/EthMD32.DSP.bin"
#define AN8811HB_MD32_DM	"airoha/an8811hb/EthMD32_CRC.DM.bin"
#define AN8811HB_MD32_DSP	"airoha/an8811hb/EthMD32_CRC.DSP.bin"

#define AIR_FW_ADDR_DM	0x00000000
#define AIR_FW_ADDR_DSP	0x00100000

/* MII Registers */
#define AIR_AUX_CTRL_STATUS		0x1d
#define   AIR_AUX_CTRL_STATUS_SPEED_MASK	GENMASK(4, 2)
#define   AIR_AUX_CTRL_STATUS_SPEED_10		0x0
#define   AIR_AUX_CTRL_STATUS_SPEED_100		0x4
#define   AIR_AUX_CTRL_STATUS_SPEED_1000	0x8
#define   AIR_AUX_CTRL_STATUS_SPEED_2500	0xc

/* Registers on MDIO_MMD_VEND1 */
#define EN8811H_PHY_FW_STATUS		0x8009
#define   EN8811H_PHY_READY			0x02

#define AIR_PHY_MCU_CMD_0		0x800b
#define AIR_PHY_MCU_CMD_1		0x800c
#define AIR_PHY_MCU_CMD_1_MODE1			0x0
#define AIR_PHY_MCU_CMD_2		0x800d
#define AIR_PHY_MCU_CMD_2_MODE1			0x0
#define AIR_PHY_MCU_CMD_3		0x800e
#define AIR_PHY_MCU_CMD_3_MODE1			0x1101
#define AIR_PHY_MCU_CMD_3_DOCMD			0x1100
#define AIR_PHY_MCU_CMD_4		0x800f
#define AIR_PHY_MCU_CMD_4_MODE1			0x0002
#define AIR_PHY_MCU_CMD_4_CABLE_PREPARE		0x00d4
#define AIR_PHY_MCU_CMD_4_CABLE_MODE		0x00d6
#define AIR_PHY_MCU_CMD_4_CABLE_MEASURE		0x00fa
#define AIR_PHY_MCU_CMD_4_INTCLR		0x00e4

/* Registers on MDIO_MMD_VEND2 */
#define AIR_PHY_LED_BCR			0x021
#define   AIR_PHY_LED_BCR_MODE_MASK		GENMASK(1, 0)
#define   AIR_PHY_LED_BCR_TIME_TEST		BIT(2)
#define   AIR_PHY_LED_BCR_CLK_EN		BIT(3)
#define   AIR_PHY_LED_BCR_EXT_CTRL		BIT(15)

#define AIR_PHY_LED_DUR_ON		0x022

#define AIR_PHY_LED_DUR_BLINK		0x023

#define AIR_PHY_LED_ON(i)	       (0x024 + ((i) * 2))
#define   AIR_PHY_LED_ON_MASK			(GENMASK(6, 0) | BIT(8))
#define   AIR_PHY_LED_ON_LINK1000		BIT(0)
#define   AIR_PHY_LED_ON_LINK100		BIT(1)
#define   AIR_PHY_LED_ON_LINK10			BIT(2)
#define   AIR_PHY_LED_ON_LINKDOWN		BIT(3)
#define   AIR_PHY_LED_ON_FDX			BIT(4) /* Full duplex */
#define   AIR_PHY_LED_ON_HDX			BIT(5) /* Half duplex */
#define   AIR_PHY_LED_ON_FORCE_ON		BIT(6)
#define   AIR_PHY_LED_ON_LINK2500		BIT(8)
#define   AIR_PHY_LED_ON_POLARITY		BIT(14)
#define   AIR_PHY_LED_ON_ENABLE			BIT(15)

#define AIR_PHY_LED_BLINK(i)	       (0x025 + ((i) * 2))
#define   AIR_PHY_LED_BLINK_1000TX		BIT(0)
#define   AIR_PHY_LED_BLINK_1000RX		BIT(1)
#define   AIR_PHY_LED_BLINK_100TX		BIT(2)
#define   AIR_PHY_LED_BLINK_100RX		BIT(3)
#define   AIR_PHY_LED_BLINK_10TX		BIT(4)
#define   AIR_PHY_LED_BLINK_10RX		BIT(5)
#define   AIR_PHY_LED_BLINK_COLLISION		BIT(6)
#define   AIR_PHY_LED_BLINK_RX_CRC_ERR		BIT(7)
#define   AIR_PHY_LED_BLINK_RX_IDLE_ERR		BIT(8)
#define   AIR_PHY_LED_BLINK_FORCE_BLINK		BIT(9)
#define   AIR_PHY_LED_BLINK_2500TX		BIT(10)
#define   AIR_PHY_LED_BLINK_2500RX		BIT(11)

/* Registers on BUCKPBUS */
#define EN8811H_TX_CTRL			0x1e00d0
#define EN8811H_TX_GATE			0x1e0228
#define   EN8811H_TX_MUTE			0xf0
#define   EN8811H_TX_RELEASE			0x0f

#define EN8811H_DM_TRAINING		0x3a9c
#define   EN8811H_DM_SAVED_MODES			GENMASK(21, 20)
#define   EN8811H_DM_RESTORE_PENDING		BIT(23)

#define EN8811H_2P5G_LPA		0x3b30
#define   EN8811H_2P5G_LPA_2P5G			BIT(0)

#define EN8811H_FW_VERSION		0x3b3c

#define EN8811H_POLARITY		0xca0f8
#define   EN8811H_POLARITY_TX_NORMAL		BIT(0)
#define   EN8811H_POLARITY_RX_REVERSE		BIT(1)

#define EN8811H_GPIO_OUTPUT		0xcf8b8
#define   EN8811H_GPIO_OUTPUT_345		(BIT(3) | BIT(4) | BIT(5))

#define EN8811H_HWTRAP1			0xcf914
#define   EN8811H_HWTRAP1_CKO			BIT(12)
#define EN8811H_CLK_CGM			0xcf958
#define   EN8811H_CLK_CGM_CKO			BIT(26)

#define EN8811H_FW_CTRL_1		0x0f0018
#define   EN8811H_FW_CTRL_1_START		0x0
#define   EN8811H_FW_CTRL_1_FINISH		0x1
#define EN8811H_FW_CTRL_2		0x800000
#define EN8811H_FW_CTRL_2_LOADING		BIT(11)

#define AN8811HB_CRC_PM_SET1		0xf020c
#define AN8811HB_CRC_PM_MON2		0xf0218
#define AN8811HB_CRC_PM_MON3		0xf021c
#define AN8811HB_CRC_DM_SET1		0xf0224
#define AN8811HB_CRC_DM_MON2		0xf0230
#define AN8811HB_CRC_DM_MON3		0xf0234
#define   AN8811HB_CRC_RD_EN			BIT(0)
#define   AN8811HB_CRC_ST			(BIT(0) | BIT(1))
#define   AN8811HB_CRC_CHECK_PASS		BIT(0)

#define AN8811HB_TX_POLARITY		0x5ce004
#define   AN8811HB_TX_POLARITY_NORMAL		BIT(7)
#define AN8811HB_RX_POLARITY		0x5ce61c
#define   AN8811HB_RX_POLARITY_NORMAL		BIT(7)

#define AN8811HB_GPIO_OUTPUT		0x5cf8b8
#define   AN8811HB_GPIO_OUTPUT_345		(BIT(3) | BIT(4) | BIT(5))
#define   AN8811HB_GPIO_OUTPUT_0115		(BIT(0) | BIT(1) | BIT(15))

#define AN8811HB_GPIO_SEL1		0x5cf8bc
#define   AN8811HB_GPIO_SEL1_0_MASK		GENMASK(3, 0)
#define   AN8811HB_GPIO_SEL1_1_MASK		GENMASK(7, 4)
#define   AN8811HB_GPIO_SEL1_0			BIT(0)
#define   AN8811HB_GPIO_SEL1_1			0

#define AN8811HB_GPIO_SEL2		0x5cf8c0
#define   AN8811HB_GPIO_SEL2_15_MASK		GENMASK(31, 28)
#define   AN8811HB_GPIO_SEL2_15			BIT(29)

#define AN8811HB_HWTRAP1		0x5cf910
#define AN8811HB_HWTRAP2		0x5cf914
#define   AN8811HB_HWTRAP2_CKO			BIT(28)
#define   AN8811HB_HWTRAP2_PKG			GENMASK(14, 12)

#define AN8811HB_CLK_DRV		0x5cf9e4
#define AN8811HB_CLK_DRV_CKO_MASK		GENMASK(14, 12)
#define   AN8811HB_CLK_DRV_CKOPWD		BIT(12)
#define   AN8811HB_CLK_DRV_CKO_LDPWD		BIT(13)
#define   AN8811HB_CLK_DRV_CKO_LPPWD		BIT(14)

#define AN8811HB_MCU_SW_RST		0x5cf9f8
#define   AN8811HB_MCU_SW_RST_HOLD		BIT(16)
#define   AN8811HB_MCU_SW_RST_RUN		(BIT(16) | BIT(0))
#define AN8811HB_MCU_SW_START		0x5cf9fc
#define   AN8811HB_MCU_SW_START_EN		BIT(16)

/* MII register constants for PBUS access (PHY addr + 8) */
#define AIR_PBUS_ADDR_HIGH		0x1c
#define AIR_PBUS_DATA_HIGH		0x10
#define AIR_PBUS_REG_ADDR_HIGH_MASK	GENMASK(15, 6)
#define AIR_PBUS_REG_ADDR_LOW_MASK	GENMASK(5, 2)

/* Led definitions */
#define EN8811H_LED_COUNT	3

#define EN8811H_PBUS_ADDR_OFFS	8

#include "air_en8811h_diag.h"

/* Default LED setup:
 * GPIO5 <-> LED0  On: Link detected, blink Rx/Tx
 * GPIO4 <-> LED1  On: Link detected at 2500 or 1000 Mbps
 * GPIO3 <-> LED2  On: Link detected at 2500 or  100 Mbps
 */
#define AIR_DEFAULT_TRIGGER_LED0 (BIT(TRIGGER_NETDEV_LINK)      | \
				  BIT(TRIGGER_NETDEV_RX)        | \
				  BIT(TRIGGER_NETDEV_TX))
#define AIR_DEFAULT_TRIGGER_LED1 (BIT(TRIGGER_NETDEV_LINK_2500) | \
				  BIT(TRIGGER_NETDEV_LINK_1000))
#define AIR_DEFAULT_TRIGGER_LED2 (BIT(TRIGGER_NETDEV_LINK_2500) | \
				  BIT(TRIGGER_NETDEV_LINK_100))

struct led {
	unsigned long rules;
	unsigned long state;
};

#define clk_hw_to_en8811h_priv(_hw)			\
	container_of(_hw, struct en8811h_priv, hw)

enum en8811h_retry_stage {
	EN8811H_RETRY_INITIAL,
	EN8811H_RETRY_AFTER_100M,
	EN8811H_RETRY_AN,
	EN8811H_RETRY_AFTER_MCU,
	EN8811H_RETRY_DONE,
};

enum en8811h_cable_stage {
	EN8811H_CABLE_IDLE,
	EN8811H_CABLE_SELECT,
	EN8811H_CABLE_MODE,
	EN8811H_CABLE_POWER_UP,
	EN8811H_CABLE_RESET,
	EN8811H_CABLE_PREPARE,
	EN8811H_CABLE_SETTLE,
	EN8811H_CABLE_MEASURE,
};

struct en8811h_cable {
	enum en8811h_cable_stage stage, timeout_stage;
	unsigned long next, deadline;
	u32 saved_ec;
	bool restore_ec;
	u32 pair[4];
	u64 boot_ms;
	int error;
};

struct en8811h_priv {
	struct en8811h_diag	*diag;
	struct en8811h_phy_stats phy_stats;
	struct en8811h_cable	cable;
	unsigned long		fast_poll_until;
	unsigned long		verify_until;
	unsigned long		ready_at;
	u32			firmware_version;
	bool			mcu_needs_restart;
	bool			lp_2p5g_asserted;
	bool			ms_fault_active;
	enum en8811h_retry_stage retry_stage;
	unsigned long		retry_rearm_at;
	unsigned long		fw_wait_until;
	unsigned long		lp_2p5g_expires;
	unsigned long		restore_2p5g_at;
	struct led		led[EN8811H_LED_COUNT];
	struct clk_hw		hw;
	struct phy_device	*phydev;
	unsigned int		cko_is_enabled;
	struct mdio_device	*pbusdev;
	bool			is_an8811hbcn;
};

enum {
	AIR_PHY_LED_STATE_FORCE_ON,
	AIR_PHY_LED_STATE_FORCE_BLINK,
};

enum {
	AIR_PHY_LED_DUR_BLINK_32MS,
	AIR_PHY_LED_DUR_BLINK_64MS,
	AIR_PHY_LED_DUR_BLINK_128MS,
	AIR_PHY_LED_DUR_BLINK_256MS,
	AIR_PHY_LED_DUR_BLINK_512MS,
	AIR_PHY_LED_DUR_BLINK_1024MS,
};

enum {
	AIR_LED_DISABLE,
	AIR_LED_ENABLE,
};

enum {
	AIR_ACTIVE_LOW,
	AIR_ACTIVE_HIGH,
};

enum {
	AIR_LED_MODE_DISABLE,
	AIR_LED_MODE_USER_DEFINE,
};

#define AIR_PHY_LED_DUR_UNIT	1024
#define AIR_PHY_LED_DUR (AIR_PHY_LED_DUR_UNIT << AIR_PHY_LED_DUR_BLINK_64MS)

static const unsigned long en8811h_led_trig = BIT(TRIGGER_NETDEV_FULL_DUPLEX) |
					      BIT(TRIGGER_NETDEV_LINK)        |
					      BIT(TRIGGER_NETDEV_LINK_10)     |
					      BIT(TRIGGER_NETDEV_LINK_100)    |
					      BIT(TRIGGER_NETDEV_LINK_1000)   |
					      BIT(TRIGGER_NETDEV_LINK_2500)   |
					      BIT(TRIGGER_NETDEV_RX)          |
					      BIT(TRIGGER_NETDEV_TX);

static int __air_pbus_reg_write(struct mdio_device *mdiodev,
				u32 pbus_reg, u32 pbus_data)
{
	int ret;

	ret = __mdiobus_write(mdiodev->bus, mdiodev->addr, AIR_EXT_PAGE_ACCESS,
			      upper_16_bits(pbus_reg));
	if (ret < 0)
		return ret;

	ret = __mdiobus_write(mdiodev->bus, mdiodev->addr, AIR_PBUS_ADDR_HIGH,
			      FIELD_GET(AIR_PBUS_REG_ADDR_HIGH_MASK, pbus_reg));
	if (ret < 0)
		return ret;

	ret = __mdiobus_write(mdiodev->bus, mdiodev->addr,
			      FIELD_GET(AIR_PBUS_REG_ADDR_LOW_MASK, pbus_reg),
			      lower_16_bits(pbus_data));
	if (ret < 0)
		return ret;

	return __mdiobus_write(mdiodev->bus, mdiodev->addr, AIR_PBUS_DATA_HIGH,
			       upper_16_bits(pbus_data));
}

static int __air_write_buf(struct phy_device *phydev, u32 address,
			   const struct firmware *fw)
{
	unsigned int offset;
	int ret;
	u16 val;

	ret = __phy_write(phydev, AIR_BPBUS_MODE, AIR_BPBUS_MODE_ADDR_INCR);
	if (ret < 0)
		return ret;

	ret = __phy_write(phydev, AIR_BPBUS_WR_ADDR_HIGH,
			  upper_16_bits(address));
	if (ret < 0)
		return ret;

	ret = __phy_write(phydev, AIR_BPBUS_WR_ADDR_LOW,
			  lower_16_bits(address));
	if (ret < 0)
		return ret;

	for (offset = 0; offset < fw->size; offset += 4) {
		val = get_unaligned_le16(&fw->data[offset + 2]);
		ret = __phy_write(phydev, AIR_BPBUS_WR_DATA_HIGH, val);
		if (ret < 0)
			return ret;

		val = get_unaligned_le16(&fw->data[offset]);
		ret = __phy_write(phydev, AIR_BPBUS_WR_DATA_LOW, val);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int air_write_buf(struct phy_device *phydev, u32 address,
			 const struct firmware *fw)
{
	int saved_page;
	int ret = 0;

	if (fw->size % 4) {
		phydev_err(phydev, "firmware size %zu is not a multiple of 4\n",
			   fw->size);
		return -EINVAL;
	}

	saved_page = phy_select_page(phydev, AIR_PHY_PAGE_EXTENDED_4);

	if (saved_page >= 0) {
		ret = __air_write_buf(phydev, address, fw);
		if (ret < 0)
			phydev_err(phydev, "%s 0x%08x failed: %d\n", __func__,
				   address, ret);
	}

	return phy_restore_page(phydev, saved_page, ret);
}

static int en8811h_wait_mcu_ready(struct phy_device *phydev)
{
	int ret, reg_value;

	ret = air_phy_buckpbus_reg_write(phydev, EN8811H_FW_CTRL_1,
					 EN8811H_FW_CTRL_1_FINISH);
	if (ret)
		return ret;

	/* Because of mdio-lock, may have to wait for multiple loads */
	ret = phy_read_mmd_poll_timeout(phydev, MDIO_MMD_VEND1,
					EN8811H_PHY_FW_STATUS, reg_value,
					reg_value == EN8811H_PHY_READY,
					20000, 7500000, true);
	if (ret) {
		phydev_err(phydev, "MCU not ready: 0x%x\n", reg_value);
		if (phy_id_compare_model(phydev->phy_id, EN8811H_PHY_ID))
			return ret;
		return -ENODEV;
	}

	return 0;
}

static int an8811hb_check_crc(struct phy_device *phydev, u32 set1,
			      u32 mon2, u32 mon3)
{
	u32 pbus_value;
	int retry = 25;
	int ret;

	/* Configure CRC */
	ret = air_phy_buckpbus_reg_modify(phydev, set1,
					  AN8811HB_CRC_RD_EN,
					  AN8811HB_CRC_RD_EN);
	if (ret < 0)
		return ret;
	air_phy_buckpbus_reg_read(phydev, set1, &pbus_value);

	do {
		msleep(300);
		air_phy_buckpbus_reg_read(phydev, mon2, &pbus_value);

		/* We do not know what errors this check is supposed
		 * catch or what to do about a failure. So print the
		 * result and continue like the vendor driver does.
		 */
		if (pbus_value & AN8811HB_CRC_ST) {
			air_phy_buckpbus_reg_read(phydev, mon3, &pbus_value);
			phydev_dbg(phydev, "CRC Check %s!\n",
				   pbus_value & AN8811HB_CRC_CHECK_PASS ?
					"PASS" : "FAIL");
			return air_phy_buckpbus_reg_modify(phydev, set1,
							   AN8811HB_CRC_RD_EN,
							   0);
		}
	} while (--retry);

	phydev_err(phydev, "CRC Check is not ready (%u)\n", pbus_value);
	return -ENODEV;
}

static int en8811h_print_fw_version(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_FW_VERSION,
					&priv->firmware_version);
	if (ret < 0 && phy_id_compare_model(phydev->phy_id, EN8811H_PHY_ID))
		return ret;
	phydev_info(phydev, "MD32 firmware version: %08x\n",
		    priv->firmware_version);
	return ret;
}

static int an8811hb_load_file(struct phy_device *phydev, const char *name,
			      u32 address)
{
	struct device *dev = &phydev->mdio.dev;
	const struct firmware *fw;
	int ret;

	ret = request_firmware_direct(&fw, name, dev);
	if (ret < 0)
		return ret;

	ret = air_write_buf(phydev, address,  fw);
	release_firmware(fw);
	return ret;
}

static int an8811hb_mcu_assert(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	phy_lock_mdio_bus(phydev);

	ret = __air_pbus_reg_write(priv->pbusdev, AN8811HB_MCU_SW_RST,
				   AN8811HB_MCU_SW_RST_HOLD);
	if (ret < 0)
		goto unlock;

	ret = __air_pbus_reg_write(priv->pbusdev, AN8811HB_MCU_SW_START, 0);
	if (ret < 0)
		goto unlock;

	msleep(50);
	phydev_dbg(phydev, "MCU asserted\n");

unlock:
	phy_unlock_mdio_bus(phydev);
	return ret;
}

static int an8811hb_mcu_deassert(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	phy_lock_mdio_bus(phydev);

	ret = __air_pbus_reg_write(priv->pbusdev, AN8811HB_MCU_SW_START,
				   AN8811HB_MCU_SW_START_EN);
	if (ret < 0)
		goto unlock;

	ret = __air_pbus_reg_write(priv->pbusdev, AN8811HB_MCU_SW_RST,
				   AN8811HB_MCU_SW_RST_RUN);
	if (ret < 0)
		goto unlock;

	msleep(50);
	phydev_dbg(phydev, "MCU deasserted\n");

unlock:
	phy_unlock_mdio_bus(phydev);
	return ret;
}

static int an8811hb_load_firmware(struct phy_device *phydev)
{
	int ret;

	ret = an8811hb_mcu_assert(phydev);
	if (ret < 0)
		return ret;

	ret = an8811hb_mcu_deassert(phydev);
	if (ret < 0)
		return ret;

	ret = air_phy_buckpbus_reg_write(phydev, EN8811H_FW_CTRL_1,
					 EN8811H_FW_CTRL_1_START);
	if (ret < 0)
		return ret;

	ret = an8811hb_load_file(phydev, AN8811HB_MD32_DM, AIR_FW_ADDR_DM);
	if (ret < 0)
		return ret;

	ret = an8811hb_check_crc(phydev, AN8811HB_CRC_DM_SET1,
				 AN8811HB_CRC_DM_MON2,
				 AN8811HB_CRC_DM_MON3);
	if (ret < 0)
		return ret;

	ret = an8811hb_load_file(phydev, AN8811HB_MD32_DSP, AIR_FW_ADDR_DSP);
	if (ret < 0)
		return ret;

	ret = an8811hb_check_crc(phydev, AN8811HB_CRC_PM_SET1,
				 AN8811HB_CRC_PM_MON2,
				 AN8811HB_CRC_PM_MON3);
	if (ret < 0)
		return ret;

	return en8811h_wait_mcu_ready(phydev);
}

static bool en8811h_use_training(struct phy_device *phydev)
{
	return IS_ENABLED(CONFIG_AIR_EN8811H_TRAINING) &&
	       phydev->phy_id == EN8811H_PHY_ID;
}

/* Airoha SDK v2.0.9 uses complete words for the two TX controls. */
static int en8811h_mute_tx(struct phy_device *phydev)
{
	int ret;

	if (!en8811h_use_training(phydev))
		return 0;

	ret = air_phy_buckpbus_reg_write(phydev, EN8811H_TX_CTRL, 0x0f);
	if (ret < 0)
		return ret;

	return air_phy_buckpbus_reg_write(phydev, EN8811H_TX_GATE,
					  EN8811H_TX_MUTE);
}

static int en8811h_download_firmware(struct phy_device *phydev,
				     const struct firmware *dm,
				     const struct firmware *dsp)
{
	int ret, clear_ret;

	/* Validate both images before stopping the MCU. */
	if (!dm->data || !dm->size || dm->size % 4 ||
	    !dsp->data || !dsp->size || dsp->size % 4)
		return -EINVAL;

	ret = en8811h_mute_tx(phydev);
	if (ret < 0)
		return ret;

	ret = air_phy_buckpbus_reg_write(phydev, EN8811H_FW_CTRL_1,
					 EN8811H_FW_CTRL_1_START);
	if (ret < 0)
		return ret;

	ret = air_phy_buckpbus_reg_modify(phydev, EN8811H_FW_CTRL_2,
					  EN8811H_FW_CTRL_2_LOADING,
					  EN8811H_FW_CTRL_2_LOADING);
	if (!ret)
		ret = air_write_buf(phydev, AIR_FW_ADDR_DM, dm);
	if (!ret)
		ret = air_write_buf(phydev, AIR_FW_ADDR_DSP, dsp);

	/* Even a failed page restore can leave LOADING set. Only FINISH
	 * releases the MCU, so keep it stopped on any transfer error.
	 */
	clear_ret = air_phy_buckpbus_reg_modify(phydev, EN8811H_FW_CTRL_2,
						EN8811H_FW_CTRL_2_LOADING, 0);
	if (clear_ret < 0)
		phydev_err(phydev, "Failed to clear firmware loading flag: %d\n",
			   clear_ret);
	if (ret || clear_ret)
		return ret ?: clear_ret;

	ret = en8811h_wait_mcu_ready(phydev);
	if (ret < 0)
		return ret;

	return en8811h_print_fw_version(phydev);
}

static int en8811h_load_firmware(struct phy_device *phydev)
{
	const struct firmware *dm __free(firmware) = NULL;
	const struct firmware *dsp __free(firmware) = NULL;
	struct device *dev = &phydev->mdio.dev;
	int ret;

	ret = request_firmware_direct(&dm, EN8811H_MD32_DM, dev);
	if (ret < 0)
		return ret;

	ret = request_firmware_direct(&dsp, EN8811H_MD32_DSP, dev);
	if (!ret)
		ret = en8811h_download_firmware(phydev, dm, dsp);
	if (ret < 0)
		phydev_err(phydev, "Load firmware failed: %d\n", ret);

	return ret;
}

static int en8811h_restart_mcu(struct phy_device *phydev)
{
	int ret;

	if (phy_id_compare_model(phydev->phy_id, AN8811HB_PHY_ID)) {
		ret = an8811hb_mcu_assert(phydev);
		if (ret < 0)
			return ret;

		ret = an8811hb_mcu_deassert(phydev);
		if (ret < 0)
			return ret;
	}

	ret = air_phy_buckpbus_reg_write(phydev, EN8811H_FW_CTRL_1,
					 EN8811H_FW_CTRL_1_START);
	if (ret < 0)
		return ret;

	return en8811h_wait_mcu_ready(phydev);
}

static int air_hw_led_on_set(struct phy_device *phydev, u8 index, bool on)
{
	struct en8811h_priv *priv = phydev->priv;
	bool changed;

	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	if (on)
		changed = !test_and_set_bit(AIR_PHY_LED_STATE_FORCE_ON,
					    &priv->led[index].state);
	else
		changed = !!test_and_clear_bit(AIR_PHY_LED_STATE_FORCE_ON,
					       &priv->led[index].state);

	changed |= (priv->led[index].rules != 0);

	/* clear netdev trigger rules in case LED_OFF has been set */
	if (!on)
		priv->led[index].rules = 0;

	if (changed)
		return phy_modify_mmd(phydev, MDIO_MMD_VEND2,
				      AIR_PHY_LED_ON(index),
				      AIR_PHY_LED_ON_MASK,
				      on ? AIR_PHY_LED_ON_FORCE_ON : 0);

	return 0;
}

static int air_hw_led_blink_set(struct phy_device *phydev, u8 index,
				bool blinking)
{
	struct en8811h_priv *priv = phydev->priv;
	bool changed;

	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	if (blinking)
		changed = !test_and_set_bit(AIR_PHY_LED_STATE_FORCE_BLINK,
					    &priv->led[index].state);
	else
		changed = !!test_and_clear_bit(AIR_PHY_LED_STATE_FORCE_BLINK,
					       &priv->led[index].state);

	changed |= (priv->led[index].rules != 0);

	if (changed)
		return phy_write_mmd(phydev, MDIO_MMD_VEND2,
				     AIR_PHY_LED_BLINK(index),
				     blinking ?
				     AIR_PHY_LED_BLINK_FORCE_BLINK : 0);
	else
		return 0;
}

static int air_led_blink_set(struct phy_device *phydev, u8 index,
			     unsigned long *delay_on,
			     unsigned long *delay_off)
{
	struct en8811h_priv *priv = phydev->priv;
	bool blinking = false;
	int err;

	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	if (delay_on && delay_off && (*delay_on > 0) && (*delay_off > 0)) {
		blinking = true;
		*delay_on = 50;
		*delay_off = 50;
	}

	err = air_hw_led_blink_set(phydev, index, blinking);
	if (err)
		return err;

	/* led-blink set, so switch led-on off */
	err = air_hw_led_on_set(phydev, index, false);
	if (err)
		return err;

	/* hw-control is off*/
	if (!!test_bit(AIR_PHY_LED_STATE_FORCE_BLINK, &priv->led[index].state))
		priv->led[index].rules = 0;

	return 0;
}

static int air_led_brightness_set(struct phy_device *phydev, u8 index,
				  enum led_brightness value)
{
	struct en8811h_priv *priv = phydev->priv;
	int err;

	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	/* led-on set, so switch led-blink off */
	err = air_hw_led_blink_set(phydev, index, false);
	if (err)
		return err;

	err = air_hw_led_on_set(phydev, index, (value != LED_OFF));
	if (err)
		return err;

	/* hw-control is off */
	if (!!test_bit(AIR_PHY_LED_STATE_FORCE_ON, &priv->led[index].state))
		priv->led[index].rules = 0;

	return 0;
}

static int air_led_hw_control_get(struct phy_device *phydev, u8 index,
				  unsigned long *rules)
{
	struct en8811h_priv *priv = phydev->priv;

	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	*rules = priv->led[index].rules;

	return 0;
};

static int air_led_hw_control_set(struct phy_device *phydev, u8 index,
				  unsigned long rules)
{
	struct en8811h_priv *priv = phydev->priv;
	u16 on = 0, blink = 0;
	int ret;

	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	priv->led[index].rules = rules;

	if (rules & BIT(TRIGGER_NETDEV_FULL_DUPLEX))
		on |= AIR_PHY_LED_ON_FDX;

	if (rules & (BIT(TRIGGER_NETDEV_LINK_10) | BIT(TRIGGER_NETDEV_LINK)))
		on |= AIR_PHY_LED_ON_LINK10;

	if (rules & (BIT(TRIGGER_NETDEV_LINK_100) | BIT(TRIGGER_NETDEV_LINK)))
		on |= AIR_PHY_LED_ON_LINK100;

	if (rules & (BIT(TRIGGER_NETDEV_LINK_1000) | BIT(TRIGGER_NETDEV_LINK)))
		on |= AIR_PHY_LED_ON_LINK1000;

	if (rules & (BIT(TRIGGER_NETDEV_LINK_2500) | BIT(TRIGGER_NETDEV_LINK)))
		on |= AIR_PHY_LED_ON_LINK2500;

	if (rules & BIT(TRIGGER_NETDEV_RX)) {
		blink |= AIR_PHY_LED_BLINK_10RX   |
			 AIR_PHY_LED_BLINK_100RX  |
			 AIR_PHY_LED_BLINK_1000RX |
			 AIR_PHY_LED_BLINK_2500RX;
	}

	if (rules & BIT(TRIGGER_NETDEV_TX)) {
		blink |= AIR_PHY_LED_BLINK_10TX   |
			 AIR_PHY_LED_BLINK_100TX  |
			 AIR_PHY_LED_BLINK_1000TX |
			 AIR_PHY_LED_BLINK_2500TX;
	}

	if (blink || on) {
		/* switch hw-control on, so led-on and led-blink are off */
		clear_bit(AIR_PHY_LED_STATE_FORCE_ON,
			  &priv->led[index].state);
		clear_bit(AIR_PHY_LED_STATE_FORCE_BLINK,
			  &priv->led[index].state);
	} else {
		priv->led[index].rules = 0;
	}

	ret = phy_modify_mmd(phydev, MDIO_MMD_VEND2, AIR_PHY_LED_ON(index),
			     AIR_PHY_LED_ON_MASK, on);

	if (ret < 0)
		return ret;

	return phy_write_mmd(phydev, MDIO_MMD_VEND2, AIR_PHY_LED_BLINK(index),
			     blink);
};

static int air_led_init(struct phy_device *phydev, u8 index, u8 state, u8 pol)
{
	int val = 0;
	int err;

	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	if (state == AIR_LED_ENABLE)
		val |= AIR_PHY_LED_ON_ENABLE;
	else
		val &= ~AIR_PHY_LED_ON_ENABLE;

	if (pol == AIR_ACTIVE_HIGH)
		val |= AIR_PHY_LED_ON_POLARITY;
	else
		val &= ~AIR_PHY_LED_ON_POLARITY;

	err = phy_modify_mmd(phydev, MDIO_MMD_VEND2, AIR_PHY_LED_ON(index),
			     AIR_PHY_LED_ON_ENABLE |
			     AIR_PHY_LED_ON_POLARITY, val);

	if (err < 0)
		return err;

	return 0;
}

static int air_leds_init(struct phy_device *phydev, int num, int dur, int mode)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret, i;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND2, AIR_PHY_LED_DUR_BLINK,
			    dur);
	if (ret < 0)
		return ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND2, AIR_PHY_LED_DUR_ON,
			    dur >> 1);
	if (ret < 0)
		return ret;

	switch (mode) {
	case AIR_LED_MODE_DISABLE:
		ret = phy_modify_mmd(phydev, MDIO_MMD_VEND2, AIR_PHY_LED_BCR,
				     AIR_PHY_LED_BCR_EXT_CTRL |
				     AIR_PHY_LED_BCR_MODE_MASK, 0);
		if (ret < 0)
			return ret;
		break;
	case AIR_LED_MODE_USER_DEFINE:
		ret = phy_modify_mmd(phydev, MDIO_MMD_VEND2, AIR_PHY_LED_BCR,
				     AIR_PHY_LED_BCR_EXT_CTRL |
				     AIR_PHY_LED_BCR_CLK_EN,
				     AIR_PHY_LED_BCR_EXT_CTRL |
				     AIR_PHY_LED_BCR_CLK_EN);
		if (ret < 0)
			return ret;
		break;
	default:
		phydev_err(phydev, "LED mode %d is not supported\n", mode);
		return -EINVAL;
	}

	for (i = 0; i < num; ++i) {
		ret = air_led_init(phydev, i, AIR_LED_ENABLE, AIR_ACTIVE_HIGH);
		if (ret < 0) {
			phydev_err(phydev, "LED%d init failed: %d\n", i, ret);
			return ret;
		}
		ret = air_led_hw_control_set(phydev, i, priv->led[i].rules);
		if (ret < 0 && phy_id_compare_model(phydev->phy_id, EN8811H_PHY_ID))
			return ret;
	}

	return 0;
}

static int en8811h_led_hw_is_supported(struct phy_device *phydev, u8 index,
				       unsigned long rules)
{
	if (index >= EN8811H_LED_COUNT)
		return -EINVAL;

	/* All combinations of the supported triggers are allowed */
	if (rules & ~en8811h_led_trig)
		return -EOPNOTSUPP;

	return 0;
};

static unsigned long an8811hb_clk_recalc_rate(struct clk_hw *hw,
					      unsigned long parent)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;
	u32 pbus_value;
	int ret;

	ret = air_phy_buckpbus_reg_read(phydev, AN8811HB_HWTRAP2, &pbus_value);
	if (ret < 0)
		return ret;

	return (pbus_value & AN8811HB_HWTRAP2_CKO) ? 50000000 : 25000000;
}

static int an8811hb_clk_enable(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;

	return air_phy_buckpbus_reg_modify(phydev, AN8811HB_CLK_DRV,
					   AN8811HB_CLK_DRV_CKO_MASK,
					   AN8811HB_CLK_DRV_CKO_MASK);
}

static void an8811hb_clk_disable(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;

	air_phy_buckpbus_reg_modify(phydev, AN8811HB_CLK_DRV,
				    AN8811HB_CLK_DRV_CKO_MASK, 0);
}

static int an8811hb_clk_is_enabled(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;
	u32 pbus_value;
	int ret;

	ret = air_phy_buckpbus_reg_read(phydev, AN8811HB_CLK_DRV, &pbus_value);
	if (ret < 0)
		return ret;

	return (pbus_value & AN8811HB_CLK_DRV_CKO_MASK);
}

static int an8811hb_clk_save_context(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);

	priv->cko_is_enabled = an8811hb_clk_is_enabled(hw);

	return 0;
}

static void an8811hb_clk_restore_context(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);

	if (!priv->cko_is_enabled)
		an8811hb_clk_disable(hw);
}

static const struct clk_ops an8811hb_clk_ops = {
	.recalc_rate		= an8811hb_clk_recalc_rate,
	.enable			= an8811hb_clk_enable,
	.disable		= an8811hb_clk_disable,
	.is_enabled		= an8811hb_clk_is_enabled,
	.save_context		= an8811hb_clk_save_context,
	.restore_context	= an8811hb_clk_restore_context,
};

static int an8811hb_clk_provider_setup(struct device *dev, struct clk_hw *hw)
{
	struct clk_init_data init = {};
	int ret;

	if (!IS_ENABLED(CONFIG_COMMON_CLK))
		return 0;

	init.name = devm_kasprintf(dev, GFP_KERNEL, "%s-cko",
				   fwnode_get_name(dev_fwnode(dev)));
	if (!init.name)
		return -ENOMEM;

	init.ops = &an8811hb_clk_ops;
	init.flags = 0;
	init.num_parents = 0;
	hw->init = &init;

	ret = devm_clk_hw_register(dev, hw);
	if (ret)
		return ret;

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, hw);
}

static unsigned long en8811h_clk_recalc_rate(struct clk_hw *hw,
					     unsigned long parent)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;
	u32 pbus_value;
	int ret;

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_HWTRAP1, &pbus_value);
	if (ret < 0)
		return ret;

	return (pbus_value & EN8811H_HWTRAP1_CKO) ? 50000000 : 25000000;
}

static int en8811h_clk_prepare(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;

	return air_phy_buckpbus_reg_modify(phydev, EN8811H_CLK_CGM,
					   EN8811H_CLK_CGM_CKO,
					   EN8811H_CLK_CGM_CKO);
}

static void en8811h_clk_unprepare(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;

	air_phy_buckpbus_reg_modify(phydev, EN8811H_CLK_CGM,
				    EN8811H_CLK_CGM_CKO, 0);
}

static int en8811h_clk_is_prepared(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);
	struct phy_device *phydev = priv->phydev;
	u32 pbus_value;
	int ret;

	ret = air_phy_buckpbus_reg_read(phydev, EN8811H_CLK_CGM, &pbus_value);
	if (ret < 0)
		return ret;

	return !!(pbus_value & EN8811H_CLK_CGM_CKO);
}

static int en8811h_clk_save_context(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);

	priv->cko_is_enabled = en8811h_clk_is_prepared(hw) > 0;

	return 0;
}

static void en8811h_clk_restore_context(struct clk_hw *hw)
{
	struct en8811h_priv *priv = clk_hw_to_en8811h_priv(hw);

	if (!priv->cko_is_enabled)
		en8811h_clk_unprepare(hw);
}

static const struct clk_ops en8811h_clk_ops = {
	.recalc_rate		= en8811h_clk_recalc_rate,
	.prepare		= en8811h_clk_prepare,
	.unprepare		= en8811h_clk_unprepare,
	.is_prepared		= en8811h_clk_is_prepared,
	.save_context		= en8811h_clk_save_context,
	.restore_context	= en8811h_clk_restore_context,
};

static int en8811h_clk_provider_setup(struct device *dev, struct clk_hw *hw)
{
	struct clk_init_data init = {};
	int ret;

	if (!IS_ENABLED(CONFIG_COMMON_CLK))
		return 0;

	init.name = devm_kasprintf(dev, GFP_KERNEL, "%s-cko",
				   fwnode_get_name(dev_fwnode(dev)));
	if (!init.name)
		return -ENOMEM;

	init.ops = &en8811h_clk_ops;
	init.flags = 0;
	init.num_parents = 0;
	hw->init = &init;

	ret = devm_clk_hw_register(dev, hw);
	if (ret)
		return ret;

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, hw);
}

static int en8811h_leds_setup(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	priv->led[0].rules = AIR_DEFAULT_TRIGGER_LED0;
	priv->led[1].rules = AIR_DEFAULT_TRIGGER_LED1;
	priv->led[2].rules = AIR_DEFAULT_TRIGGER_LED2;

	ret = air_leds_init(phydev, EN8811H_LED_COUNT, AIR_PHY_LED_DUR,
			    AIR_LED_MODE_DISABLE);
	if (ret < 0)
		phydev_err(phydev, "Failed to disable leds: %d\n", ret);

	return ret;
}

static int an8811hb_led_gpio_setup(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	if (priv->is_an8811hbcn) {
		/* AN8811HBCN: LED GPIOs are 0, 1, 15 */
		ret = air_phy_buckpbus_reg_modify(phydev, AN8811HB_GPIO_OUTPUT,
						  AN8811HB_GPIO_OUTPUT_0115,
						  AN8811HB_GPIO_OUTPUT_0115);
		if (ret < 0)
			return ret;

		ret = air_phy_buckpbus_reg_modify(phydev, AN8811HB_GPIO_SEL1,
						  AN8811HB_GPIO_SEL1_0_MASK |
						  AN8811HB_GPIO_SEL1_1_MASK,
						  AN8811HB_GPIO_SEL1_0 |
						  AN8811HB_GPIO_SEL1_1);
		if (ret < 0)
			return ret;

		ret = air_phy_buckpbus_reg_modify(phydev, AN8811HB_GPIO_SEL2,
						  AN8811HB_GPIO_SEL2_15_MASK,
						  AN8811HB_GPIO_SEL2_15);
		if (ret < 0)
			return ret;
	} else {
		/* AN8811HBN: LED GPIOs are 3, 4, 5 */
		ret = air_phy_buckpbus_reg_modify(phydev, AN8811HB_GPIO_OUTPUT,
						  AN8811HB_GPIO_OUTPUT_345,
						  AN8811HB_GPIO_OUTPUT_345);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int an8811hb_probe(struct phy_device *phydev)
{
	struct mdio_device *mdiodev;
	struct en8811h_priv *priv;
	u32 reg_val;
	int ret;

	priv = devm_kzalloc_obj(&phydev->mdio.dev, struct en8811h_priv);
	if (!priv)
		return -ENOMEM;
	phydev->priv = priv;

	/*
	 * The AN8811HB PHY address is restricted to 8-15 (decimal),
	 * depending on the board hardware strapping.
	 * This means the PBUS address is only in the range 16-21 (decimal),
	 * so we do not need to handle the case
	 * where the PBUS address exceeds 31 (decimal).
	 */
	mdiodev = mdio_device_create(phydev->mdio.bus,
				     phydev->mdio.addr + EN8811H_PBUS_ADDR_OFFS);
	if (IS_ERR(mdiodev))
		return PTR_ERR(mdiodev);

	ret = mdio_device_register(mdiodev);
	if (ret)
		goto err_dev_free;

	priv->pbusdev = mdiodev;

	ret = an8811hb_load_firmware(phydev);
	if (ret < 0) {
		phydev_err(phydev, "Load firmware failed: %d\n", ret);
		goto err_dev_create;
	}

	en8811h_print_fw_version(phydev);

	/* mcu has just restarted after firmware load */
	priv->mcu_needs_restart = false;

	/* MDIO_DEVS1/2 empty, so set mmds_present bits here */
	phydev->c45_ids.mmds_present |= MDIO_DEVS_PMAPMD | MDIO_DEVS_AN;

	/* Detect package variant */
	ret = air_phy_buckpbus_reg_read(phydev, AN8811HB_HWTRAP2, &reg_val);
	if (ret < 0)
		goto err_dev_create;
	priv->is_an8811hbcn = FIELD_GET(AN8811HB_HWTRAP2_PKG, reg_val);

	ret = en8811h_leds_setup(phydev);
	if (ret < 0)
		goto err_dev_create;

	priv->phydev = phydev;
	/* Co-Clock Output */
	ret = an8811hb_clk_provider_setup(&phydev->mdio.dev, &priv->hw);
	if (ret)
		goto err_dev_create;

	return 0;

err_dev_create:
	mdio_device_remove(mdiodev);

err_dev_free:
	mdio_device_free(mdiodev);
	return ret;
}

#include "air_en8811h_cable.h"

static int en8811h_probe(struct phy_device *phydev)
{
	struct en8811h_priv *priv;
	int ret;

	priv = devm_kzalloc_obj(&phydev->mdio.dev, struct en8811h_priv);
	if (!priv)
		return -ENOMEM;
	phydev->priv = priv;

	ret = en8811h_load_firmware(phydev);
	if (ret < 0)
		return ret;

	/* mcu has just restarted after firmware load */
	priv->mcu_needs_restart = false;

	/* MDIO_DEVS1/2 empty, so set mmds_present bits here */
	phydev->c45_ids.mmds_present |= MDIO_DEVS_PMAPMD | MDIO_DEVS_AN;

	ret = en8811h_leds_setup(phydev);
	if (ret < 0)
		return ret;

	priv->phydev = phydev;
	/* Co-Clock Output */
	ret = en8811h_clk_provider_setup(&phydev->mdio.dev, &priv->hw);
	if (ret)
		return ret;

	priv->diag = en8811h_diag_init(phydev, priv->firmware_version, &priv->phy_stats);
	en8811h_cable_debugfs(priv);
	return 0;
}

static void en8811h_remove(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;

	en8811h_diag_remove(priv->diag);
}

static unsigned int en8811h_get_next_update_time(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;

	if (time_before(jiffies, priv->fast_poll_until) &&
	    (priv->diag || en8811h_use_training(phydev)))
		return msecs_to_jiffies(200);

	return HZ;
}

static int an8811hb_config_serdes_polarity(struct phy_device *phydev)
{
	struct device *dev = &phydev->mdio.dev;
	u32 pbus_value = 0;
	unsigned int pol;
	int ret;

	ret = phy_get_manual_rx_polarity(dev_fwnode(dev),
					 phy_modes(phydev->interface), &pol);
	if (ret)
		return ret;
	if (pol == PHY_POL_NORMAL)
		pbus_value |= AN8811HB_RX_POLARITY_NORMAL;
	ret = air_phy_buckpbus_reg_modify(phydev, AN8811HB_RX_POLARITY,
					  AN8811HB_RX_POLARITY_NORMAL,
					  pbus_value);
	if (ret < 0)
		return ret;

	ret = phy_get_manual_tx_polarity(dev_fwnode(dev),
					 phy_modes(phydev->interface), &pol);
	if (ret)
		return ret;
	pbus_value = 0;
	if (pol == PHY_POL_NORMAL)
		pbus_value |= AN8811HB_TX_POLARITY_NORMAL;
	return air_phy_buckpbus_reg_modify(phydev, AN8811HB_TX_POLARITY,
					   AN8811HB_TX_POLARITY_NORMAL,
					   pbus_value);
}

static int en8811h_config_serdes_polarity(struct phy_device *phydev)
{
	struct device *dev = &phydev->mdio.dev;
	unsigned int pol, default_pol;
	u32 pbus_value = 0;
	int ret;

	default_pol = PHY_POL_NORMAL;
	if (device_property_read_bool(dev, "airoha,pnswap-rx"))
		default_pol = PHY_POL_INVERT;

	ret = phy_get_rx_polarity(dev_fwnode(dev), phy_modes(phydev->interface),
				  BIT(PHY_POL_NORMAL) | BIT(PHY_POL_INVERT),
				  default_pol, &pol);
	if (ret)
		return ret;
	if (pol == PHY_POL_INVERT)
		pbus_value |= EN8811H_POLARITY_RX_REVERSE;

	default_pol = PHY_POL_NORMAL;
	if (device_property_read_bool(dev, "airoha,pnswap-tx"))
		default_pol = PHY_POL_INVERT;

	ret = phy_get_tx_polarity(dev_fwnode(dev), phy_modes(phydev->interface),
				  BIT(PHY_POL_NORMAL) | BIT(PHY_POL_INVERT),
				  default_pol, &pol);
	if (ret)
		return ret;
	if (pol == PHY_POL_NORMAL)
		pbus_value |= EN8811H_POLARITY_TX_NORMAL;

	return air_phy_buckpbus_reg_modify(phydev, EN8811H_POLARITY,
					   EN8811H_POLARITY_RX_REVERSE |
					   EN8811H_POLARITY_TX_NORMAL,
					   pbus_value);
}

static int an8811hb_config_init(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	/* If restart happened in .probe(), no need to restart now */
	if (priv->mcu_needs_restart) {
		ret = en8811h_restart_mcu(phydev);
		if (ret < 0)
			return ret;
	} else {
		/* Next calls to .config_init() mcu needs to restart */
		priv->mcu_needs_restart = true;
	}

	ret = an8811hb_config_serdes_polarity(phydev);
	if (ret < 0)
		return ret;

	ret = air_leds_init(phydev, EN8811H_LED_COUNT, AIR_PHY_LED_DUR,
			    AIR_LED_MODE_USER_DEFINE);
	if (ret < 0) {
		phydev_err(phydev, "Failed to initialize leds: %d\n", ret);
		return ret;
	}

	ret = an8811hb_led_gpio_setup(phydev);
	if (ret < 0) {
		phydev_err(phydev, "Failed to set up LED GPIO: %d\n", ret);
		return ret;
	}
	return ret;
}

/* Mode 1 configures 2500BASE-X with rate adaptation. */
static int en8811h_config_mode1(struct phy_device *phydev)
{
	static const struct {
		u16 reg;
		u16 val;
	} cmds[] = {
		{ AIR_PHY_MCU_CMD_1, AIR_PHY_MCU_CMD_1_MODE1 },
		{ AIR_PHY_MCU_CMD_2, AIR_PHY_MCU_CMD_2_MODE1 },
		{ AIR_PHY_MCU_CMD_3, AIR_PHY_MCU_CMD_3_MODE1 },
		{ AIR_PHY_MCU_CMD_4, AIR_PHY_MCU_CMD_4_MODE1 },
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(cmds); i++) {
		ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, cmds[i].reg, cmds[i].val);
		if (ret < 0)
			return ret;
	}

	return 0;
}

static int en8811h_config_init(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	bool first = !priv->mcu_needs_restart;
	int ret;

	/* phylib aborts a running cable test via phy_init_hw(). */
	if (priv->cable.stage != EN8811H_CABLE_IDLE || priv->cable.restore_ec) {
		ret = en8811h_cable_restore(phydev);
		if (!priv->cable.error)
			priv->cable.error = ret ?: -ECANCELED;
		if (ret)
			return ret;
	}

	ret = en8811h_mute_tx(phydev);
	if (ret < 0)
		return ret;

	/* Probe started the MCU. Retry a partial setup from a fresh restart. */
	if (!first) {
		/* Wait for a fresh READY indication from this boot. */
		if (en8811h_use_training(phydev)) {
			ret = phy_write_mmd(phydev, MDIO_MMD_VEND1,
					    EN8811H_PHY_FW_STATUS, 0);
			if (ret < 0)
				return ret;
		}

		ret = en8811h_restart_mcu(phydev);
		if (ret < 0)
			return ret;
	}
	priv->mcu_needs_restart = true;

	ret = en8811h_config_mode1(phydev);
	if (ret < 0)
		return ret;

	ret = en8811h_config_serdes_polarity(phydev);
	if (ret < 0)
		return ret;

	ret = air_leds_init(phydev, EN8811H_LED_COUNT, AIR_PHY_LED_DUR,
			    AIR_LED_MODE_USER_DEFINE);
	if (ret < 0) {
		phydev_err(phydev, "Failed to initialize leds: %d\n", ret);
		return ret;
	}

	/* MCU restart resets the LED GPIO direction. */
	ret = air_phy_buckpbus_reg_modify(phydev, EN8811H_GPIO_OUTPUT,
					  EN8811H_GPIO_OUTPUT_345,
					  EN8811H_GPIO_OUTPUT_345);
	if (ret < 0)
		return ret;

	/* After a warm restart MD32 takes care of releasing TX. */
	if (first && en8811h_use_training(phydev))
		return air_phy_buckpbus_reg_write(phydev, EN8811H_TX_GATE,
						  EN8811H_TX_RELEASE);

	return 0;
}

static int en8811h_get_features(struct phy_device *phydev)
{
	linkmode_set_bit_array(phy_basic_ports_array,
			       ARRAY_SIZE(phy_basic_ports_array),
			       phydev->supported);

	return genphy_c45_pma_read_abilities(phydev);
}

static int en8811h_get_rate_matching(struct phy_device *phydev,
				     phy_interface_t iface)
{
	return RATE_MATCH_PAUSE;
}

static int en8811h_set_2p5g_adv(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	u32 adv = linkmode_adv_to_mii_10gbt_adv_t(phydev->advertising);
	int ret;

	ret = phy_modify_mmd_changed(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_CTRL,
				     MDIO_AN_10GBT_CTRL_ADV2_5G, adv);
	if (ret >= 0)
		priv->restore_2p5g_at = 0;

	return ret;
}

static int en8811h_config_aneg(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	if (phydev->autoneg == AUTONEG_DISABLE) {
		phydev_warn(phydev, "Disabling autoneg is not supported\n");
		return -EINVAL;
	}

	ret = en8811h_set_2p5g_adv(phydev);
	if (ret < 0)
		return ret;

	priv->lp_2p5g_expires = 0;
	priv->lp_2p5g_asserted = false;
	priv->ms_fault_active = false;
	priv->retry_stage = EN8811H_RETRY_INITIAL;
	priv->retry_rearm_at = 0;
	priv->fw_wait_until = 0;
	priv->ready_at = 0;
	priv->verify_until = 0;
	priv->fast_poll_until = jiffies + 25 * HZ;
	return __genphy_config_aneg(phydev, ret > 0);
}

static void en8811h_clear_link(struct phy_device *phydev)
{
	phydev->link = false;
	phydev->autoneg_complete = false;
	phydev->speed = SPEED_UNKNOWN;
	phydev->duplex = DUPLEX_UNKNOWN;
	phydev->pause = 0;
	phydev->asym_pause = 0;
	phydev->master_slave_get = MASTER_SLAVE_CFG_UNKNOWN;
	phydev->master_slave_state = MASTER_SLAVE_STATE_UNKNOWN;
	linkmode_zero(phydev->lp_advertising);
}

static void en8811h_trace_event(struct phy_device *phydev, const char *event)
{
	struct en8811h_priv *priv = phydev->priv;
	int status;

	if (!priv->diag)
		return;

	status = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_STAT);
	en8811h_diag_sample(priv->diag, phydev, status, event);
}

static int en8811h_restart_training(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret = genphy_restart_aneg(phydev);

	if (ret < 0)
		return ret;

	en8811h_clear_link(phydev);
	priv->fast_poll_until = jiffies + 25 * HZ;
	en8811h_trace_event(phydev, "restart");
	return 0;
}

static int en8811h_retry_100m(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	/* A direct restart can repeat the same downshift with RTL8156.
	 * Allow one gigabit training interval before restoring 2.5G.
	 * Only change the PHY register, keeping the requested modes intact.
	 */
	if (linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseT_Full_BIT,
			      phydev->advertising)) {
		ret = phy_clear_bits_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_CTRL,
					 MDIO_AN_10GBT_CTRL_ADV2_5G);
		if (ret < 0)
			return ret;
		priv->restore_2p5g_at = (jiffies + 8 * HZ) ?: 1;
	}

	ret = en8811h_restart_training(phydev);
	if (ret < 0) {
		if (priv->restore_2p5g_at)
			en8811h_set_2p5g_adv(phydev);
		return ret;
	}

	phydev_info(phydev, "Retrying autonegotiation after 2.5G training fell back to 100M\n");
	priv->retry_stage = EN8811H_RETRY_AFTER_100M;
	return 0;
}

static bool en8811h_can_recover(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;

	return phy_id_compare_model(phydev->phy_id, EN8811H_PHY_ID) &&
	       priv->firmware_version == 0x25062302 && phy_polling_mode(phydev) &&
	       phydev->autoneg == AUTONEG_ENABLE &&
	       (phydev->master_slave_set == MASTER_SLAVE_CFG_UNSUPPORTED ||
		phydev->master_slave_set == MASTER_SLAVE_CFG_UNKNOWN) &&
	       phydev->master_slave_get != MASTER_SLAVE_CFG_SLAVE_FORCE &&
	       linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				 phydev->advertising);
}

/* MD32 25062302 can switch to forced master after failed 2.5G training.
 * The peer may then withdraw 2.5G or both gigabit rates. Remember its
 * AN 7.33 ability for one training cycle (about 20 s on an RTL8156).
 * MD32 can leave forced master set after a successful 2.5G link,
 * so sample the peer's ability even if training starts in that mode.
 */
static int en8811h_retry_downshift(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	bool after_100m = priv->retry_stage == EN8811H_RETRY_AFTER_100M;
	unsigned long expires = priv->lp_2p5g_expires;
	int speed = phydev->speed;
	int ret;

	if (!phydev->link) {
		if (priv->retry_stage == EN8811H_RETRY_DONE ||
		    phydev->state == PHY_RUNNING ||
		    (expires && time_before_eq(jiffies, expires)))
			return 0;

		/* A continuously asserted LP bit must not renew the window. */
		ret = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_STAT);
		if (ret < 0 || ret == 0xffff)
			return 0;
		if (!(ret & MDIO_AN_10GBT_STAT_LP2_5G))
			priv->lp_2p5g_expires = 0;
		else if (!expires &&
			 phydev->master_slave_get != MASTER_SLAVE_CFG_SLAVE_FORCE)
			priv->lp_2p5g_expires = (jiffies + 25 * HZ) ?: 1;
		return 0;
	}

	/* An unstable 2.5G link can drop again after 2-3 seconds. Report
	 * carrier normally, but do not replenish the retry budget on each
	 * short link. The final attempt takes no more partner samples.
	 */
	if (phydev->state == PHY_RUNNING) {
		if (time_after_eq(jiffies, priv->retry_rearm_at))
			priv->retry_stage = EN8811H_RETRY_INITIAL;
		return 0;
	}

	priv->retry_rearm_at = jiffies + 5 * HZ;
	priv->lp_2p5g_expires = 0;

	if (!expires || time_after(jiffies, expires) ||
	    phydev->master_slave_get != MASTER_SLAVE_CFG_MASTER_FORCE)
		return 0;

	if (speed == SPEED_100) {
		priv->phy_stats.downshift_100m++;

		/* MD32 can force master again on a second 100M fallback.
		 * Clear the forced role before either retry, preserving preference.
		 */
		ret = phy_clear_bits(phydev, MII_CTRL1000,
				     CTL1000_ENABLE_MASTER | CTL1000_AS_MASTER);
		if (ret < 0)
			return ret;

		if (!after_100m)
			return en8811h_retry_100m(phydev);
	} else if (speed != SPEED_1000 ||
		   linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				     phydev->lp_advertising)) {
		return 0;
	} else {
		priv->phy_stats.downshift_1g++;
	}

	/* Keep the advertisement intact and retain the role at 1G. */
	ret = en8811h_restart_training(phydev);
	if (ret < 0)
		return ret;

	priv->retry_stage = EN8811H_RETRY_DONE;
	phydev_info(phydev, "Final autonegotiation restart after 2.5G training fell back to %dM\n",
		    speed);
	return 0;
}

static void en8811h_update_ms_fault(struct en8811h_priv *priv, bool fault)
{
	if (fault && !priv->ms_fault_active)
		priv->phy_stats.ms_fault++;
	priv->ms_fault_active = fault;
}

static bool en8811h_rx_ready(int status)
{
	const u16 ready = MDIO_AN_10GBT_STAT_LOCOK | MDIO_AN_10GBT_STAT_REMOK;

	return status >= 0 && status != 0xffff && (status & ready) == ready &&
	       !(status & MDIO_AN_10GBT_STAT_MS_FAULT);
}

/* MD32 may report BMSR link before both 2.5G receivers have converged.
 * Observe the actual receiver bits, including transitions back to zero.
 * Bound qualification for partners that never supply these indications.
 */
static bool en8811h_rx_pending(struct en8811h_priv *priv, bool ready)
{
	if (!priv->verify_until)
		priv->verify_until = (jiffies + 3 * HZ) ?: 1;

	if (time_after_eq(jiffies, priv->verify_until)) {
		/* A late poll can also cover a completed stable interval. */
		if (!ready || !priv->ready_at ||
		    time_after(priv->ready_at, priv->verify_until))
			priv->phy_stats.rx_qual_timeout++;
		return false;
	}

	if (!ready) {
		priv->ready_at = 0;
		return true;
	}

	if (!priv->ready_at)
		priv->ready_at = (jiffies + msecs_to_jiffies(400)) ?: 1;

	return time_before(jiffies, priv->ready_at);
}

/* Replay the requested advertisements after MD32 has overwritten them.
 * __genphy_config_aneg() also restores the Clause 22 gigabit modes.
 * Keep the retry budget across a warm restart.
 */
static int en8811h_recover_training(struct phy_device *phydev, bool restart_mcu)
{
	struct en8811h_priv *priv = phydev->priv;
	int ret;

	en8811h_trace_event(phydev, restart_mcu ? "mcu" : "retrain");
	if (restart_mcu) {
		ret = en8811h_config_init(phydev);
		if (ret < 0)
			return ret;
	}

	ret = phy_clear_bits(phydev, MII_CTRL1000,
			     CTL1000_ENABLE_MASTER | CTL1000_AS_MASTER);
	if (ret < 0)
		return ret;

	ret = en8811h_set_2p5g_adv(phydev);
	if (ret < 0)
		return ret;

	ret = __genphy_config_aneg(phydev, true);
	if (ret < 0)
		return ret;

	/* Preserve the original partner deadline across both restarts. */
	priv->retry_stage = restart_mcu ? EN8811H_RETRY_AFTER_MCU : EN8811H_RETRY_AN;
	priv->fast_poll_until = jiffies + 25 * HZ;
	priv->fw_wait_until = 0;
	priv->verify_until = 0;
	priv->ready_at = 0;
	en8811h_clear_link(phydev);
	return 0;
}

/* Firmware 25062302 saves both modes before withdrawing them. Bit 22
 * requests an AN restart and can clear before the first poll. Bit 23
 * stays set until the firmware starts restoring the saved modes.
 */
static bool en8811h_fw_modes(struct phy_device *phydev, bool pending)
{
	u32 flags;

	if (air_phy_buckpbus_reg_read(phydev, EN8811H_DM_TRAINING, &flags) ||
	    flags == U32_MAX)
		return false;

	return (flags & EN8811H_DM_SAVED_MODES) == EN8811H_DM_SAVED_MODES &&
	       !!(flags & EN8811H_DM_RESTORE_PENDING) == pending;
}

/* Both cases require live 2.5G advertising. During a stalled restore
 * 1G is still missing. After fallback to 100M both modes must be back
 * and the current master/slave setting must match the status poll.
 */
static bool en8811h_modes_match(struct phy_device *phydev, bool pending)
{
	u16 expected = pending ? 0 : ADVERTISE_1000FULL;
	u16 mask = ADVERTISE_1000FULL;
	int ctl, adv;

	if (!linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseT_Full_BIT,
			       phydev->advertising) || !en8811h_fw_modes(phydev, pending))
		return false;

	if (!pending) {
		mask |= CTL1000_ENABLE_MASTER;
		if (phydev->master_slave_get == MASTER_SLAVE_CFG_MASTER_FORCE) {
			mask |= CTL1000_AS_MASTER;
			expected = mask;
		} else {
			mask |= CTL1000_PREFER_MASTER;
		}
	}
	ctl = phy_read(phydev, MII_CTRL1000);
	if (ctl < 0 || ctl == 0xffff || (ctl & mask) != expected)
		return false;

	adv = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_CTRL);
	return adv >= 0 && adv != 0xffff && (adv & MDIO_AN_10GBT_CTRL_ADV2_5G);
}

/* A switch back from 1G-only advertising can complete at 1G with
 * AN 7.32 still missing the requested 2.5G mode. The partner ability
 * comes from the vendor LPA here, as AN 7.33 can already be clear.
 */
static bool en8811h_missing_2p5g(struct phy_device *phydev)
{
	u32 flags;
	int adv;

	if (!phydev->autoneg_complete ||
	    !linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
			       phydev->lp_advertising))
		return false;

	adv = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_CTRL);
	if (adv < 0 || (adv & MDIO_AN_10GBT_CTRL_ADV2_5G))
		return false;

	return !air_phy_buckpbus_reg_read(phydev, EN8811H_DM_TRAINING, &flags) &&
	       !(flags & EN8811H_DM_RESTORE_PENDING);
}

static int en8811h_monitor_training(struct phy_device *phydev, int status)
{
	struct en8811h_priv *priv = phydev->priv;
	bool forced = phydev->master_slave_get == MASTER_SLAVE_CFG_MASTER_FORCE;
	bool preferred = phydev->master_slave_get == MASTER_SLAVE_CFG_SLAVE_PREFERRED;
	bool retrained = priv->retry_stage == EN8811H_RETRY_AN;
	bool can_retry = priv->retry_stage == EN8811H_RETRY_INITIAL || retrained;
	bool waiting = priv->fw_wait_until;
	bool timed_out = waiting && time_after_eq(jiffies, priv->fw_wait_until);
	bool valid = status >= 0 && status != 0xffff;
	bool fault = valid && (status & MDIO_AN_10GBT_STAT_MS_FAULT);
	bool c22_fault = phydev->master_slave_state == MASTER_SLAVE_STATE_ERR;
	bool ready = en8811h_rx_ready(status) && !c22_fault;
	bool seen = priv->lp_2p5g_expires &&
		    time_before_eq(jiffies, priv->lp_2p5g_expires);
	int ctl, ret;

	/* A missing AN sample cannot end an observed fault. */
	if (valid || c22_fault)
		en8811h_update_ms_fault(priv, fault || c22_fault);

	/* A receiver can lose lock seconds before carrier drops. Require a
	 * fresh stable interval before granting another set of retries.
	 */
	if (phydev->state == PHY_RUNNING) {
		if (!phydev->link || (phydev->speed == SPEED_2500 && !ready))
			priv->retry_rearm_at = 0;
		else if (!priv->retry_rearm_at)
			priv->retry_rearm_at = (jiffies + 5 * HZ) ?: 1;
		else if (time_after_eq(jiffies, priv->retry_rearm_at))
			priv->retry_stage = EN8811H_RETRY_INITIAL;
		return 0;
	}

	/* Training can span several AN exchanges. Date the ability
	 * from its last rising edge, not every poll of a latched bit.
	 * Keep fast polling and the retry budget independent of it.
	 */
	if (valid) {
		bool lp = status & MDIO_AN_10GBT_STAT_LP2_5G;

		if (!phydev->link && lp && !priv->lp_2p5g_asserted) {
			priv->lp_2p5g_expires = (jiffies + 25 * HZ) ?: 1;
			seen = true;
		} else if (!seen) {
			priv->lp_2p5g_expires = 0;
		}
		priv->lp_2p5g_asserted = lp;
	}

	/* Finish an observed withdrawal even if the partner deadline falls
	 * inside this window. Never refresh the deadline on a repeated poll.
	 */
	if (waiting)
		seen = true;
	if (timed_out)
		priv->fw_wait_until = 0;

	if (!phydev->link) {
		bool pending;

		priv->ready_at = 0;
		priv->verify_until = 0;
		if (c22_fault)
			fault = true;

		/* A forced role and missing gigabit advertisement can persist
		 * across NWAY_RST. If MD32 withdraws the restored mode again
		 * before link-up, use the remaining MCU retry here.
		 */
		if (!forced && (!preferred || !valid || fault))
			return 0;
		if (!can_retry || (!seen && !fault) ||
		    !linkmode_test_bit(ETHTOOL_LINK_MODE_1000baseT_Full_BIT,
				       phydev->advertising))
			return 0;

		ctl = phy_read(phydev, MII_CTRL1000);
		if (ctl < 0)
			return ctl;
		if (ctl & ADVERTISE_1000FULL)
			return 0;

		pending = !fault && en8811h_fw_modes(phydev, true);
		if (!forced && !pending)
			return 0;

		/* Count the first observation, including immediate recovery. */
		if (!waiting)
			priv->phy_stats.adv_withdrawn++;

		if (pending && !timed_out) {
			if (!waiting)
				priv->fw_wait_until = (jiffies + 5 * HZ) ?: 1;
			return 0;
		}
		return en8811h_recover_training(phydev, fault || retrained);
	}

	if (phydev->speed == SPEED_2500) {
		if (en8811h_rx_pending(priv, ready)) {
			en8811h_clear_link(phydev);
			return 0;
		}
		if (fault && forced && can_retry)
			return en8811h_recover_training(phydev, true);

		/* With both receivers down, rx_pending() only lets us through
		 * at timeout. Replaying AN alone can leave this link at 100M.
		 */
		if (can_retry && valid && !fault &&
		    !(status & (MDIO_AN_10GBT_STAT_LOCOK | MDIO_AN_10GBT_STAT_REMOK |
				MDIO_AN_10GBT_STAT_LP2_5G)) &&
		    linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				      phydev->lp_advertising) &&
		    en8811h_modes_match(phydev, true)) {
			priv->phy_stats.false_2p5g++;
			return en8811h_recover_training(phydev, true);
		}
	} else if (priv->retry_stage == EN8811H_RETRY_INITIAL &&
		   phydev->speed == SPEED_1000 && preferred && valid &&
		   !fault && !c22_fault && en8811h_missing_2p5g(phydev)) {
		priv->phy_stats.downshift_1g++;
		return en8811h_recover_training(phydev, false);
	} else if (can_retry && preferred && waiting && valid && !fault &&
		   !c22_fault && phydev->speed == SPEED_100 &&
		   en8811h_modes_match(phydev, false)) {
		/* MD32 can release forced master while it restores both modes.
		 * The 100M result still belongs to the withdrawn advertisement.
		 */
		priv->phy_stats.downshift_100m++;
		return en8811h_recover_training(phydev, retrained);
	} else if (can_retry && (forced || retrained) && seen &&
		   (phydev->speed == SPEED_100 ||
		    (phydev->speed == SPEED_1000 &&
		     !linkmode_test_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
					phydev->lp_advertising)))) {
		if (phydev->speed == SPEED_100)
			priv->phy_stats.downshift_100m++;
		else
			priv->phy_stats.downshift_1g++;
		return en8811h_recover_training(phydev, fault || retrained);
	} else if (priv->retry_stage == EN8811H_RETRY_AFTER_MCU &&
		   phydev->speed == SPEED_100 && forced && seen && valid && !fault &&
		   en8811h_modes_match(phydev, false)) {
		priv->phy_stats.downshift_100m++;
		ret = phy_clear_bits(phydev, MII_CTRL1000,
				     CTL1000_ENABLE_MASTER | CTL1000_AS_MASTER);
		if (ret < 0)
			return ret;

		priv->retry_stage = EN8811H_RETRY_DONE;
		return en8811h_restart_training(phydev);
	}

	priv->fw_wait_until = 0;
	priv->verify_until = 0;
	priv->ready_at = 0;
	priv->lp_2p5g_expires = 0;
	priv->lp_2p5g_asserted = false;
	priv->retry_rearm_at = 0;
	return 0;
}

static int en8811h_read_partner(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_phy_stats *stats = &priv->phy_stats;
	int stat1000, ret;

	if (phy_id_compare_model(phydev->phy_id, AN8811HB_PHY_ID)) {
		ret = genphy_read_master_slave(phydev);
		if (ret < 0)
			return ret;
		return genphy_read_lpa(phydev);
	}

	ret = genphy_read_master_slave_lpa(phydev, &stat1000);
	if (stat1000 >= 0 && stat1000 != U16_MAX) {
		stats->idle_sample = FIELD_GET(EN8811H_IDLE_ERROR_MASK, stat1000);
		stats->idle_errors += stats->idle_sample;
	} else {
		stats->read_errors++;
	}

	return ret;
}

static int en8811h_read_status(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;
	u32 pbus_value;
	int ret, val;
	bool monitor, recover;

	priv->phy_stats.idle_sample = -ENODATA;
	ret = genphy_update_link(phydev);
	if (priv->restore_2p5g_at) {
		int adv;

		if (!ret)
			en8811h_trace_event(phydev, NULL);
		if (!ret && !phydev->link && time_before(jiffies, priv->restore_2p5g_at))
			return 0;

		adv = en8811h_set_2p5g_adv(phydev);
		if (adv < 0)
			return adv;
		return ret ?: en8811h_restart_training(phydev);
	}
	if (ret)
		return ret;

	phydev->master_slave_get = MASTER_SLAVE_CFG_UNSUPPORTED;
	phydev->master_slave_state = MASTER_SLAVE_STATE_UNSUPPORTED;
	phydev->speed = SPEED_UNKNOWN;
	phydev->duplex = DUPLEX_UNKNOWN;
	phydev->pause = 0;
	phydev->asym_pause = 0;
	phydev->rate_matching = RATE_MATCH_PAUSE;

	monitor = en8811h_use_training(phydev);
	ret = en8811h_read_partner(phydev);
	if (ret == -ENOLINK && monitor && phy_polling_mode(phydev)) {
		/* A Clause 22 master/slave conflict is a negotiation outcome.
		 * Keep polling, including when the user selected a fixed role.
		 */
		phydev->link = false;
		phydev->autoneg_complete = false;
		phydev->master_slave_state = MASTER_SLAVE_STATE_ERR;
		linkmode_zero(phydev->lp_advertising);
		goto training;
	}
	if (ret == -ENOLINK)
		en8811h_update_ms_fault(priv, true);
	if (ret < 0)
		return ret;

	if (phy_id_compare_model(phydev->phy_id, AN8811HB_PHY_ID)) {
		val = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_STAT);
		if (val < 0)
			return val;
		linkmode_mod_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				 phydev->lp_advertising,
				 val & MDIO_AN_10GBT_STAT_LP2_5G);
	} else {
		/* Get link partner 2.5GBASE-T ability from vendor register */
		ret = air_phy_buckpbus_reg_read(phydev, EN8811H_2P5G_LPA,
						&pbus_value);
		if (ret < 0)
			return ret;
		linkmode_mod_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				 phydev->lp_advertising,
				 pbus_value & EN8811H_2P5G_LPA_2P5G);
	}

	if (!phydev->link)
		goto training;

	/* Get real speed from vendor register */
	val = phy_read(phydev, AIR_AUX_CTRL_STATUS);
	if (val < 0)
		return val;
	switch (val & AIR_AUX_CTRL_STATUS_SPEED_MASK) {
	case AIR_AUX_CTRL_STATUS_SPEED_2500:
		phydev->speed = SPEED_2500;
		break;
	case AIR_AUX_CTRL_STATUS_SPEED_1000:
		phydev->speed = SPEED_1000;
		break;
	case AIR_AUX_CTRL_STATUS_SPEED_100:
		phydev->speed = SPEED_100;
		break;
	case AIR_AUX_CTRL_STATUS_SPEED_10:
		phydev->speed = SPEED_10;
		break;
	}

	/* Firmware before version 24011202 has no vendor register 2P5G_LPA.
	 * Assume link partner advertised it if connected at 2500Mbps.
	 */
	if (priv->firmware_version < 0x24011202) {
		linkmode_mod_bit(ETHTOOL_LINK_MODE_2500baseT_Full_BIT,
				 phydev->lp_advertising,
				 phydev->speed == SPEED_2500);
	}

	/* Only supports full duplex */
	phydev->duplex = DUPLEX_FULL;

	if (monitor && phydev->autoneg_complete)
		phy_resolve_aneg_pause(phydev);

training:
	if (phydev->link && phydev->state != PHY_RUNNING)
		priv->fast_poll_until = jiffies + 5 * HZ;
	else if (!phydev->link && phydev->state == PHY_RUNNING)
		priv->fast_poll_until = jiffies + 25 * HZ;

	recover = en8811h_can_recover(phydev);
	if (!monitor || !recover) {
		en8811h_update_ms_fault(priv, phydev->master_slave_state == MASTER_SLAVE_STATE_ERR);
		en8811h_trace_event(phydev, NULL);
		if (recover)
			return en8811h_retry_downshift(phydev);
		return 0;
	}

	val = phy_read_mmd(phydev, MDIO_MMD_AN, MDIO_AN_10GBT_STAT);
	en8811h_diag_sample(priv->diag, phydev, val, NULL);

	return en8811h_monitor_training(phydev, val);
}

static int en8811h_clear_intr(struct phy_device *phydev)
{
	int ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, AIR_PHY_MCU_CMD_3,
			    AIR_PHY_MCU_CMD_3_DOCMD);
	if (ret < 0)
		return ret;

	ret = phy_write_mmd(phydev, MDIO_MMD_VEND1, AIR_PHY_MCU_CMD_4,
			    AIR_PHY_MCU_CMD_4_INTCLR);
	if (ret < 0)
		return ret;

	return 0;
}

static irqreturn_t en8811h_handle_interrupt(struct phy_device *phydev)
{
	int ret;

	ret = en8811h_clear_intr(phydev);
	if (ret < 0) {
		phy_error(phydev);
		return IRQ_NONE;
	}

	phy_trigger_machine(phydev);

	return IRQ_HANDLED;
}

static int en8811h_resume(struct phy_device *phydev)
{
	clk_restore_context();

	return genphy_resume(phydev);
}

static int en8811h_suspend(struct phy_device *phydev)
{
	clk_save_context();

	return genphy_suspend(phydev);
}

static int en8811h_stats_value(struct en8811h_phy_stats *stats, int value)
{
	if (value == U16_MAX)
		value = -EIO;
	if (value < 0)
		stats->read_errors++;
	return value;
}

static void en8811h_collect_stats(struct phy_device *phydev,
				  struct en8811h_stat_sample *sample)
{
	struct en8811h_priv *priv = phydev->priv;
	struct en8811h_phy_stats *stats = &priv->phy_stats;
	int ret;

	lockdep_assert_held(&phydev->lock);

	phy_lock_mdio_bus(phydev);
	ret = __phy_read_mmd(phydev, MDIO_MMD_PCS, MDIO_PCS_10GBRT_STAT1);
	sample->pcs_stat1 = en8811h_stats_value(stats, ret);
	ret = __phy_read_mmd(phydev, MDIO_MMD_PCS, MDIO_PCS_10GBRT_STAT2);
	sample->pcs_stat2 = en8811h_stats_value(stats, ret);
	ret = __phy_read_mmd(phydev, MDIO_MMD_PCS, MDIO_STAT2);
	sample->pcs_fault = en8811h_stats_value(stats, ret);
	ret = __phy_read_mmd(phydev, MDIO_MMD_PMAPMD, MDIO_STAT2);
	sample->pma_fault = en8811h_stats_value(stats, ret);
	phy_unlock_mdio_bus(phydev);

	if (sample->pcs_stat1 >= 0)
		stats->pcs_stat1 = sample->pcs_stat1;
	if (sample->pcs_stat2 >= 0) {
		stats->pcs_errored_blocks += FIELD_GET(MDIO_PCS_10GBRT_STAT2_ERR,
						       sample->pcs_stat2);
		stats->pcs_ber = FIELD_GET(MDIO_PCS_10GBRT_STAT2_BER, sample->pcs_stat2);
		stats->pcs_ber_total += stats->pcs_ber;
	}
	if (sample->pcs_fault >= 0) {
		bool rx = sample->pcs_fault & MDIO_STAT2_RXFAULT;
		bool tx = sample->pcs_fault & MDIO_STAT2_TXFAULT;

		if (stats->pcs_valid && rx && !stats->pcs_rx_fault)
			stats->pcs_rx_fault_events++;
		if (stats->pcs_valid && tx && !stats->pcs_tx_fault)
			stats->pcs_tx_fault_events++;
		stats->pcs_fault_raw = sample->pcs_fault;
		stats->pcs_rx_fault = rx;
		stats->pcs_tx_fault = tx;
		stats->pcs_valid = true;
	}
	if (sample->pma_fault >= 0) {
		bool rx = sample->pma_fault & MDIO_STAT2_RXFAULT;
		bool tx = sample->pma_fault & MDIO_STAT2_TXFAULT;

		if (stats->pma_valid && rx && !stats->pma_rx_fault)
			stats->pma_rx_fault_events++;
		if (stats->pma_valid && tx && !stats->pma_tx_fault)
			stats->pma_tx_fault_events++;
		stats->pma_rx_fault = rx;
		stats->pma_tx_fault = tx;
		stats->pma_valid = true;
	}
}

static int en8811h_update_stats(struct phy_device *phydev)
{
	struct en8811h_stat_sample sample;

	/* Optional counters must not drive the PHY state machine into PHY_ERROR. */
	en8811h_collect_stats(phydev, &sample);
	return 0;
}

static void en8811h_get_phy_stats(struct phy_device *phydev,
				  struct ethtool_eth_phy_stats *eth_stats,
				  struct ethtool_phy_stats *stats)
{
	struct en8811h_phy_stats *phy_stats =
		&((struct en8811h_priv *)phydev->priv)->phy_stats;

	(void)en8811h_update_stats(phydev);

	/* PCS blocks and fault transitions have no one-to-one frame mapping. */
	eth_stats->SymbolErrorDuringCarrier = phy_stats->idle_errors;
}

static const char * const en8811h_stat_names[EN8811H_STAT_COUNT] = {
	[EN8811H_STAT_PCS_BLOCK_LOCK] = "pcs_block_lock",
	[EN8811H_STAT_PCS_HIGH_BER] = "pcs_high_ber",
	[EN8811H_STAT_PCS_ERRORED_BLOCKS] = "pcs_errored_blocks",
	[EN8811H_STAT_PCS_BER] = "pcs_ber",
	[EN8811H_STAT_PCS_BER_TOTAL] = "pcs_ber_total",
	[EN8811H_STAT_PCS_RX_FAULT_EVENTS] = "pcs_rx_fault_events",
	[EN8811H_STAT_PCS_TX_FAULT_EVENTS] = "pcs_tx_fault_events",
	[EN8811H_STAT_PMA_RX_FAULT_EVENTS] = "pma_rx_fault_events",
	[EN8811H_STAT_PMA_TX_FAULT_EVENTS] = "pma_tx_fault_events",
	[EN8811H_STAT_IDLE_ERRORS] = "idle_errors",
	[EN8811H_STAT_READ_ERRORS] = "phy_stats_read_errors",
	[EN8811H_STAT_PCS_RX_FAULT] = "pcs_rx_fault",
	[EN8811H_STAT_PCS_TX_FAULT] = "pcs_tx_fault",
	[EN8811H_STAT_PMA_RX_FAULT] = "pma_rx_fault",
	[EN8811H_STAT_PMA_TX_FAULT] = "pma_tx_fault",
	[EN8811H_STAT_MS_FAULT] = "ms_fault",
	[EN8811H_STAT_RX_QUAL_TIMEOUT] = "rx_qual_timeout",
	[EN8811H_STAT_ADV_WITHDRAWN] = "adv_withdrawn",
	[EN8811H_STAT_FALSE_2P5G] = "false_2p5g",
	[EN8811H_STAT_DOWNSHIFT_100M] = "downshift_100m",
	[EN8811H_STAT_DOWNSHIFT_1G] = "downshift_1g",
};

static int en8811h_get_sset_count(struct phy_device *phydev)
{
	return ARRAY_SIZE(en8811h_stat_names);
}

static void en8811h_get_strings(struct phy_device *phydev, u8 *data)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(en8811h_stat_names); i++)
		strscpy(data + i * ETH_GSTRING_LEN, en8811h_stat_names[i],
			ETH_GSTRING_LEN);
}

static void en8811h_get_stats(struct phy_device *phydev,
			      struct ethtool_stats *stats, u64 *data)
{
	struct en8811h_phy_stats *phy_stats =
		&((struct en8811h_priv *)phydev->priv)->phy_stats;

	(void)en8811h_update_stats(phydev);
	data[EN8811H_STAT_PCS_BLOCK_LOCK] =
		!!(phy_stats->pcs_stat1 & MDIO_PCS_10GBRT_STAT1_BLKLK);
	data[EN8811H_STAT_PCS_HIGH_BER] =
		!!(phy_stats->pcs_stat1 & EN8811H_PCS_STAT1_HI_BER);
	data[EN8811H_STAT_PCS_ERRORED_BLOCKS] = phy_stats->pcs_errored_blocks;
	data[EN8811H_STAT_PCS_BER] = phy_stats->pcs_ber;
	data[EN8811H_STAT_PCS_BER_TOTAL] = phy_stats->pcs_ber_total;
	data[EN8811H_STAT_PCS_RX_FAULT_EVENTS] = phy_stats->pcs_rx_fault_events;
	data[EN8811H_STAT_PCS_TX_FAULT_EVENTS] = phy_stats->pcs_tx_fault_events;
	data[EN8811H_STAT_PMA_RX_FAULT_EVENTS] = phy_stats->pma_rx_fault_events;
	data[EN8811H_STAT_PMA_TX_FAULT_EVENTS] = phy_stats->pma_tx_fault_events;
	data[EN8811H_STAT_IDLE_ERRORS] = phy_stats->idle_errors;
	data[EN8811H_STAT_READ_ERRORS] = phy_stats->read_errors;
	data[EN8811H_STAT_PCS_RX_FAULT] = phy_stats->pcs_rx_fault;
	data[EN8811H_STAT_PCS_TX_FAULT] = phy_stats->pcs_tx_fault;
	data[EN8811H_STAT_PMA_RX_FAULT] = phy_stats->pma_rx_fault;
	data[EN8811H_STAT_PMA_TX_FAULT] = phy_stats->pma_tx_fault;
	data[EN8811H_STAT_MS_FAULT] = phy_stats->ms_fault;
	data[EN8811H_STAT_RX_QUAL_TIMEOUT] = phy_stats->rx_qual_timeout;
	data[EN8811H_STAT_ADV_WITHDRAWN] = phy_stats->adv_withdrawn;
	data[EN8811H_STAT_FALSE_2P5G] = phy_stats->false_2p5g;
	data[EN8811H_STAT_DOWNSHIFT_100M] = phy_stats->downshift_100m;
	data[EN8811H_STAT_DOWNSHIFT_1G] = phy_stats->downshift_1g;
}

static int en8811h_get_mse_capability(struct phy_device *phydev,
				      struct phy_mse_capability *cap)
{
	int ret;

	ret = en8811h_mse_check_link(phydev);
	if (ret)
		return ret;

	*cap = (struct phy_mse_capability) {
		.max_average_mse = U16_MAX,
		.supported_caps = PHY_MSE_CAP_CHANNEL_A |
				  PHY_MSE_CAP_CHANNEL_B |
				  PHY_MSE_CAP_CHANNEL_C |
				  PHY_MSE_CAP_CHANNEL_D |
				  PHY_MSE_CAP_WORST_CHANNEL |
				  PHY_MSE_CAP_AVG,
	};

	return 0;
}

static int en8811h_get_mse_snapshot(struct phy_device *phydev,
				    enum phy_mse_channel channel,
				    struct phy_mse_snapshot *snapshot)
{
	struct phy_mse_snapshot result = {};
	u16 raw[EN8811H_MSE_REG_COUNT];
	u32 sum = 0;
	int ret;

	if (channel < PHY_MSE_CHANNEL_A || channel > PHY_MSE_CHANNEL_WORST)
		return -EOPNOTSUPP;

	ret = en8811h_read_mse_raw(phydev, raw);
	if (ret)
		return ret;

	if (channel <= PHY_MSE_CHANNEL_D) {
		result.average_mse = raw[channel];
	} else {
		for (unsigned int i = 0; i < EN8811H_MSE_REG_COUNT; i++)
			sum += raw[i];
		if (channel == PHY_MSE_CHANNEL_WORST) {
			result.average_mse = raw[0];
			for (unsigned int i = 1; i < EN8811H_MSE_REG_COUNT; i++)
				result.average_mse = max_t(u16, result.average_mse, raw[i]);
		} else {
			result.average_mse = sum / EN8811H_MSE_REG_COUNT;
		}
	}

	*snapshot = result;
	return 0;
}

static void an8811hb_remove(struct phy_device *phydev)
{
	struct en8811h_priv *priv = phydev->priv;

	if (priv->pbusdev) {
		mdio_device_remove(priv->pbusdev);
		mdio_device_free(priv->pbusdev);
	}
}

static struct phy_driver en8811h_driver[] = {
{
	PHY_ID_MATCH_MODEL(EN8811H_PHY_ID),
	.name			= "Airoha EN8811H",
	.flags			= PHY_POLL_CABLE_TEST,
	.cable_test_start	= en8811h_cable_start,
	.cable_test_get_status	= en8811h_cable_status,
	.probe			= en8811h_probe,
	.remove			= en8811h_remove,
	.get_next_update_time	= en8811h_get_next_update_time,
	.get_features		= en8811h_get_features,
	.config_init		= en8811h_config_init,
	.get_rate_matching	= en8811h_get_rate_matching,
	.config_aneg		= en8811h_config_aneg,
	.read_status		= en8811h_read_status,
	.update_stats		= en8811h_update_stats,
	.get_phy_stats		= en8811h_get_phy_stats,
	.get_sset_count		= en8811h_get_sset_count,
	.get_strings		= en8811h_get_strings,
	.get_stats		= en8811h_get_stats,
	.get_mse_capability	= en8811h_get_mse_capability,
	.get_mse_snapshot	= en8811h_get_mse_snapshot,
	.resume			= en8811h_resume,
	.suspend		= en8811h_suspend,
	.config_intr		= en8811h_clear_intr,
	.handle_interrupt	= en8811h_handle_interrupt,
	.led_hw_is_supported	= en8811h_led_hw_is_supported,
	.read_page		= air_phy_read_page,
	.write_page		= air_phy_write_page,
	.led_blink_set		= air_led_blink_set,
	.led_brightness_set	= air_led_brightness_set,
	.led_hw_control_set	= air_led_hw_control_set,
	.led_hw_control_get	= air_led_hw_control_get,
},
{
	PHY_ID_MATCH_MODEL(AN8811HB_PHY_ID),
	.name			= "Airoha AN8811HB",
	.probe			= an8811hb_probe,
	.remove			= an8811hb_remove,
	.get_features		= en8811h_get_features,
	.config_init		= an8811hb_config_init,
	.get_rate_matching	= en8811h_get_rate_matching,
	.config_aneg		= en8811h_config_aneg,
	.read_status		= en8811h_read_status,
	.resume			= en8811h_resume,
	.suspend		= en8811h_suspend,
	.config_intr		= en8811h_clear_intr,
	.handle_interrupt	= en8811h_handle_interrupt,
	.led_hw_is_supported	= en8811h_led_hw_is_supported,
	.read_page		= air_phy_read_page,
	.write_page		= air_phy_write_page,
	.led_blink_set		= air_led_blink_set,
	.led_brightness_set	= air_led_brightness_set,
	.led_hw_control_set	= air_led_hw_control_set,
	.led_hw_control_get	= air_led_hw_control_get,
} };

module_phy_driver(en8811h_driver);

static const struct mdio_device_id __maybe_unused en8811h_tbl[] = {
	{ PHY_ID_MATCH_MODEL(EN8811H_PHY_ID) },
	{ PHY_ID_MATCH_MODEL(AN8811HB_PHY_ID) },
	{ }
};

MODULE_DEVICE_TABLE(mdio, en8811h_tbl);
MODULE_FIRMWARE(EN8811H_MD32_DM);
MODULE_FIRMWARE(EN8811H_MD32_DSP);
MODULE_FIRMWARE(AN8811HB_MD32_DM);
MODULE_FIRMWARE(AN8811HB_MD32_DSP);

MODULE_DESCRIPTION("Airoha EN8811H and AN8811HB PHY drivers");
MODULE_AUTHOR("Airoha");
MODULE_AUTHOR("Eric Woudstra <ericwouds@gmail.com>");
MODULE_LICENSE("GPL");
