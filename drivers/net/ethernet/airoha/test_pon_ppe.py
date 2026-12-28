#!/usr/bin/env python3
"""Compile the production AN7581 wire parser, classifier and FOE builder on Linux."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parent


def section(filename, start, stop):
    source = (ROOT / filename).read_text()
    begin = source.index(start)
    return source[begin:source.index(stop, begin)]


host = r"""
#include <arpa/inet.h>
#include <assert.h>
#include <stddef.h>
#include <linux/if_ether.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/tcp.h>
#define ip_is_fragment(ip) ((ip)->frag_off & htons(0x3fff))
#include <linux/ppp_defs.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
#define BIT(n) (1U << (n))
#define GENMASK(h,l) ((~0U >> (31 - (h))) & (~0U << (l)))
#define __ffs __builtin_ctz
#define FIELD_PREP(m,v) (((u32)(v) << __ffs(m)) & (m))
#define FIELD_GET(m,v) (((v) & (m)) >> __ffs(m))
#define READ_ONCE(v) (v)
#define rcu_dereference(v) (v)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define VLAN_PRIO_SHIFT 13
#define VLAN_VID_MASK 4095
#define NFPROTO_IPV4 2
#define NFPROTO_IPV6 10
struct rcu_head { void *next; };
struct vlan_hdr { u16 h_vlan_TCI, h_vlan_encapsulated_proto; };
struct sk_buff {
    const u8 *data;
    size_t len;
    u16 tci;
    struct net_device *dev;
    struct airoha_skb_ext *ext;
    size_t headlen;
};
struct airoha_mac {
    bool pcs, pon_data_path;
    u32 id, pon_qdma_tag;
    struct airoha_pon_flow_table *pon_flow_table;
};
struct airoha_wlan_path { u8 wdma_idx, band, bss_idx, wcid; };
struct endpoint {
    u8 l3num, protonum;
    union { u32 ip, ip6[4]; } u3;
    struct { u16 all; } u;
};
struct nf_conntrack_tuple { struct endpoint src, dst; };
#define skb_vlan_tag_present(skb) ((skb)->tci != 0)
#define skb_vlan_tag_get(skb) ((skb)->tci)
#define ether_addr_equal(a,b) (!memcmp(a,b,ETH_ALEN))
#define is_valid_ether_addr(addr) (!((addr)[0] & 1))
#define nf_ct_get_tuplepr(skb,off,family,net,tuple) \
    ((tuple)->src.l3num = (family), (off) == (skb)->len)
static int skb_copy_bits(const struct sk_buff *skb, ptrdiff_t offset, void *dst, size_t size)
{
    if (offset + (ptrdiff_t)size > (ptrdiff_t)skb->len)
        return -1;
    memcpy(dst, skb->data + offset, size);
    return 0;
}
static u16 get_unaligned_be16(const u8 *p) { return p[0] * 256 + p[1]; }
static u32 get_unaligned_be32(const u8 *p)
{
    return (u32)get_unaligned_be16(p) << 16 | get_unaligned_be16(p + 2);
}
static void put_unaligned_be16(u16 val, u8 *p) { p[0] = val >> 8; p[1] = val; }
static void put_unaligned_be32(u32 val, u8 *p)
{
    put_unaligned_be16(val >> 16, p);
    put_unaligned_be16(val, p + 2);
}
"""

switch_host = r"""
#include <errno.h>
#include <linux/if_bridge.h>
#define __iomem
#define lockdep_assert_held(lock) ((void)0)
#define mutex_lock(lock) ((void)0)
#define mutex_unlock(lock) ((void)0)
#define readl(reg) (*(u32 *)(reg))
#define writel(value,reg) (*(u32 *)(reg) = (value))
static u32 mock_atc_rsp;
#define readl_poll_timeout(reg, val, cond, sleep, timeout) \
    ((val) = (readl(reg) & ~ATC_BUSY) | mock_atc_rsp, 0)
