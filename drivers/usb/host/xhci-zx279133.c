// SPDX-License-Identifier: GPL-2.0
/* ZX279133 USB TOP, PHY and CCI setup, adapted from ZWRT's xHCI glue. */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/mfd/syscon.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include "xhci.h"
#include "xhci-plat.h"

#define ZX_USB_TOP_PORT0_CLK_RST	0x00
#define ZX_USB_TOP_PORT0_PHY_CTRL	0x04
#define ZX_USB_TOP_PORT1_CLK_RST	0x08
#define ZX_USB_TOP_PORT1_PHY_CTRL	0x0c
#define ZX_USB_TOP_MODE			0x14
#define ZX_USB_TOP_AXI0			0x1c
#define ZX_USB_TOP_AXI1			0x20

#define ZX_USB_CLK_RST_ENABLE		0x07U
#define ZX_USB_PHY_CTRL_STEP1		0x70U
#define ZX_USB_PHY_CTRL_STEP2		0x72U
#define ZX_USB_PHY_CTRL_STEP3		0x0cU
#define ZX_USB_PHY_CTRL_STEP4		0x0dU
#define ZX_USB_PHY_CTRL_READY_MASK	0x7fU
#define ZX_USB_MODE_ZX133_MASK		0x1fU
#define ZX_USB_MODE_ZX133_VAL		0x07U
#define ZX_USB_AXI_COHERENT_VAL		0x20022002U

#define ZX_USB_CCI_S2_SNOOP_EN		BIT(0)
#define ZX_USB_CCI_S2_ENABLE		0x40000001U

#define ZX_USB_XHCI_WRAPPER_OFF		0x20b0
#define ZX_USB_XHCI_WRAPPER_BIT		BIT(26)

#define ZX_USB_PHY_TRIM_OFF		0x14
#define ZX_USB_PHY_TRIM_ZX133_BIT	BIT(6)

/* The two controllers share one reset line and TOP register bank. */
static DEFINE_MUTEX(zx279133_usb_lock);
static unsigned int zx279133_usb_users;

static void xhci_zx279133_set_wrapper_bit(struct usb_hcd *hcd)
{
	u32 val;

	if (hcd->rsrc_len >= ZX_USB_XHCI_WRAPPER_OFF + 4) {
		val = readl(hcd->regs + ZX_USB_XHCI_WRAPPER_OFF);
		if (!(val & ZX_USB_XHCI_WRAPPER_BIT)) {
			writel(val | ZX_USB_XHCI_WRAPPER_BIT,
			       hcd->regs + ZX_USB_XHCI_WRAPPER_OFF);
			/* Flush posted MMIO write before xHCI DMA/ring ops */
			readl(hcd->regs + ZX_USB_XHCI_WRAPPER_OFF);
		}
	}
}

static void xhci_zx279133_plat_start(struct usb_hcd *hcd)
{
	if (!usb_hcd_is_primary_hcd(hcd))
		return;

	/* Re-assert wrapper bit in case xhci_reset() (USBCMD.HCRST) cleared it */
	xhci_zx279133_set_wrapper_bit(hcd);
}

static int xhci_zx279133_post_resume_quirk(struct usb_hcd *hcd)
{
	/* Re-assert wrapper bit in case xhci_resume() triggered a reset */
	xhci_zx279133_set_wrapper_bit(hcd);
	return 0;
}

