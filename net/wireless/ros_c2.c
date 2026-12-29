// SPDX-License-Identifier: GPL-2.0-only
/* Local RouterOS CAPsMANv2 Ethernet ports over cfg80211 AP interfaces. */
#include <linux/etherdevice.h>
#include <linux/rtnetlink.h>
#include <linux/xarray.h>
#include <net/genetlink.h>

#include "nl80211.h"

enum {
	C2_NEW_CHANNEL = 0,
	C2_DEL_CHANNEL = 1,
	C2_NEW_WLAN = 3,
	C2_DEL_WLAN = 4,
};

enum {
	C2_ID = 1,
	C2_MODE = 2,
	C2_RADIO = 13,
	C2_WLAN = 14,
	C2_MAC = 15,
	C2_NAME = 16,
	C2_MAX = 20,
};

#define C2_MODE_NETDEV 1

struct c2_channel {
	struct list_head ports;
};

struct c2_port {
	struct list_head list;
	struct net_device *dev;
	struct net_device __rcu *ap;
	u8 radio;
	u8 wlan;
};

/* The legacy family is visible only in init_net. RTNL serializes channel
 * and port changes. The lower/upper link pins both ends during forwarding.
 */
static DEFINE_XARRAY_ALLOC1(c2_channels);
static struct genl_family c2_family;

static struct c2_port *c2_lookup(struct c2_channel *channel, u8 radio, u8 wlan)
{
	struct c2_port *port;

	list_for_each_entry(port, &channel->ports, list)
		if (port->radio == radio && port->wlan == wlan)
			return port;
	return NULL;
}

static netdev_tx_t c2_xmit(struct sk_buff *skb, struct net_device *dev)
{
	struct c2_port *port = netdev_priv(dev);
	unsigned int len = skb->len;
	struct net_device *ap;
	int ret;

	rcu_read_lock();
	ap = rcu_dereference(port->ap);
	if (unlikely(!ap || !netif_running(ap) || !netif_device_present(ap))) {
		dev_kfree_skb_any(skb);
		ret = NET_XMIT_DROP;
	} else {
		skb->dev = ap;
		ret = dev_queue_xmit(skb);
	}
	rcu_read_unlock();

	if (net_xmit_eval(ret))
		dev_core_stats_tx_dropped_inc(dev);
	else
		dev_sw_netstats_tx_add(dev, 1, len);
	return NETDEV_TX_OK;
}

static rx_handler_result_t c2_receive(struct sk_buff **pskb)
{
	struct sk_buff *skb = *pskb;
	struct net_device *dev = rcu_dereference(skb->dev->rx_handler_data);

	/* Keep authentication frames on the AP's control port. */
	if (skb->protocol == htons(ETH_P_PAE))
		return RX_HANDLER_PASS;
	if (!netif_running(dev)) {
		dev_core_stats_rx_dropped_inc(dev);
		kfree_skb(skb);
		return RX_HANDLER_CONSUMED;
	}
	skb = skb_share_check(skb, GFP_ATOMIC);
	if (!skb) {
		dev_core_stats_rx_dropped_inc(dev);
		return RX_HANDLER_CONSUMED;
	}
	*pskb = skb;
	skb->dev = dev;
	if (skb->pkt_type == PACKET_OTHERHOST &&
	    ether_addr_equal(eth_hdr(skb)->h_dest, dev->dev_addr))
		skb->pkt_type = PACKET_HOST;
	dev_sw_netstats_rx_add(dev, skb->len + ETH_HLEN);
	return RX_HANDLER_ANOTHER;
}

static void c2_detach(struct c2_port *port)
{
	struct net_device *ap = rtnl_dereference(port->ap);

	if (!ap)
		return;
	netif_carrier_off(port->dev);
	RCU_INIT_POINTER(port->ap, NULL);
	/* rx_handler_unregister also waits for outstanding TX readers. */
	netdev_rx_handler_unregister(ap);
	netdev_upper_dev_unlink(ap, port->dev);
}

bool c2_ap_bound(struct net_device *ap)
{
	return rtnl_dereference(ap->rx_handler) == c2_receive;
}

void c2_ap_down(struct net_device *ap)
{
	struct net_device *dev;

	if (!c2_ap_bound(ap))
		return;
	dev = rtnl_dereference(ap->rx_handler_data);
	c2_detach(netdev_priv(dev));
}

static void c2_remove_port(struct c2_port *port)
{
	c2_detach(port);
	list_del(&port->list);
	unregister_netdevice(port->dev);
}

/* Keep the c2 port as the flowtable ingress device. The PPE follows
 * its AP link separately to resolve the current station and WDMA queue.
 */