typedef int dsa_fdb_dump_cb_t(const unsigned char *addr, u16 vid, bool is_static, void *data);
struct dsa_switch { void *priv; int num_ports; };
struct mt7531_mmio {
    void *base;
    struct dsa_switch ds;
    int lock;
    void *bridge[MT7530_NUM_PORTS];
    unsigned enabled, filtered;
    bool firewall;
};
static bool dsa_is_user_port(struct dsa_switch *ds, int port)
{
    return port >= 1 && port <= 4;
}
"""

rx_host = r"""
typedef uint64_t u64;
typedef int8_t s8;
struct net_device { int ifindex; int *net; };
static int init_net;
#define dev_net(dev) ((dev)->net)
#define net_eq(a,b) ((a) == (b))
#define IS_ENABLED(config) 0
#define EXPORT_SYMBOL_GPL(sym)
#define likely(x) (x)
#define skb_headlen(skb) ((skb)->headlen)
#define eth_hdr(skb) ((const struct ethhdr *)(skb)->data)
#define skb_ext_exist(skb,id) ((skb)->ext != NULL)
#define skb_ext_find(skb,id) ((skb)->ext)
#define skb_ext_add(skb,id) ((skb)->ext = &storage)
#define skb_ext_del(skb,id) ((skb)->ext = NULL)
static const void *skb_header_pointer(const struct sk_buff *skb, int off, int len, void *buf)
{
    if (off + len <= skb_headlen(skb))
        return skb->data + off;
    return skb_copy_bits(skb, off, buf, len) ? NULL : buf;
}

struct hlist_node { int unused; };
struct l2_ref { struct l2_ref *next; void *flow; };
struct airoha_l2_host { u64 addr, location, seen; struct l2_ref *bindings; };
struct airoha_ppe {
    bool enabled, wifi_enabled, l2_enabled;
    u32 generation;
    bool owners[PPE_ENTRIES];
    struct airoha_l2_host hosts[1];
};
#define hash_64(addr,bits) 0
#define WRITE_ONCE(x,v) ((x) = (v))
#define spin_lock_bh(lock) ((void)0)
#define spin_unlock_bh(lock) ((void)0)
#define hlist_empty(head) (!*(head))
#define hlist_for_each_entry_safe(ref,tmp,head,node) for ((void)tmp, ref = *(head); ref; ref = ref->next)
#define HZ 100
#define jiffies 200
#define time_after(a,b) ((a) > (b))
static unsigned evictions;
static void remove_flow(struct airoha_ppe *ppe, void *flow) { evictions++; }
static u64 ether_addr_to_u64(const u8 *addr)
{
    u64 value = 0;
    memcpy(&value, addr, ETH_ALEN);
    return value;
}
"""

production = [
    section("../../dsa/mt7530.h", "#define MT7530_NUM_PORTS", "enum {"),
    section("../../dsa/mt7530.h", "#define MT7530_ATA1", "#define MT7530_VTCR"),
    section("../../dsa/mt7530.h", "#define MT7530_SSP_P", "#define MT7530_PVC_P"),
    switch_host,
    section("../../dsa/mt7530-mmio.c", "static int mt7531_atc", "static void mt7531_flush"),
    section("../../dsa/mt7530-mmio.c", "static void mt7531_stp", "static int mt7531_policy"),
    section("../../../../include/linux/airoha-eth.h", "#define AIROHA_PON_VID_ANY",
            "#define AIROHA_PON_MAX_QDMA_CHANNELS"),
    section("airoha_eth.h", "enum {\n\tFE_PSE_PORT_CDM1", "enum airoha_dma_map_type"),
    section("airoha_eth.h", "#define AIROHA_PON_QDMA_GEM_MASK", "/* NAPI completes"),
    section("airoha_eth.h", "static inline u32 airoha_pon_select_flow", "\n#ifdef"),
    section("airoha_ppe.h", "#define PPE_COUNT", "struct airoha_foe_stats {"),
    rx_host,
    section("../../../../include/linux/skbuff.h", "struct airoha_skb_ext {", "#endif"),
    "static struct airoha_skb_ext storage;",
    section("airoha_ppe_nf.c", "#define WLAN_RX", "struct l2_ref {"),
    section("airoha_ppe_nf.c", "static struct airoha_l2_host *host_slot", "static bool eligible"),
    section("airoha_ppe_nf.c", "struct wire_header {", "/* The software hash"),
]

cases = r"""
static void check_bearer(struct airoha_foe_entry *entry, u16 gem, u8 channel)
{
    struct airoha_foe_ipv4 *ip = &entry->ipv4;

    assert(FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, ip->ib2) == 2);
    assert(ip->ib2 & AIROHA_FOE_IB2_PSE_QOS);
    assert(FIELD_GET(AIROHA_FOE_IB2_NBQ, ip->ib2) == channel);
    assert(FIELD_GET(AIROHA_FOE_CHANNEL, ip->data) == channel);
    assert(ip->l2.common.etype == gem);
}

