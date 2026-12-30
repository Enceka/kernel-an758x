/* SPDX-License-Identifier: GPL-2.0-only */
/* nova/bin/net loads and unloads a conntrack/NAT pair per service. */
#include <linux/module.h>
#include "service.h"

static struct ros_service service = {
	.id = ROS_SERVICE,
#ifdef ROS_NAT
	.nat = true,
#endif
	.sip_timeout = 3600,
	.sip_direct_media = 1,
};

module_param_array_named(ports, service.ports, ushort, &service.count, 0400);
#ifdef ROS_SIP_PARAMS
module_param_named(sip_timeout, service.sip_timeout, uint, 0400);
module_param_named(sip_direct_media, service.sip_direct_media, int, 0400);
#endif

static int __init control_init(void)
{
	return ros_service_start(&service);
}

static void __exit control_exit(void)
{
	ros_service_stop(&service);
}

module_init(control_init);
module_exit(control_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("RouterOS service-port control for " KBUILD_MODNAME);
