// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2024 AIROHA Inc
 * Author: Lorenzo Bianconi <lorenzo@kernel.org>
 */
#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/if_arp.h>
#include <linux/if_vlan.h>
#include <linux/module.h>
#include <linux/of_net.h>
#include <linux/pcs-airoha.h>
#include <linux/phylink.h>
#include <linux/platform_device.h>
#include <linux/rtnetlink.h>
#include <linux/tcp.h>
#include <net/page_pool.h>
#include <uapi/linux/ppp_defs.h>

#include "airoha_regs.h"
#include "airoha_eth.h"
#include "airoha_wed.h"
#include "airoha_pon_retire.h"

u32 airoha_rr(void __iomem *base, u32 offset)
{
	return readl(base + offset);
}

void airoha_wr(void __iomem *base, u32 offset, u32 val)
{
	writel(val, base + offset);
}

u32 airoha_rmw(void __iomem *base, u32 offset, u32 mask, u32 val)
{
	val |= (airoha_rr(base, offset) & ~mask);
	airoha_wr(base, offset, val);

	return val;
}

static void airoha_qdma_set_irqmask(struct airoha_irq_bank *irq_bank,
				    int index, u32 clear, u32 set)
{
	struct airoha_qdma *qdma = irq_bank->qdma;
	int bank = irq_bank - &qdma->irq_banks[0];
	unsigned long flags;

	if (WARN_ON_ONCE(index >= ARRAY_SIZE(irq_bank->irqmask)))
		return;

	spin_lock_irqsave(&irq_bank->irq_lock, flags);

	irq_bank->irqmask[index] &= ~clear;
	irq_bank->irqmask[index] |= set;
	airoha_qdma_wr(qdma, REG_INT_ENABLE(bank, index),
		       irq_bank->irqmask[index]);
	/* Read irq_enable register in order to guarantee the update above
	 * completes in the spinlock critical section.
	 */
	airoha_qdma_rr(qdma, REG_INT_ENABLE(bank, index));

	spin_unlock_irqrestore(&irq_bank->irq_lock, flags);
}

static void airoha_qdma_irq_enable(struct airoha_irq_bank *irq_bank,
				   int index, u32 mask)
{
	airoha_qdma_set_irqmask(irq_bank, index, 0, mask);
}

static void airoha_qdma_irq_disable(struct airoha_irq_bank *irq_bank,
				    int index, u32 mask)
{
	airoha_qdma_set_irqmask(irq_bank, index, mask, 0);
}

static void airoha_set_gdm_port_fwd_cfg(struct airoha_eth *eth, u32 addr,
					u32 val)
{
	airoha_fe_rmw(eth, addr, GDM_OCFQ_MASK,
		      FIELD_PREP(GDM_OCFQ_MASK, val));
	airoha_fe_rmw(eth, addr, GDM_MCFQ_MASK,
		      FIELD_PREP(GDM_MCFQ_MASK, val));
	airoha_fe_rmw(eth, addr, GDM_BCFQ_MASK,
		      FIELD_PREP(GDM_BCFQ_MASK, val));
	airoha_fe_rmw(eth, addr, GDM_UCFQ_MASK,
		      FIELD_PREP(GDM_UCFQ_MASK, val));
}

static void airoha_fe_maccr_init(struct airoha_eth *eth)
{
	int p;

	for (p = 1; p <= ARRAY_SIZE(eth->ports); p++) {
		airoha_fe_set(eth, REG_GDM_FWD_CFG(p),
			      GDM_TCP_CKSUM_MASK | GDM_UDP_CKSUM_MASK |
			      GDM_IP4_CKSUM_MASK | GDM_DROP_CRC_ERR_MASK);
		airoha_fe_rmw(eth, REG_GDM_LEN_CFG(p),
			      GDM_SHORT_LEN_MASK | GDM_LONG_LEN_MASK,
			      FIELD_PREP(GDM_SHORT_LEN_MASK, 60) |
			      FIELD_PREP(GDM_LONG_LEN_MASK, AIROHA_MAX_RX_SIZE));
	}

	airoha_fe_rmw(eth, REG_CDM_VLAN_CTRL(1), CDM_VLAN_MASK,
		      FIELD_PREP(CDM_VLAN_MASK, 0x8100));

	airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PAD);
}

static void airoha_fe_vip_setup(struct airoha_eth *eth)
{
	airoha_fe_wr(eth, REG_FE_VIP_PATN(3), ETH_P_PPP_DISC);
	airoha_fe_wr(eth, REG_FE_VIP_EN(3), PATN_FCPU_EN_MASK | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(4), PPP_LCP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(4),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(6), PPP_IPCP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(6),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(7), PPP_CHAP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(7),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	/* BOOTP (0x43) */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(8), 0x43);
	airoha_fe_wr(eth, REG_FE_VIP_EN(8),
		     PATN_FCPU_EN_MASK | PATN_SP_EN_MASK |
		     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);

	/* BOOTP (0x44) */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(9), 0x44);
	airoha_fe_wr(eth, REG_FE_VIP_EN(9),
		     PATN_FCPU_EN_MASK | PATN_SP_EN_MASK |
		     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);

	/* ISAKMP */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(10), 0x1f401f4);
	airoha_fe_wr(eth, REG_FE_VIP_EN(10),
		     PATN_FCPU_EN_MASK | PATN_DP_EN_MASK | PATN_SP_EN_MASK |
		     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(11), PPP_IPV6CP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(11),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	/* DHCPv6 */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(12), 0x2220223);
	airoha_fe_wr(eth, REG_FE_VIP_EN(12),
		     PATN_FCPU_EN_MASK | PATN_DP_EN_MASK | PATN_SP_EN_MASK |
		     FIELD_PREP(PATN_TYPE_MASK, 4) | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(19), PPP_PAP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(19),
		     PATN_FCPU_EN_MASK | FIELD_PREP(PATN_TYPE_MASK, 1) |
		     PATN_EN_MASK);

	/* ETH->ETH_P_1905 (0x893a) */
	airoha_fe_wr(eth, REG_FE_VIP_PATN(20), 0x893a);
	airoha_fe_wr(eth, REG_FE_VIP_EN(20),
		     PATN_FCPU_EN_MASK | PATN_EN_MASK);

	airoha_fe_wr(eth, REG_FE_VIP_PATN(21), ETH_P_LLDP);
	airoha_fe_wr(eth, REG_FE_VIP_EN(21),
		     PATN_FCPU_EN_MASK | PATN_EN_MASK);
}

static u32 airoha_fe_get_pse_queue_rsv_pages(struct airoha_eth *eth,
					     u32 port, u32 queue)
{
	/* A read command contains only the port and queue selectors. */
	airoha_fe_wr(eth, REG_FE_PSE_QUEUE_CFG_WR,
		     FIELD_PREP(PSE_CFG_PORT_ID_MASK, port) |
		     FIELD_PREP(PSE_CFG_QUEUE_ID_MASK, queue));

	return airoha_fe_get(eth, REG_FE_PSE_QUEUE_CFG_VAL,
			     PSE_CFG_OQ_RSV_MASK);
}

static void airoha_fe_set_pse_queue_rsv_pages(struct airoha_eth *eth,
					      u32 port, u32 queue, u32 val)
{
	airoha_fe_rmw(eth, REG_FE_PSE_QUEUE_CFG_VAL, PSE_CFG_OQ_RSV_MASK,
		      FIELD_PREP(PSE_CFG_OQ_RSV_MASK, val));
	airoha_fe_rmw(eth, REG_FE_PSE_QUEUE_CFG_WR,
		      PSE_CFG_PORT_ID_MASK | PSE_CFG_QUEUE_ID_MASK |
		      PSE_CFG_WR_EN_MASK | PSE_CFG_OQRSV_SEL_MASK,
		      FIELD_PREP(PSE_CFG_PORT_ID_MASK, port) |
		      FIELD_PREP(PSE_CFG_QUEUE_ID_MASK, queue) |
		      PSE_CFG_WR_EN_MASK | PSE_CFG_OQRSV_SEL_MASK);
}

static u32 airoha_fe_get_pse_all_rsv(struct airoha_eth *eth)
{
	return airoha_fe_get(eth, REG_FE_PSE_BUF_SET, PSE_ALLRSV_MASK);
}

static int airoha_fe_set_pse_oq_rsv(struct airoha_eth *eth,
				    u32 port, u32 queue, u32 val)
{
	u32 orig_val = airoha_fe_get_pse_queue_rsv_pages(eth, port, queue);
	u32 tmp, all_rsv, fq_limit;

	airoha_fe_set_pse_queue_rsv_pages(eth, port, queue, val);

	/* modify all rsv */
	all_rsv = airoha_fe_get_pse_all_rsv(eth);
	all_rsv += (val - orig_val);
	airoha_fe_rmw(eth, REG_FE_PSE_BUF_SET, PSE_ALLRSV_MASK,
		      FIELD_PREP(PSE_ALLRSV_MASK, all_rsv));

	/* modify hthd */
	fq_limit = airoha_fe_get(eth, PSE_FQ_CFG, PSE_FQ_LIMIT_MASK);
	tmp = fq_limit - all_rsv - 0x20;
	airoha_fe_rmw(eth, REG_PSE_SHARE_USED_THD,
		      PSE_SHARE_USED_HTHD_MASK,
		      FIELD_PREP(PSE_SHARE_USED_HTHD_MASK, tmp));

	tmp = fq_limit - all_rsv - 0x100;
	airoha_fe_rmw(eth, REG_PSE_SHARE_USED_THD,
		      PSE_SHARE_USED_MTHD_MASK,
		      FIELD_PREP(PSE_SHARE_USED_MTHD_MASK, tmp));
	tmp = (3 * tmp) >> 2;
	airoha_fe_rmw(eth, REG_FE_PSE_BUF_SET,
		      PSE_SHARE_USED_LTHD_MASK,
		      FIELD_PREP(PSE_SHARE_USED_LTHD_MASK, tmp));

	return 0;
}

static void airoha_fe_pse_ports_init(struct airoha_eth *eth)
{
	const u32 pse_port_num_queues[] = {
		[FE_PSE_PORT_CDM1] = 6,
		[FE_PSE_PORT_GDM1] = 6,
		[FE_PSE_PORT_GDM2] = 32,
		[FE_PSE_PORT_GDM3] = 6,
		[FE_PSE_PORT_PPE1] = 4,
		[FE_PSE_PORT_CDM2] = 6,
		[FE_PSE_PORT_CDM3] = 8,
		[FE_PSE_PORT_CDM4] = 10,
		[FE_PSE_PORT_PPE2] = 4,
		[FE_PSE_PORT_GDM4] = 2,
		[FE_PSE_PORT_CDM5] = 2,
	};
	int q;

	/* Hardware omits PPE2's reset reservations from the shared total.
	 * Account for them once, before applying per-queue deltas.
	 */
	if (IS_ENABLED(CONFIG_NET_AIROHA_PPE)) {
		u32 all_rsv = airoha_fe_get_pse_all_rsv(eth);

		all_rsv += PSE_RSV_PAGES * pse_port_num_queues[FE_PSE_PORT_PPE2];
		airoha_fe_rmw(eth, REG_FE_PSE_BUF_SET, PSE_ALLRSV_MASK,
			      FIELD_PREP(PSE_ALLRSV_MASK, all_rsv));
	}

	/* CDM1 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM1]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM1, q,
					 PSE_QUEUE_RSV_PAGES);
	/* GDM1 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_GDM1]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM1, q,
					 PSE_QUEUE_RSV_PAGES);
	/* GDM2 */
	for (q = 6; q < pse_port_num_queues[FE_PSE_PORT_GDM2]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM2, q, 0);
	/* GDM3 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_GDM3]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM3, q,
					 PSE_QUEUE_RSV_PAGES);
	/* Both engines reserve pages for the first half of their queues. */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_PPE1]; q++) {
		u32 pages = q < pse_port_num_queues[FE_PSE_PORT_PPE1] / 2 ?
			    PSE_QUEUE_RSV_PAGES : 0;

		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_PPE1, q, pages);
		if (IS_ENABLED(CONFIG_NET_AIROHA_PPE))
			airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_PPE2, q, pages);
	}
	/* CDM2 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM2]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM2, q,
					 PSE_QUEUE_RSV_PAGES);
	/* CDM3 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM3] - 1; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM3, q, 0);
	/* CDM4 */
	for (q = 4; q < pse_port_num_queues[FE_PSE_PORT_CDM4]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM4, q,
					 PSE_QUEUE_RSV_PAGES);
	/* GDM4 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_GDM4]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_GDM4, q,
					 PSE_QUEUE_RSV_PAGES);
	/* CDM5 */
	for (q = 0; q < pse_port_num_queues[FE_PSE_PORT_CDM5]; q++)
		airoha_fe_set_pse_oq_rsv(eth, FE_PSE_PORT_CDM5, q,
					 PSE_QUEUE_RSV_PAGES);
}

static int airoha_fe_mc_vlan_clear(struct airoha_eth *eth)
{
	int i;

	for (i = 0; i < AIROHA_FE_MC_MAX_VLAN_TABLE; i++) {
		int err, j;
		u32 val;

		airoha_fe_wr(eth, REG_MC_VLAN_DATA, 0x0);

		val = FIELD_PREP(MC_VLAN_CFG_TABLE_ID_MASK, i) |
		      MC_VLAN_CFG_TABLE_SEL_MASK | MC_VLAN_CFG_RW_MASK;
		airoha_fe_wr(eth, REG_MC_VLAN_CFG, val);
		err = readl_poll_timeout(eth->fe_regs + REG_MC_VLAN_CFG, val,
					 val & MC_VLAN_CFG_CMD_DONE_MASK,
					 USEC_PER_MSEC, 5 * USEC_PER_MSEC);
		if (err)
			return err;

		for (j = 0; j < AIROHA_FE_MC_MAX_VLAN_PORT; j++) {
			airoha_fe_wr(eth, REG_MC_VLAN_DATA, 0x0);

			val = FIELD_PREP(MC_VLAN_CFG_TABLE_ID_MASK, i) |
			      FIELD_PREP(MC_VLAN_CFG_PORT_ID_MASK, j) |
			      MC_VLAN_CFG_RW_MASK;
			airoha_fe_wr(eth, REG_MC_VLAN_CFG, val);
			err = readl_poll_timeout(eth->fe_regs + REG_MC_VLAN_CFG, val,
					 val & MC_VLAN_CFG_CMD_DONE_MASK,
					 USEC_PER_MSEC, 5 * USEC_PER_MSEC);
			if (err)
				return err;
		}
	}

	return 0;
}