static int fdb_cb(const unsigned char *addr, u16 vid, bool is_static, void *data)
{
    u8 *out = data;

    memcpy(out, addr, ETH_ALEN);
    out[6] = vid >> 8;
    out[7] = vid & 0xff;
    out[8] = is_static;
    return 0;
}

static void check_switch(void)
{
    u32 regs[0x2700 / sizeof(u32)] = {};
    unsigned cpu = BIT(MT7530_CPU_PORT);
    int first, second;
    struct mt7531_mmio sw = {
        .base = regs, .ds = {&sw, MT7530_NUM_PORTS}, .enabled = 0x1e,
        .bridge = {[1] = &first, [2] = &first, [3] = &second},
    };
    const u8 mac[ETH_ALEN] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    u8 dumped[9] = {};
    u8 states[] = {0, 1, 2, 3, 1};

    mock_atc_rsp = 0;
    assert(!mt7531_fdb_add(&sw.ds, 2, mac, 0x123));
    assert(readl(sw.base + MT7530_ATA1) == 0x02112233U);
    assert(readl(sw.base + MT7530_ATA2) == 0x44550123U);
    assert(readl(sw.base + MT7530_ATWD) ==
           (((u32)AGE_TIMER_MASK << AGE_TIMER) | (BIT(2) << PORT_MAP) |
            (STATIC_ENT << ENT_STATUS)));
    writel(readl(sw.base + MT7530_ATA1), sw.base + MT7530_TSRA1);
    writel(readl(sw.base + MT7530_ATA2), sw.base + MT7530_TSRA2);
    writel(readl(sw.base + MT7530_ATWD), sw.base + MT7530_ATRD);
    mock_atc_rsp = ATC_SRCH_HIT | ATC_SRCH_END;
    assert(!mt7531_fdb_dump(&sw.ds, 2, fdb_cb, dumped));
    assert(!memcmp(dumped, mac, ETH_ALEN) && dumped[6] == 0x01 &&
           dumped[7] == 0x23 && dumped[8] == 1);
    mock_atc_rsp = ATC_INVALID;
    assert(!mt7531_fdb_dump(&sw.ds, 2, fdb_cb, dumped));
    mock_atc_rsp = 0;
    assert(!mt7531_fdb_del(&sw.ds, 2, mac, 0x123));
    assert(((readl(sw.base + MT7530_ATWD) >> ENT_STATUS) & ENT_STATUS_MASK) == STATIC_EMP);
    puts("PASS MT7531 FDB add/del/dump 6-byte MAC and VID register encoding");

    mt7531_matrix(&sw);
    assert(readl(sw.base + MT7530_PCR_P(1)) == PCR_MATRIX(cpu | BIT(2)));
    assert(readl(sw.base + MT7530_PCR_P(2)) == PCR_MATRIX(cpu | BIT(1)));
    assert(readl(sw.base + MT7530_PCR_P(3)) == PCR_MATRIX(cpu));
    assert(readl(sw.base + MT7530_PCR_P(4)) == PCR_MATRIX(cpu));
    assert(readl(sw.base + MT7530_PSC_P(4)) & SA_DIS);
    assert(!(readl(sw.base + MT7530_PSC_P(1)) & SA_DIS));
    sw.filtered = BIT(2);
    mt7531_matrix(&sw);
    assert(readl(sw.base + MT7530_PCR_P(1)) == PCR_MATRIX(cpu));
    assert(readl(sw.base + MT7530_PSC_P(1)) & SA_DIS);
    sw.filtered = 0;
    sw.firewall = true;
    mt7531_matrix(&sw);
    assert(readl(sw.base + MT7530_PCR_P(2)) == PCR_MATRIX(cpu));
    sw.firewall = false;
    sw.bridge[2] = NULL;
    sw.enabled &= ~BIT(3);
    mt7531_matrix(&sw);
    assert(readl(sw.base + MT7530_PCR_P(1)) == PCR_MATRIX(cpu));
    assert(readl(sw.base + MT7530_PSC_P(2)) & SA_DIS);
    assert(!readl(sw.base + MT7530_PCR_P(3)));
    writel(0xffff, sw.base + MT7530_SSP_P(1));
    for (unsigned i = 0; i < ARRAY_SIZE(states); i++) {
        mt7531_stp(&sw.ds, 1, i);
        assert(readl(sw.base + MT7530_SSP_P(1)) == (0xfffc | states[i]));
    }
    puts("PASS MT7531 matrix, learning, VLAN/firewall fallback and five STP states");
}