static int c2_fill_forward_path(struct net_device_path_ctx *ctx,
				struct net_device_path *path)
{
	const struct net_device *dev = ctx->dev;
	struct c2_port *port = netdev_priv(dev);
	struct net_device *ap = rcu_dereference(port->ap);

	if (!ap || !netif_running(ap) || !ap->netdev_ops->ndo_fill_forward_path)
		return -ENODEV;
	if (ctx->ieee80211) {
		path->type = DEV_PATH_IEEE80211;
		path->dev = dev;
		ctx->dev = NULL;
		return 0;
	}

	ctx->dev = ap;
	return ap->netdev_ops->ndo_fill_forward_path(ctx, path);
}

static const struct net_device_ops c2_ops = {
	.ndo_fill_forward_path = c2_fill_forward_path,
	.ndo_start_xmit = c2_xmit,
	.ndo_set_mac_address = eth_mac_addr,
	.ndo_validate_addr = eth_validate_addr,
};

static void c2_setup(struct net_device *dev)
{
	ether_setup(dev);
	dev->netdev_ops = &c2_ops;
	dev->priv_flags |= IFF_NO_QUEUE;
	dev->pcpu_stat_type = NETDEV_PCPU_STAT_TSTATS;
	dev->needs_free_netdev = true;
	dev->netns_immutable = true;
	dev->max_mtu = 1560;
	dev->ros_l2mtu = dev->max_mtu;
	netif_carrier_off(dev);
}

