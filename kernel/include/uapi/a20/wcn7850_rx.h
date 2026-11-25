/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */
/* Wire subset from Linux ath12k/wifi7/hal_rx_desc.h, commit
 * ced9abcc73b9034433e443fe44080637962339bb. Members are little endian. */
#ifndef A20_UAPI_WCN7850_RX_H
#define A20_UAPI_WCN7850_RX_H
#include "wcn7850.h"
struct wcn_rx_msdu_end_qcn9274 {
	a20_wcn_u16 info0;
	a20_wcn_u16 phy_ppdu_id;
	a20_wcn_u16 ip_hdr_cksum;
	a20_wcn_u16 info1;
	a20_wcn_u16 info2;
	a20_wcn_u16 cumulative_l3_checksum;
	a20_wcn_u32 rule_indication0;
	a20_wcn_u32 ipv6_options_crc;
	a20_wcn_u16 info3;
	a20_wcn_u16 l3_type;
	a20_wcn_u32 rule_indication1;
	a20_wcn_u32 tcp_seq_num;
	a20_wcn_u32 tcp_ack_num;
	a20_wcn_u16 info4;
	a20_wcn_u16 window_size;
	a20_wcn_u16 sa_sw_peer_id;
	a20_wcn_u16 info5;
	a20_wcn_u16 sa_idx;
	a20_wcn_u16 da_idx_or_sw_peer_id;
	a20_wcn_u32 info6;
	a20_wcn_u32 fse_metadata;
	a20_wcn_u16 cce_metadata;
	a20_wcn_u16 tcp_udp_cksum;
	a20_wcn_u16 info7;
	a20_wcn_u16 cumulative_ip_length;
	a20_wcn_u32 info8;
	a20_wcn_u32 info9;
	a20_wcn_u32 info10;
	a20_wcn_u32 info11;
	a20_wcn_u16 vlan_ctag_ci;
	a20_wcn_u16 vlan_stag_ci;
	a20_wcn_u32 peer_meta_data;
	a20_wcn_u32 info12;
	a20_wcn_u32 flow_id_toeplitz;
	a20_wcn_u32 ppdu_start_timestamp_63_32;
	a20_wcn_u32 phy_meta_data;
	a20_wcn_u32 ppdu_start_timestamp_31_0;
	a20_wcn_u32 toeplitz_hash_2_or_4;
	a20_wcn_u16 res0;
	a20_wcn_u16 sa_15_0;
	a20_wcn_u32 sa_47_16;
	a20_wcn_u32 info13;
	a20_wcn_u32 info14;
} __attribute__((packed));

struct wcn_rx_mpdu_start_qcn9274 {
	a20_wcn_u32 info0;
	a20_wcn_u32 reo_queue_desc_lo;
	a20_wcn_u32 info1;
	a20_wcn_u32 pn[4];
	a20_wcn_u32 info2;
	a20_wcn_u32 peer_meta_data;
	a20_wcn_u16 info3;
	a20_wcn_u16 phy_ppdu_id;
	a20_wcn_u16 ast_index;
	a20_wcn_u16 sw_peer_id;
	a20_wcn_u32 info4;
	a20_wcn_u32 info5;
	a20_wcn_u32 info6;
	a20_wcn_u16 frame_ctrl;
	a20_wcn_u16 duration;
	a20_wcn_u8 addr1[6];
	a20_wcn_u8 addr2[6];
	a20_wcn_u8 addr3[6];
	a20_wcn_u16 seq_ctrl;
	a20_wcn_u8 addr4[6];
	a20_wcn_u16 qos_ctrl;
	a20_wcn_u32 ht_ctrl;
	a20_wcn_u32 info7;
	a20_wcn_u8 multi_link_addr1[6];
	a20_wcn_u8 multi_link_addr2[6];
	a20_wcn_u32 info8;
	a20_wcn_u32 res0;
	a20_wcn_u32 res1;
} __attribute__((packed));

struct wcn_rx_pkt_hdr_tlv {
	__UINT64_TYPE__ tag;
	__UINT64_TYPE__ phy_ppdu_id;
	a20_wcn_u8 rx_pkt_hdr[112];
};

struct wcn_hal_rx_desc_wcn7850 {
	__UINT64_TYPE__ msdu_end_tag;
	struct wcn_rx_msdu_end_qcn9274 msdu_end;
	a20_wcn_u8 rx_padding0[8];
	__UINT64_TYPE__ mpdu_start_tag;
	struct wcn_rx_mpdu_start_qcn9274 mpdu_start;
	struct wcn_rx_pkt_hdr_tlv	 pkt_hdr_tlv;
	a20_wcn_u8 msdu_payload[];
};

#endif