static void airoha_fe_crsn_qsel_init(struct airoha_eth *eth)
{
	/* CDM1_CRSN_QSEL */
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(1, CRSN_22 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_22),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_22),
				 CDM_CRSN_QSEL_Q1));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(1, CRSN_08 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_08),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_08),
				 CDM_CRSN_QSEL_Q1));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(1, CRSN_21 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_21),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_21),
				 CDM_CRSN_QSEL_Q1));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(1, CRSN_24 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_24),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_24),
				 CDM_CRSN_QSEL_Q6));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(1, CRSN_25 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_25),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_25),
				 CDM_CRSN_QSEL_Q1));
	/* CDM2_CRSN_QSEL */
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(2, CRSN_08 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_08),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_08),
				 CDM_CRSN_QSEL_Q1));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(2, CRSN_21 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_21),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_21),
				 CDM_CRSN_QSEL_Q1));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(2, CRSN_22 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_22),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_22),
				 CDM_CRSN_QSEL_Q1));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(2, CRSN_24 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_24),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_24),
				 CDM_CRSN_QSEL_Q6));
	airoha_fe_rmw(eth, REG_CDM_CRSN_QSEL(2, CRSN_25 >> 2),
		      CDM_CRSN_QSEL_REASON_MASK(CRSN_25),
		      FIELD_PREP(CDM_CRSN_QSEL_REASON_MASK(CRSN_25),
				 CDM_CRSN_QSEL_Q1));
}

static int airoha_fe_init(struct airoha_eth *eth)
{
	airoha_fe_maccr_init(eth);

	/* PSE IQ reserve */
	airoha_fe_rmw(eth, REG_PSE_IQ_REV1, PSE_IQ_RES1_P2_MASK,
		      FIELD_PREP(PSE_IQ_RES1_P2_MASK, 0x10));
	airoha_fe_rmw(eth, REG_PSE_IQ_REV2,
		      PSE_IQ_RES2_P5_MASK | PSE_IQ_RES2_P4_MASK,
		      FIELD_PREP(PSE_IQ_RES2_P5_MASK, 0x40) |
		      FIELD_PREP(PSE_IQ_RES2_P4_MASK, 0x34));

	/* enable FE copy engine for MC/KA/DPI */
	airoha_fe_wr(eth, REG_FE_PCE_CFG,
		     PCE_DPI_EN_MASK | PCE_KA_EN_MASK | PCE_MC_EN_MASK);
	/* set vip queue selection to ring 1 */
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(1), CDM_VIP_QSEL_MASK,
		      FIELD_PREP(CDM_VIP_QSEL_MASK, 0x4));
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2), CDM_VIP_QSEL_MASK,
		      FIELD_PREP(CDM_VIP_QSEL_MASK, 0x4));
	/* set GDM4 source interface offset to 8 */
	airoha_fe_rmw(eth, REG_GDM_SRC_PORT_SET(4),
		      GDM_SPORT_OFF2_MASK |
		      GDM_SPORT_OFF1_MASK |
		      GDM_SPORT_OFF0_MASK,
		      FIELD_PREP(GDM_SPORT_OFF2_MASK, 8) |
		      FIELD_PREP(GDM_SPORT_OFF1_MASK, 8) |
		      FIELD_PREP(GDM_SPORT_OFF0_MASK, 8));

	/* GDM4's Ethernet SerDes is source 24, serviced by QDMA1. */
	airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN1_EN_MASK | WAN1_MASK | WAN0_MASK,
		      FIELD_PREP(WAN0_MASK, HSGMII_LAN_7581_ETH_SRCPORT));
	airoha_fe_rmw(eth, REG_SP_DFT_CPORT(HSGMII_LAN_7581_ETH_SRCPORT >> 3),
		      SP_CPORT_MASK(0), FIELD_PREP(SP_CPORT_MASK(0), FE_PSE_PORT_CDM2));

	/* set PSE Page as 128B */
	airoha_fe_rmw(eth, REG_FE_DMA_GLO_CFG,
		      FE_DMA_GLO_L2_SPACE_MASK | FE_DMA_GLO_PG_SZ_MASK,
		      FIELD_PREP(FE_DMA_GLO_L2_SPACE_MASK, 2) |
		      FE_DMA_GLO_PG_SZ_MASK);
	airoha_fe_wr(eth, REG_FE_RST_GLO_CFG,
		     FE_RST_CORE_MASK | FE_RST_GDM3_MBI_ARB_MASK |
		     FE_RST_GDM4_MBI_ARB_MASK);
	usleep_range(1000, 2000);

	/* connect RxRing1 and RxRing15 to PSE Port0 OQ-1
	 * connect other rings to PSE Port0 OQ-0
	 */
	airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP0, BIT(4));
	airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP1, BIT(28));
	airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP2, BIT(4));
	airoha_fe_wr(eth, REG_FE_CDM1_OQ_MAP3, BIT(28));

	airoha_fe_vip_setup(eth);

	/* Allow EN7581 PSE Port 7 (CDM4/TDMA) to borrow from the shared pool. */
	airoha_fe_clear(eth, REG_FE_PSE_FC_CFG,
				PSE_FC_TDMA_SHARE_DIS_MASK);

	airoha_fe_pse_ports_init(eth);

	airoha_fe_set(eth, REG_GDM_MISC_CFG,
		      GDM2_RDM_ACK_WAIT_PREF_MASK |
		      GDM2_CHN_VLD_MODE_MASK);
	airoha_fe_rmw(eth, REG_CDM_FWD_CFG(2), CDM_OAM_QSEL_MASK,
		      FIELD_PREP(CDM_OAM_QSEL_MASK, 15));

	airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM1_IDX),
		      GDM_PAD_EN_MASK);
	airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM3_IDX),
		      GDM_PAD_EN_MASK | GDM_STRIP_CRC_MASK);
	airoha_fe_set(eth, REG_GDM_FWD_CFG(AIROHA_GDM4_IDX),
		      GDM_PAD_EN_MASK | GDM_STRIP_CRC_MASK);

	/* Enable split for MIB counters for GDM3 and GDM4 */
	airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM3_IDX),
		      FE_GDM_TX_MIB_SPLIT_EN_MASK |
		      FE_GDM_RX_MIB_SPLIT_EN_MASK);
	airoha_fe_set(eth, REG_FE_GDM_MIB_CFG(AIROHA_GDM4_IDX),
		      FE_GDM_TX_MIB_SPLIT_EN_MASK |
		      FE_GDM_RX_MIB_SPLIT_EN_MASK);

	airoha_fe_crsn_qsel_init(eth);

	airoha_fe_clear(eth, REG_FE_CPORT_CFG, FE_CPORT_QUEUE_XFC_MASK);
	airoha_fe_set(eth, REG_FE_CPORT_CFG, FE_CPORT_PORT_XFC_MASK);

	/* default aging mode for mbi unlock issue */
	airoha_fe_rmw(eth, REG_GDM_CHN_RLS(2),
		      MBI_RX_AGE_SEL_MASK | MBI_TX_AGE_SEL_MASK,
		      FIELD_PREP(MBI_RX_AGE_SEL_MASK, 3) |
		      FIELD_PREP(MBI_TX_AGE_SEL_MASK, 3));

	/* disable IFC by default */
	airoha_fe_clear(eth, REG_FE_CSR_IFC_CFG, FE_IFC_EN_MASK);

	/* enable 1:N vlan action, init vlan table */
	airoha_fe_set(eth, REG_MC_VLAN_EN, MC_VLAN_EN_MASK);

	return airoha_fe_mc_vlan_clear(eth);
}

static int airoha_qdma_fill_rx_queue(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	int qid = q - &qdma->q_rx[0];
	int nframes = 0;

	while (q->queued < q->ndesc - 1) {
		struct airoha_queue_entry *e = &q->entry[q->head];
		struct airoha_qdma_desc *desc = &q->desc[q->head];
		struct page *page;
		int offset;
		u32 val;

		page = page_pool_dev_alloc_pages(q->page_pool);
		if (!page)
			break;

		q->head = (q->head + 1) % q->ndesc;
		q->queued++;
		nframes++;

		offset = AIROHA_RX_HEADROOM;
		e->buf = page_address(page) + offset;
		e->dma_addr = page_pool_get_dma_addr(page) + offset;
		e->dma_len = min_t(u32, AIROHA_MAX_RX_SIZE,
				   SKB_WITH_OVERHEAD(AIROHA_RX_LEN(q->buf_size)));

		WRITE_ONCE(desc->tcp_ts_reply, 0);
		val = FIELD_PREP(QDMA_DESC_LEN_MASK, e->dma_len);
		WRITE_ONCE(desc->ctrl, cpu_to_le32(val));
		WRITE_ONCE(desc->addr, cpu_to_le32(e->dma_addr));
		val = FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, q->head);
		WRITE_ONCE(desc->data, cpu_to_le32(val));
		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		WRITE_ONCE(desc->msg2, 0);
		WRITE_ONCE(desc->msg3, 0);
	}

	dma_wmb();
	if (nframes)
		airoha_qdma_rmw(qdma, REG_RX_CPU_IDX(qid),
				RX_RING_CPU_IDX_MASK,
				FIELD_PREP(RX_RING_CPU_IDX_MASK, q->head));

	return nframes;
}

static void airoha_qdma_decode_pon_control(u32 msg0,
					  struct airoha_pon_ctrl_rx_info *info)
{
	/* Translate QDMA fields into protocol-neutral control metadata. */
	info->id = FIELD_GET(QDMA_ETH_RXMSG_GEM_MASK, msg0);
	info->channel = FIELD_GET(QDMA_ETH_RXMSG_CHANNEL_MASK, msg0);
	info->oam = !!(msg0 & QDMA_ETH_RXMSG_OAM_MASK);
	info->no_mic = !!(msg0 & QDMA_ETH_RXMSG_NO_MIC_MASK);
}

static bool airoha_qdma_is_pon_control(struct airoha_mac *dev,
				       u32 msg0)
{
	const struct airoha_pon_link_ops *ops;
	struct airoha_pon_ctrl_rx_info info;
	bool matched = false;
	void *priv;

	airoha_qdma_decode_pon_control(msg0, &info);
	if (info.oam)
		return true;

	/* The ITU-T path also matches the active OMCC ID for control frames. */
	rcu_read_lock();
	ops = smp_load_acquire(&dev->pon_link_ops);
	priv = READ_ONCE(dev->pon_link_priv);
	if (ops && ops->match_control && priv)
		matched = ops->match_control(priv, &info);
	rcu_read_unlock();

	return matched;
}

static void airoha_qdma_dispatch_pon_control(struct airoha_mac *dev,
					      struct sk_buff *skb, u32 msg0)
{
	const struct airoha_pon_link_ops *ops;
	struct airoha_pon_ctrl_rx_info info;
	void *priv;

	/* AN7581 marks valid 44/48-byte OMCI PDUs as Ethernet runts. */
	/* The control layer validates protocol, OMCC ID, length, and MIC status. */

	airoha_qdma_decode_pon_control(msg0, &info);

	/* RCU keeps controller private data alive through NAPI callbacks. */
	rcu_read_lock();
	ops = smp_load_acquire(&dev->pon_link_ops);
	priv = READ_ONCE(dev->pon_link_priv);
	if (ops && ops->rx_control && priv)
		ops->rx_control(priv, skb, &info);
	else
		dev_kfree_skb(skb);
	rcu_read_unlock();
}