static void check_ingress(void)
{
    u8 frame[ETH_HLEN + 8] = {0};
    struct sk_buff skb = {frame, sizeof(frame), 0};
    u16 vlan;

    frame[12] = 0x81;
    frame[15] = 100;
    frame[16] = 0x08;
    assert(ingress_proto(&skb, true, -1, &vlan) == ETH_P_IP && vlan == 100);
    skb.data += ETH_HLEN;
    skb.len -= ETH_HLEN;
    assert(ingress_proto(&skb, false, -1, &vlan) == ETH_P_IP && vlan == 100);
    memmove(frame + 16, frame + 12, 6);
    assert(ingress_proto(&skb, false, 1, &vlan) == ETH_P_IP && vlan == 100);
    frame[19] = 0;
    assert(!ingress_proto(&skb, false, 1, &vlan));
    skb.len--;
    assert(!ingress_proto(&skb, false, 1, &vlan));
    puts("PASS WLAN, GDM4 and DSA ingress offsets, priority-only and short tags");
}

static void check_l2_tcp(bool v6)
{
    u8 data[96] = {};
    struct sk_buff skb = {.data = data, .len = sizeof(data)};
    struct tcphdr tcp = {.doff = 5, .ack = 1};
    unsigned off = ETH_HLEN + sizeof(struct vlan_hdr);
    unsigned start = off + (v6 ? 40 : 20);
    bool closing = false;

    data[off] = v6 ? 0x60 : 0x45;
    data[off + (v6 ? 6 : 9)] = IPPROTO_TCP;
    memcpy(data + start, &tcp, sizeof(tcp));
    assert(l2_tcp_valid(&skb, off, v6, &closing) && !closing);
    for (int flags = 0; flags < 16; flags++) {
        tcp.syn = flags & 1;
        tcp.ack = (flags >> 1) & 1;
        tcp.fin = (flags >> 2) & 1;
        tcp.rst = (flags >> 3) & 1;
        memcpy(data + start, &tcp, sizeof(tcp));
        closing = false;
        bool valid = l2_tcp_valid(&skb, off, v6, &closing);
        assert(closing == !!(flags & 12));
        assert((valid && !closing) == (flags == 2));
    }
    skb.len = start + sizeof(tcp) - 1;
    assert(!l2_tcp_valid(&skb, off, v6, &closing));
}

