// SPDX-License-Identifier: GPL-2.0-only
/* AN7581 flow learning for the Linux 5.6 conntrack path. */
#include <linux/if_vlan.h>
#include <linux/if_bridge.h>
#include <linux/netfilter_bridge_offload.h>
#include <net/switchdev.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#include <linux/ppp_defs.h>
#include <asm/unaligned.h>
#include <net/dsa.h>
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
#include "airoha_wed.h"

/* Keep ingress identity across FORWARD and POST_ROUTING. */
#define WLAN_RX BIT(7)

enum learning_stage {
	WIRED_RX,
	FORWARDED,
	POST_NAT,
	ROUTED,
};

static struct airoha_ppe *active_ppe;

struct l2_ref {
	struct hlist_node node;
	struct airoha_flow *flow;
};

struct l2_flow {
	struct airoha_flow common;
	struct l2_ref src, dst;
	int in, out, bridge;
	u8 pkt_type;
	bool retiring;
};

static int remove_flow(struct airoha_ppe *ppe, struct airoha_flow *flow);

static struct airoha_l2_host *host_slot(struct airoha_ppe *ppe, u64 addr)
{
	return &ppe->hosts[hash_64(addr, ilog2(ARRAY_SIZE(ppe->hosts)))];
}

static u64 location(int ifindex, u16 wcid)
{
	return ((u64)ifindex << 16) | wcid;
}

/* Keep an inverse index for both directions. A cache collision retires
 * the old bindings before reuse. Steady-state RX takes no PPE lock.
 */
static void observe_source(struct airoha_ppe *ppe, const u8 *source, u64 where)
{
	u64 addr = ether_addr_to_u64(source);
	struct airoha_l2_host *host = host_slot(ppe, addr);
	struct hlist_node *tmp;
	struct l2_ref *ref;

	if (READ_ONCE(host->addr) == addr && READ_ONCE(host->location) == where) {
		if (time_after(jiffies, READ_ONCE(host->seen) + HZ))
			WRITE_ONCE(host->seen, jiffies);
		return;
	}
	spin_lock_bh(&ppe->lock);
	if (host->addr != addr || host->location != where) {
		if (!hlist_empty(&host->bindings))
			WRITE_ONCE(ppe->generation, ppe->generation + 1);
		hlist_for_each_entry_safe(ref, tmp, &host->bindings, node)
			remove_flow(ppe, ref->flow);
		WRITE_ONCE(host->addr, addr);
		WRITE_ONCE(host->location, where);
		WRITE_ONCE(host->seen, jiffies);
	}
	spin_unlock_bh(&ppe->lock);
}

static struct net_device *port_dev(struct net_device *dev, int port)
{
#if IS_ENABLED(CONFIG_NET_DSA)
	struct dsa_port *dp;

	if (port >= 0) {
		if (!dev || !netdev_uses_dsa(dev))
			return NULL;
		dp = dsa_to_port(dev->dsa_ptr->ds, port);
		return dp && dp->type == DSA_PORT_TYPE_USER ? dp->slave : NULL;
	}
#endif
	return dev;
}

/* Wired skb->data follows eth_type_trans; the restored DSA header adds
 * four bytes before the payload. Reject stacked or priority-only tags.
 */
static u16 ingress_proto(const struct sk_buff *skb, bool wlan, int port, u16 *vlan)
{
	int off = wlan ? 2 * ETH_ALEN : (port >= 0 ? 2 : -2);
	__be16 type;
	struct vlan_hdr vh;

	*vlan = 0;
	if (skb_copy_bits(skb, off, &type, sizeof(type)))
		return 0;
	if (type != htons(ETH_P_8021Q))
		return ntohs(type);
	if (skb_copy_bits(skb, off + (int)sizeof(type), &vh, sizeof(vh)))
		return 0;
	*vlan = ntohs(vh.h_vlan_TCI);
	return *vlan & VLAN_VID_MASK ? ntohs(vh.h_vlan_encapsulated_proto) : 0;
}

static bool unbind_reason(u32 reason)
{
	return reason == PPE_UNBIND_RATE || reason == PPE_UNBIND;
}

static void learn_rx(struct airoha_ppe *ppe, struct sk_buff *skb, u32 msg,
		     u8 flags, int port, u16 wcid)
{
	struct net_device *in = port_dev(skb->dev, port);
	u32 reason = FIELD_GET(AIROHA_RXD4_PPE_CPU_REASON, msg);
	u32 slot = FIELD_GET(AIROHA_RXD4_FOE_ENTRY, msg);
	struct airoha_skb_ext *ext;

	if (!READ_ONCE(ppe->enabled))
		return;
	/* napi_alloc_skb() may supply an unregistered dummy device. */
	if (in && (!in->ifindex || !net_eq(dev_net(in), &init_net)))
		in = NULL;
	if (in && READ_ONCE(ppe->l2_enabled)) {
		/* Wired RX has passed eth_type_trans. NPU RX is still 802.3. */
		const struct ethhdr *eth = flags & WLAN_RX ?
			(const struct ethhdr *)skb->data : eth_hdr(skb);

		if ((!(flags & WLAN_RX) || skb_headlen(skb) >= ETH_HLEN) &&
		    is_valid_ether_addr(eth->h_source))
			observe_source(ppe, eth->h_source, location(in->ifindex, wcid));
	}
	if ((flags && !READ_ONCE(ppe->wifi_enabled)) || slot >= PPE_ENTRIES ||
	    /* A bound TCP close may arrive with a different CPU reason.
	     * Recheck ownership under the lock before retiring it.
	     */
	    (!unbind_reason(reason) &&
	     (!READ_ONCE(ppe->l2_enabled) || !READ_ONCE(ppe->owners[slot])))) {
		/* RouterOS C2 assigns skb->dev later in wlandev_recv; tag WCID
		 * so __netif_receive_skb_core still observes source/roaming.
		 */
		if ((flags & WLAN_RX) && !in && wcid && wcid <= 255 &&
		    READ_ONCE(ppe->l2_enabled)) {
			ext = skb_ext_add(skb, SKB_EXT_AIROHA);
			if (ext) {
				ext->generation = READ_ONCE(ppe->generation);
				ext->in_ifindex = 0;
				ext->in_dsa_port = -1;
				ext->in_vlan = 0;
				ext->in_proto = 0;
				ext->src_wcid = wcid;
				ext->ct_id = 0;
				ext->slot = PPE_ENTRIES;
				ext->reason = reason;
				ext->stage = WIRED_RX | flags;
			}
		}
		return;
	}
	ext = skb_ext_add(skb, SKB_EXT_AIROHA);
	if (!ext)
		return;
	ext->generation = READ_ONCE(ppe->generation);
	ext->in_ifindex = in ? in->ifindex : 0;
	ext->in_dsa_port = port;
	ext->in_proto = ingress_proto(skb, flags & WLAN_RX, port, &ext->in_vlan);
	ext->src_wcid = wcid;
	ext->ct_id = 0;
	ext->slot = slot;
	ext->reason = reason;
	ext->stage = WIRED_RX | flags;
}

