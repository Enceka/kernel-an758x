/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (C) 2015-2019 Jason A. Donenfeld <Jason@zx2c4.com>. All Rights Reserved.
 */

#ifndef _WG_NETLINK_H
#define _WG_NETLINK_H

#include <uapi/linux/wireguard.h>

struct net_device;
struct wg_peer;

#ifdef CONFIG_ROUTEROS_74_COMPAT
void wg_log_event(struct net_device *dev, const struct wg_peer *peer,
		  enum wglog_level level, const char *message);
#else
static inline void wg_log_event(struct net_device *dev, const struct wg_peer *peer,
				enum wglog_level level, const char *message) {}
#endif

int wg_genetlink_init(void);
void wg_genetlink_uninit(void);

#endif /* _WG_NETLINK_H */
