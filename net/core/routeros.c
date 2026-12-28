// SPDX-License-Identifier: GPL-2.0-only
/* RouterOS 7.25 control sockets for the RAMBoot network namespace. */
#include <linux/compat.h>
#include <linux/etherdevice.h>
#include <linux/if_arp.h>
#include <linux/miscdevice.h>
#include <linux/of_net.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/addrconf.h>
#include <net/net_namespace.h>
#include <net/netdev_lock.h>

#define NETLINK_PACKET_HOOK 27
#define NETLINK_ADDRLIST 29
#define NETLINK_SWITCH 31

struct ros_list {
	int ifindex;
	u32 bits[8];
};

struct ros_ipv6 {
	int ifindex;
	int disable;
};

#define ROS_IPV6_DISABLE _IOW('x', 1, struct ros_ipv6)
#define ROS_LIST_SET     _IOW('x', 2, struct ros_list)
#define ROS_LIST_GET     _IOR('x', 3, struct ros_list)

static long ros_util_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	void __user *user = (void __user *)arg;
	struct net_device *dev;
	struct ros_list list;
	struct ros_ipv6 ipv6;
	int index, ret = 0;

	if (!net_eq(current->nsproxy->net_ns, &init_net) || !capable(CAP_NET_ADMIN))
		return -EPERM;

	switch (cmd) {
	case ROS_IPV6_DISABLE:
		if (copy_from_user(&ipv6, user, sizeof(ipv6)))
			return -EFAULT;
		index = ipv6.ifindex;
		break;
	case ROS_LIST_SET:
	case ROS_LIST_GET:
		if (copy_from_user(&list, user, sizeof(list)))
			return -EFAULT;
		index = list.ifindex;
		break;
	default:
		return -ENOTTY;
	}

	rtnl_net_lock(&init_net);
	dev = __dev_get_by_index(&init_net, index);
	if (!dev)
		ret = -ENODEV;
	else if (cmd == ROS_IPV6_DISABLE)
		ret = ros_disable_ipv6(dev, ipv6.disable);
	else if (cmd == ROS_LIST_SET)
		memcpy(dev->ros_list_bitmap, list.bits, sizeof(list.bits));
	else
		memcpy(list.bits, dev->ros_list_bitmap, sizeof(list.bits));
	rtnl_net_unlock(&init_net);

	if (!ret && cmd == ROS_LIST_GET && copy_to_user(user, &list, sizeof(list)))
		return -EFAULT;
	return ret;
}

static const struct file_operations ros_util_fops = {
	.unlocked_ioctl = ros_util_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static struct miscdevice ros_util = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "util",
	.fops = &ros_util_fops,
};

static bool fp_allowed[26];

static ssize_t fp_allowed_show(struct kobject *kobj, struct kobj_attribute *attr,
			       char *buf)
{
	int i, len = 0;

	for (i = 0; i < ARRAY_SIZE(fp_allowed); i++)
		len += sysfs_emit_at(buf, len, "%u: %u 0\n", i, READ_ONCE(fp_allowed[i]));
	return len;
}

static ssize_t fp_allowed_store(struct kobject *kobj, struct kobj_attribute *attr,
				const char *buf, size_t count)
{
	unsigned int index, enable;

	if (sscanf(buf, "%u %u", &index, &enable) != 2 || index >= ARRAY_SIZE(fp_allowed))
		return -EINVAL;
	WRITE_ONCE(fp_allowed[index], !!enable);
	return count;
}

static struct kobj_attribute fp_allowed_attr = __ATTR_RW(fp_allowed);

/* Record the requested policy, while all packets use the Linux stack. */
static ssize_t fp_status(struct kobject *kobj, struct kobj_attribute *attr, char *buf)
{
	if (strends(attr->attr.name, "_counter"))
		return sysfs_emit(buf, "0 0\n");
	return sysfs_emit(buf, "0\n");
}

#define FP_STATUS(name) &((struct kobj_attribute)__ATTR(name, 0444, fp_status, NULL)).attr
static struct attribute *ros_attrs[] = {
	&fp_allowed_attr.attr,
	FP_STATUS(fp_ipv4_active),
	FP_STATUS(fp_ipv4_counter),
	FP_STATUS(fp_ipv4_ct_active),
	FP_STATUS(fp_ipv4_ct_counter),
	FP_STATUS(fp_ipv6_active),
	FP_STATUS(fp_ipv6_counter),
	FP_STATUS(fp_ipv6_ct_active),
	FP_STATUS(fp_ipv6_ct_counter),
	FP_STATUS(fp_bridge_active),
	FP_STATUS(fp_bridge_counter),
	FP_STATUS(fp_openflow_counter),
	NULL,
};

static const struct attribute_group ros_group = {
	.attrs = ros_attrs,
};

/* UBI-backed cells may appear after the FE and DSA user ports. Only
 * replace a temporary address, before the driver's first successful open.
 */
static void ros_set_port_mac(struct net_device *dev)
{
	struct device_node *np = dev->dev.of_node;
	struct sockaddr_storage addr = { .ss_family = ARPHRD_ETHER };

	if (netif_running(dev) || dev->type != ARPHRD_ETHER ||
	    dev->addr_assign_type != NET_ADDR_RANDOM || !np)
		return;
	if (!of_device_is_compatible(np, "airoha,eth-mac") &&
	    !of_property_present(np, "ros-name"))
		return;
	if (of_property_match_string(np, "nvmem-cell-names", "mac-address") >= 0 &&
	    !of_get_mac_address(np, addr.__data) && !netif_set_mac_address(dev, &addr, NULL)) {
		ether_addr_copy(dev->perm_addr, dev->dev_addr);
		dev->addr_assign_type = NET_ADDR_PERM;
	}
}

/* UBI attaches at late_initcall. RouterOS snapshots port addresses before
 * bringing the interfaces up, so resolve temporary addresses before init.
 */
static int __init ros_init_port_macs(void)
{
	struct net_device *dev;

	rtnl_lock();
	for_each_netdev(&init_net, dev) {
		if (dev->addr_assign_type != NET_ADDR_RANDOM)
			continue;
		netdev_lock_ops(dev);
		ros_set_port_mac(dev);
		netdev_unlock_ops(dev);
	}
	rtnl_unlock();
	return 0;
}
late_initcall_sync(ros_init_port_macs);

static int ros_retry_port_mac(struct notifier_block *nb, unsigned long event, void *ptr)
{
	if (event == NETDEV_PRE_UP)
		ros_set_port_mac(netdev_notifier_info_to_dev(ptr));

	return NOTIFY_DONE;
}

static struct notifier_block ros_mac_notifier = {
	.notifier_call = ros_retry_port_mac,
};

static int __init ros_net_init(void)
{
	static const int protocols[] = {
		NETLINK_NFLOG, NETLINK_PACKET_HOOK, NETLINK_ADDRLIST, NETLINK_SWITCH,
	};
	struct sock *sockets[ARRAY_SIZE(protocols)];
	int i, err = -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(protocols); i++) {
		sockets[i] = netlink_kernel_create(&init_net, protocols[i], NULL);
		if (!sockets[i])
			goto release;
	}
	err = misc_register(&ros_util);
	if (err)
		goto release;
	err = sysfs_create_group(kernel_kobj, &ros_group);
	if (!err) {
		err = register_netdevice_notifier(&ros_mac_notifier);
		if (!err)
			return 0;
		sysfs_remove_group(kernel_kobj, &ros_group);
	}
	misc_deregister(&ros_util);
release:
	while (i--)
		netlink_kernel_release(sockets[i]);
	return err;
}
late_initcall(ros_net_init);