void airoha_ppe_rx(struct airoha_ppe *ppe, struct sk_buff *skb, u32 msg, int port)
{
	learn_rx(ppe, skb, msg, 0, port, 0);
}

void airoha_ppe_rx_wlan_sta(struct sk_buff *skb, u16 slot, u8 reason, u16 wcid)
{
	struct airoha_ppe *ppe = READ_ONCE(active_ppe);

	if (ppe)
		learn_rx(ppe, skb, slot | FIELD_PREP(AIROHA_RXD4_PPE_CPU_REASON, reason),
			 WLAN_RX, -1, wcid);
}
EXPORT_SYMBOL_GPL(airoha_ppe_rx_wlan_sta);

void airoha_ppe_rx_wlan(struct sk_buff *skb, u16 slot, u8 reason)
{
	airoha_ppe_rx_wlan_sta(skb, slot, reason, 0);
}
EXPORT_SYMBOL_GPL(airoha_ppe_rx_wlan);

static bool observe_wlan_dev(struct sk_buff *skb, struct net_device *dev,
			     const u8 *source)
{
	struct airoha_ppe *ppe;
	struct airoha_skb_ext *ext;

	if (likely(!skb_ext_exist(skb, SKB_EXT_AIROHA)))
		return false;
	ext = skb_ext_find(skb, SKB_EXT_AIROHA);
	if (!ext || !(ext->stage & WLAN_RX) || ext->in_ifindex)
		return false;
	ppe = READ_ONCE(active_ppe);
	if (!ppe || !dev || !dev->ifindex || !net_eq(dev_net(dev), &init_net)) {
		if (ext->slot >= PPE_ENTRIES)
			skb_ext_del(skb, SKB_EXT_AIROHA);
		return false;
	}
	if (READ_ONCE(ppe->l2_enabled) && is_valid_ether_addr(source))
		observe_source(ppe, source, location(dev->ifindex, ext->src_wcid));
	if (ext->slot >= PPE_ENTRIES || !READ_ONCE(ppe->wifi_enabled)) {
		skb_ext_del(skb, SKB_EXT_AIROHA);
		return false;
	}
	ext = skb_ext_add(skb, SKB_EXT_AIROHA);
	if (!ext)
		return false;
	ext->in_ifindex = dev->ifindex;
	return true;
}

void airoha_ppe_rx_netdev(struct sk_buff *skb)
{
	observe_wlan_dev(skb, skb->dev, eth_hdr(skb)->h_source);
}

bool airoha_ppe_rx_wlan_dev(struct sk_buff *skb, struct net_device *dev)
{
	struct ethhdr eth;
	const struct ethhdr *hdr = skb_header_pointer(skb, 0, sizeof(eth), &eth);

	return hdr && observe_wlan_dev(skb, dev, hdr->h_source);
}
EXPORT_SYMBOL_GPL(airoha_ppe_rx_wlan_dev);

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

static int remove_flow(struct airoha_ppe *ppe, struct airoha_flow *flow)
{
	struct l2_flow *l2 = flow->ct ? NULL : container_of(flow, struct l2_flow, common);

	if (flow->bound) {
		if (airoha_ppe_write(ppe, flow->slot, NULL)) {
			ppe->stats.offload_errs++;
			/* Keep ownership until the next retirement attempt. */
			if (l2) {
				l2->retiring = true;
				return -EIO;
			}
			if (flow->egress && flow->egress->pon_data_path)
				return -EIO;
		}
		if (l2) {
			hlist_del(&l2->src.node);
			hlist_del(&l2->dst.node);
		} else {
			account_flow(ppe, flow, false, false);
		}
		ppe->owners[flow->slot] = NULL;
		ppe->stats.bound_flows--;
		if (flow->wifi)
			ppe->stats.wifi_flows--;
		if (flow->wifi_peer)
			ppe->stats.wifi_peer_flows--;
		if (l2)
			ppe->stats.l2_flows--;
		else if (nf_ct_l3num(flow->ct) == NFPROTO_IPV4)
			ppe->stats.ipv4_flows--;
		else
			ppe->stats.ipv6_flows--;
		ppe->stats.offload_dels++;
	}
	hash_del(&flow->node);
	if (flow->ct) {
		airoha_ppe_counter_stop(ppe, flow->group);
		nf_ct_put(flow->ct);
	}
	kfree(flow);
	return 0;
}

