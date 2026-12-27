// SPDX-License-Identifier: GPL-2.0-only
/* AN7581 wired flow learning for the Linux 5.6 conntrack path. */
#include <linux/if_vlan.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/ppp_defs.h>
#include <asm/unaligned.h>
#include <net/ip.h>
#include <net/ipv6.h>
#include <net/tcp.h>
#include <net/netfilter/nf_conntrack_acct.h>
#include <net/netfilter/nf_conntrack_core.h>
#include <net/netfilter/nf_conntrack_ecache.h>
#include <net/netfilter/nf_conntrack_helper.h>
#include <net/netfilter/nf_conntrack_timeout.h>
#include <net/netfilter/nf_conntrack_zones.h>
#include "airoha_ppe.h"

enum learning_stage {
	WIRED_RX,
	FORWARDED,
	POST_NAT,
};

static struct airoha_ppe *active_ppe;

void airoha_ppe_rx(struct airoha_ppe *ppe, struct sk_buff *skb, u32 msg)
{
	u32 reason = FIELD_GET(AIROHA_RXD4_PPE_CPU_REASON, msg);
	u32 slot = FIELD_GET(AIROHA_RXD4_FOE_ENTRY, msg);
	struct airoha_skb_ext *ext;

	if (!READ_ONCE(ppe->enabled) || slot >= PPE_ENTRIES ||
	    (reason != PPE_UNBIND_RATE && reason != PPE_UNBIND))
		return;
	ext = skb_ext_add(skb, SKB_EXT_AIROHA);
	if (!ext)
		return;
	ext->generation = READ_ONCE(ppe->generation);
	ext->ct_id = 0;
	ext->slot = slot;
	ext->reason = reason;
	ext->stage = WIRED_RX;
}

static bool eligible(struct nf_conn *ct)
{
	if (!nf_ct_is_confirmed(ct) || nf_ct_is_dying(ct) || nf_ct_is_expired(ct) ||
	    ct->status & (IPS_EXPECTED | IPS_SEQ_ADJUST) || nfct_help(ct))
		return false;
	switch (nf_ct_protonum(ct)) {
	case IPPROTO_TCP:
		return READ_ONCE(ct->proto.tcp.state) == TCP_CONNTRACK_ESTABLISHED;
	case IPPROTO_UDP:
		return ct->status & IPS_SEEN_REPLY;
	default:
		return false;
	}
}

static void account_flow(struct airoha_ppe *ppe, struct airoha_flow *flow,
			 bool active, bool refresh)
{
	struct airoha_foe_stats64 now;
	struct nf_conn_acct *acct;
	u64 packets, bytes;

	if (!airoha_ppe_foe_entry_get_stats(ppe, flow, &now)) {
		packets = now.packets - flow->last.packets;
		bytes = now.bytes - flow->last.bytes;
		flow->last = now;
		ppe->stats.hw_packets += packets;
		ppe->stats.hw_bytes += bytes;
		acct = nf_conn_acct_find(flow->ct);
		if (acct) {
			atomic64_add(packets, &acct->counter[flow->dir].packets);
			atomic64_add(bytes, &acct->counter[flow->dir].bytes);
		}
		active |= packets || bytes;
	}
	if (refresh && active && eligible(flow->ct)) {
		struct nf_conn *ct = flow->ct;
		unsigned int *timeouts, timeout;

		rcu_read_lock();
		timeouts = nf_ct_timeout_lookup(ct);
		if (nf_ct_protonum(ct) == IPPROTO_TCP) {
			if (!timeouts)
				timeouts = nf_tcp_pernet(nf_ct_net(ct))->timeouts;
			timeout = timeouts[TCP_CONNTRACK_ESTABLISHED];
		} else {
			if (!timeouts)
				timeouts = nf_udp_pernet(nf_ct_net(ct))->timeouts;
			timeout = timeouts[UDP_CT_REPLIED];
		}
		rcu_read_unlock();
		/* The accounting variant dereferences skb->len in 5.6. */
		nf_ct_refresh(ct, NULL, timeout);
		ppe->stats.aging_refreshes++;
	}
}