static void check_l2_ip(bool v6, bool udp)
{
    u32 type = v6 ? PPE_PKT_TYPE_IPV6_ROUTE_5T : PPE_PKT_TYPE_IPV4_HNAPT;
    struct airoha_foe_entry hw = {
        .ib1 = AIROHA_FOE_IB1_UNBIND_PREBIND |
               FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE, AIROHA_FOE_STATE_UNBIND) |
               FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, type) |
               FIELD_PREP(AIROHA_FOE_IB1_BIND_UDP, udp) |
               FIELD_PREP(AIROHA_FOE_IB1_UNBIND_PACKETS, 8),
    };
    struct wire_header wire = {
        .eth = {.h_dest = {2,17,34,51,68,85}, .h_source = {2,102,119,136,153,170}},
        .layers = 1, .vlan = {100},
    };
    struct nf_conntrack_tuple tuple = {
        .src = {.l3num = v6 ? NFPROTO_IPV6 : NFPROTO_IPV4, .u.all = htons(5201)},
        .dst = {.protonum = udp ? IPPROTO_UDP : IPPROTO_TCP, .u.all = htons(60995)},
    };
    struct airoha_wlan_path wed = {.wdma_idx = 1, .band = 1, .wcid = 211, .bss_idx = 9};
    struct airoha_mac mac = {.id = 4, .pcs = true};
    struct airoha_foe_entry entry = {};

    if (v6) {
        for (int i = 0; i < 4; i++) {
            hw.ipv6.src_ip[i] = 0xfe800000 + i;
            hw.ipv6.dest_ip[i] = 0xfe800010 + i;
            tuple.src.u3.ip6[i] = htonl(hw.ipv6.src_ip[i]);
            tuple.dst.u3.ip6[i] = htonl(hw.ipv6.dest_ip[i]);
        }
        hw.ipv6.src_port = 5201;
        hw.ipv6.dest_port = 60995;
    } else {
        hw.ipv4.orig_tuple = (struct airoha_foe_ipv4_tuple){
            .src_ip = 0xc0a809fd, .dest_ip = 0xc0a809fe,
            .src_port = 5201, .dest_port = 60995,
        };
        tuple.src.u3.ip = htonl(hw.ipv4.orig_tuple.src_ip);
        tuple.dst.u3.ip = htonl(hw.ipv4.orig_tuple.dest_ip);
    }
    assert(!build_l2(&entry, &hw, &mac, &wire, 0, NULL, &tuple, 9));
    hw.ib1 ^= AIROHA_FOE_IB1_BIND_UDP;
    assert(!build_l2(&entry, &hw, &mac, &wire, 0, NULL, &tuple, 8));
    hw.ib1 ^= AIROHA_FOE_IB1_BIND_UDP;
    for (int i = 0; i < (v6 ? 9 : 3); i++) {
        hw.d[i] ^= 0x10001;
        assert(!build_l2(&entry, &hw, &mac, &wire, 0, NULL, &tuple, 8));
        hw.d[i] ^= 0x10001;
    }
    wire.sid = 1;
    assert(!build_l2(&entry, &hw, &mac, &wire, 0, NULL, &tuple, 8));
    wire.sid = 0;
    wire.layers = 2;
    assert(!build_l2(&entry, &hw, &mac, &wire, 0, NULL, &tuple, 8));
    wire.layers = 1;
    mac.pon_data_path = true;
    assert(!build_l2(&entry, &hw, &mac, &wire, 0, NULL, &tuple, 8));
    mac.pon_data_path = false;

    for (int i = 0; i < 3; i++) {
        mac.pcs = i == 0;
        mac.id = mac.pcs ? 4 : 1;
        assert(build_l2(&entry, &hw, i == 2 ? NULL : &mac, &wire,
                        i == 1 ? BIT(2) : 0, i == 2 ? &wed : NULL, &tuple, 8));
        assert(FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry.ib1) == AIROHA_FOE_STATE_BIND);
        assert(FIELD_GET(AIROHA_FOE_IB1_BIND_PACKET_TYPE, entry.ib1) == type);
        assert(FIELD_GET(AIROHA_FOE_IB1_BIND_UDP, entry.ib1) == udp);
        assert(!(entry.ib1 & AIROHA_FOE_IB1_BIND_TTL));
        assert(match_key(&hw, &entry));
        struct airoha_foe_mac_info_common *l2 = v6 ? &entry.ipv6.l2 : &entry.ipv4.l2.common;
        u32 ib2 = v6 ? entry.ipv6.ib2 : entry.ipv4.ib2;
        u32 data = v6 ? entry.ipv6.data : entry.ipv4.data;
        assert(l2->dest_mac_hi == 0x02112233 && l2->dest_mac_lo == 0x4455);
        assert(l2->vlan1 == 100 && !l2->vlan2);
        if (v6) {
            assert(l2->src_mac_hi == FIELD_PREP(AIROHA_FOE_MAC_SMAC_ID, 0xf));
        } else {
            assert(l2->src_mac_hi == 0x02667788 && entry.ipv4.l2.src_mac_lo == 0x99aa);
            assert(!memcmp(&entry.ipv4.new_tuple, &hw.ipv4.orig_tuple,
                           sizeof(hw.ipv4.orig_tuple)));
        }
        const u16 ports[] = {9, 1, 3}, channels[] = {0, 2, 9}, nbq[] = {0, 2, 3};
        const u16 types[] = {v6 ? ETH_P_IPV6 : ETH_P_IP, BIT(2), (211 << 6) | 9};
        assert(FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, ib2) == ports[i]);
        assert(FIELD_GET(AIROHA_FOE_IB2_NBQ, ib2) == nbq[i]);
        assert(FIELD_GET(AIROHA_FOE_CHANNEL, data) == channels[i]);
        assert(l2->etype == types[i]);
        assert(!build_l2(&hw, &entry, &mac, &wire, 0, NULL, &tuple, 8));
    }
    printf("PASS IPv%d %s bridge key, TTL, MAC, VLAN, GDM4/GDM1/WED\n",
           v6 ? 6 : 4, udp ? "UDP" : "TCP");
}

