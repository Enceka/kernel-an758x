// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS IPv4 endpoint-independent UDP mappings. */
#include <linux/hashtable.h>
#include <linux/inetdevice.h>
#include <linux/module.h>
#include <linux/netfilter/x_tables.h>
#include <linux/random.h>
#include <net/netfilter/nf_conntrack_zones.h>
#include <net/netfilter/nf_nat.h>
#include <net/netfilter/nf_nat_masquerade.h>
#include <net/route.h>

/* Each outbound conntrack owns one reservation. Peers of the same inside
 * endpoint share a port. Only confirmed, live owners admit new inbound flows.
 * The lock also protects the ct pointer until nf_conntrack_free unlinks it.
 */
struct ein_flow {
	struct hlist_node inside;
	struct hlist_node outside;
	struct nf_conn *ct;
	int ifindex;
	__be32 address;
	__be16 port;
};

static DEFINE_HASHTABLE(ein_inside, 10);
static DEFINE_HASHTABLE(ein_outside, 10);
static DEFINE_SPINLOCK(ein_lock);

static u32 ein_key(__be32 addr, __be16 port)
{
	return (__force u32)addr ^ (__force u16)port;
}

static bool ein_same_scope(const struct ein_flow *flow, const struct nf_conn *ct,
			   int ifindex, __be32 address)
{
	return flow->address == address && flow->ifindex == ifindex &&
	       net_eq(nf_ct_net(flow->ct), nf_ct_net(ct)) &&
	       nf_ct_zone_equal(flow->ct, nf_ct_zone(ct), IP_CT_DIR_ORIGINAL) &&
	       nf_ct_zone_equal(flow->ct, nf_ct_zone(ct), IP_CT_DIR_REPLY);
}

static bool ein_port_busy(const struct ein_flow *candidate, __be16 port)
{
	struct ein_flow *flow;

	hash_for_each_possible(ein_outside, flow, outside,
			       ein_key(candidate->address, port)) {
		if (flow->port == port &&
		    ein_same_scope(flow, candidate->ct, candidate->ifindex,
				   candidate->address))
			return true;
	}
	return false;
}

static __be16 ein_choose_port(const struct ein_flow *candidate, bool randomize)
{
	const struct nf_conntrack_tuple *orig;
	struct ein_flow *flow;
	__be16 port;
	int i;

	orig = nf_ct_tuple(candidate->ct, IP_CT_DIR_ORIGINAL);
	hash_for_each_possible(ein_inside, flow, inside,
			       ein_key(orig->src.u3.ip, orig->src.u.udp.port)) {
		const struct nf_conntrack_tuple *owner;

		owner = nf_ct_tuple(flow->ct, IP_CT_DIR_ORIGINAL);
		if (owner->src.u3.ip == orig->src.u3.ip &&
		    owner->src.u.udp.port == orig->src.u.udp.port &&
		    ein_same_scope(flow, candidate->ct, candidate->ifindex,
				   candidate->address))
			return flow->port;
	}

	port = orig->src.u.udp.port;
	if (!randomize && port && !ein_port_busy(candidate, port))
		return port;

	/* Bound work per first packet even when the port space is saturated. */
	for (i = 0; i < 64; i++) {
		port = htons(get_random_u32_inclusive(1024, 65535));
		if (!ein_port_busy(candidate, port))
			return port;
	}
	return 0;
}

void nf_ein_release(struct nf_conn *ct)
{
	struct ein_flow *flow = ct->ein;

	spin_lock_bh(&ein_lock);
	hash_del(&flow->outside);
	hash_del(&flow->inside);
	ct->ein = NULL;
	spin_unlock_bh(&ein_lock);
	kfree(flow);
}