static void remove_flow(struct airoha_ppe *ppe, struct airoha_flow *flow)
{
	if (flow->bound) {
		if (airoha_ppe_write(ppe, flow->slot, NULL))
			ppe->stats.offload_errs++;
		account_flow(ppe, flow, false, false);
		ppe->owners[flow->slot] = NULL;
		ppe->stats.bound_flows--;
		if (nf_ct_l3num(flow->ct) == NFPROTO_IPV4)
			ppe->stats.ipv4_flows--;
		else
			ppe->stats.ipv6_flows--;
		ppe->stats.offload_dels++;
	}
	airoha_ppe_counter_stop(ppe, flow->group);
	hash_del(&flow->node);
	nf_ct_put(flow->ct);
	kfree(flow);
}

void airoha_ppe_flush(struct airoha_ppe *ppe)
{
	struct airoha_flow *flow;
	struct hlist_node *tmp;
	int bucket;

	spin_lock_bh(&ppe->lock);
	WRITE_ONCE(ppe->generation, ppe->generation + 1);
	hash_for_each_safe(ppe->flows, bucket, tmp, flow, node)
		remove_flow(ppe, flow);
	spin_unlock_bh(&ppe->lock);
}

static void evict_ct(struct airoha_ppe *ppe, struct nf_conn *ct)
{
	struct airoha_flow *flow;
	struct hlist_node *tmp;

	spin_lock_bh(&ppe->lock);
	hash_for_each_possible_safe(ppe->flows, flow, tmp, node, (unsigned long)ct)
		if (flow->ct == ct)
			remove_flow(ppe, flow);
	spin_unlock_bh(&ppe->lock);
}

static int ct_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct nf_conn *ct = data;

	if (event == IPCT_DESTROY && net_eq(nf_ct_net(ct), &init_net))
		evict_ct(active_ppe, ct);
	return NOTIFY_DONE;
}

static struct notifier_block notifier = { .notifier_call = ct_event };

static unsigned int learn(void *priv, struct sk_buff *skb,
			  const struct nf_hook_state *state)
{
	struct airoha_ppe *ppe = active_ppe;
	struct airoha_skb_ext *ext;
	enum ip_conntrack_info info;
	struct nf_conn *ct;
	unsigned int offset;
	u8 proto;

	if (!READ_ONCE(ppe->enabled) || !state->out)
		return NF_ACCEPT;
	ct = nf_ct_get(skb, &info);
	if (!ct || info == IP_CT_UNTRACKED || !nf_ct_is_confirmed(ct))
		return NF_ACCEPT;
	if (state->pf == NFPROTO_IPV4) {
		const struct iphdr *ip = ip_hdr(skb);

		if (ip->ihl != 5 || ip_is_fragment(ip))
			return NF_ACCEPT;
		proto = ip->protocol;
		offset = sizeof(*ip);
	} else {
		proto = ipv6_hdr(skb)->nexthdr;
		offset = sizeof(struct ipv6hdr);
	}
	if (proto == IPPROTO_TCP) {
		struct tcphdr buf, *tcp;

		tcp = skb_header_pointer(skb, skb_network_offset(skb) + offset,
					 sizeof(buf), &buf);
		if (!tcp || tcp->doff < 5 || tcp->syn || !tcp->ack || tcp->fin || tcp->rst) {
			if (tcp && (tcp->fin || tcp->rst))
				evict_ct(ppe, ct);
			return NF_ACCEPT;
		}
	}
	ext = skb_ext_find(skb, SKB_EXT_AIROHA);
	if (!ext || ext->generation != READ_ONCE(ppe->generation) ||
	    proto != nf_ct_protonum(ct) || !eligible(ct))
		return NF_ACCEPT;
	if (state->hook == NF_INET_FORWARD) {
		if (!state->in || ext->stage != WIRED_RX)
			return NF_ACCEPT;
		ext = skb_ext_add(skb, SKB_EXT_AIROHA);
		if (ext) {
			ext->ct_id = nf_ct_get_id(ct);
			ext->stage = FORWARDED;
		}
	} else if (ext->stage == FORWARDED && ext->ct_id == nf_ct_get_id(ct)) {
		ext = skb_ext_add(skb, SKB_EXT_AIROHA);
		if (ext)
			ext->stage = POST_NAT;
	}
	return NF_ACCEPT;
}