static void check_l2b(void)
{
    const struct airoha_foe_entry learned = {
        .ib1 = AIROHA_FOE_IB1_UNBIND_PREBIND |
               FIELD_PREP(AIROHA_FOE_IB1_BIND_STATE, AIROHA_FOE_STATE_UNBIND) |
               FIELD_PREP(AIROHA_FOE_IB1_BIND_PACKET_TYPE, PPE_PKT_TYPE_BRIDGE) |
               FIELD_PREP(AIROHA_FOE_IB1_UNBIND_PACKETS, 8),
        .l2b = {
            .dest_mac_hi = 0x02112233, .dest_mac_lo = 0x4455,
            .src_mac_hi = 0x02667788, .src_mac_lo = 0x99aa,
            .key = 0xa5abcdef, .ingress_vlan = 100,
        },
    };
    struct wire_header wire = {
        .eth = {.h_dest = {2,17,34,51,68,85}, .h_source = {2,102,119,136,153,170}},
        .layers = 1, .vlan = {100},
    };
    struct airoha_mac mac = {.id = 1};
    struct airoha_wlan_path wed = {.wdma_idx = 1, .band = 1, .wcid = 211, .bss_idx = 9};
    struct airoha_foe_entry entry = learned;

    assert(offsetof(struct airoha_foe_entry, l2b.src_mac_hi) == 16);
    assert(offsetof(struct airoha_foe_entry, l2b.data) == 40);
    assert(offsetof(struct airoha_foe_entry, l2b.ib2) == 44);
    assert(offsetof(struct airoha_foe_entry, l2b.vlan1) == 48);
    assert(sizeof(entry) == 80);
    puts("PASS L2B offsets 16/40/44/48, FOE size 80");

    assert(!build_l2b(&entry, &mac, &wire, 2, NULL, false, 9));
    entry.ib1 ^= BIT(25);
    assert(!build_l2b(&entry, &mac, &wire, 2, NULL, false, 8));
    entry = learned;
    wire.vlan[0]++;
    assert(!build_l2b(&entry, &mac, &wire, 2, NULL, false, 8));
    wire.vlan[0]--;
    wire.eth.h_source[5]++;
    assert(!build_l2b(&entry, &mac, &wire, 2, NULL, false, 8));
    wire.eth.h_source[5]--;
    wire.eth.h_dest[1]++;
    assert(!build_l2b(&entry, &mac, &wire, 2, NULL, false, 8));
    wire.eth.h_dest[1]--;
    puts("PASS L2B rejects low rate, wrong type, VLAN and MAC rewrites");

    for (unsigned port = 1; port <= 4; port++) {
        entry = learned;
        assert(build_l2b(&entry, &mac, &wire, BIT(port), NULL, false, 8));
        assert(!memcmp(entry.d, learned.d, 36));
        assert(!(entry.ib1 & AIROHA_FOE_IB1_BIND_TTL));
        assert(FIELD_GET(AIROHA_FOE_IB1_BIND_STATE, entry.ib1) == AIROHA_FOE_STATE_BIND);
        assert(FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, entry.l2b.ib2) == 1);
        assert(FIELD_GET(AIROHA_FOE_IB2_NBQ, entry.l2b.ib2) == port);
        assert(FIELD_GET(AIROHA_FOE_CHANNEL, entry.l2b.data) == port % 4);
        assert(entry.l2b.etype == BIT(port) && entry.l2b.vlan1 == 100);
        assert(!build_l2b(&entry, &mac, &wire, BIT(port), NULL, false, 8));
        entry = learned;
        entry.l2b.ingress_vlan = wire.layers = wire.vlan[0] = 0;
        assert(build_l2b(&entry, &mac, &wire, BIT(port), NULL, false, 8));
        assert(entry.l2b.etype == (BIT(15) | BIT(port)));
        wire.layers = 1;
        wire.vlan[0] = 100;
    }
    puts("PASS L2B preserves learned key and TTL, tagged/untagged GDM1 DSA ports 1-4");
    entry = learned;
    mac.id = 4;
    mac.pcs = true;
    assert(build_l2b(&entry, &mac, &wire, 0, NULL, true, 8));
    assert(FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, entry.l2b.ib2) == 9);
    assert(entry.l2b.etype == ETH_P_IPV6 && !(entry.ib1 & AIROHA_FOE_IB1_BIND_TTL));
    entry = learned;
    assert(build_l2b(&entry, NULL, &wire, 0, &wed, false, 8));
    assert(FIELD_GET(AIROHA_FOE_IB2_PSE_PORT, entry.l2b.ib2) == 3);
    assert(FIELD_GET(AIROHA_FOE_IB2_NBQ, entry.l2b.ib2) == 3);
    assert(FIELD_GET(AIROHA_FOE_CHANNEL, entry.l2b.data) == 9);
    assert(entry.l2b.etype == ((211 << 6) | 9));
    assert(!memcmp(entry.d, learned.d, 36));
    puts("PASS L2B GDM4 IPv6 and GDM3 WED WCID 211 BSS 9");
}