int airoha_ppe_remove_egress_flows(struct airoha_mac *mac)
{
	struct airoha_ppe *ppe = smp_load_acquire(&mac->eth->ppe);
	struct airoha_flow *flow;
	struct hlist_node *tmp;
	int bucket, err = 0;

	if (!ppe)
		return 0;
	spin_lock_bh(&ppe->lock);
	hash_for_each_safe(ppe->flows, bucket, tmp, flow, node)
		if (flow->egress == mac && remove_flow(ppe, flow))
			err = -EIO;
	WRITE_ONCE(ppe->generation, ppe->generation + 1);
	hash_for_each_safe(ppe->l2_flows, bucket, tmp, flow, node)
		if (flow->egress == mac && remove_flow(ppe, flow))
			err = -EIO;
	spin_unlock_bh(&ppe->lock);
	return err;
}

enum flush_scope { FLUSH_ALL, FLUSH_WIFI, FLUSH_PEERS, FLUSH_L2 };

static bool flush_match(struct airoha_flow *flow, enum flush_scope scope)
{
	return scope == FLUSH_ALL || (scope == FLUSH_WIFI && flow->wifi) ||
	       (scope == FLUSH_PEERS && flow->wifi_peer) ||
	       (scope == FLUSH_L2 && !flow->ct);
}

static void flush_flows(struct airoha_ppe *ppe, enum flush_scope scope)
{
	struct airoha_flow *flow;
	struct hlist_node *tmp;
	int bucket;

	spin_lock_bh(&ppe->lock);
	WRITE_ONCE(ppe->generation, ppe->generation + 1);
	hash_for_each_safe(ppe->flows, bucket, tmp, flow, node)
		if (flush_match(flow, scope))
			remove_flow(ppe, flow);
	hash_for_each_safe(ppe->l2_flows, bucket, tmp, flow, node)
		if (flush_match(flow, scope))
			remove_flow(ppe, flow);
	spin_unlock_bh(&ppe->lock);
}

void airoha_ppe_flush(struct airoha_ppe *ppe)
{
	flush_flows(ppe, FLUSH_ALL);
}

void airoha_ppe_flush_wifi(struct airoha_ppe *ppe)
{
	flush_flows(ppe, FLUSH_WIFI);
}

void airoha_ppe_flush_l2(struct airoha_ppe *ppe)
{
	flush_flows(ppe, FLUSH_L2);
}

void airoha_ppe_flush_peers(struct airoha_ppe *ppe)
{
	flush_flows(ppe, FLUSH_PEERS);
}

void airoha_ppe_evict_wlan(void)
{
	struct airoha_ppe *ppe = READ_ONCE(active_ppe);

	if (ppe)
		airoha_ppe_flush_wifi(ppe);
}
EXPORT_SYMBOL_GPL(airoha_ppe_evict_wlan);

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
	/* An ineligible routed packet must never fall back to L2 learning. */
	if (state->hook == NF_INET_FORWARD && skb_ext_exist(skb, SKB_EXT_AIROHA)) {
		ext = skb_ext_add(skb, SKB_EXT_AIROHA);
		if (!ext) {
			skb_ext_del(skb, SKB_EXT_AIROHA);
			return NF_ACCEPT;
		}
		ext->stage = (ext->stage & WLAN_RX) | ROUTED;
	}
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
	if (!ext || !unbind_reason(ext->reason) || ext->slot >= PPE_ENTRIES ||
	    ext->generation != READ_ONCE(ppe->generation) ||
	    proto != nf_ct_protonum(ct) || !eligible(ct))
		return NF_ACCEPT;
	if (state->hook == NF_INET_FORWARD) {
		if (!state->in || (ext->stage & ~WLAN_RX) != ROUTED)
			return NF_ACCEPT;
		ext->ct_id = nf_ct_get_id(ct);
		ext->stage = (ext->stage & WLAN_RX) | FORWARDED;
	} else if ((ext->stage & ~WLAN_RX) == FORWARDED && ext->ct_id == nf_ct_get_id(ct)) {
		ext = skb_ext_add(skb, SKB_EXT_AIROHA);
		if (ext)
			ext->stage = (ext->stage & WLAN_RX) | POST_NAT;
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
	unsigned int network_offset;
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
	wire->network_offset = off;
	return nf_ct_get_tuplepr(skb, off, family, &init_net, tuple);
}

struct foe_action {
	u32 data, ib2;
	u16 etype;
};