static const struct nf_hook_ops hooks[] = {
	{ .hook = learn, .pf = NFPROTO_IPV4, .hooknum = NF_INET_FORWARD,
	  .priority = NF_IP_PRI_LAST },
	{ .hook = learn, .pf = NFPROTO_IPV6, .hooknum = NF_INET_FORWARD,
	  .priority = NF_IP6_PRI_LAST },
	{ .hook = learn, .pf = NFPROTO_IPV4, .hooknum = NF_INET_POST_ROUTING,
	  .priority = NF_IP_PRI_LAST },
	{ .hook = learn, .pf = NFPROTO_IPV6, .hooknum = NF_INET_POST_ROUTING,
	  .priority = NF_IP6_PRI_LAST },
};

struct wire_header {
	struct ethhdr eth;
	u16 vlan[2], sid;
	int layers;
};

/* airoha_get_dsa_tag has already removed the switch header and restored
 * the real TPID. Read through non-linear skbs without touching the packet.
 */
static bool wire_tuple(struct sk_buff *skb, struct wire_header *wire,
		       struct nf_conntrack_tuple *tuple)
{
	unsigned int off = ETH_HLEN;
	u16 type, family;

	if (skb_copy_bits(skb, 0, &wire->eth, ETH_HLEN) ||
	    !is_valid_ether_addr(wire->eth.h_dest) ||
	    !is_valid_ether_addr(wire->eth.h_source))
		return false;
	type = ntohs(wire->eth.h_proto);
	if (skb_vlan_tag_present(skb))
		wire->vlan[wire->layers++] = skb_vlan_tag_get(skb);
	while (type == ETH_P_8021Q && wire->layers < ARRAY_SIZE(wire->vlan)) {
		struct vlan_hdr vh;

		if (skb_copy_bits(skb, off, &vh, sizeof(vh)))
			return false;
		wire->vlan[wire->layers++] = ntohs(vh.h_vlan_TCI);
		type = ntohs(vh.h_vlan_encapsulated_proto);
		off += sizeof(vh);
	}
	if (type == ETH_P_PPP_SES) {
		u8 ph[8];

		if (skb_copy_bits(skb, off, ph, sizeof(ph)) || ph[0] != 0x11 || ph[1])
			return false;
		wire->sid = get_unaligned_be16(ph + 2);
		type = get_unaligned_be16(ph + 6);
		if (!wire->sid || (type != PPP_IP && type != PPP_IPV6))
			return false;
		type = type == PPP_IP ? ETH_P_IP : ETH_P_IPV6;
		off += sizeof(ph);
	}
	if (type != ETH_P_IP && type != ETH_P_IPV6)
		return false;
	family = type == ETH_P_IP ? NFPROTO_IPV4 : NFPROTO_IPV6;
	return nf_ct_get_tuplepr(skb, off, family, &init_net, tuple);
}