static unsigned int ein_snat(struct sk_buff *skb, struct nf_conn *ct,
			     const struct net_device *out, bool randomize)
{
	const struct nf_conntrack_tuple *orig = nf_ct_tuple(ct, IP_CT_DIR_ORIGINAL);
	struct nf_nat_range2 range = { .flags = NF_NAT_RANGE_PROTO_SPECIFIED };
	const struct nf_conntrack_tuple *reply;
	struct ein_flow *flow;
	unsigned int verdict;
	__be32 nh, address;

	if (!orig->src.u3.ip || ct->ein)
		return XT_CONTINUE;

	nh = rt_nexthop(skb_rtable(skb), ip_hdr(skb)->daddr);
	address = inet_select_addr(out, nh, RT_SCOPE_UNIVERSE);
	if (!address)
		return NF_DROP;

	flow = kmalloc_obj(*flow, GFP_ATOMIC);
	if (!flow)
		return NF_DROP;
	flow->ct = ct;
	flow->ifindex = out->ifindex;
	flow->address = address;

	spin_lock_bh(&ein_lock);
	flow->port = ein_choose_port(flow, randomize);
	if (!flow->port) {
		spin_unlock_bh(&ein_lock);
		kfree(flow);
		return NF_DROP;
	}
	hash_add(ein_inside, &flow->inside, ein_key(orig->src.u3.ip,
						   orig->src.u.udp.port));
	hash_add(ein_outside, &flow->outside, ein_key(address, flow->port));
	ct->ein = flow;
	spin_unlock_bh(&ein_lock);

	/* NAT setup may collect expired conntracks and take ein_lock again. */
	range.min_proto.udp.port = flow->port;
	range.max_proto.udp.port = flow->port;
	verdict = nf_nat_masquerade_ipv4(skb, NF_INET_POST_ROUTING, &range, out);
	reply = nf_ct_tuple(ct, IP_CT_DIR_REPLY);
	if (verdict != NF_ACCEPT || reply->dst.u3.ip != address ||
	    reply->dst.u.udp.port != flow->port) {
		nf_ein_release(ct);
		return NF_DROP;
	}
	return NF_ACCEPT;
}

static unsigned int ein_dnat(struct nf_conn *ct, const struct net_device *in)
{
	const struct nf_conntrack_tuple *orig = nf_ct_tuple(ct, IP_CT_DIR_ORIGINAL);
	__be32 address = orig->dst.u3.ip;
	__be16 port = orig->dst.u.udp.port;
	struct nf_nat_range2 range = {};
	struct ein_flow *flow;

	spin_lock_bh(&ein_lock);
	hash_for_each_possible(ein_outside, flow, outside, ein_key(address, port)) {
		const struct nf_conntrack_tuple *owner;

		if (flow->port != port || !ein_same_scope(flow, ct, in->ifindex, address))
			continue;
		if (!nf_ct_is_confirmed(flow->ct))
			continue;
		smp_acquire__after_ctrl_dep();
		if (nf_ct_is_dying(flow->ct) || nf_ct_is_expired(flow->ct))
			continue;

		owner = nf_ct_tuple(flow->ct, IP_CT_DIR_ORIGINAL);
		range.flags = NF_NAT_RANGE_MAP_IPS | NF_NAT_RANGE_PROTO_SPECIFIED;
		range.min_addr.ip = owner->src.u3.ip;
		range.max_addr.ip = owner->src.u3.ip;
		range.min_proto = owner->src.u;
		range.max_proto = owner->src.u;
		break;
	}
	spin_unlock_bh(&ein_lock);

	if (!range.flags || inet_dev_addr_type(nf_ct_net(ct), in, address) != RTN_LOCAL)
		return XT_CONTINUE;
	return nf_nat_setup_info(ct, &range, NF_NAT_MANIP_DST);
}

static unsigned int ein_target(struct sk_buff *skb, const struct xt_action_param *par)
{
	const struct nf_nat_ipv4_multi_range_compat *mr = par->targinfo;
	enum ip_conntrack_info info;
	struct nf_conn *ct = nf_ct_get(skb, &info);

	if (!ct || info != IP_CT_NEW || nf_ct_protonum(ct) != IPPROTO_UDP ||
	    nf_ct_is_confirmed(ct))
		return XT_CONTINUE;
	if (xt_hooknum(par) == NF_INET_PRE_ROUTING)
		return ein_dnat(ct, xt_in(par));
	return ein_snat(skb, ct, xt_out(par),
			mr->range[0].flags & NF_NAT_RANGE_PROTO_RANDOM);
}

static int ein_check(const struct xt_tgchk_param *par)
{
	const struct nf_nat_ipv4_multi_range_compat *mr = par->targinfo;

	if (mr->rangesize != 1 || (mr->range[0].flags & ~NF_NAT_RANGE_PROTO_RANDOM))
		return -EINVAL;
	return nf_ct_netns_get(par->net, par->family);
}

static void ein_destroy(const struct xt_tgdtor_param *par)
{
	nf_ct_netns_put(par->net, par->family);
}

static struct xt_target ein_reg __read_mostly = {
	.name = "EINAT",
	.family = NFPROTO_IPV4,
	.table = "nat",
	.hooks = BIT(NF_INET_PRE_ROUTING) | BIT(NF_INET_POST_ROUTING),
	.proto = IPPROTO_UDP,
	.targetsize = sizeof(struct nf_nat_ipv4_multi_range_compat),
	.target = ein_target,
	.checkentry = ein_check,
	.destroy = ein_destroy,
	.me = THIS_MODULE,
};

static int __init ein_init(void)
{
	return xt_register_target(&ein_reg);
}
module_init(ein_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RouterOS endpoint-independent IPv4 UDP NAT");
