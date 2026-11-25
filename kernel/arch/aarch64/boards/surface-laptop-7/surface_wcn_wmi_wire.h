/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/*
 * Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 */

/* Firmware ABI subset from Linux ath12k/wmi.h, commit
 * ced9abcc73b9034433e443fe44080637962339bb. Host state is separate.
 * Every 32-bit firmware member is little endian on the wire. */
#ifndef A20_SURFACE_WCN_WMI_WIRE_H
#define A20_SURFACE_WCN_WMI_WIRE_H
#include "core/types.h"

struct wcn_ath12k_wmi_abi_version_params {
	uint32_t abi_version_0;
	uint32_t abi_version_1;
	uint32_t abi_version_ns_0;
	uint32_t abi_version_ns_1;
	uint32_t abi_version_ns_2;
	uint32_t abi_version_ns_3;
} __attribute__((packed));

struct wcn_wmi_init_cmd {
	uint32_t tlv_header;
	struct wcn_ath12k_wmi_abi_version_params host_abi_vers;
	uint32_t num_host_mem_chunks;
} __attribute__((packed));

struct wcn_ath12k_wmi_resource_config_params {
	uint32_t tlv_header;
	uint32_t num_vdevs;
	uint32_t num_peers;
	uint32_t num_offload_peers;
	uint32_t num_offload_reorder_buffs;
	uint32_t num_peer_keys;
	uint32_t num_tids;
	uint32_t ast_skid_limit;
	uint32_t tx_chain_mask;
	uint32_t rx_chain_mask;
	uint32_t rx_timeout_pri[4];
	uint32_t rx_decap_mode;
	uint32_t scan_max_pending_req;
	uint32_t bmiss_offload_max_vdev;
	uint32_t roam_offload_max_vdev;
	uint32_t roam_offload_max_ap_profiles;
	uint32_t num_mcast_groups;
	uint32_t num_mcast_table_elems;
	uint32_t mcast2ucast_mode;
	uint32_t tx_dbg_log_size;
	uint32_t num_wds_entries;
	uint32_t dma_burst_size;
	uint32_t mac_aggr_delim;
	uint32_t rx_skip_defrag_timeout_dup_detection_check;
	uint32_t vow_config;
	uint32_t gtk_offload_max_vdev;
	uint32_t num_msdu_desc;
	uint32_t max_frag_entries;
	uint32_t num_tdls_vdevs;
	uint32_t num_tdls_conn_table_entries;
	uint32_t beacon_tx_offload_max_vdev;
	uint32_t num_multicast_filter_entries;
	uint32_t num_wow_filters;
	uint32_t num_keep_alive_pattern;
	uint32_t keep_alive_pattern_size;
	uint32_t max_tdls_concurrent_sleep_sta;
	uint32_t max_tdls_concurrent_buffer_sta;
	uint32_t wmi_send_separate;
	uint32_t num_ocb_vdevs;
	uint32_t num_ocb_channels;
	uint32_t num_ocb_schedules;
	uint32_t flag1;
	uint32_t smart_ant_cap;
	uint32_t bk_minfree;
	uint32_t be_minfree;
	uint32_t vi_minfree;
	uint32_t vo_minfree;
	uint32_t alloc_frag_desc_for_data_pkt;
	uint32_t num_ns_ext_tuples_cfg;
	uint32_t bpf_instruction_size;
	uint32_t max_bssid_rx_filters;
	uint32_t use_pdev_id;
	uint32_t max_num_dbs_scan_duty_cycle;
	uint32_t max_num_group_keys;
	uint32_t peer_map_unmap_version;
	uint32_t sched_params;
	uint32_t twt_ap_pdev_count;
	uint32_t twt_ap_sta_count;
	uint32_t max_nlo_ssids;
	uint32_t num_pkt_filters;
	uint32_t num_max_sta_vdevs;
	uint32_t max_bssid_indicator;
	uint32_t ul_resp_config;
	uint32_t msdu_flow_override_config0;
	uint32_t msdu_flow_override_config1;
	uint32_t flags2;
	uint32_t host_service_flags;
	uint32_t max_rnr_neighbours;
	uint32_t ema_max_vap_cnt;
	uint32_t ema_max_profile_period;
} __attribute__((packed));

struct wcn_ath12k_wmi_ppe_threshold_params {
	uint32_t numss_m1;
	uint32_t ru_info;
	uint32_t ppet16_ppet8_ru3_ru0[8];
} __attribute__((packed));

struct wcn_wmi_service_ready_event {
	uint32_t fw_build_vers;
	struct wcn_ath12k_wmi_abi_version_params fw_abi_vers;
	uint32_t phy_capability;
	uint32_t max_frag_entry;
	uint32_t num_rf_chains;
	uint32_t ht_cap_info;
	uint32_t vht_cap_info;
	uint32_t vht_supp_mcs;
	uint32_t hw_min_tx_power;
	uint32_t hw_max_tx_power;
	uint32_t sys_cap_info;
	uint32_t min_pkt_size_enable;
	uint32_t max_bcn_ie_size;
	uint32_t num_mem_reqs;
	uint32_t max_num_scan_channels;
	uint32_t hw_bd_id;
	uint32_t hw_bd_info[5];
	uint32_t max_supported_macs;
	uint32_t wmi_fw_sub_feat_caps;
	uint32_t num_dbs_hw_modes;