static void build_entry(struct airoha_foe_entry *entry, struct airoha_mac *mac,
			const struct wire_header *wire, int tag,
			const struct nf_conntrack_tuple *in,
			const struct nf_conntrack_tuple *out)
{
	bool v6 = in->src.l3num == NFPROTO_IPV6;
	int type = v6 ? PPE_PKT_TYPE_IPV6_ROUTE_5T : PPE_PKT_TYPE_IPV4_HNAPT;
	int port = mac->pcs ? FE_PSE_PORT_GDM4 : FE_PSE_PORT_GDM1;
	int channel = tag ? __ffs(tag) : mac->id;
	struct airoha_foe_mac_info_common *l2;
	u32 data, ib2;
	int i;

	entry->ib1 = FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE, AIROHA_FOE_STATE_BIND) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, type) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_UDP, in->dst.protonum == IPPROTO_UDP) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_VLAN_LAYER, wire->layers) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, wire->layers) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_PPPOE, !!wire->sid) |
		     AIROHA_FOE_IB1_BIND_TTL;
	data = FIELD_PREP(AIROHA_FOE_SHAPER_ID, 0x7f) |
	       FIELD_PREP(AIROHA_FOE_CHANNEL, channel % 4);
	ib2 = FIELD_PREP(AIROHA_FOE_IB2_PORT_AG, 0x1f) |
	      FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, port) |
	      FIELD_PREP(AIROHA_FOE_IB2_NBQ, tag ? channel : 0) |
	      AIROHA_FOE_IB2_PSE_QOS | AIROHA_FOE_IB2_FAST_PATH;
	if (v6) {
		struct airoha_foe_ipv6 *ip = &entry->ipv6;

		for (i = 0; i < 4; i++) {
			ip->src_ip[i] = ntohl(in->src.u3.ip6[i]);
			ip->dest_ip[i] = ntohl(in->dst.u3.ip6[i]);
		}
		ip->src_port = ntohs(in->src.u.all);
		ip->dest_port = ntohs(in->dst.u.all);
		ip->ib2 = ib2;
		ip->data = data;
		l2 = &ip->l2;
		l2->src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, mac->id) |
				 FIELD_PREP(AIROHA_FOE_MAC_PPPOE_ID, wire->sid);
		l2->etype = ETH_P_IPV6;
	} else {
		struct airoha_foe_ipv4 *ip = &entry->ipv4;

		ip->orig_tuple.src_ip = ntohl(in->src.u3.ip);
		ip->orig_tuple.dest_ip = ntohl(in->dst.u3.ip);
		ip->orig_tuple.src_port = ntohs(in->src.u.all);
		ip->orig_tuple.dest_port = ntohs(in->dst.u.all);
		ip->new_tuple.src_ip = ntohl(out->src.u3.ip);
		ip->new_tuple.dest_ip = ntohl(out->dst.u3.ip);
		ip->new_tuple.src_port = ntohs(out->src.u.all);
		ip->new_tuple.dest_port = ntohs(out->dst.u.all);
		ip->ib2 = ib2;
		ip->data = data;
		l2 = &ip->l2.common;
		l2->src_mac_hi = get_unaligned_be32(wire->eth.h_source);
		ip->l2.src_mac_lo = get_unaligned_be16(wire->eth.h_source + 4);
		ip->l2.pppoe_id = wire->sid;
		l2->etype = ETH_P_IP;
	}
	l2->dest_mac_hi = get_unaligned_be32(wire->eth.h_dest);
	l2->dest_mac_lo = get_unaligned_be16(wire->eth.h_dest + 4);
	l2->vlan1 = wire->vlan[0];
	l2->vlan2 = wire->vlan[1];
	if (tag)
		l2->etype = tag | (wire->layers ? 0 : BIT(15));
	else if (wire->sid)
		l2->etype = ETH_P_PPP_SES;
}

static bool match_key(struct airoha_foe_entry *hw, struct airoha_foe_entry *key)
{
	u32 mask = AIROHA_FOE_IB1_BIND_PACKET_TYPE | AIROHA_FOE_IB1_BIND_UDP;
	int len = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, key->ib1) ==
		  PPE_PKT_TYPE_IPV4_HNAPT ? 3 : 9;

	return !((hw->ib1 ^ key->ib1) & mask) &&
	       !memcmp(hw->d, key->d, len * sizeof(u32));
}

/* The software hash identifies a tuple. Only the RX descriptor accounts
 * for the actual engine, alternate hash, IFC group and bucket collision.
 */
