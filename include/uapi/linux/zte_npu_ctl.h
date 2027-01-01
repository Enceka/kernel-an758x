/* SPDX-License-Identifier: GPL-2.0-only WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_ZTE_NPU_CTL_H
#define _UAPI_LINUX_ZTE_NPU_CTL_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define ZTE_NPU_CTL_VERSION		2U
#define ZTE_NPU_CTL_MAX_CLIENTS		32U
#define ZTE_NPU_CTL_MAX_FLOWS_BATCH	4096U
#define ZTE_NPU_QOS_MAX_SHAPERS		64U
#define ZTE_NPU_QOS_MAX_SCHEDS		8U
#define ZTE_NPU_WAN_MAX_PORTS		8U

struct zte_npu_client_entry {
	__u8  mac[6];
	__u8  slot;
	__u8  programmed;
	__s32 error;
	__u32 burst_bytes;
	__u64 upload_bps;
	__u64 download_bps;
};

struct zte_npu_clients_resp {
	__u32 version;
	__u32 count;
	__u32 capacity;
	__u32 experimental_enabled;
	struct zte_npu_client_entry entries[ZTE_NPU_CTL_MAX_CLIENTS];
};

struct zte_npu_client_req {
	__u8  mac[6];
	__u16 reserved;
	__u32 burst_bytes;
	__u32 reserved2;
	__u64 upload_bps;
	__u64 download_bps;
};

#define ZTE_NPU_FLOW_F_UPSTREAM		(1U << 0)
#define ZTE_NPU_FLOW_F_LAN_ROUTED	(1U << 1)
#define ZTE_NPU_FLOW_F_IN_DDR		(1U << 2)
#define ZTE_NPU_FLOW_F_HAS_STAT		(1U << 3)
#define ZTE_NPU_FLOW_F_POLICE_SET	(1U << 4)

struct zte_npu_flow_record {
	__u8  key[16];
	__u32 flags;
	__u16 queue;
	__u16 meter_bucket;
	__u64 packets;
	__u64 bytes;
};

struct zte_npu_flows_req {
	__u32 version;
	__u32 max_records;
	__u32 count;
	__u32 total_zcam;
	__u32 total_ddr;
	__u32 reserved;
	__u64 records_ptr;
};

/* QoS & offload feature status/control (0x04 / 0x05) */
#define ZTE_NPU_QOS_F_SQM_ENABLED	(1U << 0)
#define ZTE_NPU_QOS_F_POLICE_ENABLED	(1U << 1)
#define ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED	(1U << 2)
#define ZTE_NPU_QOS_F_NAT66_ENABLED	(1U << 3)
#define ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED (1U << 4)
#define ZTE_NPU_QOS_F_QUEUE_SPLIT	(1U << 5)
#define ZTE_NPU_QOS_F_ALL_MASK		(ZTE_NPU_QOS_F_SQM_ENABLED | \
					 ZTE_NPU_QOS_F_POLICE_ENABLED | \
					 ZTE_NPU_QOS_F_MAC_LIMIT_ENABLED | \
					 ZTE_NPU_QOS_F_NAT66_ENABLED | \
					 ZTE_NPU_QOS_F_4IN6_PPPOE_ENABLED | \
					 ZTE_NPU_QOS_F_QUEUE_SPLIT)

struct zte_npu_qos_shaper_entry {
	char  ifname[16];
	__u8  port;
	__u8  queue;		/* 0..7, or 8 for aggregate port */
	__u8  applied;
	__u8  uncertain;
	__u8  bdp_red;
	__u8  reserved[3];
	__u32 rate_kbps;
	__u32 nominal_kbps;
	__u32 fill_time;
	__u32 fill;
	__u32 cap_raw;
	__u64 owner;
	__u64 clock_hz;
};

