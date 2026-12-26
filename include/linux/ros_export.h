/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_ROS_EXPORT_H
#define _LINUX_ROS_EXPORT_H

#include <linux/export.h>

/* RouterOS jiffies, ticker and switch import these APIs without MODULE_LICENSE. */
#ifdef CONFIG_ROUTEROS_725_ABI
#define EXPORT_SYMBOL_ROS(sym) EXPORT_SYMBOL(sym)
#else
#define EXPORT_SYMBOL_ROS(sym) EXPORT_SYMBOL_GPL(sym)
#endif

#endif