static void check_wlan_rx(void)
{
    static struct airoha_ppe ppe = {.enabled = true, .wifi_enabled = true, .l2_enabled = true};
    struct net_device napi = {0, &init_net}, wifi = {17, &init_net}, foreign = {9, NULL};
    struct ethhdr eth = {.h_source = {2, 1, 2, 3, 4, 5}, .h_proto = htons(ETH_P_IP)};
    struct sk_buff skb = {.data = (u8 *)&eth, .len = ETH_HLEN, .headlen = ETH_HLEN, .dev = &napi};
    struct airoha_l2_host *host = &ppe.hosts[0];
    struct l2_ref binding = {0};
    u64 where = location(wifi.ifindex, 23);

    active_ppe = &ppe;
    host->addr = ether_addr_to_u64(eth.h_source);
    host->location = where;
    host->bindings = &binding;
    airoha_ppe_rx_wlan_sta(&skb, 7, 1, 23);
    assert(skb.ext && !skb.ext->in_ifindex && skb.ext->slot == PPE_ENTRIES);
    assert(!host->seen && host->location == where && !evictions);
    skb.dev = &wifi;
    airoha_ppe_rx_netdev(&skb);
    assert(!skb.ext && host->seen == jiffies && host->location == where && !evictions);
    puts("PASS dummy NAPI defers source observation and preserves L2 bindings");

    skb.dev = &napi;
    for (int linear = 0; linear <= 1; linear++) {
        skb.headlen = linear ? ETH_HLEN : 4;
        host->seen = 0;
        airoha_ppe_rx_wlan_sta(&skb, 7, linear ? PPE_UNBIND : PPE_UNBIND_RATE, 23);
        assert(skb.ext && skb.ext->slot == 7 && !skb.ext->in_ifindex);
        assert(!airoha_ppe_rx_wlan_dev(&skb, &napi));
        assert(!airoha_ppe_rx_wlan_dev(&skb, &foreign));
        assert(!host->seen && !evictions);
        assert(airoha_ppe_rx_wlan_dev(&skb, &wifi));
        assert(skb.ext->in_ifindex == wifi.ifindex && host->seen == jiffies);
        host->seen = 0;
        assert(!airoha_ppe_rx_wlan_dev(&skb, &wifi) && !host->seen);
        skb.ext = NULL;
    }
    airoha_ppe_rx_wlan_sta(&skb, 7, 1, 23);
    assert(!airoha_ppe_rx_wlan_dev(&skb, &wifi));
    assert(!skb.ext && host->seen == jiffies && host->location == where && !evictions);
    host->seen = 0;
    airoha_ppe_rx(&ppe, &skb, FIELD_PREP(AIROHA_RXD4_PPE_CPU_REASON, PPE_UNBIND), -1);
    assert(!airoha_ppe_rx_wlan_dev(&skb, &wifi));
    assert(skb.ext && !skb.ext->in_ifindex && !host->seen && !evictions);
    active_ppe = NULL;
    puts("PASS WLAN hairpin linear and split headers, observation-only and duplicate guards");
}