struct zte_npu_qos_sched_entry {
	char  ifname[16];
	__u8  port;
	__u8  strict_queue;	/* 0..7, or 8 for all-DWRR */
	__u8  applied;
	__u8  uncertain;
	__u32 reserved;
	__u64 owner;
	__u32 weights[8];
};

struct zte_npu_qos_status {
	__u32 version;
	__u32 flags;
	__u32 seddr_mb;
	__u32 plcr_buckets;
	__u32 shaper_count;
	__u32 sched_count;
	struct zte_npu_qos_shaper_entry shapers[ZTE_NPU_QOS_MAX_SHAPERS];
	struct zte_npu_qos_sched_entry  scheds[ZTE_NPU_QOS_MAX_SCHEDS];
};

#define ZTE_NPU_QOS_OP_SET_SHAPER	1U
#define ZTE_NPU_QOS_OP_CLEAR_SHAPER	2U
#define ZTE_NPU_QOS_OP_SET_SCHED	3U
#define ZTE_NPU_QOS_OP_CLEAR_SCHED	4U
#define ZTE_NPU_QOS_OP_SET_FLAGS	5U

struct zte_npu_qos_op_req {
	__u32 version;
	__u32 op;
	char  ifname[16];
	__u8  queue;
	__u8  strict_queue;
	__u16 reserved;
	__u32 rate_kbps;
	__u32 cap_raw;
	__u32 flags_mask;
	__u32 flags_val;
	__u32 reserved2;
	__u32 weights[8];
};

/* WAN port topology sync & query (0x06) */
#define ZTE_NPU_WAN_OP_GET		0U
#define ZTE_NPU_WAN_OP_SYNC		1U
#define ZTE_NPU_WAN_OP_SET_ONE		2U

struct zte_npu_wan_ports_req {
	__u32 version;
	__u32 op;
	__u32 count;
	__u32 active_count;
	__u32 wan_enable;	/* used by SET_ONE */
	__u32 has_pon_port;
	char  ifnames[ZTE_NPU_WAN_MAX_PORTS][16];
	char  active_ifnames[ZTE_NPU_WAN_MAX_PORTS][16];
};

#define ZTE_NPU_CTL_IOC_MAGIC		'N'
#define ZTE_NPU_CTL_IOC_GET_CLIENTS	_IOR(ZTE_NPU_CTL_IOC_MAGIC, 0x01, struct zte_npu_clients_resp)
#define ZTE_NPU_CTL_IOC_SET_CLIENT	_IOW(ZTE_NPU_CTL_IOC_MAGIC, 0x02, struct zte_npu_client_req)
#define ZTE_NPU_CTL_IOC_DUMP_FLOWS	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x03, struct zte_npu_flows_req)
#define ZTE_NPU_CTL_IOC_GET_QOS_STATUS	_IOR(ZTE_NPU_CTL_IOC_MAGIC, 0x04, struct zte_npu_qos_status)
#define ZTE_NPU_CTL_IOC_QOS_OP		_IOW(ZTE_NPU_CTL_IOC_MAGIC, 0x05, struct zte_npu_qos_op_req)
#define ZTE_NPU_CTL_IOC_SYNC_WAN_PORTS	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x06, struct zte_npu_wan_ports_req)

/* FTTR + Mesh <1ms cross-medium roaming hardware FDB/ZCAM flush (0x0b) */
#define ZTE_NPU_MESH_ROAM_F_ALL_BACKHAUL	(1U << 0)

struct zte_npu_mesh_roam_req {
	__u8  sta_mac[6];
	__u16 vid;
	__u32 new_ifindex;
	__u32 flags;
	__u32 flushed_fdb;
	__u32 flushed_flows;
};

#define ZTE_NPU_CTL_IOC_MESH_ROAM	_IOWR(ZTE_NPU_CTL_IOC_MAGIC, 0x0b, struct zte_npu_mesh_roam_req)

#endif /* _UAPI_LINUX_ZTE_NPU_CTL_H */
