// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS simple queue filters, ordered by the insertion handle. */
#include <linux/compat.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/module.h>
#include <net/pkt_cls.h>

enum {
	LINEAR_UNSPEC,
	LINEAR_FLAGS,
	LINEAR_CLASSID,
	LINEAR_BEFORE,
	LINEAR_MATCH,
};

struct linear_prefix {
	__be32 addr[4];
	__be32 mask[4];
};

struct linear_match {
	u32 iif;
	u32 oif;
	u8 upload;
	u8 download;
	__be16 protocol;
	struct linear_prefix src;
	struct linear_prefix dst;
	u32 mark;
};

struct linear_rule {
	struct list_head list;
	struct rcu_head rcu;
	u32 handle;
	u32 flags;
	u32 classid;
	struct linear_match match;
};

struct linear_head {
	struct list_head rules;
	struct rcu_head rcu;
};

static const struct nla_policy linear_policy[LINEAR_MATCH + 1] = {
	[LINEAR_FLAGS] = { .type = NLA_U32 },
	[LINEAR_CLASSID] = { .type = NLA_U32 },
	[LINEAR_BEFORE] = { .type = NLA_U32 },
	[LINEAR_MATCH] = NLA_POLICY_EXACT_LEN(sizeof(struct linear_match)),
};

static bool linear_match_addr(const struct linear_prefix *prefix,
			      const __be32 *addr, int words)
{
	int i;

	for (i = 0; i < words; i++)
		if ((addr[i] ^ prefix->addr[i]) & prefix->mask[i])
			return false;
	return true;
}

static int linear_classify(struct sk_buff *skb, const struct tcf_proto *tp,
			   struct tcf_result *res)
{
	struct linear_head *head = rcu_dereference_bh(tp->root);
	struct linear_rule *rule;
	struct ipv6hdr ip6buf;
	struct iphdr ipbuf;
	const __be32 *src, *dst;
	int words;

	if (skb->protocol == htons(ETH_P_IP)) {
		const struct iphdr *ip = skb_header_pointer(skb, skb_network_offset(skb),
							    sizeof(ipbuf), &ipbuf);

		if (!ip)
			return -1;
		src = &ip->saddr;
		dst = &ip->daddr;
		words = 1;
	} else if (skb->protocol == htons(ETH_P_IPV6)) {
		const struct ipv6hdr *ip6 = skb_header_pointer(skb, skb_network_offset(skb),
							       sizeof(ip6buf), &ip6buf);

		if (!ip6)
			return -1;
		src = ip6->saddr.s6_addr32;
		dst = ip6->daddr.s6_addr32;
		words = 4;
	} else {
		return -1;
	}

	list_for_each_entry_rcu(rule, &head->rules, list) {
		const struct linear_match *m = &rule->match;

		if ((m->protocol != htons(ETH_P_ALL) && m->protocol != skb->protocol) ||
		    (m->iif && m->iif != skb->skb_iif) ||
		    (m->oif && m->oif != skb->ros_imq_oif) ||
		    (m->mark != U32_MAX && m->mark != skb->mark) ||
		    !linear_match_addr(&m->src, src, words) ||
		    !linear_match_addr(&m->dst, dst, words))
			continue;

		res->classid = rule->classid;
		res->class = 0;
		return 0;
	}
	return -1;
}

static int linear_init(struct tcf_proto *tp)
{
	struct linear_head *head = kzalloc_obj(*head);

	if (!head)
		return -ENOMEM;
	INIT_LIST_HEAD(&head->rules);
	rcu_assign_pointer(tp->root, head);
	return 0;
}

static void *linear_get(struct tcf_proto *tp, u32 handle)
{
	struct linear_head *head = rtnl_dereference(tp->root);
	struct linear_rule *rule;

	list_for_each_entry(rule, &head->rules, list)
		if (rule->handle == handle)
			return rule;
	return NULL;
}