static bool build_action(struct foe_action *action, struct airoha_mac *mac,
			 const struct wire_header *wire, int tag,
			 const struct airoha_wlan_path *path, bool v6)
{
	int port = mac && mac->pcs ? FE_PSE_PORT_GDM4 : FE_PSE_PORT_GDM1;
	int smac = path ? 5 + path->bss_idx : mac->id;
	int channel = tag ? __ffs(tag) : smac;
	u16 wlan_etype = 0;
	u32 pon_tag = 0;
	u32 data, ib2;

	data = FIELD_PREP(AIROHA_FOE_SHAPER_ID, 0x7f);
	ib2 = FIELD_PREP(AIROHA_FOE_IB2_PORT_AG, 0x1f);
	if (path) {
		/* AN7581 WED v1 direct WDMA TX offload uses PSE port 3 (GDM3),
		 * PSE_QOS=1, nbq=(wdma_idx<<1)|band, channel=6+nbq, and
		 * etype=(wcid<<6)|bss_idx.
		 */
		u8 nbq = ((path->wdma_idx & 0x1) << 1) | (path->band & 0x1);

		ib2 |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, FE_PSE_PORT_GDM3) |
		       FIELD_PREP(AIROHA_FOE_IB2_NBQ, nbq) |
		       AIROHA_FOE_IB2_PSE_QOS;
		data |= FIELD_PREP(AIROHA_FOE_CHANNEL, 6 + nbq);
		wlan_etype = FIELD_PREP(AIROHA_FOE_MAC_WED_WCID, path->wcid) |
			     FIELD_PREP(AIROHA_FOE_MAC_WED_BSS, path->bss_idx);
	} else if (mac->pon_data_path) {
		u16 tci = wire->vlan[0];
		u16 vid = wire->layers ? tci & VLAN_VID_MASK : AIROHA_PON_VID_ANY;
		u8 pbit = wire->layers ? tci >> VLAN_PRIO_SHIFT : 0;

		pon_tag = airoha_pon_select_flow(mac, vid, pbit);
		if (!(pon_tag & AIROHA_PON_QDMA_VALID))
			return false;

		channel = FIELD_GET(AIROHA_PON_QDMA_TCONT_MASK, pon_tag);
		ib2 |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, FE_PSE_PORT_GDM2) |
		       FIELD_PREP(AIROHA_FOE_IB2_NBQ, channel) |
		       AIROHA_FOE_IB2_PSE_QOS | AIROHA_FOE_IB2_FAST_PATH;
		data |= FIELD_PREP(AIROHA_FOE_CHANNEL, channel);
	} else {
		ib2 |= FIELD_PREP(AIROHA_FOE_IB2_PSE_PORT, port) |
		       FIELD_PREP(AIROHA_FOE_IB2_NBQ, tag ? channel : 0) |
		       AIROHA_FOE_IB2_PSE_QOS | AIROHA_FOE_IB2_FAST_PATH;
		data |= FIELD_PREP(AIROHA_FOE_CHANNEL, channel % 4);
	}
	action->data = data;
	action->ib2 = ib2;
	action->etype = v6 ? ETH_P_IPV6 : ETH_P_IP;
	if (path)
		action->etype = wlan_etype;
	else if (tag)
		action->etype = tag | (wire->layers ? 0 : BIT(15));
	else if (pon_tag)
		/* PPPoE has its own IB1 flag and session field. */
		action->etype = pon_tag & AIROHA_PON_QDMA_EPON ? 0 :
			    FIELD_GET(AIROHA_PON_QDMA_GEM_MASK, pon_tag);
	else if (wire->sid)
		action->etype = ETH_P_PPP_SES;
	return true;
}

static bool build_l2b(struct airoha_foe_entry *entry, struct airoha_mac *mac,
		      const struct wire_header *wire, int tag,
		      const struct airoha_wlan_path *path, bool v6, u32 min_pkts)
{
	struct airoha_foe_l2b *l2 = &entry->l2b;
	const u8 *src = wire->eth.h_source, *dst = wire->eth.h_dest;
	struct foe_action action;

	if (FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry->ib1) != AIROHA_FOE_STATE_UNBIND ||
	    FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry->ib1) != PPE_PKT_TYPE_BRIDGE ||
	    FIELD_GET(AIROHA_FOE_IB1_UNBIND_PACKETS, entry->ib1) < min_pkts ||
	    l2->src_mac_hi != get_unaligned_be32(src) ||
	    l2->src_mac_lo != get_unaligned_be16(src + 4) ||
	    l2->dest_mac_hi != get_unaligned_be32(dst) ||
	    l2->dest_mac_lo != get_unaligned_be16(dst + 4) ||
	    ether_addr_equal(src, dst) || wire->sid || wire->layers > 1 ||
	    (wire->layers && !(wire->vlan[0] & VLAN_VID_MASK)) ||
	    l2->ingress_vlan != wire->vlan[0] || (mac && mac->pon_data_path) ||
	    !build_action(&action, mac, wire, tag, path, v6))
		return false;

	/* Rebuild IB1 from scratch. UNBIND_PREBIND aliases BIND_TTL. */
	entry->ib1 = FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE, AIROHA_FOE_STATE_BIND) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, PPE_PKT_TYPE_BRIDGE) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_VLAN_LAYER, wire->layers) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, wire->layers);
	l2->data = action.data;
	l2->ib2 = action.ib2;
	l2->vlan1 = wire->vlan[0];
	l2->vlan2 = wire->vlan[1];
	l2->etype = action.etype;
	return true;
}

static bool build_entry(struct airoha_foe_entry *entry, struct airoha_mac *mac,
			const struct wire_header *wire, int tag,
			const struct airoha_wlan_path *path,
			const struct nf_conntrack_tuple *in,
			const struct nf_conntrack_tuple *out)
{
	bool v6 = in->src.l3num == NFPROTO_IPV6;
	int type = v6 ? PPE_PKT_TYPE_IPV6_ROUTE_5T : PPE_PKT_TYPE_IPV4_HNAPT;
	int smac = path ? 5 + path->bss_idx : mac->id;
	struct foe_action action;
	struct airoha_foe_mac_info_common *l2;
	int i;

	if (!build_action(&action, mac, wire, tag, path, v6))
		return false;
	entry->ib1 = FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE, AIROHA_FOE_STATE_BIND) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, type) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_UDP, in->dst.protonum == IPPROTO_UDP) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_VLAN_LAYER, wire->layers) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_VPM, wire->layers) |
		     FIELD_PREP(AIROHA_FOE_IB1_BIND_PPPOE, !!wire->sid) |
		     AIROHA_FOE_IB1_BIND_TTL;
	if (v6) {
		struct airoha_foe_ipv6 *ip = &entry->ipv6;

		for (i = 0; i < 4; i++) {
			ip->src_ip[i] = ntohl(in->src.u3.ip6[i]);
			ip->dest_ip[i] = ntohl(in->dst.u3.ip6[i]);
		}
		ip->src_port = ntohs(in->src.u.all);
		ip->dest_port = ntohs(in->dst.u.all);
		ip->ib2 = action.ib2;
		ip->data = action.data;
		l2 = &ip->l2;
		l2->src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, smac) |
				 FIELD_PREP(AIROHA_FOE_MAC_PPPOE_ID, wire->sid);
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
		ip->ib2 = action.ib2;
		ip->data = action.data;
		l2 = &ip->l2.common;
		l2->src_mac_hi = get_unaligned_be32(wire->eth.h_source);
		ip->l2.src_mac_lo = get_unaligned_be16(wire->eth.h_source + 4);
		ip->l2.pppoe_id = wire->sid;
	}
	l2->dest_mac_hi = get_unaligned_be32(wire->eth.h_dest);
	l2->dest_mac_lo = get_unaligned_be16(wire->eth.h_dest + 4);
	l2->vlan1 = wire->vlan[0];
	l2->vlan2 = wire->vlan[1];
	l2->etype = action.etype;
	return true;
}