static int zx279133_usb_power_on(struct usb_hcd *hcd, struct regmap *top,
				 unsigned int port)
{
	struct xhci_hcd *xhci = hcd_to_xhci(hcd);
	u32 clk = port ? ZX_USB_TOP_PORT1_CLK_RST : ZX_USB_TOP_PORT0_CLK_RST;
	u32 phy = port ? ZX_USB_TOP_PORT1_PHY_CTRL : ZX_USB_TOP_PORT0_PHY_CTRL;
	u32 rst, ctrl, mode;
	int ret;

	ret = regmap_read(top, clk, &rst);
	if (ret)
		return ret;
	ret = regmap_read(top, phy, &ctrl);
	if (ret)
		return ret;
	ret = regmap_read(top, ZX_USB_TOP_MODE, &mode);
	if (ret)
		return ret;
	if ((rst & ZX_USB_CLK_RST_ENABLE) == ZX_USB_CLK_RST_ENABLE &&
	    (ctrl & ZX_USB_PHY_CTRL_READY_MASK) == ZX_USB_PHY_CTRL_READY_MASK &&
	    (mode & ZX_USB_MODE_ZX133_VAL) == ZX_USB_MODE_ZX133_VAL)
		return 0;

	/* The bootloader can leave both ports gated after usb_close(). */
	if (!zx279133_usb_users) {
		ret = reset_control_assert(xhci->reset);
		if (ret)
			return ret;
		usleep_range(1600, 2000);
		ret = reset_control_deassert(xhci->reset);
		if (ret)
			return ret;
		usleep_range(100, 200);
	}
	ret = regmap_update_bits(top, ZX_USB_TOP_MODE, ZX_USB_MODE_ZX133_MASK,
				 ZX_USB_MODE_ZX133_VAL);
	if (ret)
		return ret;
	usleep_range(1600, 2000);

	/* Release power, POR and PLL in the firmware's order. */
	ret = regmap_read(top, phy, &ctrl);
	if (ret)
		return ret;
	ret = regmap_write(top, phy, ctrl | ZX_USB_PHY_CTRL_STEP1);
	if (ret)
		return ret;
	usleep_range(1600, 2000);
	ret = regmap_write(top, phy, ctrl | ZX_USB_PHY_CTRL_STEP2);
	if (ret)
		return ret;
	usleep_range(1600, 2000);
	ret = regmap_read(top, phy, &ctrl);
	if (ret)
		return ret;
	ret = regmap_write(top, phy, ctrl | ZX_USB_PHY_CTRL_STEP3);
	if (ret)
		return ret;
	msleep(16);
	ret = regmap_write(top, phy, ctrl | ZX_USB_PHY_CTRL_STEP4);
	if (ret)
		return ret;
	msleep(16);
	ret = regmap_write(top, clk, ZX_USB_CLK_RST_ENABLE);
	if (ret)
		return ret;
	usleep_range(100, 200);
	return 0;
}

static void zx279133_usb_release(void *data)
{
	guard(mutex)(&zx279133_usb_lock);
	zx279133_usb_users--;
}

static int zx279133_usb_init(struct usb_hcd *hcd)
{
	struct device *dev = hcd->self.controller;
	struct device_node *np = dev->of_node;
	struct regmap *top, *phy, *cci;
	struct clk *clk;
	u32 port, snoop;
	int ret;

	if (!usb_hcd_is_primary_hcd(hcd))
		return 0;

	if (of_property_read_u32(np, "zte,usb-port", &port) || port > 1)
		return -EINVAL;
	clk = devm_clk_get_enabled(dev, "cci");
	if (IS_ERR(clk))
		return PTR_ERR(clk);
	top = syscon_regmap_lookup_by_phandle(np, "zte,usb-top");
	if (IS_ERR(top))
		return PTR_ERR(top);
	phy = syscon_regmap_lookup_by_phandle(np, "zte,usb-phy");
	if (IS_ERR(phy))
		return PTR_ERR(phy);
	cci = syscon_regmap_lookup_by_phandle(np, "zte,usb-cci");
	if (IS_ERR(cci))
		return PTR_ERR(cci);

	scoped_guard(mutex, &zx279133_usb_lock) {
		ret = zx279133_usb_power_on(hcd, top, port);
		if (ret)
			return ret;
		xhci_zx279133_set_wrapper_bit(hcd);
		ret = regmap_set_bits(phy, ZX_USB_PHY_TRIM_OFF, ZX_USB_PHY_TRIM_ZX133_BIT);
		if (ret)
			return ret;

		/* Direct bootm skips the zxboot AXI coherency setup. */
		ret = regmap_write(top, port ? ZX_USB_TOP_AXI1 : ZX_USB_TOP_AXI0,
				   ZX_USB_AXI_COHERENT_VAL);
		if (ret)
			return ret;
		ret = regmap_read(cci, 0, &snoop);
		if (ret)
			return ret;
		if (!(snoop & ZX_USB_CCI_S2_SNOOP_EN)) {
			ret = regmap_write(cci, 0, ZX_USB_CCI_S2_ENABLE);
			if (ret)
				return ret;
		}
		zx279133_usb_users++;
	}

	return devm_add_action_or_reset(dev, zx279133_usb_release, NULL);
}

const struct xhci_plat_priv xhci_plat_zx279133 = {
	.quirks = XHCI_TRB_OVERFETCH | XHCI_NO_SOFT_RETRY,
	.init_quirk = zx279133_usb_init,
	.plat_start = xhci_zx279133_plat_start,
	.post_resume_quirk = xhci_zx279133_post_resume_quirk,
};
