/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_NETFILTER_BRIDGE_OFFLOAD_H
#define _LINUX_NETFILTER_BRIDGE_OFFLOAD_H

#include <linux/notifier.h>
#include <linux/if_bridge.h>
#include <linux/module.h>

/* RouterOS supplies br_vlan_enabled in bridge2.ko even when the built-in
 * bridge VLAN helper is a stub. Query the owning module through its API.
 */
static inline bool bridge_offload_vlan_enabled(const struct net_device *br)
{
#if defined(CONFIG_ROUTEROS_725_ABI) && defined(CONFIG_MODULES)
	typeof(&br_vlan_enabled) query = symbol_get(br_vlan_enabled);
	bool enabled;

	if (!query)
		return true;
	enabled = query(br);
	symbol_put(br_vlan_enabled);
	return enabled;
#else
	return br_vlan_enabled(br);
#endif
}

#if IS_ENABLED(CONFIG_NETFILTER) && IS_ENABLED(CONFIG_BRIDGE)
/* Built-in consumers only. Callbacks run under nf_hook_mutex. */
void nf_bridge_offload_register(struct notifier_block *nb);
void nf_bridge_offload_unregister(struct notifier_block *nb);
#else
static inline void nf_bridge_offload_register(struct notifier_block *nb) {}
static inline void nf_bridge_offload_unregister(struct notifier_block *nb) {}
#endif
#endif