static bool peer_allowed(u16 src_wcid, u16 dst_wcid, const struct ethhdr *eth)
{
	return src_wcid && src_wcid <= 255 && src_wcid != dst_wcid &&
	       !ether_addr_equal(eth->h_source, eth->h_dest);
}

static bool match_key(struct airoha_foe_entry *hw, struct airoha_foe_entry *key)
{
	u32 mask = AIROHA_FOE_IB1_BIND_PACKET_TYPE | AIROHA_FOE_IB1_BIND_UDP;
	int len = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, key->ib1) ==
		  PPE_PKT_TYPE_IPV4_HNAPT ? 3 : 9;

	return !((hw->ib1 ^ key->ib1) & mask) &&
	       !memcmp(hw->d, key->d, len * sizeof(u32));
}

static bool build_l2_ip(struct airoha_foe_entry *entry, struct airoha_foe_entry *hw,
			struct airoha_mac *mac, const struct wire_header *wire,
			int tag, const struct airoha_wlan_path *path,
			const struct nf_conntrack_tuple *tuple)
{
	if ((tuple->dst.protonum != IPPROTO_TCP && tuple->dst.protonum != IPPROTO_UDP) ||
	    wire->sid || wire->layers > 1 || (mac && mac->pon_data_path) ||
	    ether_addr_equal(wire->eth.h_source, wire->eth.h_dest) ||
	    (wire->layers && !(wire->vlan[0] & VLAN_VID_MASK)))
		return false;

	/* Identical input and output tuples disable translation. match_key
	 * checks the hardware type, UDP bit, addresses and ports.
	 */
	if (!build_entry(entry, mac, wire, tag, path, tuple, tuple) ||
	    !match_key(hw, entry))
		return false;

	entry->ib1 &= ~AIROHA_FOE_IB1_BIND_TTL;
	if (tuple->src.l3num == NFPROTO_IPV6)
		/* SMAC ID 0xf preserves the incoming source MAC on AN7581. */
		entry->ipv6.l2.src_mac_hi = FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, 0xf);
	return true;
}

static bool build_l2(struct airoha_foe_entry *entry, struct airoha_foe_entry *hw,
		     struct airoha_mac *mac, const struct wire_header *wire,
		     int tag, const struct airoha_wlan_path *path,
		     const struct nf_conntrack_tuple *tuple, u32 min_pkts)
{
	switch (FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hw->ib1)) {
	case PPE_PKT_TYPE_BRIDGE:
		*entry = *hw;
		return build_l2b(entry, mac, wire, tag, path,
				 tuple->src.l3num == NFPROTO_IPV6, min_pkts);
	case PPE_PKT_TYPE_IPV4_HNAPT:
	case PPE_PKT_TYPE_IPV6_ROUTE_5T:
		if (FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hw->ib1) != AIROHA_FOE_STATE_UNBIND ||
		    FIELD_GET(AIROHA_FOE_IB1_UNBIND_PACKETS, hw->ib1) < min_pkts)
			return false;
		return build_l2_ip(entry, hw, mac, wire, tag, path, tuple);
	default:
		return false;
	}
}

static bool l2_tcp_valid(struct sk_buff *skb, unsigned int off, bool v6, bool *closing)
{
	struct tcphdr tcp;

	if (v6) {
		struct ipv6hdr ip6;

		if (skb_copy_bits(skb, off, &ip6, sizeof(ip6)) ||
		    ip6.nexthdr != IPPROTO_TCP)
			return false;
		off += sizeof(ip6);
	} else {
		struct iphdr ip;

		if (skb_copy_bits(skb, off, &ip, sizeof(ip)) ||
		    ip.ihl < 5 || ip_is_fragment(&ip))
			return false;
		off += ip.ihl * 4;
	}
	if (skb_copy_bits(skb, off, &tcp, sizeof(tcp)) || tcp.doff < 5)
		return false;
	*closing = tcp.fin || tcp.rst;
	return *closing || (tcp.ack && !tcp.syn);
}

/* The software hash identifies a tuple. Only the RX descriptor accounts
 * for the actual engine, alternate hash, IFC group and bucket collision.
 */
