// SPDX-License-Identifier: GPL-2.0-only
/*
 *	xt_iprange - Netfilter module to match IP address ranges
 *
 *	(C) 2003 Jozsef Kadlecsik <kadlec@netfilter.org>
 *	(C) CC Computer Consultants GmbH, 2008
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/module.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/netfilter/x_tables.h>
#include <linux/netfilter/xt_iprange.h>

static bool iprange_match4(const struct iphdr *iph, __be32 src_min,
			   __be32 src_max, __be32 dst_min, __be32 dst_max,
			   u8 flags)
{
	bool outside;

	if (flags & IPRANGE_SRC) {
		outside = ntohl(iph->saddr) < ntohl(src_min) ||
			  ntohl(iph->saddr) > ntohl(src_max);
		if (outside != !!(flags & IPRANGE_SRC_INV))
			return false;
	}
	if (flags & IPRANGE_DST) {
		outside = ntohl(iph->daddr) < ntohl(dst_min) ||
			  ntohl(iph->daddr) > ntohl(dst_max);
		if (outside != !!(flags & IPRANGE_DST_INV))
			return false;
	}
	return true;
}

#ifdef CONFIG_ROUTEROS_74_COMPAT
/* RouterOS uses the original IPv4-only layout, before nf_inet_addr. */
struct iprange_mtinfo_v0 {
	__be32 src_min, src_max;
	__be32 dst_min, dst_max;
	u8 flags;
};

static bool iprange_mt4_v0(const struct sk_buff *skb, struct xt_action_param *par)
{
	const struct iprange_mtinfo_v0 *info = par->matchinfo;

	return iprange_match4(ip_hdr(skb), info->src_min, info->src_max,
			      info->dst_min, info->dst_max, info->flags);
}
#endif

static bool
iprange_mt4(const struct sk_buff *skb, struct xt_action_param *par)
{
	const struct xt_iprange_mtinfo *info = par->matchinfo;

	return iprange_match4(ip_hdr(skb), info->src_min.ip, info->src_max.ip,
			      info->dst_min.ip, info->dst_max.ip, info->flags);
}

static inline int
iprange_ipv6_lt(const struct in6_addr *a, const struct in6_addr *b)
{
	unsigned int i;

	for (i = 0; i < 4; ++i) {
		if (a->s6_addr32[i] != b->s6_addr32[i])
			return ntohl(a->s6_addr32[i]) < ntohl(b->s6_addr32[i]);
	}

	return 0;
}

static bool
iprange_mt6(const struct sk_buff *skb, struct xt_action_param *par)
{
	const struct xt_iprange_mtinfo *info = par->matchinfo;
	const struct ipv6hdr *iph = ipv6_hdr(skb);
	bool m;

	if (info->flags & IPRANGE_SRC) {
		m  = iprange_ipv6_lt(&iph->saddr, &info->src_min.in6);
		m |= iprange_ipv6_lt(&info->src_max.in6, &iph->saddr);
		m ^= !!(info->flags & IPRANGE_SRC_INV);
		if (m)
			return false;
	}
	if (info->flags & IPRANGE_DST) {
		m  = iprange_ipv6_lt(&iph->daddr, &info->dst_min.in6);
		m |= iprange_ipv6_lt(&info->dst_max.in6, &iph->daddr);
		m ^= !!(info->flags & IPRANGE_DST_INV);
		if (m)
			return false;
	}
	return true;
}

static struct xt_match iprange_mt_reg[] __read_mostly = {
#ifdef CONFIG_ROUTEROS_74_COMPAT
	{
		.name      = "iprange",
		.revision  = 0,
		.family    = NFPROTO_IPV4,
		.match     = iprange_mt4_v0,
		.matchsize = sizeof(struct iprange_mtinfo_v0),
		.me        = THIS_MODULE,
	},
#endif
	{
		.name      = "iprange",
		.revision  = 1,
		.family    = NFPROTO_IPV4,
		.match     = iprange_mt4,
		.matchsize = sizeof(struct xt_iprange_mtinfo),
		.me        = THIS_MODULE,
	},
	{
		.name      = "iprange",
		.revision  = 1,
		.family    = NFPROTO_IPV6,
		.match     = iprange_mt6,
		.matchsize = sizeof(struct xt_iprange_mtinfo),
		.me        = THIS_MODULE,
	},
};

static int __init iprange_mt_init(void)
{
	return xt_register_matches(iprange_mt_reg, ARRAY_SIZE(iprange_mt_reg));
}

static void __exit iprange_mt_exit(void)
{
	xt_unregister_matches(iprange_mt_reg, ARRAY_SIZE(iprange_mt_reg));
}

module_init(iprange_mt_init);
module_exit(iprange_mt_exit);
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jozsef Kadlecsik <kadlec@netfilter.org>");
MODULE_AUTHOR("Jan Engelhardt <jengelh@medozas.de>");
MODULE_DESCRIPTION("Xtables: arbitrary IPv4 range matching");
MODULE_ALIAS("ipt_iprange");
MODULE_ALIAS("ip6t_iprange");