static int airoha_qdma_rx_process(struct airoha_queue *q, int budget)
{
	struct airoha_eth *eth = q->qdma->eth;
	int done = 0;

	while (q->queued && done < budget) {
		struct airoha_queue_entry *e = &q->entry[q->tail];
		struct airoha_qdma_desc *desc = &q->desc[q->tail];
		u32 ctrl = le32_to_cpu(READ_ONCE(desc->ctrl));
		struct net_device *ndev;
		struct sk_buff *skb;
		struct airoha_mac *pon = NULL;
		u32 sport, len, msg0;
		int tag = -1;
		bool control = false;
		struct page *page;

		if (!(ctrl & QDMA_DESC_DONE_MASK))
			break;
		dma_rmb();
		q->tail = (q->tail + 1) % q->ndesc;
		q->queued--;
		done++;
		page = virt_to_head_page(e->buf);
		sport = FIELD_GET(QDMA_ETH_RXMSG_SPORT_MASK, le32_to_cpu(desc->msg1));
		if (sport == 1 || (sport >= 0x10 && sport <= 0x14))
			ndev = eth->ports[AIROHA_GDM1_IDX - 1];
		else if (sport == AIROHA_GDM2_IDX)
			ndev = eth->ports[AIROHA_GDM2_IDX - 1];
		else if (sport == HSGMII_LAN_7581_ETH_SRCPORT || sport == 4)
			ndev = eth->ports[AIROHA_GDM4_IDX - 1];
		else
			goto recycle;
		if (!ndev)
			goto recycle;

		msg0 = le32_to_cpu(desc->msg0);
		if (sport == AIROHA_GDM2_IDX) {
			pon = netdev_priv(ndev);
			control = airoha_qdma_is_pon_control(pon, msg0);
			WRITE_ONCE(pon->pon_stats.last_rx_msg0, msg0);
			WRITE_ONCE(pon->pon_stats.last_rx_msg1, le32_to_cpu(desc->msg1));
			if (msg0 & QDMA_ETH_RXMSG_CRC_ERR_MASK)
				atomic64_inc(&pon->pon_stats.rx_crc_errors);
			if (msg0 & QDMA_ETH_RXMSG_RUNT_MASK)
				atomic64_inc(&pon->pon_stats.rx_runt_frames);
			if (msg0 & QDMA_ETH_RXMSG_LONG_MASK)
				atomic64_inc(&pon->pon_stats.rx_long_frames);
		}
		len = FIELD_GET(QDMA_DESC_LEN_MASK, ctrl);
		if (!len || (!control && len < ETH_HLEN) || len > e->dma_len ||
		    ctrl & (QDMA_DESC_MORE_MASK | QDMA_DESC_DROP_MASK)) {
			ndev->stats.rx_errors++;
			goto recycle;
		}
		if (!netif_running(ndev))
			goto recycle;

		dma_sync_single_for_cpu(eth->dev, e->dma_addr, len, DMA_FROM_DEVICE);
		/* Transfer the page to the skb. Linux 5.6 lacks skb_mark_for_recycle. */
		page_pool_release_page(q->page_pool, page);
		skb = build_skb(page_address(page), q->buf_size);
		if (!skb) {
			put_page(page);
			if (pon)
				atomic64_inc(&pon->pon_stats.rx_descriptors_dropped);
			ndev->stats.rx_dropped++;
			continue;
		}
		if (netdev_uses_dsa(ndev)) {
			u8 *data = e->buf - MTK_HDR_LEN;

			tag = FIELD_GET(QDMA_ETH_RXMSG_SPTAG, le32_to_cpu(desc->msg0));
			memmove(data, e->buf, 2 * ETH_ALEN);
			data[2 * ETH_ALEN] = 0;
			data[2 * ETH_ALEN + 1] = tag;
			data[2 * ETH_ALEN + 2] = 0;
			data[2 * ETH_ALEN + 3] = 0;
			skb_reserve(skb, AIROHA_RX_HEADROOM - MTK_HDR_LEN);
			__skb_put(skb, len + MTK_HDR_LEN);
		} else {
			skb_reserve(skb, AIROHA_RX_HEADROOM);
			__skb_put(skb, len);
		}
		if (pon) {
			u8 channel = FIELD_GET(QDMA_ETH_RXMSG_CHANNEL_MASK, msg0);

			atomic64_inc(&pon->pon_stats.rx_channel_packets[channel]);
			if (control) {
				atomic64_inc(&pon->pon_stats.rx_control_packets);
				if (!(msg0 & QDMA_ETH_RXMSG_OAM_MASK))
					atomic64_inc(&pon->pon_stats.rx_control_fallback);
				skb->dev = ndev;
				skb->ip_summed = CHECKSUM_UNNECESSARY;
				skb_record_rx_queue(skb, q - q->qdma->q_rx);
				airoha_qdma_dispatch_pon_control(pon, skb, msg0);
				continue;
			}
			atomic64_inc(&pon->pon_stats.rx_data_packets);
			atomic64_inc(&pon->pon_stats.rx_packets_delivered);
		}
		ndev->stats.rx_packets++;
		ndev->stats.rx_bytes += len;
		skb->protocol = eth_type_trans(skb, ndev);
		if (ndev->features & NETIF_F_RXCSUM)
			skb->ip_summed = CHECKSUM_UNNECESSARY;
#ifdef CONFIG_NET_AIROHA_PPE
		if (READ_ONCE(eth->ppe))
			airoha_ppe_rx(eth->ppe, skb, le32_to_cpu(desc->msg1),
				      tag < 0 ? -1 : tag & 7);
#endif
		napi_gro_receive(&q->napi, skb);
		continue;
recycle:
		if (pon)
			atomic64_inc(&pon->pon_stats.rx_descriptors_dropped);
		page_pool_put_page(q->page_pool, page, true);
	}
	airoha_qdma_fill_rx_queue(q);
	return done;
}

static int airoha_qdma_rx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_queue *q = container_of(napi, struct airoha_queue, napi);
	int cur, done = 0;

	do {
		cur = airoha_qdma_rx_process(q, budget - done);
		done += cur;
	} while (cur && done < budget);

	if (done < budget && napi_complete(napi)) {
		struct airoha_qdma *qdma = q->qdma;
		int i, qid = q - &qdma->q_rx[0];
		int intr_reg = qid < RX_DONE_HIGH_OFFSET ? QDMA_INT_REG_IDX1
							 : QDMA_INT_REG_IDX2;

		for (i = 0; i < ARRAY_SIZE(qdma->irq_banks); i++) {
			if (!(BIT(qid) & RX_IRQ_BANK_PIN_MASK(i)))
				continue;

			airoha_qdma_irq_enable(&qdma->irq_banks[i], intr_reg,
					       BIT(qid % RX_DONE_HIGH_OFFSET));
		}
	}

	return done;
}

static int airoha_qdma_init_rx_queue(struct airoha_queue *q,
				     struct airoha_qdma *qdma, int ndesc)
{
	struct page_pool_params pp_params = {
		.pool_size = ndesc,
		.offset = AIROHA_RX_HEADROOM,
		.max_len = AIROHA_MAX_RX_SIZE,
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.dma_dir = DMA_FROM_DEVICE,
		.nid = NUMA_NO_NODE,
		.dev = qdma->eth->dev,
	};
	struct airoha_eth *eth = qdma->eth;
	int qid = q - &qdma->q_rx[0], thr;
	dma_addr_t dma_addr;

	q->qdma = qdma;

	q->entry = devm_kzalloc(eth->dev, ndesc * sizeof(*q->entry),
				GFP_KERNEL);
	if (!q->entry)
		return -ENOMEM;

	q->desc = dmam_alloc_coherent(eth->dev, ndesc * sizeof(*q->desc),
				      &dma_addr, GFP_KERNEL);
	if (!q->desc)
		return -ENOMEM;

	q->page_pool = page_pool_create(&pp_params);
	if (IS_ERR(q->page_pool)) {
		int err = PTR_ERR(q->page_pool);

		q->page_pool = NULL;
		return err;
	}

	q->buf_size = PAGE_SIZE;
	q->ndesc = ndesc;
	netif_napi_add(eth->napi_dev, &q->napi, airoha_qdma_rx_napi_poll, NAPI_POLL_WEIGHT);

	airoha_qdma_wr(qdma, REG_RX_RING_BASE(qid), dma_addr);
	airoha_qdma_rmw(qdma, REG_RX_RING_SIZE(qid),
			RX_RING_SIZE_MASK,
			FIELD_PREP(RX_RING_SIZE_MASK, ndesc));

	thr = clamp(ndesc >> 3, 1, 32);
	airoha_qdma_rmw(qdma, REG_RX_RING_SIZE(qid), RX_RING_THR_MASK,
			FIELD_PREP(RX_RING_THR_MASK, thr));
	airoha_qdma_rmw(qdma, REG_RX_DMA_IDX(qid), RX_RING_DMA_IDX_MASK,
			FIELD_PREP(RX_RING_DMA_IDX_MASK, q->head));
	airoha_qdma_clear(qdma, REG_RX_SCATTER_CFG(qid), RX_RING_SG_EN_MASK);
	if (airoha_qdma_fill_rx_queue(q) != ndesc - 1)
		return -ENOMEM;

	return 0;
}

static void airoha_qdma_cleanup_rx_queue(struct airoha_queue *q)
{
	struct airoha_qdma *qdma = q->qdma;
	int qid = q - &qdma->q_rx[0];

	while (q->queued) {
		struct airoha_queue_entry *e = &q->entry[q->tail];
		struct airoha_qdma_desc *desc = &q->desc[q->tail];
		struct page *page = virt_to_head_page(e->buf);

		page_pool_put_page(q->page_pool, page, false);
		/* Reset DMA descriptor */
		WRITE_ONCE(desc->tcp_ts_reply, 0);
		WRITE_ONCE(desc->ctrl, 0);
		WRITE_ONCE(desc->addr, 0);
		WRITE_ONCE(desc->data, 0);
		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		WRITE_ONCE(desc->msg2, 0);
		WRITE_ONCE(desc->msg3, 0);

		q->tail = (q->tail + 1) % q->ndesc;
		q->queued--;
	}

	q->head = q->tail;
	/* Set RX_DMA_IDX to RX_CPU_IDX to notify the hw the QDMA RX ring is
	 * empty.
	 */
	airoha_qdma_rmw(qdma, REG_RX_CPU_IDX(qid), RX_RING_CPU_IDX_MASK,
			FIELD_PREP(RX_RING_CPU_IDX_MASK, q->head));
	airoha_qdma_rmw(qdma, REG_RX_DMA_IDX(qid), RX_RING_DMA_IDX_MASK,
			FIELD_PREP(RX_RING_DMA_IDX_MASK, q->tail));
}

static int airoha_qdma_init_rx(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(qdma->q_rx); i++) {
		int err;

		if (!(RX_DONE_INT_MASK & BIT(i))) {
			/* rx-queue not binded to irq */
			continue;
		}

		err = airoha_qdma_init_rx_queue(&qdma->q_rx[i], qdma,
						RX_DSCP_NUM(i));
		if (err)
			return err;
	}

	return 0;
}

static void airoha_unmap_xmit_buf(struct airoha_eth *eth,
				  struct airoha_queue_entry *e)
{
	switch (e->dma_type) {
	case AIROHA_DMA_MAP_PAGE:
		dma_unmap_page(eth->dev, e->dma_addr, e->dma_len,
			       DMA_TO_DEVICE);
		break;
	case AIROHA_DMA_MAP_SINGLE:
		dma_unmap_single(eth->dev, e->dma_addr, e->dma_len,
				 DMA_TO_DEVICE);
		break;
	case AIROHA_DMA_UNMAPPED:
	default:
		break;
	}
	e->dma_type = AIROHA_DMA_UNMAPPED;
}

static void airoha_pon_tx_complete(struct airoha_queue_entry *e,
				   struct sk_buff *skb, bool dropped)
{
	struct airoha_mac *mac = e->pon_owner;

	if (!mac)
		return;
	if (skb->dev == mac->eth->ports[AIROHA_GDM2_IDX - 1]) {
		if (dropped) {
			atomic64_inc(&mac->pon_stats.tx_packets_hw_dropped);
		} else {
			atomic64_inc(&mac->pon_stats.tx_packets_completed);
			atomic64_add(skb->len, &mac->pon_stats.tx_bytes_completed);
		}
	}
	dev_put(skb->dev);
	e->pon_owner = NULL;
	if (atomic_dec_and_test(&mac->pon_tx_pending))
		wake_up(&mac->pon_tx_wait);
}

static int airoha_qdma_tx_napi_poll(struct napi_struct *napi, int budget)
{
	struct airoha_tx_irq_queue *irq_q;
	int id, done = 0, irq_queued;
	struct airoha_qdma *qdma;
	struct airoha_eth *eth;
	u32 status, head;

	irq_q = container_of(napi, struct airoha_tx_irq_queue, napi);
	qdma = irq_q->qdma;
	id = irq_q - &qdma->q_tx_irq[0];
	eth = qdma->eth;

	status = airoha_qdma_rr(qdma, REG_IRQ_STATUS(id));
	head = FIELD_GET(IRQ_HEAD_IDX_MASK, status);
	head = head % irq_q->size;
	irq_queued = FIELD_GET(IRQ_ENTRY_LEN_MASK, status);

	while (irq_queued > 0 && done < budget) {
		u32 qid, val = irq_q->q[head];
		struct airoha_qdma_desc *desc;
		struct airoha_queue_entry *e;
		struct airoha_queue *q;
		u32 index, desc_ctrl;
		struct sk_buff *skb;

		if (val == U32_MAX)
			break;

		irq_q->q[head] = U32_MAX; /* mark as done */
		head = (head + 1) % irq_q->size;
		irq_queued--;
		done++;

		qid = FIELD_GET(IRQ_RING_IDX_MASK, val);
		if (qid >= ARRAY_SIZE(qdma->q_tx))
			continue;

		q = &qdma->q_tx[qid];
		if (!q->ndesc)
			continue;

		index = FIELD_GET(IRQ_DESC_IDX_MASK, val);
		if (index >= q->ndesc)
			continue;

		spin_lock_bh(&q->lock);

		if (!q->queued)
			goto unlock;

		desc = &q->desc[index];
		desc_ctrl = le32_to_cpu(desc->ctrl);

		if (!(desc_ctrl & QDMA_DESC_DONE_MASK) &&
		    !(desc_ctrl & QDMA_DESC_DROP_MASK))
			goto unlock;

		e = &q->entry[index];
		if (e->dma_type == AIROHA_DMA_UNMAPPED)
			goto unlock;
		skb = e->skb;
		e->skb = NULL;

		airoha_unmap_xmit_buf(eth, e);
		list_add_tail(&e->list, &q->tx_list);

		WRITE_ONCE(desc->msg0, 0);
		WRITE_ONCE(desc->msg1, 0);
		q->queued--;

		if (skb) {
			if (desc_ctrl & QDMA_DESC_DROP_MASK)
				skb->dev->stats.tx_dropped++;
			else {
				skb->dev->stats.tx_packets++;
				skb->dev->stats.tx_bytes += skb->len;
			}
			airoha_pon_tx_complete(e, skb, desc_ctrl & QDMA_DESC_DROP_MASK);
			dev_kfree_skb_any(skb);
		}
		if (q->txq_stopped && q->ndesc - q->queued >= q->free_thr) {
			int i;

			q->txq_stopped = false;
			for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
				struct net_device *ndev = eth->ports[i];
				struct airoha_mac *mac;

				if (!ndev || !netif_running(ndev))
					continue;
				mac = netdev_priv(ndev);
				if (mac->qdma != qdma || READ_ONCE(mac->pon_update_blocked))
					continue;
				if (!mac->pon_data_path || netif_carrier_ok(ndev))
					netif_wake_queue(ndev);
				if (mac->pon_data_path) {
					const struct airoha_pon_link_ops *ops;
					void *priv;

					rcu_read_lock();
					ops = smp_load_acquire(&mac->pon_link_ops);
					priv = READ_ONCE(mac->pon_link_priv);
					if (ops && ops->wake_control_tx && priv)
						ops->wake_control_tx(priv);
					rcu_read_unlock();
				}
			}
		}
unlock:
		spin_unlock_bh(&q->lock);
	}

	if (done) {
		int i, len = done >> 7;

		for (i = 0; i < len; i++)
			airoha_qdma_rmw(qdma, REG_IRQ_CLEAR_LEN(id),
					IRQ_CLEAR_LEN_MASK, 0x80);
		airoha_qdma_rmw(qdma, REG_IRQ_CLEAR_LEN(id),
				IRQ_CLEAR_LEN_MASK, (done & 0x7f));
	}

	if (done < budget && napi_complete(napi))
		airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
				       TX_DONE_INT_MASK(id));

	return done;
}

