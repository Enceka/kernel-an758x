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
struct sk_buff { const u8 *data; size_t len; u16 tci; };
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
static int skb_copy_bits(struct sk_buff *skb, size_t offset, void *dst, size_t size)
{
    if (offset + size > skb->len)
        return -1;
    memcpy(dst, skb->data + offset, size);
    return 0;
}
static u16 get_unaligned_be16(const u8 *p) { return p[0] * 256 + p[1]; }
static u32 get_unaligned_be32(const u8 *p)
{
    return (u32)get_unaligned_be16(p) << 16 | get_unaligned_be16(p + 2);
}
"""

production = [
    section("../../../../include/linux/airoha-eth.h", "#define AIROHA_PON_VID_ANY",
            "#define AIROHA_PON_MAX_QDMA_CHANNELS"),
    section("airoha_eth.h", "enum {\n\tFE_PSE_PORT_CDM1", "enum airoha_dma_map_type"),
    section("airoha_eth.h", "#define AIROHA_PON_QDMA_GEM_MASK", "/* NAPI completes"),
    section("airoha_eth.h", "static inline u32 airoha_pon_select_flow", "\n#ifdef"),
    section("airoha_ppe.h", "#define PPE_COUNT", "struct airoha_foe_stats {"),
    section("airoha_ppe_nf.c", "struct wire_header {", "static bool match_key"),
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

int main(void)
{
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