static int linear_change(struct net *net, struct sk_buff *skb, struct tcf_proto *tp,
			 unsigned long base, u32 handle, struct nlattr **tca,
			 void **arg, u32 flags, struct netlink_ext_ack *extack)
{
	struct linear_head *head = rtnl_dereference(tp->root);
	struct linear_rule *rule, *before, *old = *arg;
	struct nlattr *tb[LINEAR_MATCH + 1];
	int err;

	if (!handle || !tca[TCA_OPTIONS] || !in_compat_syscall())
		return -EINVAL;
	err = nla_parse_nested_deprecated(tb, LINEAR_MATCH, tca[TCA_OPTIONS],
					  linear_policy, extack);
	if (err)
		return err;
	if (!tb[LINEAR_MATCH] || !tb[LINEAR_CLASSID])
		return -EINVAL;
	before = linear_get(tp, nla_get_u32_default(tb[LINEAR_BEFORE], 0));
	rule = kzalloc_obj(*rule);
	if (!rule)
		return -ENOMEM;
	rule->handle = handle;
	rule->classid = nla_get_u32(tb[LINEAR_CLASSID]);
	rule->flags = nla_get_u32_default(tb[LINEAR_FLAGS], 0);
	nla_memcpy(&rule->match, tb[LINEAR_MATCH], sizeof(rule->match));
	if (old) {
		list_replace_rcu(&old->list, &rule->list);
		kfree_rcu(old, rcu);
	} else {
		list_add_tail_rcu(&rule->list, before ? &before->list : &head->rules);
	}
	*arg = rule;
	return 0;
}

static int linear_delete(struct tcf_proto *tp, void *arg, bool *last,
			 bool rtnl_held, struct netlink_ext_ack *extack)
{
	struct linear_head *head = rtnl_dereference(tp->root);
	struct linear_rule *rule = arg;

	list_del_rcu(&rule->list);
	kfree_rcu(rule, rcu);
	*last = list_empty(&head->rules);
	return 0;
}

static void linear_destroy(struct tcf_proto *tp, bool rtnl_held,
			   struct netlink_ext_ack *extack)
{
	struct linear_head *head = rtnl_dereference(tp->root);
	struct linear_rule *rule, *next;

	list_for_each_entry_safe(rule, next, &head->rules, list) {
		list_del_rcu(&rule->list);
		kfree_rcu(rule, rcu);
	}
	kfree_rcu(head, rcu);
}

static void linear_walk(struct tcf_proto *tp, struct tcf_walker *arg, bool rtnl_held)
{
	struct linear_head *head = rtnl_dereference(tp->root);
	struct linear_rule *rule;

	list_for_each_entry(rule, &head->rules, list)
		if (!tc_cls_stats_dump(tp, arg, rule))
			break;
}

static int linear_dump(struct net *net, struct tcf_proto *tp, void *arg,
		       struct sk_buff *skb, struct tcmsg *t, bool rtnl_held)
{
	struct linear_rule *rule = arg;
	struct nlattr *nest;

	if (!rule)
		return skb->len;
	t->tcm_handle = rule->handle;
	nest = nla_nest_start_noflag(skb, TCA_OPTIONS);
	if (!nest)
		return -EMSGSIZE;
	if (nla_put_u32(skb, LINEAR_FLAGS, rule->flags) ||
	    nla_put_u32(skb, LINEAR_CLASSID, rule->classid) ||
	    nla_put(skb, LINEAR_MATCH, sizeof(rule->match), &rule->match)) {
		nla_nest_cancel(skb, nest);
		return -EMSGSIZE;
	}
	nla_nest_end(skb, nest);
	return skb->len;
}

static struct tcf_proto_ops linear_ops __read_mostly = {
	.kind = "linear",
	.classify = linear_classify,
	.init = linear_init,
	.destroy = linear_destroy,
	.get = linear_get,
	.change = linear_change,
	.delete = linear_delete,
	.walk = linear_walk,
	.dump = linear_dump,
	.owner = THIS_MODULE,
};

static int __init linear_register(void)
{
	return register_tcf_proto_ops(&linear_ops);
}
module_init(linear_register);