static int airoha_qdma_init_tx_queue(struct airoha_queue *q,
				     struct airoha_qdma *qdma, int size)
{
	struct airoha_eth *eth = qdma->eth;
	int i, qid = q - &qdma->q_tx[0];
	dma_addr_t dma_addr;

	spin_lock_init(&q->lock);
	q->qdma = qdma;
	q->free_thr = 1 + MAX_SKB_FRAGS;
	INIT_LIST_HEAD(&q->tx_list);

	q->entry = devm_kzalloc(eth->dev, size * sizeof(*q->entry),
				GFP_KERNEL);
	if (!q->entry)
		return -ENOMEM;

	q->desc = dmam_alloc_coherent(eth->dev, size * sizeof(*q->desc),
				      &dma_addr, GFP_KERNEL);
	if (!q->desc)
		return -ENOMEM;

	for (i = 0; i < size; i++) {
		u32 val = FIELD_PREP(QDMA_DESC_DONE_MASK, 1);

		list_add_tail(&q->entry[i].list, &q->tx_list);
		WRITE_ONCE(q->desc[i].ctrl, cpu_to_le32(val));
	}
	q->ndesc = size;

	/* xmit ring drop default setting */
	airoha_qdma_set(qdma, REG_TX_RING_BLOCKING(qid),
			TX_RING_IRQ_BLOCKING_TX_DROP_EN_MASK);

	airoha_qdma_wr(qdma, REG_TX_RING_BASE(qid), dma_addr);
	airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(qid), TX_RING_CPU_IDX_MASK,
			FIELD_PREP(TX_RING_CPU_IDX_MASK, 0));
	airoha_qdma_rmw(qdma, REG_TX_DMA_IDX(qid), TX_RING_DMA_IDX_MASK,
			FIELD_PREP(TX_RING_DMA_IDX_MASK, 0));

	return 0;
}

static int airoha_qdma_tx_irq_init(struct airoha_tx_irq_queue *irq_q,
				   struct airoha_qdma *qdma, int size)
{
	int id = irq_q - &qdma->q_tx_irq[0];
	struct airoha_eth *eth = qdma->eth;
	dma_addr_t dma_addr;

	irq_q->q = dmam_alloc_coherent(eth->dev, size * sizeof(u32),
				       &dma_addr, GFP_KERNEL);
	if (!irq_q->q)
		return -ENOMEM;

	memset(irq_q->q, 0xff, size * sizeof(u32));
	irq_q->size = size;
	irq_q->qdma = qdma;

	netif_napi_add(eth->napi_dev, &irq_q->napi,
			  airoha_qdma_tx_napi_poll, 256);

	airoha_qdma_wr(qdma, REG_TX_IRQ_BASE(id), dma_addr);
	airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_DEPTH_MASK,
			FIELD_PREP(TX_IRQ_DEPTH_MASK, size));
	airoha_qdma_rmw(qdma, REG_TX_IRQ_CFG(id), TX_IRQ_THR_MASK,
			FIELD_PREP(TX_IRQ_THR_MASK, 1));

	return 0;
}

static int airoha_qdma_init_tx(struct airoha_qdma *qdma)
{
	int i, err;

	for (i = 0; i < ARRAY_SIZE(qdma->q_tx_irq); i++) {
		err = airoha_qdma_tx_irq_init(&qdma->q_tx_irq[i], qdma,
					      IRQ_QUEUE_LEN(i));
		if (err)
			return err;
	}

	for (i = 0; i < ARRAY_SIZE(qdma->q_tx); i++) {
		err = airoha_qdma_init_tx_queue(&qdma->q_tx[i], qdma,
						TX_DSCP_NUM);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_qdma_init_hfwd_queues(struct airoha_qdma *qdma)
{
	int size, num_desc = HW_DSCP_NUM;
	struct airoha_eth *eth = qdma->eth;
	int id = qdma - &eth->qdma[0];
	u32 status, buf_size;
	dma_addr_t dma_addr;

	buf_size = id ? AIROHA_MAX_PACKET_SIZE / 2 : AIROHA_MAX_PACKET_SIZE;
	size = buf_size * num_desc;
	if (!dmam_alloc_coherent(eth->dev, size, &dma_addr, GFP_KERNEL))
		return -ENOMEM;

	airoha_qdma_wr(qdma, REG_FWD_BUF_BASE, dma_addr);

	size = num_desc * sizeof(struct airoha_qdma_fwd_desc);
	if (!dmam_alloc_coherent(eth->dev, size, &dma_addr, GFP_KERNEL))
		return -ENOMEM;

	airoha_qdma_wr(qdma, REG_FWD_DSCP_BASE, dma_addr);
	/* QDMA0: 2KB. QDMA1: 1KB */
	airoha_qdma_rmw(qdma, REG_HW_FWD_DSCP_CFG,
			HW_FWD_DSCP_PAYLOAD_SIZE_MASK,
			FIELD_PREP(HW_FWD_DSCP_PAYLOAD_SIZE_MASK, !!id));
	airoha_qdma_rmw(qdma, REG_FWD_DSCP_LOW_THR, FWD_DSCP_LOW_THR_MASK,
			FIELD_PREP(FWD_DSCP_LOW_THR_MASK, 128));
	airoha_qdma_rmw(qdma, REG_LMGR_INIT_CFG,
			LMGR_INIT_START | LMGR_SRAM_MODE_MASK |
			HW_FWD_DESC_NUM_MASK,
			FIELD_PREP(HW_FWD_DESC_NUM_MASK, num_desc) |
			LMGR_INIT_START | LMGR_SRAM_MODE_MASK);


	return readl_poll_timeout(qdma->regs + REG_LMGR_INIT_CFG, status,
				  !(status & LMGR_INIT_START), USEC_PER_MSEC,
				  30 * USEC_PER_MSEC);
}

static void airoha_qdma_init_lan_sram_congestion(struct airoha_qdma *qdma)
{
	struct {
		u32 normal_reg;
		u32 dei_reg;
		u16 max;
		u16 min;
	} thresholds[] = {
		{ REG_TXQ_DYN_TOTAL_THR, REG_TXQ_DEI_TOTAL_THR, 0x3ff0, 0x3f00 },
		{ REG_TXQ_DYN_CHAN_THR, REG_TXQ_DEI_CHAN_THR, 0x3ff0, 0x0400 },
		{ REG_TXQ_DYN_QUEUE_THR, REG_TXQ_DEI_QUEUE_THR, 0x2000, 0x0020 },
	};
	u32 cfg, mask, num_desc;
	int i;

	/* Initialize AN7581 LAN SRAM dynamic thresholds for all pool sizes. */
	if (qdma != &qdma->eth->qdma[0])
		return;

	cfg = airoha_qdma_rr(qdma, REG_LMGR_INIT_CFG);
	if (!(cfg & LMGR_SRAM_MODE_MASK))
		return;

	num_desc = FIELD_GET(HW_FWD_DESC_NUM_MASK, cfg);
	if (num_desc < 0x200)
		return;

	/* Hardware thresholds count blocks, not forwarding descriptors. */
	if (num_desc != 0x4000) {
		thresholds[0].max = min_t(u32, 0x3ff0, num_desc << 1);
		thresholds[0].min = min_t(u32, 0x3f00, (num_desc * 11) >> 3);
		thresholds[1].max = min_t(u32, 0x3ff0, (num_desc * 3) >> 1);
		thresholds[1].min = clamp_t(u32, num_desc >> 3, 0x0080, 0x0400);
		thresholds[2].max = min_t(u32, 0x2000, num_desc);
		thresholds[2].min = clamp_t(u32, num_desc >> 5, 0x0020, 0x0080);
	}

	/* Small inherited channel thresholds drop 2.5G-to-1G bursts early.
	 * Program the matching total/channel/queue bounds together, including
	 * the SDK's separate DEI bounds at half the normal values.
	 */
	for (i = 0; i < ARRAY_SIZE(thresholds); i++) {
		airoha_qdma_wr(qdma, thresholds[i].normal_reg,
			       FIELD_PREP(TXQ_CNGST_MAX_THR_MASK, thresholds[i].max) |
			       FIELD_PREP(TXQ_CNGST_MIN_THR_MASK, thresholds[i].min));
		airoha_qdma_wr(qdma, thresholds[i].dei_reg,
			       FIELD_PREP(TXQ_CNGST_MAX_THR_MASK, thresholds[i].max >> 1) |
			       FIELD_PREP(TXQ_CNGST_MIN_THR_MASK, thresholds[i].min >> 1));
	}

	/* Stage WRED bands and probabilities before enabling congestion WRED. */
	airoha_qdma_wr(qdma, REG_TXQ_WRED_NORM_CFG, 0x00c398a4);
	airoha_qdma_wr(qdma, REG_TXQ_WRED_DEI_CFG, 0x00c398a4);
	airoha_qdma_wr(qdma, REG_TXQ_WRED_NORM_PROB, 0x260d0502);
	airoha_qdma_wr(qdma, REG_TXQ_WRED_DEI_PROB, 0x260d0502);

	/* Recalculate on configuration, packet arrival and every 250 us. */
	mask = TXQ_CNGST_DYN_EN | TXQ_CNGST_WRED_EN | TXQ_CNGST_CFG_TRIGGER |
	       TXQ_CNGST_PACKET_TRIGGER | TXQ_CNGST_TIME_TRIGGER |
	       TXQ_CNGST_TICKSEL_MASK;
	cfg = TXQ_CNGST_DYN_EN | TXQ_CNGST_WRED_EN | TXQ_CNGST_CFG_TRIGGER |
	      TXQ_CNGST_PACKET_TRIGGER | TXQ_CNGST_TIME_TRIGGER |
	      FIELD_PREP(TXQ_CNGST_TICKSEL_MASK, 250);
	airoha_qdma_rmw(qdma, REG_TXQ_CNGST_CFG, mask, cfg);
}

static void airoha_qdma_init_wan_sram_congestion(struct airoha_qdma *qdma)
{
	struct {
		u32 normal_reg;
		u32 dei_reg;
		u16 max;
		u16 min;
	} thresholds[] = {
		{ REG_TXQ_DYN_TOTAL_THR, REG_TXQ_DEI_TOTAL_THR, 0x3999, 0x2e00 },
		{ REG_TXQ_DYN_CHAN_THR, REG_TXQ_DEI_CHAN_THR, 0x3999, 0x0400 },
		{ REG_TXQ_DYN_QUEUE_THR, REG_TXQ_DEI_QUEUE_THR, 0x2000, 0x0020 },
	};
	u32 cfg, mask, num_desc;
	int i;

	/* Initialize AN7581 WAN SRAM dynamic thresholds for all pool sizes. */
	if (qdma != &qdma->eth->qdma[1])
		return;

	cfg = airoha_qdma_rr(qdma, REG_LMGR_INIT_CFG);
	if (!(cfg & LMGR_SRAM_MODE_MASK))
		return;

	num_desc = FIELD_GET(HW_FWD_DESC_NUM_MASK, cfg);
	if (num_desc < 0x200)
		return;

	if (num_desc != 0x4000) {
		thresholds[0].max = (num_desc * 9) / 10;
		thresholds[0].min = num_desc >> 1;
		thresholds[1].max = num_desc >> 1;
		thresholds[1].min = min_t(u32, 0x0400,
					  max_t(u32, 0x0080, num_desc >> 4));
		thresholds[2].max = num_desc >> 1;
	}

	/* WAN has its own total/channel limits; do not reuse the LAN profile.
	 * The SDK initializes DEI bounds to half the normal values, rounded down.
	 */
	for (i = 0; i < ARRAY_SIZE(thresholds); i++) {
		airoha_qdma_wr(qdma, thresholds[i].normal_reg,
			       FIELD_PREP(TXQ_CNGST_MAX_THR_MASK, thresholds[i].max) |
			       FIELD_PREP(TXQ_CNGST_MIN_THR_MASK, thresholds[i].min));
		airoha_qdma_wr(qdma, thresholds[i].dei_reg,
			       FIELD_PREP(TXQ_CNGST_MAX_THR_MASK, thresholds[i].max >> 1) |
			       FIELD_PREP(TXQ_CNGST_MIN_THR_MASK, thresholds[i].min >> 1));
	}

	/* Recalculate on configuration, packet arrival and every 250 us. */
	mask = TXQ_CNGST_DYN_EN | TXQ_CNGST_CFG_TRIGGER |
	       TXQ_CNGST_PACKET_TRIGGER | TXQ_CNGST_TIME_TRIGGER |
	       TXQ_CNGST_TICKSEL_MASK;
	cfg = TXQ_CNGST_DYN_EN | TXQ_CNGST_CFG_TRIGGER |
	      TXQ_CNGST_PACKET_TRIGGER | TXQ_CNGST_TIME_TRIGGER |
	      FIELD_PREP(TXQ_CNGST_TICKSEL_MASK, 250);
	airoha_qdma_rmw(qdma, REG_TXQ_CNGST_CFG, mask, cfg);
}

static void airoha_qdma_init_qos(struct airoha_qdma *qdma)
{
	airoha_qdma_clear(qdma, REG_TXWRR_MODE_CFG, TWRR_WEIGHT_SCALE_MASK);
	airoha_qdma_set(qdma, REG_TXWRR_MODE_CFG, TWRR_WEIGHT_BASE_MASK);

	airoha_qdma_clear(qdma, REG_PSE_BUF_USAGE_CFG,
			  PSE_BUF_ESTIMATE_EN_MASK);

	airoha_qdma_set(qdma, REG_EGRESS_RATE_METER_CFG,
			EGRESS_RATE_METER_EN_MASK |
			EGRESS_RATE_METER_EQ_RATE_EN_MASK);
	/* 2047us x 31 = 63.457ms */
	airoha_qdma_rmw(qdma, REG_EGRESS_RATE_METER_CFG,
			EGRESS_RATE_METER_WINDOW_SZ_MASK,
			FIELD_PREP(EGRESS_RATE_METER_WINDOW_SZ_MASK, 0x1f));
	airoha_qdma_rmw(qdma, REG_EGRESS_RATE_METER_CFG,
			EGRESS_RATE_METER_TIMESLICE_MASK,
			FIELD_PREP(EGRESS_RATE_METER_TIMESLICE_MASK, 0x7ff));

	/* ratelimit init */
	airoha_qdma_set(qdma, REG_GLB_TRTCM_CFG, GLB_TRTCM_EN_MASK);
	/* fast-tick 25us */
	airoha_qdma_rmw(qdma, REG_GLB_TRTCM_CFG, GLB_FAST_TICK_MASK,
			FIELD_PREP(GLB_FAST_TICK_MASK, 25));
	airoha_qdma_rmw(qdma, REG_GLB_TRTCM_CFG, GLB_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(GLB_SLOW_TICK_RATIO_MASK, 40));

	airoha_qdma_set(qdma, REG_EGRESS_TRTCM_CFG, EGRESS_TRTCM_EN_MASK);
	airoha_qdma_rmw(qdma, REG_EGRESS_TRTCM_CFG, EGRESS_FAST_TICK_MASK,
			FIELD_PREP(EGRESS_FAST_TICK_MASK, 25));
	airoha_qdma_rmw(qdma, REG_EGRESS_TRTCM_CFG,
			EGRESS_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(EGRESS_SLOW_TICK_RATIO_MASK, 40));

	airoha_qdma_set(qdma, REG_INGRESS_TRTCM_CFG, INGRESS_TRTCM_EN_MASK);
	airoha_qdma_clear(qdma, REG_INGRESS_TRTCM_CFG,
			  INGRESS_TRTCM_MODE_MASK);
	airoha_qdma_rmw(qdma, REG_INGRESS_TRTCM_CFG, INGRESS_FAST_TICK_MASK,
			FIELD_PREP(INGRESS_FAST_TICK_MASK, 125));
	airoha_qdma_rmw(qdma, REG_INGRESS_TRTCM_CFG,
			INGRESS_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(INGRESS_SLOW_TICK_RATIO_MASK, 8));

	airoha_qdma_set(qdma, REG_SLA_TRTCM_CFG, SLA_TRTCM_EN_MASK);
	airoha_qdma_rmw(qdma, REG_SLA_TRTCM_CFG, SLA_FAST_TICK_MASK,
			FIELD_PREP(SLA_FAST_TICK_MASK, 25));
	airoha_qdma_rmw(qdma, REG_SLA_TRTCM_CFG, SLA_SLOW_TICK_RATIO_MASK,
			FIELD_PREP(SLA_SLOW_TICK_RATIO_MASK, 40));
}

static int airoha_qdma_hw_init(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(qdma->irq_banks); i++) {
		/* clear pending irqs */
		airoha_qdma_wr(qdma, REG_INT_STATUS(i), 0xffffffff);
		/* setup rx irqs */
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX0,
				       INT_RX0_MASK(RX_IRQ_BANK_PIN_MASK(i)));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX1,
				       INT_RX1_MASK(RX_IRQ_BANK_PIN_MASK(i)));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX2,
				       INT_RX2_MASK(RX_IRQ_BANK_PIN_MASK(i)));
		airoha_qdma_irq_enable(&qdma->irq_banks[i], QDMA_INT_REG_IDX3,
				       INT_RX3_MASK(RX_IRQ_BANK_PIN_MASK(i)));
	}
	/* setup tx irqs */
	airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX0,
			       TX_COHERENT_LOW_INT_MASK | INT_TX_MASK);
	airoha_qdma_irq_enable(&qdma->irq_banks[0], QDMA_INT_REG_IDX4,
			       TX_COHERENT_HIGH_INT_MASK);

	/* setup irq binding */
	for (i = 0; i < ARRAY_SIZE(qdma->q_tx); i++) {
		if (!qdma->q_tx[i].ndesc)
			continue;

		if (TX_RING_IRQ_BLOCKING_MAP_MASK & BIT(i))
			airoha_qdma_set(qdma, REG_TX_RING_BLOCKING(i),
					TX_RING_IRQ_BLOCKING_CFG_MASK);
		else
			airoha_qdma_clear(qdma, REG_TX_RING_BLOCKING(i),
					  TX_RING_IRQ_BLOCKING_CFG_MASK);
	}

	airoha_qdma_wr(qdma, REG_QDMA_GLOBAL_CFG,
		       FIELD_PREP(GLOBAL_CFG_DMA_PREFERENCE_MASK, 3) |
		       GLOBAL_CFG_CPU_TXR_RR_MASK |
		       GLOBAL_CFG_PAYLOAD_BYTE_SWAP_MASK |
		       GLOBAL_CFG_MULTICAST_MODIFY_FP_MASK |
		       GLOBAL_CFG_MULTICAST_EN_MASK |
		       GLOBAL_CFG_IRQ0_EN_MASK | GLOBAL_CFG_IRQ1_EN_MASK |
		       GLOBAL_CFG_TX_WB_DONE_MASK |
		       FIELD_PREP(GLOBAL_CFG_MAX_ISSUE_NUM_MASK, 2));

	airoha_qdma_init_qos(qdma);
	airoha_qdma_init_lan_sram_congestion(qdma);
	airoha_qdma_init_wan_sram_congestion(qdma);

	/* disable qdma rx delay interrupt */
	for (i = 0; i < ARRAY_SIZE(qdma->q_rx); i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		airoha_qdma_clear(qdma, REG_RX_DELAY_INT_IDX(i),
				  RX_DELAY_INT_MASK);
	}

	airoha_qdma_set(qdma, REG_TXQ_CNGST_CFG,
			TXQ_CNGST_DROP_EN | TXQ_CNGST_DEI_DROP_EN);

	return 0;
}

