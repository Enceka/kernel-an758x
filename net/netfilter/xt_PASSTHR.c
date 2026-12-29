// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS counting target. The table walker accounts the packet first. */
#include <linux/module.h>
#include <linux/netfilter/x_tables.h>

static unsigned int passthr_tg(struct sk_buff *skb,
			       const struct xt_action_param *par)
{
	return XT_CONTINUE;
}

static struct xt_target passthr_reg __read_mostly = {
	.name       = "PASSTHR",
	.family     = NFPROTO_UNSPEC,
	.target     = passthr_tg,
	.targetsize = sizeof(__u32),
	.me         = THIS_MODULE,
};

static int __init passthr_init(void)
{
	return xt_register_target(&passthr_reg);
}

static void __exit passthr_exit(void)
{
	xt_unregister_target(&passthr_reg);
}

module_init(passthr_init);
module_exit(passthr_exit);
MODULE_LICENSE("GPL");
MODULE_ALIAS("ipt_PASSTHR");
MODULE_ALIAS("ip6t_PASSTHR");