	uint32_t txrx_chainmask;
	uint32_t default_dbs_hw_mode_index;
	uint32_t num_msdu_desc;
} __attribute__((packed));

struct wcn_wmi_service_ready_ext_event {
	uint32_t default_conc_scan_config_bits;
	uint32_t default_fw_config_bits;
	struct wcn_ath12k_wmi_ppe_threshold_params ppet;
	uint32_t he_cap_info;
	uint32_t mpdu_density;
	uint32_t max_bssid_rx_filters;
	uint32_t fw_build_vers_ext;
	uint32_t max_nlo_ssids;
	uint32_t max_bssid_indicator;
	uint32_t he_cap_info_ext;
} __attribute__((packed));

struct wcn_ath12k_wmi_soc_mac_phy_hw_mode_caps_params {
	uint32_t num_hw_modes;
	uint32_t num_chainmask_tables;
} __attribute__((packed));

struct wcn_ath12k_wmi_hw_mode_cap_params {
	uint32_t tlv_header;
	uint32_t hw_mode_id;
	uint32_t phy_id_map;
	uint32_t hw_mode_config_type;
} __attribute__((packed));

struct wcn_ath12k_wmi_mac_phy_caps_params {
	uint32_t hw_mode_id;
	uint32_t pdev_and_hw_link_ids;
	uint32_t phy_id;
	uint32_t supported_flags;
	uint32_t supported_bands;
	uint32_t ampdu_density;
	uint32_t max_bw_supported_2g;
	uint32_t ht_cap_info_2g;
	uint32_t vht_cap_info_2g;
	uint32_t vht_supp_mcs_2g;
	uint32_t he_cap_info_2g;
	uint32_t he_supp_mcs_2g;
	uint32_t tx_chain_mask_2g;
	uint32_t rx_chain_mask_2g;
	uint32_t max_bw_supported_5g;
	uint32_t ht_cap_info_5g;
	uint32_t vht_cap_info_5g;
	uint32_t vht_supp_mcs_5g;
	uint32_t he_cap_info_5g;
	uint32_t he_supp_mcs_5g;
	uint32_t tx_chain_mask_5g;
	uint32_t rx_chain_mask_5g;
	uint32_t he_cap_phy_info_2g[3];
	uint32_t he_cap_phy_info_5g[3];
	struct wcn_ath12k_wmi_ppe_threshold_params he_ppet2g;
	struct wcn_ath12k_wmi_ppe_threshold_params he_ppet5g;
	uint32_t chainmask_table_id;
	uint32_t lmac_id;
	uint32_t he_cap_info_2g_ext;
	uint32_t he_cap_info_5g_ext;
	uint32_t he_cap_info_internal;
	uint32_t wireless_modes;
	uint32_t low_2ghz_chan_freq;
	uint32_t high_2ghz_chan_freq;
	uint32_t low_5ghz_chan_freq;
	uint32_t high_5ghz_chan_freq;
	uint32_t nss_ratio;
} __attribute__((packed));

struct wcn_ath12k_wmi_hal_reg_caps_ext_params {
	uint32_t tlv_header;
	uint32_t phy_id;
	uint32_t eeprom_reg_domain;
	uint32_t eeprom_reg_domain_ext;
	uint32_t regcap1;
	uint32_t regcap2;
	uint32_t wireless_modes;
	uint32_t low_2ghz_chan;
	uint32_t high_2ghz_chan;
	uint32_t low_5ghz_chan;
	uint32_t high_5ghz_chan;
} __attribute__((packed));

struct wcn_ath12k_wmi_soc_hal_reg_caps_params {
	uint32_t num_phy;
} __attribute__((packed));

struct wcn_wmi_service_ready_ext2_event {
	uint32_t reg_db_version;
	uint32_t hw_min_max_tx_power_2ghz;
	uint32_t hw_min_max_tx_power_5ghz;
	uint32_t chwidth_num_peer_caps;
	uint32_t preamble_puncture_bw;
	uint32_t max_user_per_ppdu_ofdma;
	uint32_t max_user_per_ppdu_mumimo;
	uint32_t target_cap_flags;
	uint32_t eht_cap_mac_info[2];
	uint32_t max_num_linkview_peers;
	uint32_t max_num_msduq_supported_per_tid;
	uint32_t default_num_msduq_supported_per_tid;
} __attribute__((packed));

struct wcn_ath12k_wmi_mac_addr_params {
	uint8_t addr[6];
	uint8_t padding[2];
} __attribute__((packed));

struct wcn_ath12k_wmi_ready_event_min_params {
	struct wcn_ath12k_wmi_abi_version_params fw_abi_vers;
	struct wcn_ath12k_wmi_mac_addr_params mac_addr;
	uint32_t status;
	uint32_t num_dscp_table;
	uint32_t num_extra_mac_addr;
	uint32_t num_total_peers;
	uint32_t num_extra_peers;
} __attribute__((packed));

struct wcn_wmi_ready_event {
	struct wcn_ath12k_wmi_ready_event_min_params ready_event_min;
	uint32_t max_ast_index;
	uint32_t pktlog_defs_checksum;
} __attribute__((packed));

struct wcn_wmi_service_available_event {
	uint32_t wmi_service_segment_offset;
	uint32_t wmi_service_segment_bitmap[4];
} __attribute__((packed));

#endif