static void bind_flow(struct airoha_ppe *ppe, struct nf_conn *ct, int dir,
		      struct airoha_skb_ext *ext, struct airoha_foe_entry *entry,
		      struct airoha_mac *mac, const u8 *source,
		      const struct airoha_wlan_path *path)
{
	struct nf_conn_acct *acct = nf_conn_acct_find(ct);
	struct airoha_flow *flow;
	struct airoha_foe_entry *hw;
	u32 hash = airoha_ppe_foe_get_entry_hash(entry);
	bool peer = path && (ext->stage & WLAN_RX);
	bool wifi = path || (ext->stage & WLAN_RX);
	u16 slot = ext->slot;
	u64 count;

	spin_lock_bh(&ppe->lock);
	if (!ppe->enabled || (peer && !READ_ONCE(ppe->wifi_peer_enabled)) ||
	    (wifi && !READ_ONCE(ppe->wifi_enabled)) ||
	    ext->generation != ppe->generation ||
	    (mac && READ_ONCE(mac->pon_update_blocked)) ||
	    !eligible(ct) || ppe->owners[slot])
		goto out;
	hw = airoha_ppe_read(ppe, slot);
	if (!hw || FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hw->ib1) !=
	    AIROHA_FOE_STATE_UNBIND || !match_key(hw, entry))
		goto out;
	hash_for_each_possible(ppe->flows, flow, node, (unsigned long)ct) {
		if (flow->ct != ct || flow->dir != dir)
			continue;
		if (flow->egress != mac || flow->bound || flow->wifi != wifi ||
		    flow->wifi_peer != peer || flow->hash != hash)
			goto out;
		if (flow->slot == slot) {
			struct airoha_foe_stats64 now;

			if (time_before(jiffies, flow->expires - HZ))
				goto out;
			/* Same-slot WLAN hits can still count. Release idle rules. */
			if ((ext->stage & WLAN_RX) &&
			    !airoha_ppe_foe_entry_get_stats(ppe, flow, &now) &&
			    now.packets != flow->last.packets)
				goto commit;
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
	flow->egress = mac;
	flow->wifi = wifi;
	flow->wifi_peer = peer;
	flow->ct = ct;
	flow->hash = hash;
	flow->dir = dir;
	flow->slot = slot;
	hash_add(ppe->flows, &flow->node, (unsigned long)ct);
	flow->group = airoha_ppe_counter_start(ppe, entry);
	if (flow->group >= 0) {
		/* IFC groups are reused. Sample before waiting for WLAN relearning. */
		if ((ext->stage & WLAN_RX) &&
		    airoha_ppe_foe_entry_get_stats(ppe, flow, &flow->last))
			goto discard;
		flow->expires = jiffies + 3 * HZ;
		goto out;
	}
commit:
	if (flow->group >= 0) {
		flow->last = (struct airoha_foe_stats64){};
		if (airoha_ppe_foe_entry_get_stats(ppe, flow, &flow->baseline))
			goto discard;
	}
	if (nf_ct_l3num(ct) == NFPROTO_IPV6)
		airoha_ppe_set_smac(ppe->eth, path ? 5 + path->bss_idx : mac->id, source);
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
	if (wifi)
		ppe->stats.wifi_flows++;
	if (peer)
		ppe->stats.wifi_peer_flows++;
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

/* Switchdev can publish VLAN policy even when br_vlan_enabled() is a
 * stub (RouterOS supplies its own bridge module). Key it by master.
 */
static DEFINE_XARRAY(filtered_bridges);

static bool host_matches(struct airoha_l2_host *host, u64 addr, int index, u16 wcid)
{
	return host->addr == addr && host->location == location(index, wcid) &&
	       time_before(jiffies, READ_ONCE(host->seen) + 30 * HZ);
}

static void bind_l2(struct airoha_ppe *ppe, struct airoha_mac *mac,
		    struct sk_buff *skb, const struct airoha_skb_ext *ext,
		    const struct wire_header *wire, int tag,
		    const struct airoha_wlan_path *path,
		    const struct nf_conntrack_tuple *tuple)
{
	u64 smac = ether_addr_to_u64(wire->eth.h_source);
	u64 dmac = ether_addr_to_u64(wire->eth.h_dest);
	struct airoha_l2_host *src = host_slot(ppe, smac);
	struct airoha_l2_host *dst = host_slot(ppe, dmac);
	bool peer = path && (ext->stage & WLAN_RX);
	bool wifi = path || (ext->stage & WLAN_RX);
	bool v6 = tuple->src.l3num == NFPROTO_IPV6;
	bool closing = false;
	struct airoha_foe_entry entry = {}, *hw;
	struct net_device *in, *out, *br;
	struct airoha_flow *flow;
	struct l2_flow *l2;
	u16 slot = ext->slot;

	if (!ext->in_ifindex || src == dst || ext->in_vlan != wire->vlan[0] ||
	    ext->in_proto != (v6 ? ETH_P_IPV6 : ETH_P_IP) ||
	    (mac && mac->id != AIROHA_GDM1_IDX && mac->id != AIROHA_GDM4_IDX) ||
	    (ext->in_dsa_port >= 0 && tag) ||
	    (skb_vlan_tag_present(skb) && skb->vlan_proto != htons(ETH_P_8021Q)))
		return;

	if (tuple->dst.protonum == IPPROTO_TCP &&
	    !l2_tcp_valid(skb, wire->network_offset, v6, &closing))
		return;
	if (!closing && !unbind_reason(ext->reason))
		return;

	rcu_read_lock();
	in = dev_get_by_index_rcu(&init_net, ext->in_ifindex);
	out = port_dev(skb->dev, tag ? __ffs(tag) : -1);
	if (!in || !out || (!peer && in == out) ||
	    !netif_running(in) || !netif_running(out))
		goto done;
	if (!(ext->stage & WLAN_RX)) {
		int id = ext->in_dsa_port < 0 ? AIROHA_GDM4_IDX : AIROHA_GDM1_IDX;

		if (in != port_dev(ppe->eth->ports[id - 1], ext->in_dsa_port))
			goto done;
	}
	br = netdev_master_upper_dev_get_rcu(in);
	if (!br || !netif_is_bridge_master(br) || br != netdev_master_upper_dev_get_rcu(out) ||
	    !netif_running(br) || bridge_offload_vlan_enabled(br))
		goto done;

	spin_lock_bh(&ppe->lock);
	if (!ppe->enabled || !READ_ONCE(ppe->l2_enabled) || ppe->bridge_hooks ||
	    (wifi && !READ_ONCE(ppe->wifi_enabled)) ||
	    (peer && !READ_ONCE(ppe->wifi_peer_enabled)) ||
	    ext->generation != ppe->generation ||
	    xa_load(&filtered_bridges, br->ifindex) ||
	    !host_matches(src, smac, in->ifindex, ext->src_wcid) ||
	    !host_matches(dst, dmac, out->ifindex, path ? path->wcid : 0))
		goto unlock;

	flow = ppe->owners[slot];
	if (flow && (!closing || flow->ct))
		goto unlock;
	hw = airoha_ppe_read(ppe, slot);
	if (!hw)
		goto unlock;
	if (closing) {
		if (flow && build_l2_ip(&entry, hw, mac, wire, tag, path, tuple))
			remove_flow(ppe, flow);
		goto unlock;
	}
	if (!build_l2(&entry, hw, mac, wire, tag, path, tuple, READ_ONCE(ppe->min_pkts)))
		goto unlock;
	l2 = kzalloc(sizeof(*l2), GFP_ATOMIC);
	if (!l2)
		goto unlock;
	if (airoha_ppe_write(ppe, slot, &entry)) {
		ppe->stats.offload_errs++;
		kfree(l2);
		goto unlock;
	}
	flow = &l2->common;
	l2->pkt_type = FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry.ib1);
	l2->in = in->ifindex;
	l2->out = out->ifindex;
	l2->bridge = br->ifindex;
	l2->src.flow = l2->dst.flow = flow;
	flow->slot = slot;
	flow->group = -1;
	flow->egress = mac;
	flow->wifi = wifi;
	flow->wifi_peer = peer;
	flow->bound = true;
	flow->expires = jiffies + 20 * HZ;
	flow->timestamp = FIELD_GET(AIROHA_FOE_IB1_BIND_TIMESTAMP, entry.ib1);
	hlist_add_head(&l2->src.node, &src->bindings);
	hlist_add_head(&l2->dst.node, &dst->bindings);
	hash_add(ppe->l2_flows, &flow->node, smac ^ rol64(dmac, 16) ^ wire->vlan[0]);
	ppe->owners[slot] = flow;
	ppe->stats.bound_flows++;
	ppe->stats.l2_flows++;
	if (wifi)
		ppe->stats.wifi_flows++;
	if (peer)
		ppe->stats.wifi_peer_flows++;
	ppe->stats.offload_adds++;
unlock:
	spin_unlock_bh(&ppe->lock);
done:
	rcu_read_unlock();
}

static void learn_xmit(struct airoha_ppe *ppe, struct airoha_mac *mac,
		       struct sk_buff *skb, int tag, const struct airoha_wlan_path *path)
{
	struct airoha_skb_ext *ext = skb_ext_find(skb, SKB_EXT_AIROHA);
	struct nf_conntrack_tuple_hash *found = NULL;
	struct nf_conntrack_tuple out, reverse;
	struct airoha_foe_entry entry = {};
	struct wire_header wire = {};
	enum ip_conntrack_info info;
	struct nf_conn *ct;
	int dir;

	if (!ext || !ppe || !skb->dev || ext->slot >= PPE_ENTRIES ||
	    ((ext->stage & ~WLAN_RX) != POST_NAT &&
	     ((ext->stage & ~WLAN_RX) != WIRED_RX || !READ_ONCE(ppe->l2_enabled))) ||
	    !net_eq(dev_net(skb->dev), &init_net) ||
	    (mac && mac->id == AIROHA_GDM1_IDX && (!is_power_of_2(tag) || tag > BIT(5))) ||
	    !wire_tuple(skb, &wire, &out))
		return;
	if (path && (ext->stage & WLAN_RX) &&
	    (!READ_ONCE(ppe->wifi_peer_enabled) ||
	     !peer_allowed(ext->src_wcid, path->wcid, &wire.eth)))
		return;
	if ((ext->stage & ~WLAN_RX) == WIRED_RX) {
		bind_l2(ppe, mac, skb, ext, &wire, tag, path, &out);
		return;
	}
	if (!nf_ct_invert_tuple(&reverse, &out))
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
	/* IPv6 uses the four-bit SMAC table. Reserve 0..4 for wired ports. */
	if (path && out.src.l3num == NFPROTO_IPV6 && path->bss_idx > 10)
		goto put;
	/* The IPv6 5T format has no translated tuple. */
	if (out.src.l3num == NFPROTO_IPV6 &&
	    !nf_ct_tuple_equal(&out, &ct->tuplehash[dir].tuple))
		goto put;
	if (!build_entry(&entry, mac, &wire, tag, path, &ct->tuplehash[dir].tuple, &out))
		goto put;
	bind_flow(ppe, ct, dir, ext, &entry, mac, wire.eth.h_source, path);
put:
	if (found)
		nf_ct_put(ct);
}

void airoha_ppe_nf_xmit(struct airoha_mac *mac, struct sk_buff *skb, int tag)
{
	learn_xmit(mac->eth->ppe, mac, skb, tag, NULL);
}

/* Called under RCU after c2 resolves the vif and mt7915 validates the STA. */
void airoha_ppe_nf_wlan_xmit(struct sk_buff *skb, const struct airoha_wlan_path *path)
{
	struct airoha_ppe *ppe = READ_ONCE(active_ppe);

	if (!ppe || !READ_ONCE(ppe->wifi_enabled) || !path->wcid ||
	    path->wcid > 255 || path->band > 1 || path->bss_idx > 63 ||
	    !airoha_wed_is_active(ppe->eth, path->wdma_idx))
		return;
	learn_xmit(ppe, NULL, skb, 0, path);
}
EXPORT_SYMBOL_GPL(airoha_ppe_nf_wlan_xmit);

static void age_l2_bucket(struct airoha_ppe *ppe, int bucket)
{
	struct airoha_flow *flow;
	struct hlist_node *tmp;

	hlist_for_each_entry_safe(flow, tmp, &ppe->l2_flows[bucket], node) {
		struct l2_flow *l2 = container_of(flow, struct l2_flow, common);
		struct airoha_foe_entry *hw = airoha_ppe_read(ppe, flow->slot);
		u16 ts;

		if (!l2->retiring && hw &&
		    FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, hw->ib1) == AIROHA_FOE_STATE_BIND &&
		    FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, hw->ib1) == l2->pkt_type) {
			ts = FIELD_GET(AIROHA_FOE_IB1_BIND_TIMESTAMP, hw->ib1);
			if (flow->timestamp != ts) {
				flow->timestamp = ts;
				flow->expires = jiffies + 20 * HZ;
			}
			if (time_before(jiffies, flow->expires))
				continue;
		}
		ppe->stats.aging_evicts++;
		remove_flow(ppe, flow);
	}
}

