// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <net/netfilter/nf_conntrack.h>
#include <net/netfilter/nf_conntrack_helper.h>
#include "ros74/service.h"

struct service_pair {
	const char *name;
	u16 port;
	struct ros_service __rcu *ct;
	struct ros_service __rcu *nat;
};

static struct service_pair services[ROS_SERVICE_COUNT] = {
	[ROS_FTP] = { "ftp", 21 },
	[ROS_TFTP] = { "tftp", 69 },
	[ROS_IRC] = { "irc", 6667 },
	[ROS_H323] = { "Q.931", 1720 },
	[ROS_SIP] = { "sip", 5060 },
	[ROS_PPTP] = { "pptp", 1723 },
};

/* The module loader serializes loads of the same name. */
static struct ros_service __rcu **service_slot(struct ros_service *service)
{
	struct service_pair *pair = &services[service->id];

	return service->nat ? &pair->nat : &pair->ct;
}

int ros_service_start(struct ros_service *service)
{
	if ((unsigned int)service->id >= ARRAY_SIZE(services))
		return -EINVAL;
#if IS_BUILTIN(CONFIG_NF_CONNTRACK_SIP)
	if (service->id == ROS_SIP && !service->nat)
		ros_sip_configure(service->sip_timeout, service->sip_direct_media);
#endif
	rcu_assign_pointer(*service_slot(service), service);
	return 0;
}
EXPORT_SYMBOL_GPL(ros_service_start);

void ros_service_stop(struct ros_service *service)
{
	RCU_INIT_POINTER(*service_slot(service), NULL);
	synchronize_rcu();
}
EXPORT_SYMBOL_GPL(ros_service_stop);

static const char *match_service(const struct service_pair *pair, u8 proto, u16 port)
{
	struct ros_service *ct = rcu_dereference(pair->ct);
	unsigned int i;

	if (!ct || !rcu_access_pointer(pair->nat))
		return NULL;
	if (ct->id == ROS_H323) {
		if (proto == IPPROTO_UDP && port == 1719)
			return "RAS";
		return proto == IPPROTO_TCP && port == pair->port ? pair->name : NULL;
	}
	if (!ct->count)
		return port == pair->port ? pair->name : NULL;
	for (i = 0; i < ct->count; i++)
		if (ct->ports[i] == port)
			return pair->name;
	return NULL;
}

/* Called under RCU only for new, untemplated connections in RouterOS. */
struct nf_conntrack_helper *ros_service_find(struct nf_conn *ct)
{
	u8 proto = nf_ct_protonum(ct);
	u16 port = ntohs(ct->tuplehash[IP_CT_DIR_ORIGINAL].tuple.dst.u.all);
	unsigned int i;

	if (!net_eq(nf_ct_net(ct), &init_net) ||
	    (proto != IPPROTO_TCP && proto != IPPROTO_UDP))
		return NULL;
	for (i = 0; i < ARRAY_SIZE(services); i++) {
		const char *name = match_service(&services[i], proto, port);
		struct nf_conntrack_helper *helper;

		if (!name)
			continue;
		helper = __nf_conntrack_helper_find(name, nf_ct_l3num(ct), proto);
		if (helper)
			return helper;
	}
	return NULL;
}
