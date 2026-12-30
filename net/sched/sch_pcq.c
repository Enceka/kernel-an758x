// SPDX-License-Identifier: GPL-2.0-only
/* Per-connection queuing for the RouterOS traffic control ABI. */
#include <linux/hashtable.h>
#include <linux/jhash.h>
#include <linux/module.h>
#include <net/pkt_sched.h>

struct pcq_options {
	u32 reserved;
	__be32 src, dst;
	struct in6_addr src6, dst6;
	__be16 sport, dport;
	u32 rate, burst_rate, threshold, seconds;
	u32 limit, total_limit;
};

static_assert(sizeof(struct pcq_options) == 72);

struct pcq_key {
	struct in6_addr src, dst;
	__be16 sport, dport, family;
	u16 pad;
};

struct pcq_flow {
	struct hlist_node hash;
	struct list_head list;
	struct pcq_key key;
	struct qdisc_skb_head fifo;
	u32 bytes;
	u64 next, expires, interval;
	u64 history[16], sum;
};

struct pcq_sched {
	struct pcq_options opt;
	struct qdisc_watchdog watchdog;
	DECLARE_HASHTABLE(flows, 8);
	struct list_head active, idle;
	u32 seed, count, cached;
};

static void pcq_classify(struct sk_buff *skb, const struct pcq_options *o,
			 struct pcq_key *key)
{
	struct flow_keys f;
	int i;

	if (!skb_flow_dissect_flow_keys(skb, &f, FLOW_DISSECTOR_F_STOP_AT_ENCAP))
		return;
	key->family = f.basic.n_proto;
	if (key->family == htons(ETH_P_IP)) {
		key->src.s6_addr32[0] = f.addrs.v4addrs.src & o->src;
		key->dst.s6_addr32[0] = f.addrs.v4addrs.dst & o->dst;
	} else if (key->family == htons(ETH_P_IPV6)) {
		for (i = 0; i < 4; i++) {
			key->src.s6_addr32[i] = f.addrs.v6addrs.src.s6_addr32[i] &
						o->src6.s6_addr32[i];
			key->dst.s6_addr32[i] = f.addrs.v6addrs.dst.s6_addr32[i] &
						o->dst6.s6_addr32[i];
		}
	}
	switch (f.basic.ip_proto) {
	case IPPROTO_TCP:
	case IPPROTO_UDP:
		key->sport = f.ports.src & o->sport;
		key->dport = f.ports.dst & o->dport;
		break;
	case IPPROTO_ICMP:
	case IPPROTO_ICMPV6:
		key->sport = htons(f.icmp.id) & o->sport;
		key->dport = htons((f.icmp.type << 8) | f.icmp.code) & o->dport;
		break;
	}
}

static void pcq_free(struct pcq_flow *flow)
{
	hash_del(&flow->hash);
	list_del(&flow->list);
	kfree(flow);
}

/* Empty flows retain their pacing debt across gaps in the packet train. */
static void pcq_expire(struct pcq_sched *q, u64 now)
{
	struct pcq_flow *flow;

	while (!list_empty(&q->idle)) {
		flow = list_first_entry(&q->idle, struct pcq_flow, list);
		if (flow->expires > now && q->cached <= min(q->opt.total_limit, 4096U))
			break;
		pcq_free(flow);
		q->cached--;
	}
}

static int pcq_enqueue(struct sk_buff *skb, struct Qdisc *sch,
		       struct sk_buff **to_free)
{
	struct pcq_sched *q = qdisc_priv(sch);
	struct pcq_key key = {};
	struct pcq_flow *flow;
	u32 len = qdisc_pkt_len(skb);
	u32 hash;

	if (sch->q.qlen >= q->opt.total_limit ||
	    len > q->opt.total_limit * 1000 - sch->qstats.backlog ||
	    len > q->opt.limit * 1000)
		goto drop;

	pcq_expire(q, ktime_get_ns());
	pcq_classify(skb, &q->opt, &key);
	hash = jhash(&key, sizeof(key), q->seed);
	hash_for_each_possible(q->flows, flow, hash, hash) {
		if (!memcmp(&flow->key, &key, sizeof(key)))
			goto found;
	}
	flow = kzalloc(sizeof(*flow), GFP_ATOMIC);
	if (!flow)
		goto drop;
	flow->key = key;
	hash_add(q->flows, &flow->hash, hash);
	INIT_LIST_HEAD(&flow->list);
	q->cached++;
found:
	if (flow->fifo.qlen >= q->opt.limit ||
	    len > q->opt.limit * 1000 - flow->bytes)
		goto drop;
	if (!flow->fifo.qlen) {
		list_move_tail(&flow->list, &q->active);
		q->count++;
		q->cached--;
	}
	__qdisc_enqueue_tail(skb, &flow->fifo);
	flow->bytes += len;
	sch->q.qlen++;
	qdisc_qstats_backlog_inc(sch, skb);
	return NET_XMIT_SUCCESS;
drop:
	return qdisc_drop(skb, sch, to_free);
}

static u32 pcq_rate(struct pcq_flow *f, const struct pcq_options *o,
		    u64 now, u32 len)
{
	u64 interval;
	u32 rate = o->rate;

	if (!rate || !o->burst_rate || !o->threshold || !o->seconds)
		return rate;

	/* Maintain a sliding byte count in sixteenths of burst-time. */
	interval = div64_u64(now, (u64)o->seconds * (NSEC_PER_SEC / 16));
	if (interval - f->interval >= 16) {
		memset(f->history, 0, sizeof(f->history));
		f->sum = 0;
		f->interval = interval;
	}
	while (f->interval < interval) {
		unsigned int i = ++f->interval & 15;

		f->sum -= f->history[i];
		f->history[i] = 0;
	}
	if (f->sum < (u64)o->threshold * o->seconds / 8)
		rate = o->burst_rate;
	f->history[interval & 15] += len;
	f->sum += len;
	return rate;
}

