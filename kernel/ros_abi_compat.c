// SPDX-License-Identifier: GPL-2.0-only
/*
 * RouterOS v7 (7.25.x) ARM64 kernel ABI compatibility exports.
 *
 * Supplies post-2022 exported hooks and backported helpers referenced by
 * RouterOS 7.x binary modules (packet_hook.ko, rb.ko, bridge2.ko, vxlan2.ko,
 * mpls_router.ko, jiffies.ko, ebtables.ko, udp_tunnel.ko).
 *
 * Author: Enceka <enceka@yeah.net>
 */

#include <linux/export.h>
#include <linux/ethtool.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/netdevice.h>
#include <linux/notifier.h>
#include <linux/string.h>
#include <linux/types.h>
#include <net/if_inet6.h>
#include <net/net_namespace.h>

/* Binary offsets used by packet_hook and virtio_net. */
static_assert(offsetof(struct ethtool_ops, get_drvinfo) == 8);
static_assert(offsetof(struct ethtool_ops, get_ethtool_stats) == 176);
static_assert(offsetof(struct ethtool_ops, get_link_ksettings) == 416);
static_assert(offsetof(struct net_device, dev_addr) == 768);
static_assert(offsetof(struct net_device, dev) == 1224);
static_assert(offsetof(struct net_device, fp) == 0x6f8);
static_assert(offsetof(struct net_device, fp.fp_counter_725) == 1912);
static_assert(offsetof(struct net_device, fp.queue_stopped_drop) == 1920);
static_assert(offsetof(struct fp_dev_pcpu_stats, queue_stopped_drop) == 36);
static_assert(sizeof(struct net_device) == 0x880);
/* jf_open stores its context here, before the epoll lists. */
static_assert(offsetof(struct file, private_data) == 200);
static_assert(offsetof(struct ipv6_devconf, disable_ipv6) == 112);
static_assert(offsetof(struct inet6_dev, cnf.disable_ipv6) == 392);
static_assert(offsetof(struct net, ipv6.devconf_all) == 1800);
static_assert(offsetof(struct net, nf.hooks_ipv6) == 2800);
static_assert(offsetof(struct net, nf.hooks_bridge) == 2864);
static_assert(offsetof(struct net, gen) == 3704);
static_assert(WORK_CPU_UNBOUND == 128);
static_assert(VA_BITS == 48 && PAGE_SHIFT == 12);

static BLOCKING_NOTIFIER_HEAD(ros_nexthop_notifier_chain);

/* RouterOS 7.25.3 arm64 has tracing disabled (Image + 0x649ba8: ret). */
void do_trace_netlink_extack(const char *msg)
{
}
EXPORT_SYMBOL(do_trace_netlink_extack);

bool is_ampere_routerboard(void)
{
	return false;
}
EXPORT_SYMBOL(is_ampere_routerboard);

ssize_t sized_strscpy(char *dest, const char *src, size_t count)
{
	return strscpy(dest, src, count);
}
EXPORT_SYMBOL(sized_strscpy);

void make_world_runny(u8 val)
{
	(void)val;
}
EXPORT_SYMBOL(make_world_runny);

int register_nexthop_notifier(struct net *net, struct notifier_block *nb,
			      struct netlink_ext_ack *extack)
{
	(void)net;
	(void)extack;
	return blocking_notifier_chain_register(&ros_nexthop_notifier_chain, nb);
}
EXPORT_SYMBOL(register_nexthop_notifier);

int unregister_nexthop_notifier(struct net *net, struct notifier_block *nb)
{
	(void)net;
	return blocking_notifier_chain_unregister(&ros_nexthop_notifier_chain, nb);
}
EXPORT_SYMBOL(unregister_nexthop_notifier);

const void *udp_tunnel_nic_ops;
EXPORT_SYMBOL_GPL(udp_tunnel_nic_ops);

/* flash-uefi supplies the soft settings API. RAMBoot has neither a
 * RouterBOOT hard settings region nor a writable BIOS image.
 */
u32 hw_options;
EXPORT_SYMBOL(hw_options);

u32 get_hard_ptr(void)
{
	return 0;
}
EXPORT_SYMBOL(get_hard_ptr);

u32 get_hard_size(void)
{
	return 0;
}
EXPORT_SYMBOL(get_hard_size);

u32 get_bios_ptr(void)
{
	return 0;
}
EXPORT_SYMBOL(get_bios_ptr);

u32 get_bios_size(void)
{
	return 0;
}
EXPORT_SYMBOL(get_bios_size);

void get_bios_extra_info(u32 *region)
{
	region[0] = 0;
	region[1] = 0;
}
EXPORT_SYMBOL(get_bios_extra_info);