int main(void)
{
    check_wlan_rx();
    check_switch();
    check_ingress();
    assert(unbind_reason(PPE_UNBIND) && unbind_reason(PPE_UNBIND_RATE));
    assert(!unbind_reason(0));
    check_l2b();
    for (int family = 0; family < 2; family++) {
        check_l2_tcp(family);
        check_l2_ip(family, false);
        check_l2_ip(family, true);
    }
    u8 frame[] = {2,1,2,3,4,5, 2,6,7,8,9,10, 0x81,0, 0xa0,100,
                  0x88,0x64, 0x11,0, 0x12,0x34, 0,2, 0,0x21};
    struct sk_buff skb = {frame, sizeof(frame), 0};
    struct nf_conntrack_tuple tuple = {};
    struct wire_header wire = {};
    struct airoha_mac mac = {.pon_data_path = true, .id = 2};
    struct airoha_foe_entry entry = {};
    struct airoha_pon_flow_table *table = calloc(1, sizeof(*table) +
                                                2 * sizeof(*table->entries));
    struct airoha_wlan_path wed = {.wdma_idx = 1, .band = 1, .wcid = 7};

    assert(table && sizeof(entry) == 80);
    assert(wire_tuple(&skb, &wire, &tuple));
    assert(peer_allowed(1, 2, &wire.eth));
    assert(!peer_allowed(1, 1, &wire.eth));
    assert(!peer_allowed(0, 2, &wire.eth));
    assert(!peer_allowed(1, 2, &(struct ethhdr){}));
    puts("PASS Wi-Fi peer rejects missing or same WCID and identical MACs");
    assert(wire.layers == 1 && wire.vlan[0] == 0xa064 && wire.sid == 0x1234);
    assert(!build_entry(&entry, &mac, &wire, 0, NULL, &tuple, &tuple));
    puts("PASS unprovisioned PON skips binding");

    mac.pon_flow_table = table;
    table->count = 2;
    table->entries[0] = (struct airoha_pon_flow_entry){
        BIT(31) | (3 << 16) | 100, AIROHA_PON_VID_ANY, BIT(0) | BIT(5)};
    table->entries[1] = (struct airoha_pon_flow_entry){
        BIT(31) | (23 << 16) | 4094, 100, BIT(5)};
    assert(build_entry(&entry, &mac, &wire, 0, NULL, &tuple, &tuple));
    check_bearer(&entry, 4094, 23);
    assert(entry.ib1 & AIROHA_FOE_IB1_BIND_PPPOE);
    assert(entry.ipv4.l2.pppoe_id == 0x1234 && entry.ipv4.l2.common.vlan1 == 0xa064);
    puts("PASS pon1.100 PCP 5 PPPoE 0x1234 GEM 4094 T-CONT 23");

    wire.vlan[0] = 100 | (6 << 13);
    assert(!build_entry(&entry, &mac, &wire, 0, NULL, &tuple, &tuple));
    wire.vlan[0] = 101 | (5 << 13);
    assert(build_entry(&entry, &mac, &wire, 0, NULL, &tuple, &tuple));
    check_bearer(&entry, 100, 3);
    wire = (struct wire_header){};
    assert(build_entry(&entry, &mac, &wire, 0, NULL, &tuple, &tuple));
    check_bearer(&entry, 100, 3);
    puts("PASS P-bit miss, wildcard VID and untagged fallback");

    memmove(frame + 12, frame + 16, sizeof(frame) - 16);
    skb.len -= 4;
    skb.tci = 0xa064;
    assert(wire_tuple(&skb, &wire, &tuple));
    mac.pon_flow_table = NULL;
    mac.pon_qdma_tag = BIT(31) | BIT(30) | (31 << 16);
    assert(build_entry(&entry, &mac, &wire, 0, NULL, &tuple, &tuple));
    check_bearer(&entry, 0, 31);
    assert(entry.ipv4.l2.pppoe_id == 0x1234 && entry.ipv4.l2.common.vlan1 == skb.tci);
    puts("PASS 10G-EPON LLID channel 31, zero special tag and VLAN metadata");

    mac.pon_data_path = false;
    mac.id = 1;
    assert(build_entry(&entry, &mac, &wire, 4, NULL, &tuple, &tuple));
    assert(entry.ipv4.l2.common.etype == 4);
    mac.id = 4;
    mac.pcs = true;
    assert(build_entry(&entry, &mac, &wire, 0, NULL, &tuple, &tuple));
    assert(entry.ipv4.l2.common.etype == ETH_P_PPP_SES);
    assert(build_entry(&entry, NULL, &wire, 0, &wed, &tuple, &tuple));
    assert(entry.ipv4.l2.common.etype == (7 << 6));
    puts("PASS GDM1 DSA, GDM4 PPPoE and GDM3 WED metadata");
    free(table);
}
"""

with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "pon-ppe"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-x", "c", "-",
                    "-o", binary], input="\n".join([host, *production, cases]),
                   text=True, check=True)
    subprocess.run([binary], check=True)