static irqreturn_t airoha_irq_handler(int irq, void *dev_instance)
{
	struct airoha_irq_bank *irq_bank = dev_instance;
	struct airoha_qdma *qdma = irq_bank->qdma;
	u32 rx_intr_mask = 0, rx_intr1, rx_intr2;
	u32 intr[ARRAY_SIZE(irq_bank->irqmask)];
	int i;

	for (i = 0; i < ARRAY_SIZE(intr); i++) {
		intr[i] = airoha_qdma_rr(qdma, REG_INT_STATUS(i));
		intr[i] &= irq_bank->irqmask[i];
		airoha_qdma_wr(qdma, REG_INT_STATUS(i), intr[i]);
	}

	if (!test_bit(DEV_STATE_INITIALIZED, &qdma->eth->state))
		return IRQ_NONE;

	rx_intr1 = intr[1] & RX_DONE_LOW_INT_MASK;
	if (rx_intr1) {
		airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX1, rx_intr1);
		rx_intr_mask |= rx_intr1;
	}

	rx_intr2 = intr[2] & RX_DONE_HIGH_INT_MASK;
	if (rx_intr2) {
		airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX2, rx_intr2);
		rx_intr_mask |= (rx_intr2 << 16);
	}

	for (i = 0; rx_intr_mask && i < ARRAY_SIZE(qdma->q_rx); i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		if (rx_intr_mask & BIT(i))
			napi_schedule(&qdma->q_rx[i].napi);
	}

	if (intr[0] & INT_TX_MASK) {
		for (i = 0; i < ARRAY_SIZE(qdma->q_tx_irq); i++) {
			if (!(intr[0] & TX_DONE_INT_MASK(i)))
				continue;

			airoha_qdma_irq_disable(irq_bank, QDMA_INT_REG_IDX0,
						TX_DONE_INT_MASK(i));
			napi_schedule(&qdma->q_tx_irq[i].napi);
		}
	}

	return IRQ_HANDLED;
}

static int airoha_qdma_init_irq_banks(struct platform_device *pdev,
				      struct airoha_qdma *qdma)
{
	struct airoha_eth *eth = qdma->eth;
	int i, id = qdma - &eth->qdma[0];

	for (i = 0; i < ARRAY_SIZE(qdma->irq_banks); i++) {
		struct airoha_irq_bank *irq_bank = &qdma->irq_banks[i];
		int err, irq_index = 4 * id + i;
		const char *name;

		spin_lock_init(&irq_bank->irq_lock);
		irq_bank->qdma = qdma;

		irq_bank->irq = platform_get_irq(pdev, irq_index);
		if (irq_bank->irq < 0)
			return irq_bank->irq;

		name = devm_kasprintf(eth->dev, GFP_KERNEL,
				      KBUILD_MODNAME ".%d", irq_index);
		if (!name)
			return -ENOMEM;

		err = devm_request_irq(eth->dev, irq_bank->irq,
				       airoha_irq_handler, IRQF_SHARED, name,
				       irq_bank);
		if (err)
			return err;
	}

	return 0;
}

static int airoha_qdma_init(struct platform_device *pdev,
			    struct airoha_eth *eth,
			    struct airoha_qdma *qdma)
{
	int err, id = qdma - &eth->qdma[0];
	const char *res;

	qdma->eth = eth;
	res = devm_kasprintf(eth->dev, GFP_KERNEL, "qdma%d", id);
	if (!res)
		return -ENOMEM;

	qdma->regs = devm_platform_ioremap_resource_byname(pdev, res);
	if (IS_ERR(qdma->regs))
		return PTR_ERR(qdma->regs);

	err = airoha_qdma_init_irq_banks(pdev, qdma);
	if (err)
		return err;

	err = airoha_qdma_init_rx(qdma);
	if (err)
		return err;

	err = airoha_qdma_init_tx(qdma);
	if (err)
		return err;

	err = airoha_qdma_init_hfwd_queues(qdma);
	if (err)
		return err;

	return airoha_qdma_hw_init(qdma);
}

static void airoha_qdma_cleanup(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(qdma->q_rx); i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		netif_napi_del(&qdma->q_rx[i].napi);
		airoha_qdma_cleanup_rx_queue(&qdma->q_rx[i]);
		if (qdma->q_rx[i].page_pool) {
			page_pool_destroy(qdma->q_rx[i].page_pool);
			qdma->q_rx[i].page_pool = NULL;
		}
	}

	for (i = 0; i < ARRAY_SIZE(qdma->q_tx_irq); i++) {
		if (!qdma->q_tx_irq[i].size)
			continue;

		netif_napi_del(&qdma->q_tx_irq[i].napi);
	}

	for (i = 0; i < ARRAY_SIZE(qdma->q_tx); i++) {
		struct airoha_queue *q = &qdma->q_tx[i];
		int j;

		for (j = 0; j < q->ndesc; j++) {
			struct airoha_queue_entry *e = &q->entry[j];

			if (e->dma_type == AIROHA_DMA_UNMAPPED)
				continue;
			airoha_pon_tx_complete(e, e->skb, true);
			airoha_unmap_xmit_buf(qdma->eth, e);
			if (e->skb)
				dev_kfree_skb_any(e->skb);
		}
	}
}

static void airoha_qdma_start_napi(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(qdma->q_tx_irq); i++)
		napi_enable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < ARRAY_SIZE(qdma->q_rx); i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_enable(&qdma->q_rx[i].napi);
	}
}

static void airoha_qdma_stop_napi(struct airoha_qdma *qdma)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(qdma->q_tx_irq); i++)
		napi_disable(&qdma->q_tx_irq[i].napi);

	for (i = 0; i < ARRAY_SIZE(qdma->q_rx); i++) {
		if (!qdma->q_rx[i].ndesc)
			continue;

		napi_disable(&qdma->q_rx[i].napi);
	}
}

static int airoha_get_dsa_tag(struct sk_buff *skb, struct net_device *dev)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct ethhdr *ehdr;
	u8 xmit_tpid;
	u16 tag;

	if (!netdev_uses_dsa(dev))
		return 0;

	if (dev->dsa_ptr->tag_ops->proto != DSA_TAG_PROTO_MTK)
		return 0;

	if (!pskb_may_pull(skb, ETH_HLEN + MTK_HDR_LEN))
		return -EINVAL;
	if (skb_cow_head(skb, 0))
		return -ENOMEM;

	ehdr = (struct ethhdr *)skb->data;
	tag = be16_to_cpu(ehdr->h_proto);
	xmit_tpid = tag >> 8;

	switch (xmit_tpid) {
	case MTK_HDR_XMIT_TAGGED_TPID_8100:
		ehdr->h_proto = cpu_to_be16(ETH_P_8021Q);
		tag &= ~(MTK_HDR_XMIT_TAGGED_TPID_8100 << 8);
		break;
	case MTK_HDR_XMIT_TAGGED_TPID_88A8:
		ehdr->h_proto = cpu_to_be16(ETH_P_8021AD);
		tag &= ~(MTK_HDR_XMIT_TAGGED_TPID_88A8 << 8);
		break;
	default:
		/* Pass the target port bitmap in the TX descriptor. */
		memmove(skb->data + MTK_HDR_LEN, skb->data, 2 * ETH_ALEN);
		__skb_pull(skb, MTK_HDR_LEN);
		break;
	}

	return tag;
#else
	return 0;
#endif
}

static void airoha_pon_skb_vlan(struct sk_buff *skb, u16 *vlan_id,
				 u8 *pbit)
{
	struct vlan_ethhdr vlan_header;
	const struct vlan_ethhdr *header;
	u16 tci;

	*vlan_id = AIROHA_PON_VID_ANY;
	*pbit = 0;
	if (skb_vlan_tag_present(skb)) {
		*vlan_id = skb_vlan_tag_get_id(skb);
		*pbit = skb_vlan_tag_get_prio(skb);
		return;
	}
	header = skb_header_pointer(skb, 0, sizeof(vlan_header), &vlan_header);
	if (!header || !eth_type_vlan(header->h_vlan_proto))
		return;

	tci = ntohs(header->h_vlan_TCI);
	*vlan_id = tci & VLAN_VID_MASK;
	*pbit = (tci & VLAN_PRIO_MASK) >> VLAN_PRIO_SHIFT;
}

