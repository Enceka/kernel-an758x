/* SPDX-License-Identifier: GPL-2.0-only */
#if defined(CONFIG_ROUTEROS_74_COMPAT) && !defined(MODULE)
/* Reserve the legacy sysfs name for the service-port control module. */
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "ros_" KBUILD_MODNAME "."
#endif
