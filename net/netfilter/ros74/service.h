/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _ROS74_SERVICE_H
#define _ROS74_SERVICE_H
#include <linux/types.h>

struct nf_conn;
struct nf_conntrack_helper *ros_service_find(struct nf_conn *ct);

enum ros_service_id {
	ROS_FTP, ROS_TFTP, ROS_IRC, ROS_H323, ROS_SIP, ROS_PPTP,
	ROS_SERVICE_COUNT,
};

struct ros_service {
	enum ros_service_id id;
	bool nat;
	unsigned short ports[8];
	unsigned int count;
	unsigned int sip_timeout;
	int sip_direct_media;
};

int ros_service_start(struct ros_service *service);
void ros_service_stop(struct ros_service *service);
void ros_sip_configure(unsigned int timeout, int direct_media);
#endif