static netdev_tx_t airoha_dev_xmit_common(
	struct sk_buff *skb, struct net_device *ndev, struct airoha_mac *mac,
	const struct airoha_pon_ctrl_tx_info *control)
{
	struct airoha_qdma *qdma = mac->qdma;
	struct airoha_queue *q = &qdma->q_tx[0];
	struct airoha_queue_entry *mapped[MAX_SKB_FRAGS + 1];
	struct device *dev = mac->eth->dev;
	bool pon_data = mac->pon_data_path && !control;
	u8 channel = 0;
	int nr_frags, tag = 0, i;
	u32 fport, index, msg0, msg1;

	spin_lock_bh(&q->lock);
	/* Reserve the list terminator before modifying a possibly retried skb. */
	nr_frags = 1 + skb_shinfo(skb)->nr_frags;
	if (mac->pon_data_path && smp_load_acquire(&mac->pon_update_blocked)) {
		netif_stop_queue(ndev);
		spin_unlock_bh(&q->lock);
		return NETDEV_TX_BUSY;
	}
	if (q->queued + nr_frags >= q->ndesc) {
		if (pon_data)
			atomic64_inc(&mac->pon_stats.tx_busy);
		netif_stop_queue(ndev);
		q->txq_stopped = true;
		spin_unlock_bh(&q->lock);
		return NETDEV_TX_BUSY;
	}
	if (control) {
		msg0 = QDMA_ETH_TXMSG_OAM_MASK;
		if (control->type == AIROHA_PON_CTRL_OMCI) {
			msg0 |= FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK, control->id) |
				FIELD_PREP(QDMA_ETH_TXMSG_MIC_IDX_MASK, control->key_index);
		} else {
			channel = control->channel;
			msg0 |= FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK, channel);
		}
	} else if (pon_data) {
		u16 vid;
		u8 pbit;
		u32 bearer;

		airoha_pon_skb_vlan(skb, &vid, &pbit);
		bearer = airoha_pon_select_flow(mac, vid, pbit);
		if (!(bearer & AIROHA_PON_QDMA_VALID)) {
			atomic64_inc(&mac->pon_stats.tx_no_mapping);
			goto drop;
		}
		channel = FIELD_GET(AIROHA_PON_QDMA_TCONT_MASK, bearer);
		msg0 = FIELD_PREP(QDMA_ETH_TXMSG_CHAN_MASK, channel);
		if (!(bearer & AIROHA_PON_QDMA_EPON))
			msg0 |= FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK,
					   FIELD_GET(AIROHA_PON_QDMA_GEM_MASK, bearer));
	} else {
		tag = airoha_get_dsa_tag(skb, ndev);
		if (tag < 0)
			goto drop;
		msg0 = FIELD_PREP(QDMA_ETH_TXMSG_SP_TAG_MASK, tag);
	}
#ifdef CONFIG_NET_AIROHA_PPE
	if (!control && skb_ext_exist(skb, SKB_EXT_AIROHA))
		airoha_ppe_nf_xmit(mac, skb, tag);
#endif
	if (!control && skb->len < ETH_ZLEN && __skb_put_padto(skb, ETH_ZLEN, false))
		goto drop;

	if (!control && skb->ip_summed == CHECKSUM_PARTIAL)
		msg0 |= QDMA_ETH_TXMSG_TCO_MASK | QDMA_ETH_TXMSG_UCO_MASK |
			QDMA_ETH_TXMSG_ICO_MASK;
	if (!control && skb_is_gso(skb) &&
	    (skb_shinfo(skb)->gso_type & (SKB_GSO_TCPV4 | SKB_GSO_TCPV6))) {
		if (skb_cow_head(skb, 0))
			goto drop;
		tcp_hdr(skb)->check = (__force __sum16)cpu_to_be16(skb_shinfo(skb)->gso_size);
		msg0 |= FIELD_PREP(QDMA_ETH_TXMSG_TSO_MASK, 1);
	}

	fport = mac->id == AIROHA_GDM4_IDX ? FE_PSE_PORT_GDM4 : FE_PSE_PORT_GDM1;
	if (mac->pon_data_path)
		fport = FE_PSE_PORT_GDM2;
	msg1 = FIELD_PREP(QDMA_ETH_TXMSG_FPORT_MASK, fport) |
	       FIELD_PREP(QDMA_ETH_TXMSG_METER_MASK, 0x7f);

	if (mac->pon_data_path)
		msg1 |= FIELD_PREP(QDMA_ETH_TXMSG_NBOQ_MASK, channel) |
			FIELD_PREP(QDMA_ETH_TXMSG_ACNT_G0_MASK, 0x1f) |
			FIELD_PREP(QDMA_ETH_TXMSG_ACNT_G1_MASK, 0x1f);
	if (control)
		msg1 |= QDMA_ETH_TXMSG_NO_DROP;

	/* Pulling the DSA tag or padding may have consumed fragments. */
	nr_frags = 1 + skb_shinfo(skb)->nr_frags;
	for (i = 0; i < nr_frags; i++) {
		struct airoha_queue_entry *e, *next;
		struct airoha_qdma_desc *desc;
		dma_addr_t addr;
		u32 len, ctrl;

		if (!i) {
			len = skb_headlen(skb);
			addr = dma_map_single(dev, skb->data, len, DMA_TO_DEVICE);
		} else {
			skb_frag_t *frag = &skb_shinfo(skb)->frags[i - 1];

			len = skb_frag_size(frag);
			addr = skb_frag_dma_map(dev, frag, 0, len, DMA_TO_DEVICE);
		}
		if (dma_mapping_error(dev, addr))
			goto unmap;

		e = list_first_entry(&q->tx_list, struct airoha_queue_entry, list);
		list_del_init(&e->list);
		mapped[i] = e;
		e->dma_addr = addr;
		e->dma_len = len;
		e->dma_type = i ? AIROHA_DMA_MAP_PAGE : AIROHA_DMA_MAP_SINGLE;
		e->skb = i == nr_frags - 1 ? skb : NULL;

		next = list_first_entry(&q->tx_list, struct airoha_queue_entry, list);
		index = next - q->entry;
		ctrl = FIELD_PREP(QDMA_DESC_LEN_MASK, len);
		if (i < nr_frags - 1)
			ctrl |= QDMA_DESC_MORE_MASK;
		desc = &q->desc[e - q->entry];
		desc->addr = cpu_to_le32(addr);
		desc->data = cpu_to_le32(FIELD_PREP(QDMA_DESC_NEXT_ID_MASK, index));
		desc->msg0 = cpu_to_le32(msg0);
		desc->msg1 = cpu_to_le32(msg1);
		desc->msg2 = cpu_to_le32(0xffff);
		desc->ctrl = cpu_to_le32(ctrl);
	}
	if (mac->pon_data_path) {
		mapped[nr_frags - 1]->pon_owner = mac;
		atomic_inc(&mac->pon_tx_pending);
		/* Control interfaces can disappear while DMA is outstanding. */
		dev_hold(ndev);
		skb->dev = ndev;
	}
	if (pon_data) {
		atomic64_inc(&mac->pon_stats.tx_packets_submitted);
		atomic64_add(skb->len, &mac->pon_stats.tx_bytes_submitted);
		atomic64_inc(&mac->pon_stats.tx_channel_packets[channel]);
		WRITE_ONCE(mac->pon_stats.last_tx_msg0, msg0);
		WRITE_ONCE(mac->pon_stats.last_tx_msg1, msg1);
	}
	q->queued += nr_frags;
	if (q->ndesc - q->queued < q->free_thr) {
		netif_stop_queue(ndev);
		q->txq_stopped = true;
	}
	skb_tx_timestamp(skb);
	dma_wmb();
	airoha_qdma_rmw(qdma, REG_TX_CPU_IDX(0), TX_RING_CPU_IDX_MASK,
			FIELD_PREP(TX_RING_CPU_IDX_MASK, index));
	spin_unlock_bh(&q->lock);
	return NETDEV_TX_OK;

unmap:
	while (i) {
		struct airoha_queue_entry *e = mapped[--i];

		airoha_unmap_xmit_buf(mac->eth, e);
		list_add(&e->list, &q->tx_list);
	}
drop:
	if (pon_data)
		atomic64_inc(&mac->pon_stats.tx_dropped);
	spin_unlock_bh(&q->lock);
	ndev->stats.tx_dropped++;
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static netdev_tx_t airoha_xmit(struct sk_buff *skb,
				   struct net_device *netdev)
{
	return airoha_dev_xmit_common(skb, netdev, netdev_priv(netdev), NULL);
}

static void airoha_pon_read_datapath_stats(
	struct airoha_mac *dev, struct airoha_pon_datapath_stats *stats)
{
	unsigned int i;

	stats->tx_packets_submitted =
		atomic64_read(&dev->pon_stats.tx_packets_submitted);
	stats->tx_bytes_submitted =
		atomic64_read(&dev->pon_stats.tx_bytes_submitted);
	stats->tx_packets_completed =
		atomic64_read(&dev->pon_stats.tx_packets_completed);
	stats->tx_bytes_completed =
		atomic64_read(&dev->pon_stats.tx_bytes_completed);
	stats->tx_packets_hw_dropped =
		atomic64_read(&dev->pon_stats.tx_packets_hw_dropped);
	stats->tx_busy = atomic64_read(&dev->pon_stats.tx_busy);
	stats->tx_dropped = atomic64_read(&dev->pon_stats.tx_dropped);
	stats->tx_no_mapping = atomic64_read(&dev->pon_stats.tx_no_mapping);
	stats->rx_data_packets =
		atomic64_read(&dev->pon_stats.rx_data_packets);
	stats->rx_control_packets =
		atomic64_read(&dev->pon_stats.rx_control_packets);
	stats->rx_control_fallback =
		atomic64_read(&dev->pon_stats.rx_control_fallback);
	stats->rx_packets_delivered =
		atomic64_read(&dev->pon_stats.rx_packets_delivered);
	stats->rx_descriptors_dropped =
		atomic64_read(&dev->pon_stats.rx_descriptors_dropped);
	stats->rx_crc_errors = atomic64_read(&dev->pon_stats.rx_crc_errors);
	stats->rx_runt_frames = atomic64_read(&dev->pon_stats.rx_runt_frames);
	stats->rx_long_frames = atomic64_read(&dev->pon_stats.rx_long_frames);
	for (i = 0; i < AIROHA_PON_MAX_QDMA_CHANNELS; i++) {
		stats->tx_channel_packets[i] =
			atomic64_read(&dev->pon_stats.tx_channel_packets[i]);
		stats->rx_channel_packets[i] =
			atomic64_read(&dev->pon_stats.rx_channel_packets[i]);
	}
	stats->last_tx_msg0 = READ_ONCE(dev->pon_stats.last_tx_msg0);
	stats->last_tx_msg1 = READ_ONCE(dev->pon_stats.last_tx_msg1);
	stats->last_rx_msg0 = READ_ONCE(dev->pon_stats.last_rx_msg0);
	stats->last_rx_msg1 = READ_ONCE(dev->pon_stats.last_rx_msg1);
}

static void airoha_validate(struct phylink_config *config, unsigned long *supported,
			    struct phylink_link_state *state)
{
	struct airoha_mac *mac = container_of(config, struct airoha_mac, config);
	__ETHTOOL_DECLARE_LINK_MODE_MASK(mask) = { 0, };

	phylink_set_port_modes(mask);
	phylink_set(mask, Pause);
	phylink_set(mask, Asym_Pause);
	if (mac->pcs) {
		phylink_set(mask, Autoneg);
		phylink_set(mask, 10baseT_Full);
		phylink_set(mask, 100baseT_Full);
		phylink_set(mask, 1000baseT_Full);
		phylink_set(mask, 2500baseT_Full);
		phylink_set(mask, 2500baseX_Full);
	} else {
		phylink_set(mask, 10000baseT_Full);
	}
	linkmode_and(supported, supported, mask);
	linkmode_and(state->advertising, state->advertising, mask);
}

static void airoha_mac_state(struct phylink_config *config,
			     struct phylink_link_state *state)
{
	struct airoha_mac *mac = container_of(config, struct airoha_mac, config);

	if (mac->pcs)
		airoha_pcs_get_state(mac->pcs, state);
}

static void airoha_mac_config(struct phylink_config *config, unsigned int mode,
			      const struct phylink_link_state *state)
{
	struct airoha_mac *mac = container_of(config, struct airoha_mac, config);
	/* Rate-adapting PHYs keep the host SerDes at 2500BASE-X. */
	int speed = state->interface == PHY_INTERFACE_MODE_2500BASEX ?
		    SPEED_2500 : state->speed;
	u32 tx = speed == SPEED_2500 ? 2 : 1;
	u32 rx = speed == SPEED_2500 ? 1 : 0;

	if (!mac->pcs)
		return;
	if (state->link && airoha_pcs_config(mac->pcs, speed)) {
		dev_err(mac->eth->dev, "failed to set PCS speed %d\n", speed);
		return;
	}
	airoha_fe_rmw(mac->eth, REG_FE_GDM4_TMBI_FRAG, GDM4_SGMII0_TX_FRAG_SIZE_MASK,
		      FIELD_PREP(GDM4_SGMII0_TX_FRAG_SIZE_MASK, tx));
	airoha_fe_rmw(mac->eth, REG_FE_GDM4_RMBI_FRAG, GDM4_SGMII0_RX_FRAG_SIZE_MASK,
		      FIELD_PREP(GDM4_SGMII0_RX_FRAG_SIZE_MASK, rx));
}

static void airoha_mac_up(struct phylink_config *config, unsigned int mode,
			  phy_interface_t interface, struct phy_device *phy)
{
	struct airoha_mac *mac = container_of(config, struct airoha_mac, config);

	if (mac->pcs)
		airoha_pcs_link_up(mac->pcs);
}

static void airoha_mac_down(struct phylink_config *config, unsigned int mode,
			    phy_interface_t interface)
{
	struct airoha_mac *mac = container_of(config, struct airoha_mac, config);

	if (mac->pcs)
		airoha_pcs_link_down(mac->pcs);
}

static void airoha_an_restart(struct phylink_config *config)
{
	/* The external PHY owns copper negotiation, the PCS is forced. */
}

static const struct phylink_mac_ops airoha_link_ops = {
	.mac_an_restart = airoha_an_restart,
	.validate = airoha_validate,
	.mac_config = airoha_mac_config,
	.mac_pcs_get_state = airoha_mac_state,
	.mac_link_up = airoha_mac_up,
	.mac_link_down = airoha_mac_down,
};

struct airoha_mac_range {
	u32 high;
	u32 low_min;
	u32 low_max;
	bool valid;
};

static void airoha_mac_range_add(struct airoha_mac_range *range, const u8 *addr)
{
	u32 high = (addr[0] << 16) | (addr[1] << 8) | addr[2];
	u32 low = (addr[3] << 16) | (addr[4] << 8) | addr[5];

	if (!range->valid) {
		range->high = high;
		range->low_min = low;
		range->low_max = low;
		range->valid = true;
	} else if (range->high == high) {
		range->low_min = min(range->low_min, low);
		range->low_max = max(range->low_max, low);
	}
}