static int c2_reply(struct genl_info *info, u32 id, struct c2_port *port)
{
	struct sk_buff *msg;
	void *hdr;

	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put_reply(msg, info, &c2_family, 0, info->genlhdr->cmd);
	if (!hdr || nla_put_u32(msg, C2_ID, id))
		goto fail;
	if (port) {
		if (nla_put_u8(msg, C2_RADIO, port->radio) ||
		    nla_put_u8(msg, C2_WLAN, port->wlan) ||
		    nla_put(msg, C2_MAC, ETH_ALEN, port->dev->dev_addr) ||
		    nla_put_string(msg, C2_NAME, port->dev->name))
			goto fail;
	} else if (nla_put_u32(msg, C2_MODE, C2_MODE_NETDEV)) {
		goto fail;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
fail:
	nlmsg_free(msg);
	return -EMSGSIZE;
}

static int c2_new_channel(struct genl_info *info)
{
	struct c2_channel *channel;
	u32 id;
	int err;

	if (!info->attrs[C2_MODE])
		return -EINVAL;
	if (nla_get_u32(info->attrs[C2_MODE]) != C2_MODE_NETDEV)
		return -EOPNOTSUPP;
	channel = kzalloc_obj(*channel);
	if (!channel)
		return -ENOMEM;
	INIT_LIST_HEAD(&channel->ports);
	err = xa_alloc(&c2_channels, &id, channel, xa_limit_32b, GFP_KERNEL);
	if (!err) {
		err = c2_reply(info, id, NULL);
		if (!err)
			return 0;
		xa_erase(&c2_channels, id);
	}
	kfree(channel);
	return err;
}

static void c2_del_channel(u32 id, struct c2_channel *channel)
{
	struct c2_port *port, *next;

	xa_erase(&c2_channels, id);
	list_for_each_entry_safe(port, next, &channel->ports, list)
		c2_remove_port(port);
	kfree(channel);
}

static int c2_request(struct genl_info *info)
{
	struct nlattr **attrs = info->attrs;
	u8 cmd = info->genlhdr->cmd;
	struct c2_channel *channel;
	struct net_device *dev;
	struct c2_port *port;
	u8 radio, wlan;
	u32 id;
	int err;

	if (cmd == C2_NEW_CHANNEL)
		return c2_new_channel(info);
	if (!attrs[C2_ID])
		return -EINVAL;
	id = nla_get_u32(attrs[C2_ID]);
	channel = xa_load(&c2_channels, id);
	if (!channel)
		return -ENOENT;
	if (cmd == C2_DEL_CHANNEL) {
		c2_del_channel(id, channel);
		return 0;
	}
	if (!attrs[C2_RADIO] || !attrs[C2_WLAN])
		return -EINVAL;
	radio = nla_get_u8(attrs[C2_RADIO]);
	wlan = nla_get_u8(attrs[C2_WLAN]);
	port = c2_lookup(channel, radio, wlan);
	if (cmd == C2_DEL_WLAN) {
		if (!port)
			return -ENOENT;
		c2_remove_port(port);
		return 0;
	}
	if (port)
		return -EEXIST;
	if (!attrs[C2_MAC] || !is_valid_ether_addr(nla_data(attrs[C2_MAC])))
		return -EINVAL;

	dev = alloc_netdev(sizeof(*port), "wifi_cap%d", NET_NAME_ENUM, c2_setup);
	if (!dev)
		return -ENOMEM;
	eth_hw_addr_set(dev, nla_data(attrs[C2_MAC]));
	port = netdev_priv(dev);
	port->dev = dev;
	port->radio = radio;
	port->wlan = wlan;
	err = register_netdevice(dev);
	if (err) {
		free_netdev(dev);
		return err;
	}
	list_add(&port->list, &channel->ports);
	err = c2_reply(info, id, port);
	if (err)
		c2_remove_port(port);
	return err;
}

static int c2_doit(struct sk_buff *skb, struct genl_info *info)
{
	int err;

	rtnl_lock();
	err = c2_request(info);
	rtnl_unlock();
	return err;
}

static const struct nla_policy c2_policy[C2_MAX + 1] = {
	[C2_ID] = { .type = NLA_U32 },
	[C2_MODE] = { .type = NLA_U32 },
	[C2_RADIO] = { .type = NLA_U8 },
	[C2_WLAN] = { .type = NLA_U8 },
	[C2_MAC] = NLA_POLICY_ETH_ADDR,
};

static const struct genl_small_ops c2_commands[] = {
	{ .cmd = C2_NEW_CHANNEL, .flags = GENL_ADMIN_PERM, .doit = c2_doit },
	{ .cmd = C2_DEL_CHANNEL, .flags = GENL_ADMIN_PERM, .doit = c2_doit },
	{ .cmd = C2_NEW_WLAN, .flags = GENL_ADMIN_PERM, .doit = c2_doit },
	{ .cmd = C2_DEL_WLAN, .flags = GENL_ADMIN_PERM, .doit = c2_doit },
};

static const struct genl_multicast_group c2_groups[] = {
	{ .name = "keepalive" },
};

static struct genl_family c2_family __ro_after_init = {
	.name = "CAPsMANv2",
	.version = 1,
	.module = THIS_MODULE,
	.maxattr = C2_MAX,
	.policy = c2_policy,
	.small_ops = c2_commands,
	.n_small_ops = ARRAY_SIZE(c2_commands),
	.mcgrps = c2_groups,
	.n_mcgrps = ARRAY_SIZE(c2_groups),
};

int __init c2_init(void)
{
	return genl_register_family(&c2_family);
}

void c2_exit(void)
{
	struct c2_channel *channel;
	unsigned long id;

	genl_unregister_family(&c2_family);
	rtnl_lock();
	xa_for_each(&c2_channels, id, channel)
		c2_del_channel(id, channel);
	rtnl_unlock();
	xa_destroy(&c2_channels);
}

static const struct nla_policy c2_bind_policy[] = {
	[1] = { .type = NLA_U32 },
	[2] = { .type = NLA_U8 },
	[3] = { .type = NLA_U8 },
	[4] = { .type = NLA_U8 },
};

int c2_bind(struct wireless_dev *wdev, struct nlattr *data,
	    struct netlink_ext_ack *extack)
{
	struct nlattr *attrs[ARRAY_SIZE(c2_bind_policy)];
	struct c2_channel *channel;
	struct net_device *ap;
	struct c2_port *port;
	int err;

	ASSERT_RTNL();
	if (!wdev || !wdev->netdev || !data)
		return -EINVAL;
	ap = wdev->netdev;
	if (wdev->iftype != NL80211_IFTYPE_AP || !net_eq(dev_net(ap), &init_net))
		return -EOPNOTSUPP;
	if (!netif_running(ap))
		return -ENETDOWN;
	err = nla_parse_nested(attrs, ARRAY_SIZE(attrs) - 1, data,
			       c2_bind_policy, extack);
	if (err)
		return err;
	if (!attrs[1] || !attrs[2] || !attrs[3] || !nla_get_u32(attrs[1]))
		return -EINVAL;
	channel = xa_load(&c2_channels, nla_get_u32(attrs[1]));
	if (!channel)
		return -ENOENT;
	port = c2_lookup(channel, nla_get_u8(attrs[2]), nla_get_u8(attrs[3]));
	if (!port)
		return -ENOENT;
	if (rtnl_dereference(port->ap) == ap)
		return 0;
	if (rcu_access_pointer(port->ap) || netdev_is_rx_handler_busy(ap))
		return -EBUSY;
	err = netdev_upper_dev_link(ap, port->dev, extack);
	if (err)
		return err;
	err = netdev_rx_handler_register(ap, c2_receive, port->dev);
	if (err) {
		netdev_upper_dev_unlink(ap, port->dev);
		return err;
	}
	rcu_assign_pointer(port->ap, ap);
	netif_carrier_on(port->dev);
	return 0;
}