static void airoha_ppe_nf_aging_work(struct work_struct *work)
{
	struct airoha_ppe *ppe = container_of(to_delayed_work(work),
					      struct airoha_ppe, aging);
	struct airoha_flow *flow;
	struct hlist_node *tmp;
	int bucket;

	BUILD_BUG_ON(HASH_SIZE(ppe->flows) != HASH_SIZE(ppe->l2_flows));
	for (bucket = 0; bucket < HASH_SIZE(ppe->flows); bucket++) {
		spin_lock_bh(&ppe->lock);
		age_l2_bucket(ppe, bucket);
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

static int bridge_policy(struct notifier_block *nb, unsigned long active, void *ptr)
{
	struct airoha_ppe *ppe = container_of(nb, struct airoha_ppe, policy);

	spin_lock_bh(&ppe->lock);
	ppe->bridge_hooks = active;
	spin_unlock_bh(&ppe->lock);
	if (active)
		airoha_ppe_flush_l2(ppe);
	return NOTIFY_OK;
}

static void evict_device(int index)
{
	struct airoha_ppe *ppe = READ_ONCE(active_ppe);
	struct airoha_flow *flow;
	struct hlist_node *tmp;
	int bucket;

	if (!ppe)
		return;
	spin_lock_bh(&ppe->lock);
	WRITE_ONCE(ppe->generation, ppe->generation + 1);
	hash_for_each_safe(ppe->l2_flows, bucket, tmp, flow, node) {
		struct l2_flow *l2 = container_of(flow, struct l2_flow, common);

		if (index == l2->in || index == l2->out || index == l2->bridge)
			remove_flow(ppe, flow);
	}
	spin_unlock_bh(&ppe->lock);
}

static int device_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct net_device *dev = netdev_notifier_info_to_dev(ptr);

	if (!net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;
	if (event == NETDEV_UNREGISTER)
		xa_erase(&filtered_bridges, dev->ifindex);
	if (event == NETDEV_DOWN || event == NETDEV_UNREGISTER ||
	    event == NETDEV_CHANGEUPPER ||
	    (event == NETDEV_CHANGE && !netif_carrier_ok(dev)))
		evict_device(dev->ifindex);
	return NOTIFY_DONE;
}

static int switch_event(struct notifier_block *nb, unsigned long event, void *ptr)
{
	struct switchdev_notifier_port_attr_info *info = ptr;
	const struct switchdev_attr *attr;
	struct net_device *dev;

	if (event != SWITCHDEV_PORT_ATTR_SET)
		return NOTIFY_DONE;
	attr = info->attr;
	dev = attr->orig_dev;
	if (!dev || !net_eq(dev_net(dev), &init_net))
		return NOTIFY_DONE;
	if (attr->id == SWITCHDEV_ATTR_ID_BRIDGE_VLAN_FILTERING) {
		if (attr->u.vlan_filtering) {
			void *old = xa_store(&filtered_bridges, dev->ifindex,
					     xa_mk_value(1), GFP_KERNEL);

			if (xa_is_err(old)) {
				info->handled = true;
				return notifier_from_errno(xa_err(old));
			}
		} else {
			xa_erase(&filtered_bridges, dev->ifindex);
		}
		evict_device(dev->ifindex);
	} else if (attr->id == SWITCHDEV_ATTR_ID_PORT_STP_STATE ||
		   attr->id == SWITCHDEV_ATTR_ID_PORT_BRIDGE_FLAGS) {
		evict_device(dev->ifindex);
	}
	return NOTIFY_DONE;
}

/* The FE is built in. NPU attach/detach already hold RTNL. */
static int __init airoha_l2_init(void)
{
	static struct notifier_block device_nb = { .notifier_call = device_event };
	static struct notifier_block switch_nb = {
		.notifier_call = switch_event,
		.priority = 1,
	};
	int err;

	err = register_netdevice_notifier(&device_nb);
	if (err)
		return err;
	err = register_switchdev_blocking_notifier(&switch_nb);
	if (err)
		unregister_netdevice_notifier(&device_nb);
	return err;
}
fs_initcall(airoha_l2_init);

int airoha_ppe_nf_start(struct airoha_ppe *ppe)
{
	int err;

	WRITE_ONCE(active_ppe, ppe);
	err = nf_register_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
	if (err)
		goto fail;
	err = atomic_notifier_chain_register(&nf_ct_destroy_chain, &notifier);
	if (err) {
		nf_unregister_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
		goto fail;
	}
	ppe->policy.notifier_call = bridge_policy;
	nf_bridge_offload_register(&ppe->policy);
	INIT_DELAYED_WORK(&ppe->aging, airoha_ppe_nf_aging_work);
	schedule_delayed_work(&ppe->aging, HZ);
	return 0;
fail:
	WRITE_ONCE(active_ppe, NULL);
	return err;
}

void airoha_ppe_nf_stop(struct airoha_ppe *ppe)
{
	nf_bridge_offload_unregister(&ppe->policy);
	nf_unregister_net_hooks(&init_net, hooks, ARRAY_SIZE(hooks));
	atomic_notifier_chain_unregister(&nf_ct_destroy_chain, &notifier);
	synchronize_net();
	cancel_delayed_work_sync(&ppe->aging);
	WRITE_ONCE(active_ppe, NULL);
}