static void airoha_mac_range_write(struct airoha_eth *eth, u32 reg,
				   const struct airoha_mac_range *range)
{
	airoha_fe_wr(eth, reg, range->high);
	airoha_fe_wr(eth, REG_FE_MAC_LMIN(reg), range->low_min);
	airoha_fe_wr(eth, REG_FE_MAC_LMAX(reg), range->low_max);
}

static void airoha_add_dsa_macs(struct airoha_mac_range *lan,
				struct net_device *master)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct dsa_port *cpu = master->dsa_ptr;
	struct dsa_port *dp;

	if (!cpu)
		return;

	list_for_each_entry(dp, &cpu->dst->ports, list) {
		if (dp->type == DSA_PORT_TYPE_USER && dp->cpu_dp == cpu &&
		    dp->slave && (dp->slave->flags & IFF_UP))
			airoha_mac_range_add(lan, dp->slave->dev_addr);
	}
#endif
}

void airoha_eth_sync_fe_macs(struct airoha_eth *eth)
{
	struct net_device *gdm1 = eth->ports[AIROHA_GDM1_IDX - 1];
	struct net_device *gdm2 = eth->ports[AIROHA_GDM2_IDX - 1];
	struct net_device *gdm4 = eth->ports[AIROHA_GDM4_IDX - 1];
	struct airoha_mac_range lan = {}, wan = {};
	struct net_device *dev;

	bool gdm4_bridged = gdm4 && (gdm4->flags & IFF_PROMISC);

	ASSERT_RTNL();

	/* Bridged GDM4 acts as a LAN port (FE_LAN_MAC / PPE1) so GDM2 PON can
	 * own FE_WAN_MAC / PPE2 without an OUI conflict.
	 */
	airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN0_MASK,
		      FIELD_PREP(WAN0_MASK,
				 gdm4 && !gdm4_bridged ? HSGMII_LAN_7581_ETH_SRCPORT : 0));

	/* The first address selects the only OUI each comparator can match.
	 * RouterOS signals a bridged GDM4 via promiscuity, without an upper.
	 */
	if (gdm4 && (gdm4->flags & IFF_UP) && !gdm4_bridged)
		airoha_mac_range_add(&wan, gdm4->dev_addr);
	if (gdm2 && (gdm2->flags & IFF_UP))
		airoha_mac_range_add(&wan, gdm2->dev_addr);

	for_each_netdev(&init_net, dev) {
		if (!(dev->flags & IFF_UP) || dev->type != ARPHRD_ETHER ||
		    dev->dev.parent || dev->ieee80211_ptr ||
		    (dev->flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) ||
		    !is_valid_ether_addr(dev->dev_addr))
			continue;

		airoha_mac_range_add(&lan, dev->dev_addr);
		if (!gdm4_bridged)
			airoha_mac_range_add(&wan, dev->dev_addr);
	}

	if (gdm1) {
		airoha_add_dsa_macs(&lan, gdm1);
		if (!lan.valid)
			airoha_mac_range_add(&lan, gdm1->dev_addr);
		airoha_mac_range_write(eth, REG_FE_LAN_MAC_H, &lan);
	}
	if ((gdm4 && (gdm4->flags & IFF_UP) && !gdm4_bridged) ||
	    (gdm2 && (gdm2->flags & IFF_UP))) {
		airoha_mac_range_write(eth, REG_FE_WAN_MAC_H, &wan);
	}
}

/* UBI may attach after the GDM and DSA devices were registered. Retry
 * only temporary addresses, before the first open or at xPON bind.
 */
static void airoha_retry_factory_mac(struct net_device *ndev)
{
	struct sockaddr addr = { .sa_family = ARPHRD_ETHER };

	ASSERT_RTNL();
	if (ndev->addr_assign_type != NET_ADDR_RANDOM ||
	    !ndev->dev.of_node || ndev->type != ARPHRD_ETHER)
		return;
	if (!of_device_is_compatible(ndev->dev.of_node, "airoha,eth-mac") &&
	    !(ndev->dev.parent && ndev->dev.parent->of_node &&
	      of_device_is_compatible(ndev->dev.parent->of_node, "airoha,en7581-switch")))
		return;
	if (!nvmem_get_mac_address(&ndev->dev, addr.sa_data))
		dev_set_mac_address(ndev, &addr, NULL);
}

static int airoha_netdev_event(struct notifier_block *nb, unsigned long event,
			       void *ptr)
{
	struct airoha_eth *eth = container_of(nb, struct airoha_eth, netdev_nb);

	switch (event) {
	case NETDEV_PRE_UP:
		airoha_retry_factory_mac(netdev_notifier_info_to_dev(ptr));
		break;
	case NETDEV_UP:
	case NETDEV_DOWN:
	case NETDEV_CHANGEADDR:
	case NETDEV_CHANGE:
		airoha_eth_sync_fe_macs(eth);
		break;
	}
	return NOTIFY_DONE;
}

static void airoha_change_rx_flags(struct net_device *ndev, int flags)
{
	struct airoha_mac *mac = netdev_priv(ndev);

	/* Linux 5.6 excludes standalone IFF_PROMISC changes from NETDEV_CHANGE. */
	if (mac->id == AIROHA_GDM4_IDX && (flags & IFF_PROMISC)) {
		bool wan = !(ndev->flags & IFF_PROMISC);

		airoha_eth_sync_fe_macs(mac->eth);
		airoha_set_gdm_port_fwd_cfg(mac->eth, REG_GDM_FWD_CFG(mac->id),
					    wan ? FE_PSE_PORT_CDM2 : FE_PSE_PORT_CDM1);
#ifdef CONFIG_NET_AIROHA_PPE
		airoha_ppe_port(mac);
#endif
	}
}

static int airoha_change_mac(struct net_device *ndev, void *addr)
{
	struct airoha_mac *mac = netdev_priv(ndev);
	int ret = eth_mac_addr(ndev, addr);

	if (!ret)
		airoha_eth_sync_fe_macs(mac->eth);
	return ret;
}

static int airoha_open(struct net_device *ndev)
{
	struct airoha_mac *mac = netdev_priv(ndev);
	int ret;

	if (mac->pon_data_path) {
		if (!mac->pon_link_ops)
			return -ENODEV;
		netif_carrier_off(ndev);
		netif_tx_disable(ndev);
		airoha_eth_sync_fe_macs(mac->eth);
		airoha_set_gdm_port_fwd_cfg(mac->eth, REG_GDM_FWD_CFG(mac->id),
					    FE_PSE_PORT_CDM2);
#ifdef CONFIG_NET_AIROHA_PPE
		airoha_ppe_port(mac);
#endif
		ret = mac->pon_link_ops->start(mac->pon_link_priv);
		if (ret)
			airoha_set_gdm_port_fwd_cfg(mac->eth, REG_GDM_FWD_CFG(mac->id),
						    FE_PSE_PORT_DROP);
		return ret;
	}
	ret = phylink_of_phy_connect(mac->phylink, ndev->dev.of_node, 0);
	if (ret)
		return ret;
	if (mac->pcs) {
		ret = airoha_pcs_config(mac->pcs, SPEED_2500);
		if (ret) {
			phylink_disconnect_phy(mac->phylink);
			return ret;
		}
		airoha_fe_set(mac->eth, REG_FE_VIP_PORT_EN, XSI_ETH_VIP_PORT_MASK);
		airoha_fe_set(mac->eth, REG_FE_IFC_PORT_EN, XSI_ETH_VIP_PORT_MASK);
	}
	airoha_eth_sync_fe_macs(mac->eth);
	airoha_fe_set(mac->eth, REG_GDM_INGRESS_CFG(mac->id), GDM_STAG_EN_MASK);
	/* Keep flood traffic on the CPU when PPE handles unicast. */
	airoha_set_gdm_port_fwd_cfg(mac->eth, REG_GDM_FWD_CFG(mac->id),
				    (mac->pcs && !(ndev->flags & IFF_PROMISC)) ?
					    FE_PSE_PORT_CDM2 : FE_PSE_PORT_CDM1);
#ifdef CONFIG_NET_AIROHA_PPE
	airoha_ppe_port(mac);
#endif
	phylink_start(mac->phylink);
	netif_start_queue(ndev);
	return 0;
}

static int airoha_stop(struct net_device *ndev)
{
	struct airoha_mac *mac = netdev_priv(ndev);

	netif_tx_disable(ndev);
	airoha_set_gdm_port_fwd_cfg(mac->eth, REG_GDM_FWD_CFG(mac->id),
				    FE_PSE_PORT_DROP);
#ifdef CONFIG_NET_AIROHA_PPE
	if (!mac->pon_data_path && mac->eth->ppe)
		airoha_ppe_flush(mac->eth->ppe);
#endif
	if (mac->pon_data_path) {
		mac->pon_link_ops->stop(mac->pon_link_priv);
		netif_carrier_off(ndev);
		return 0;
	}
	phylink_stop(mac->phylink);
	phylink_disconnect_phy(mac->phylink);
	return 0;
}

static const struct net_device_ops airoha_netdev_ops = {
	.ndo_open = airoha_open,
	.ndo_change_rx_flags = airoha_change_rx_flags,
	.ndo_stop = airoha_stop,
	.ndo_start_xmit = airoha_xmit,
	.ndo_set_mac_address = airoha_change_mac,
	.ndo_validate_addr = eth_validate_addr,
};

int airoha_eth_pon_xmit_control(
	struct net_device *pon_netdev, struct net_device *control_netdev,
	struct sk_buff *skb, const struct airoha_pon_ctrl_tx_info *info)
{
	struct airoha_mac *dev;

	/* pon_netdev owns QDMA while control_netdev owns the control queue. */
	if (!pon_netdev || !control_netdev || !skb || !info ||
	    pon_netdev->netdev_ops != &airoha_netdev_ops)
		goto drop;
	dev = netdev_priv(pon_netdev);
	if (!dev->pon_data_path ||
	    !netif_running(pon_netdev) || !READ_ONCE(dev->pon_link_ops))
		goto drop;
	if (info->type != AIROHA_PON_CTRL_OMCI &&
	    info->type != AIROHA_PON_CTRL_EPON_OAM)
		goto drop;
	if (info->channel >= 32 || info->key_index >= 2)
		goto drop;
	if (info->type == AIROHA_PON_CTRL_OMCI && info->channel)
		goto drop;

	return airoha_dev_xmit_common(skb, control_netdev, dev, info);

drop:
	if (skb)
		dev_kfree_skb_any(skb);
	if (control_netdev)
		control_netdev->stats.tx_dropped++;
	return NETDEV_TX_OK;
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_xmit_control);

#include "airoha_pon_transaction.h"

static int airoha_eth_pon_commit_config(struct airoha_mac *dev,
					struct airoha_pon_flow_table *table, u32 tag)
{
	struct airoha_pon_flow_table *old;
	int err;

	/* update_begin has blocked TX and drained all pre-update readers. */
	mutex_lock(&dev->pon_config_lock);
	err = -EBUSY;
	if (!dev->pon_update_ready)
		goto unlock;
	err = -EINVAL;
	if (airoha_pon_table_channels(table, tag) & ~dev->pon_update_channels)
		goto unlock;
	err = airoha_ppe_remove_egress_flows(dev);
	if (err)
		goto unlock;
	old = rcu_replace_pointer(dev->pon_flow_table, table,
				  lockdep_is_held(&dev->pon_config_lock));
	WRITE_ONCE(dev->pon_qdma_tag, tag);
	if (old)
		kfree_rcu(old, rcu);
unlock:
	mutex_unlock(&dev->pon_config_lock);
	if (err)
		kfree(table);
	return err;
}

int airoha_eth_pon_replace_flows(
	struct net_device *netdev, const struct airoha_pon_flow_config *flows,
	unsigned int count)
{
	struct airoha_pon_flow_table *table = NULL;
	struct airoha_mac *dev;
	unsigned int i, j;

	if (!netdev || netdev->netdev_ops != &airoha_netdev_ops)
		return -EINVAL;
	dev = netdev_priv(netdev);
	if (!dev->pon_data_path)
		return -EOPNOTSUPP;
	if (count > 32 || (count && !flows))
		return -EINVAL;
	if (count) {
		table = kzalloc(struct_size(table, entries, count), GFP_KERNEL);
		if (!table)
			return -ENOMEM;
		table->count = count;
		for (i = 0; i < count; i++) {
			if (flows[i].tcont >= 32 ||
			    (flows[i].vlan_id > 4094 &&
			     flows[i].vlan_id != AIROHA_PON_VID_ANY) ||
			    !flows[i].pbit_mask) {
				kfree(table);
				return -EINVAL;
			}
			/*
			 * VID_ANY matches untagged frames and follows exact VID lookup.
			 * Duplicate VID and P-bit keys conflict.
			 */
			for (j = 0; j < i; j++)
				if (flows[i].vlan_id == flows[j].vlan_id &&
				    flows[i].pbit_mask & flows[j].pbit_mask) {
					kfree(table);
					return -EINVAL;
				}
			table->entries[i].vlan_id = flows[i].vlan_id;
			table->entries[i].pbit_mask = flows[i].pbit_mask;
			table->entries[i].tag = AIROHA_PON_QDMA_VALID |
				FIELD_PREP(AIROHA_PON_QDMA_TCONT_MASK,
					   flows[i].tcont) |
				FIELD_PREP(AIROHA_PON_QDMA_GEM_MASK,
					   flows[i].gem_id) |
				FIELD_PREP(AIROHA_PON_QDMA_PBIT_MASK,
					   flows[i].pbit_mask);
		}
	}

	return airoha_eth_pon_commit_config(dev, table, 0);
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_replace_flows);

int airoha_eth_pon_configure(struct net_device *netdev, u8 tcont,
			     u16 gem_id, bool valid)
{
	struct airoha_pon_flow_config flow = {
		.tcont = tcont,
		.gem_id = gem_id,
		.vlan_id = AIROHA_PON_VID_ANY,
		.pbit_mask = 0xff,
	};

	return airoha_eth_pon_replace_flows(netdev, valid ? &flow : NULL,
					    valid ? 1 : 0);
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_configure);