static struct sk_buff *pcq_dequeue(struct Qdisc *sch)
{
	struct pcq_sched *q = qdisc_priv(sch);
	u64 now = ktime_get_ns(), wake = U64_MAX;
	struct pcq_flow *f;
	struct sk_buff *skb;
	u32 len, rate;

	list_for_each_entry(f, &q->active, list) {
		if (f->next > now) {
			wake = min(wake, f->next);
			continue;
		}
		skb = __qdisc_dequeue_head(&f->fifo);
		len = qdisc_pkt_len(skb);
		rate = pcq_rate(f, &q->opt, now, len);
		if (rate) {
			/* Allow one tick of credit for late watchdog wakeups,
			 * but start a new flow without accumulated credit.
			 */
			if (!f->next)
				f->next = now;
			else if (now - f->next > TICK_NSEC)
				f->next = now - TICK_NSEC;
			f->next += div_u64((u64)len * 8 * NSEC_PER_SEC, rate);
		}
		f->bytes -= len;
		if (f->fifo.qlen) {
			list_move_tail(&f->list, &q->active);
		} else {
			q->count--;
			if (rate) {
				f->expires = max_t(u64, f->next, now +
					(u64)max(1U, q->opt.seconds) * NSEC_PER_SEC);
				list_move_tail(&f->list, &q->idle);
				q->cached++;
				pcq_expire(q, now);
			} else {
				pcq_free(f);
			}
		}
		sch->q.qlen--;
		qdisc_qstats_backlog_dec(sch, skb);
		qdisc_bstats_update(sch, skb);
		return skb;
	}
	if (wake != U64_MAX)
		qdisc_watchdog_schedule_ns(&q->watchdog, wake);
	return NULL;
}

static void pcq_reset(struct Qdisc *sch)
{
	struct pcq_sched *q = qdisc_priv(sch);
	struct pcq_flow *flow;
	struct hlist_node *tmp;
	int i;

	qdisc_watchdog_cancel(&q->watchdog);
	hash_for_each_safe(q->flows, i, tmp, flow, hash) {
		__qdisc_reset_queue(&flow->fifo);
		pcq_free(flow);
	}
	q->count = 0;
	q->cached = 0;
	sch->q.qlen = 0;
	sch->qstats.backlog = 0;
}

static int pcq_change(struct Qdisc *sch, struct nlattr *opt,
		      struct netlink_ext_ack *extack)
{
	struct pcq_sched *q = qdisc_priv(sch);
	struct pcq_options o;
	u32 packets, bytes;

	if (!opt || nla_len(opt) != sizeof(o))
		return -EINVAL;
	memcpy(&o, nla_data(opt), sizeof(o));
	if (!o.limit || !o.total_limit || o.limit > U32_MAX / 1000 ||
	    o.total_limit > U32_MAX / 1000)
		return -EINVAL;
	sch_tree_lock(sch);
	packets = sch->q.qlen;
	bytes = sch->qstats.backlog;
	qdisc_reset(sch);
	if (packets)
		qdisc_tree_reduce_backlog(sch, packets, bytes);
	q->opt = o;
	sch_tree_unlock(sch);
	return 0;
}

static int pcq_init(struct Qdisc *sch, struct nlattr *opt,
		    struct netlink_ext_ack *extack)
{
	struct pcq_sched *q = qdisc_priv(sch);

	INIT_LIST_HEAD(&q->active);
	INIT_LIST_HEAD(&q->idle);
	q->seed = get_random_u32();
	qdisc_watchdog_init(&q->watchdog, sch);
	return pcq_change(sch, opt, extack);
}

static int pcq_dump(struct Qdisc *sch, struct sk_buff *skb)
{
	struct pcq_sched *q = qdisc_priv(sch);
	struct pcq_options o = q->opt;

	o.limit *= 1000;
	o.total_limit *= 1000;
	return nla_put(skb, TCA_OPTIONS, sizeof(o), &o) ? -1 : skb->len;
}

static int pcq_dump_stats(struct Qdisc *sch, struct gnet_dump *d)
{
	struct pcq_sched *q = qdisc_priv(sch);
	u32 count = READ_ONCE(q->count);

	/* RouterOS TCA_STATS_APP_EXT (5) is a native u32, not APP (4). */
	if (!d->tail || !nla_put_u32(d->skb, 5, count))
		return 0;
	if (d->lock)
		spin_unlock_bh(d->lock);
	return -1;
}

static struct Qdisc_ops pcq_qdisc_ops __read_mostly = {
	.id = "pcq",
	.priv_size = sizeof(struct pcq_sched),
	.enqueue = pcq_enqueue,
	.dequeue = pcq_dequeue,
	.peek = qdisc_peek_dequeued,
	.init = pcq_init,
	.change = pcq_change,
	.reset = pcq_reset,
	.destroy = pcq_reset,
	.dump = pcq_dump,
	.dump_stats = pcq_dump_stats,
	.owner = THIS_MODULE,
};

static int __init pcq_register(void)
{
	return register_qdisc(&pcq_qdisc_ops);
}
module_init(pcq_register);
MODULE_ALIAS_NET_SCH("pcq");
MODULE_LICENSE("GPL");