static void bind_flow(struct airoha_ppe *ppe, struct nf_conn *ct, int dir,
		      struct airoha_skb_ext *ext, struct airoha_foe_entry *entry,
		      struct airoha_mac *mac, const u8 *source)
{
	struct nf_conn_acct *acct = nf_conn_acct_find(ct);
	struct airoha_flow *flow;
	struct airoha_foe_entry *hw;
	u32 hash = airoha_ppe_foe_get_entry_hash(entry);
	u16 slot = ext->slot;
	u64 count;

	spin_lock_bh(&ppe->lock);
	if (!ppe->enabled || ext->generation != ppe->generation ||
	    !eligible(ct) || ppe->owners[slot])
		goto out;
	hw = airoha_ppe_read(ppe, slot);
	if (!hw || FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hw->ib1) !=
	    AIROHA_FOE_STATE_UNBIND || !match_key(hw, entry))
		goto out;
	hash_for_each_possible(ppe->flows, flow, node, (unsigned long)ct) {
		if (flow->ct != ct || flow->dir != dir)
			continue;
		if (flow->bound || flow->hash != hash)
			goto out;
		if (flow->slot == slot) {
			/* A classifier miss must not block offload indefinitely. */
			if (time_before(jiffies, flow->expires - HZ))
				goto out;
			airoha_ppe_counter_stop(ppe, flow->group);
			flow->group = -1;
		}
		goto commit;
	}

	count = FIELD_GET(AIROHA_FOE_IB1_UNBIND_PACKETS, hw->ib1);
	if (acct)
		count = atomic64_read(&acct->counter[0].packets) +
			atomic64_read(&acct->counter[1].packets);
	if (count < READ_ONCE(ppe->min_pkts))
		goto out;

	flow = kzalloc(sizeof(*flow), GFP_ATOMIC);
	if (!flow)
		goto error;
	nf_conntrack_get(&ct->ct_general);
	flow->ct = ct;
	flow->hash = hash;
	flow->dir = dir;
	flow->slot = slot;
	hash_add(ppe->flows, &flow->node, (unsigned long)ct);
	flow->group = airoha_ppe_counter_start(ppe, entry);
	if (flow->group >= 0) {
		flow->expires = jiffies + 3 * HZ;
		goto out;
	}
commit:
	if (flow->group >= 0 &&
	    airoha_ppe_foe_entry_get_stats(ppe, flow, &flow->baseline))
		goto discard;
	if (nf_ct_l3num(ct) == NFPROTO_IPV6)
		airoha_ppe_set_smac(ppe->eth, mac->id, source);
	if (airoha_ppe_write(ppe, slot, entry)) {
		airoha_ppe_write(ppe, slot, NULL);
		goto discard;
	}
	/* Once either direction bypasses conntrack its peer's ACKs can
	 * advance beyond the last window observed by the CPU.
	 */
	if (nf_ct_protonum(ct) == IPPROTO_TCP) {
		spin_lock(&ct->lock);
		ct->proto.tcp.seen[0].flags |= IP_CT_TCP_FLAG_BE_LIBERAL;
		ct->proto.tcp.seen[1].flags |= IP_CT_TCP_FLAG_BE_LIBERAL;
		spin_unlock(&ct->lock);
	}
	flow->bound = true;
	flow->slot = slot;
	flow->timestamp = FIELD_GET(AIROHA_FOE_IB1_BIND_TIMESTAMP, entry->ib1);
	ppe->owners[slot] = flow;
	ppe->stats.bound_flows++;
	ppe->stats.offload_adds++;
	if (nf_ct_l3num(ct) == NFPROTO_IPV4)
		ppe->stats.ipv4_flows++;
	else
		ppe->stats.ipv6_flows++;
	goto out;
discard:
	remove_flow(ppe, flow);
error:
	ppe->stats.offload_errs++;
out:
	spin_unlock_bh(&ppe->lock);
}