int airoha_eth_pon_configure_epon(struct net_device *netdev, u8 channel,
				  bool valid)
{
	struct airoha_mac *dev;
	u32 value = 0;

	if (!netdev || netdev->netdev_ops != &airoha_netdev_ops)
		return -EINVAL;
	dev = netdev_priv(netdev);
	if (!dev->pon_data_path)
		return -EOPNOTSUPP;
	if (valid && channel >= 32)
		return -ERANGE;
	if (valid)
		value = AIROHA_PON_QDMA_VALID | AIROHA_PON_QDMA_EPON |
			FIELD_PREP(AIROHA_PON_QDMA_TCONT_MASK, channel);

	return airoha_eth_pon_commit_config(dev, NULL, value);
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_configure_epon);

int airoha_eth_pon_get_datapath_stats(
	struct net_device *netdev, struct airoha_pon_datapath_stats *stats)
{
	struct airoha_mac *dev;

	if (!netdev || !stats || netdev->netdev_ops != &airoha_netdev_ops)
		return -EINVAL;
	dev = netdev_priv(netdev);
	if (!dev->pon_data_path)
		return -EOPNOTSUPP;

	memset(stats, 0, sizeof(*stats));
	airoha_pon_read_datapath_stats(dev, stats);
	return 0;
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_get_datapath_stats);

int airoha_eth_pon_register_controller(
	struct net_device *netdev, const struct airoha_pon_link_ops *ops,
	void *priv)
{
	struct airoha_mac *dev;
	int ret = 0;

	if (!netdev || !ops || !ops->start || !ops->stop || !priv ||
	    netdev->netdev_ops != &airoha_netdev_ops)
		return -EINVAL;
	dev = netdev_priv(netdev);
	if (!dev->pon_data_path)
		return -EOPNOTSUPP;

	/* RTNL serializes controller registration and interface state. */
	/* The controller takes line ownership while the interface is down. */
	rtnl_lock();
	if (netif_running(netdev))
		ret = -EBUSY;
	else if (dev->pon_link_ops)
		ret = -EEXIST;
	else {
		struct net_device *port;

		for_each_netdev(&init_net, port)
			airoha_retry_factory_mac(port);
		WRITE_ONCE(dev->pon_link_priv, priv);
		/* Publishing ops marks the fully initialized private context. */
		smp_store_release(&dev->pon_link_ops, ops);
	}
	rtnl_unlock();

	return ret;
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_register_controller);

void airoha_eth_pon_unregister_controller(struct net_device *netdev,
					  void *priv)
{
	struct airoha_mac *dev;

	if (!netdev || netdev->netdev_ops != &airoha_netdev_ops)
		return;
	dev = netdev_priv(netdev);
	if (!dev->pon_data_path)
		return;

	rtnl_lock();
	if (READ_ONCE(dev->pon_link_priv) == priv) {
		/* dev_close() completes ndo_stop before clearing the controller pointer. */
		if (netif_running(netdev))
			dev_close(netdev);
		/* synchronize_net() drains NAPI callbacks holding the old ops pointer. */
		WRITE_ONCE(dev->pon_link_ops, NULL);
		synchronize_net();
		WRITE_ONCE(dev->pon_link_priv, NULL);
	}
	rtnl_unlock();
}
EXPORT_SYMBOL_GPL(airoha_eth_pon_unregister_controller);

static void airoha_drvinfo(struct net_device *ndev, struct ethtool_drvinfo *info)
{
	struct airoha_mac *mac = netdev_priv(ndev);

	strscpy(info->driver, "airoha_eth", sizeof(info->driver));
	snprintf(info->bus_info, sizeof(info->bus_info), "airoha-gdm%u", mac->id);
}

static int airoha_ksettings(struct net_device *ndev,
			    struct ethtool_link_ksettings *cmd)
{
	struct airoha_mac *mac = netdev_priv(ndev);

	if (mac->pon_data_path)
		return -EOPNOTSUPP;
	return phylink_ethtool_ksettings_get(mac->phylink, cmd);
}

static const struct ethtool_ops airoha_ethtool_ops = {
	.get_drvinfo = airoha_drvinfo,
	.get_link = ethtool_op_get_link,
	.get_link_ksettings = airoha_ksettings,
};

static int airoha_add_mac(struct airoha_eth *eth, struct device_node *np)
{
	struct net_device *ndev;
	struct airoha_mac *mac;
	bool pon = of_property_read_bool(np, "airoha,pon-data-path");
	phy_interface_t mode = PHY_INTERFACE_MODE_NA;
	const u8 *addr;
	u32 id;
	int ret;

	if (of_property_read_u32(np, "reg", &id) ||
	    (id != AIROHA_GDM1_IDX && id != AIROHA_GDM2_IDX && id != AIROHA_GDM4_IDX) ||
	    pon != (id == AIROHA_GDM2_IDX) || eth->ports[id - 1])
		return -EINVAL;
	if (!pon) {
		ret = of_get_phy_mode(np, &mode);
		if (ret)
			return ret;
	}

	ndev = devm_alloc_etherdev(eth->dev, sizeof(*mac));
	if (!ndev)
		return -ENOMEM;
	/* RouterOS enumerates eth* devices even without a ros-name. */
	if (!of_property_read_bool(np, "ros-name"))
		snprintf(ndev->name, IFNAMSIZ, "gdm%u", id);
	SET_NETDEV_DEV(ndev, eth->dev);
	ndev->dev.of_node = np;
	ndev->netdev_ops = &airoha_netdev_ops;
	ndev->ethtool_ops = &airoha_ethtool_ops;
	ndev->hw_features = NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM | NETIF_F_RXCSUM |
			    NETIF_F_SG | NETIF_F_TSO | NETIF_F_TSO6;
	ndev->features |= ndev->hw_features;
	ndev->vlan_features = ndev->hw_features;
	ndev->max_mtu = ETH_DATA_LEN + MTK_HDR_LEN;
	mac = netdev_priv(ndev);
	mac->id = id;
	mac->eth = eth;
	mac->qdma = &eth->qdma[pon || id == AIROHA_GDM4_IDX];
	mac->pon_data_path = pon;
	ndev->irq = mac->qdma->irq_banks[0].irq;
	if (id == AIROHA_GDM4_IDX) {
		mac->pcs = airoha_pcs_get(np);
		if (IS_ERR(mac->pcs))
			return PTR_ERR(mac->pcs);
	}

	addr = of_get_mac_address(np);
	if (!IS_ERR_OR_NULL(addr) && is_valid_ether_addr(addr)) {
		ether_addr_copy(ndev->dev_addr, addr);
	} else if (pon || of_property_match_string(np, "nvmem-cell-names",
						   "mac-address") >= 0) {
		if (nvmem_get_mac_address(&ndev->dev, ndev->dev_addr)) {
			/* DSA opens GDM1 before the factory volume is available.
			 * The FE comparator can be updated while the MAC runs.
			 */
			if (!pon)
				ndev->priv_flags |= IFF_LIVE_ADDR_CHANGE;
			eth_hw_addr_random(ndev);
		}
	} else {
		u8 fallback[ETH_ALEN] = { 0x02, 0x75, 0x81, 0x55, 0x85, id };

		ether_addr_copy(ndev->dev_addr, fallback);
	}
	if (pon) {
		mac->pon_retirement = devm_kzalloc(eth->dev,
						    sizeof(*mac->pon_retirement), GFP_KERNEL);
		if (!mac->pon_retirement)
			return -ENOMEM;
		mutex_init(&mac->pon_config_lock);
		init_waitqueue_head(&mac->pon_tx_wait);
		/* Keep GDM4 on WAN0. GDM2 uses the second WAN source on QDMA1. */
		airoha_set_gdm_port_fwd_cfg(eth, REG_GDM_FWD_CFG(id), FE_PSE_PORT_DROP);
		airoha_fe_clear(eth, REG_GDM_LPBK_CFG(id),
				LPBK_CHAN_MASK | LPBK_MODE_MASK | LPBK_EN_MASK);
		airoha_fe_set(eth, REG_GDM_FWD_CFG(id), GDM_STRIP_CRC_MASK);
		airoha_fe_rmw(eth, REG_FE_WAN_PORT, WAN1_EN_MASK | WAN1_MASK,
			      WAN1_EN_MASK | FIELD_PREP(WAN1_MASK, AIROHA_GDM2_IDX));
		airoha_fe_rmw(eth, REG_SP_DFT_CPORT(0), SP_CPORT_MASK(2),
			      FIELD_PREP(SP_CPORT_MASK(2), FE_PSE_PORT_CDM2));
		airoha_fe_set(eth, REG_FE_VIP_PORT_EN, BIT(AIROHA_GDM2_IDX));
		airoha_fe_set(eth, REG_FE_IFC_PORT_EN, BIT(AIROHA_GDM2_IDX));
		goto ready;
	}
	mac->config.dev = &ndev->dev;
	mac->config.type = PHYLINK_NETDEV;
	mac->phylink = phylink_create(&mac->config, of_fwnode_handle(np), mode,
				      &airoha_link_ops);
	if (IS_ERR(mac->phylink))
		return PTR_ERR(mac->phylink);
ready:
	netif_carrier_off(ndev);
	eth->ports[id - 1] = ndev;
	return 0;
}

static int airoha_reset(struct device *dev)
{
	static const char * const names[] = {
		"hsi0-mac", "hsi1-mac", "hsi-mac", "xfp-mac", "fe", "pdma", "qdma",
	};
	struct reset_control *rst[ARRAY_SIZE(names)];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(names); i++) {
		rst[i] = devm_reset_control_get_exclusive(dev, names[i]);
		if (IS_ERR(rst[i]))
			return PTR_ERR(rst[i]);
	}
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		ret = reset_control_assert(rst[i]);
		if (ret)
			return ret;
	}
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		if (i == 4)
			msleep(20);
		ret = reset_control_deassert(rst[i]);
		if (ret)
			return ret;
	}
	msleep(20);
	return 0;
}

static int airoha_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct airoha_eth *eth;
	int i, j, ret;

	eth = devm_kzalloc(dev, sizeof(*eth), GFP_KERNEL);
	if (!eth)
		return -ENOMEM;
	eth->dev = dev;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	eth->fe_regs = devm_platform_ioremap_resource_byname(pdev, "fe");
	if (IS_ERR(eth->fe_regs))
		return PTR_ERR(eth->fe_regs);
	eth->napi_dev = devm_kzalloc(dev, sizeof(*eth->napi_dev), GFP_KERNEL);
	if (!eth->napi_dev)
		return -ENOMEM;
	init_dummy_netdev(eth->napi_dev);
	ret = airoha_reset(dev);
	if (ret)
		return ret;
	ret = airoha_fe_init(eth);
	if (ret)
		return ret;
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		ret = airoha_qdma_init(pdev, eth, &eth->qdma[i]);
		if (ret)
			goto cleanup;
	}
	for_each_available_child_of_node(dev->of_node, np) {
		if (!of_device_is_compatible(np, "airoha,eth-mac"))
			continue;
		ret = airoha_add_mac(eth, np);
		if (ret) {
			of_node_put(np);
			goto cleanup;
		}
	}

	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		airoha_qdma_start_napi(&eth->qdma[i]);
	set_bit(DEV_STATE_INITIALIZED, &eth->state);
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		airoha_qdma_set(&eth->qdma[i], REG_QDMA_GLOBAL_CFG,
				GLOBAL_CFG_TX_DMA_EN_MASK | GLOBAL_CFG_RX_DMA_EN_MASK);

	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		if (!eth->ports[i])
			continue;
		ret = register_netdev(eth->ports[i]);
		if (ret)
			goto unregister;
	}
	eth->netdev_nb.notifier_call = airoha_netdev_event;
	ret = register_netdevice_notifier_net(&init_net, &eth->netdev_nb);
	if (ret)
		goto unregister;
#ifdef CONFIG_NET_AIROHA_PPE
	airoha_ppe_register(eth);
	for (i = 0; i < 2; i++) {
		np = of_parse_phandle(dev->of_node, "airoha,wed", i);
		if (!np)
			break;
		ret = airoha_wed_add_hw(eth, np, i);
		if (ret) {
			dev_warn(dev, "WED%d unavailable: %d\n", i, ret);
			break;
		}
	}
#endif
	return 0;

unregister:
	while (i--)
		if (eth->ports[i])
			unregister_netdev(eth->ports[i]);
	clear_bit(DEV_STATE_INITIALIZED, &eth->state);
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++) {
		struct airoha_qdma *qdma = &eth->qdma[i];
		u32 status;

		airoha_qdma_clear(qdma, REG_QDMA_GLOBAL_CFG,
				  GLOBAL_CFG_TX_DMA_EN_MASK | GLOBAL_CFG_RX_DMA_EN_MASK);
		if (readl_poll_timeout(qdma->regs + REG_QDMA_GLOBAL_CFG, status,
				       !(status & (GLOBAL_CFG_RX_DMA_BUSY_MASK |
						   GLOBAL_CFG_TX_DMA_BUSY_MASK)),
				       1000, 50000))
			dev_warn(dev, "QDMA%d busy on shutdown\n", i);
		for (j = 0; j < ARRAY_SIZE(qdma->irq_banks); j++)
			synchronize_irq(qdma->irq_banks[j].irq);
		airoha_qdma_stop_napi(qdma);
	}
cleanup:
	for (i = 0; i < ARRAY_SIZE(eth->qdma); i++)
		airoha_qdma_cleanup(&eth->qdma[i]);
	for (i = 0; i < ARRAY_SIZE(eth->ports); i++) {
		struct airoha_mac *mac;

		if (!eth->ports[i])
			continue;
		mac = netdev_priv(eth->ports[i]);
		if (mac->phylink)
			phylink_destroy(mac->phylink);
	}
	return ret;
}

static const struct of_device_id airoha_match[] = {
	{ .compatible = "airoha,en7581-eth" },
	{}
};

static struct platform_driver airoha_driver = {
	.probe = airoha_probe,
	.driver = {
		.name = "airoha-eth",
		.of_match_table = airoha_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(airoha_driver);

MODULE_AUTHOR("Lorenzo Bianconi <lorenzo@kernel.org>");
MODULE_LICENSE("GPL");
