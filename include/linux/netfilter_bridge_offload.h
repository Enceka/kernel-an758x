/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_NETFILTER_BRIDGE_OFFLOAD_H
#define _LINUX_NETFILTER_BRIDGE_OFFLOAD_H

#include <linux/notifier.h>

#if IS_ENABLED(CONFIG_NETFILTER) && IS_ENABLED(CONFIG_BRIDGE)
/* Built-in consumers only. Callbacks run under nf_hook_mutex. */
void nf_bridge_offload_register(struct notifier_block *nb);
void nf_bridge_offload_unregister(struct notifier_block *nb);
#else
static inline void nf_bridge_offload_register(struct notifier_block *nb) {}
static inline void nf_bridge_offload_unregister(struct notifier_block *nb) {}
#endif
#endif