void airoha_ppe_nf_xmit(struct airoha_mac *mac, struct sk_buff *skb, int tag)
{
	struct airoha_skb_ext *ext = skb_ext_find(skb, SKB_EXT_AIROHA);
	struct nf_conntrack_tuple_hash *found = NULL;
	struct nf_conntrack_tuple out, reverse;
	struct airoha_foe_entry entry = {};
	struct wire_header wire = {};
	enum ip_conntrack_info info;
	struct nf_conn *ct;
	int dir;

	if (ext->stage != POST_NAT || !mac->eth->ppe ||
	    !net_eq(dev_net(skb->dev), &init_net) ||
	    (!mac->pcs && (!is_power_of_2(tag) || tag > BIT(5))) ||
	    !wire_tuple(skb, &wire, &out) || !nf_ct_invert_tuple(&reverse, &out))
		return;
	ct = nf_ct_get(skb, &info);
	if (ct) {
		if (info == IP_CT_UNTRACKED || !net_eq(nf_ct_net(ct), &init_net))
			return;
		dir = CTINFO2DIR(info);
	} else {
		/* For SNAT the inverse of the wire tuple is the reply key.
		 * Require the same forwarded connection even after bridge2.
		 */
		found = nf_conntrack_find_get(&init_net, &nf_ct_zone_dflt, &reverse);
		if (!found)
			return;
		ct = nf_ct_tuplehash_to_ctrack(found);
		dir = !NF_CT_DIRECTION(found);
	}
	if (nf_ct_get_id(ct) != ext->ct_id || !eligible(ct) ||
	    !nf_ct_tuple_equal(&reverse, &ct->tuplehash[!dir].tuple))
		goto put;
	/* The IPv6 5T format has no translated tuple. */
	if (out.src.l3num == NFPROTO_IPV6 &&
	    !nf_ct_tuple_equal(&out, &ct->tuplehash[dir].tuple))
		goto put;
	build_entry(&entry, mac, &wire, tag, &ct->tuplehash[dir].tuple, &out);
	bind_flow(mac->eth->ppe, ct, dir, ext, &entry, mac, wire.eth.h_source);
put:
	if (found)
		nf_ct_put(ct);
}

static void airoha_ppe_nf_aging_work(struct work_struct *work)
{
	struct airoha_ppe *ppe = container_of(to_delayed_work(work),
					      struct airoha_ppe, aging);
	struct airoha_flow *flow;
	struct hlist_node *tmp;
	int bucket;

	for (bucket = 0; bucket < HASH_SIZE(ppe->flows); bucket++) {
		spin_lock_bh(&ppe->lock);
		hlist_for_each_entry_safe(flow, tmp, &ppe->flows[bucket], node) {
			struct airoha_foe_entry *hw;
			u16 ts;

			if (!eligible(flow->ct))
				goto evict;
			if (!flow->bound) {
				if (time_before(jiffies, flow->expires))
					continue;
				goto evict;
			}
			hw = airoha_ppe_read(ppe, flow->slot);
			if (!hw || FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hw->ib1) !=
			    AIROHA_FOE_STATE_BIND)
				goto evict;
			ts = FIELD_GET(AIROHA_FOE_IB1_BIND_TIMESTAMP, hw->ib1);
			account_flow(ppe, flow, ts != flow->timestamp, true);
			flow->timestamp = ts;
			continue;
evict:
			ppe->stats.aging_evicts++;
			remove_flow(ppe, flow);
		}
		spin_unlock_bh(&ppe->lock);
		cond_resched();
	}
	schedule_delayed_work(&ppe->aging, HZ);
}

int airoha_ppe_nf_start(struct airoha_ppe *ppe)
{
	int err;

	active_ppe = ppe;
	err = nf_register_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
	if (err)
		return err;
	err = atomic_notifier_chain_register(&nf_ct_destroy_chain, &notifier);
	if (err) {
		nf_unregister_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
		return err;
	}
	INIT_DELAYED_WORK(&ppe->aging, airoha_ppe_nf_aging_work);
	schedule_delayed_work(&ppe->aging, HZ);
	return 0;
}

void airoha_ppe_nf_stop(struct airoha_ppe *ppe)
{
	nf_unregister_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
	atomic_notifier_chain_unregister(&nf_ct_destroy_chain, &notifier);
	synchronize_net();
	cancel_delayed_work_sync(&ppe->aging);
}
