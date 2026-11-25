/* SPDX-License-Identifier: BSD-3-Clause-Clear */
/* Copyright (c) 2018-2021 The Linux Foundation. All rights reserved.
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * Wire declarations from Linux ath12k/wmi.h, commit
 * ced9abcc73b9034433e443fe44080637962339bb. All fields are little endian. */
#ifndef A20_WCN7850_WIRE_H
#define A20_WCN7850_WIRE_H
#include <stdint.h>
struct wcn_ath12k_wmi_mac_addr_params {
	uint8_t addr[6];
	uint8_t padding[2];
} __attribute__((packed));

struct wcn_ath12k_wmi_ssid_params {
	uint32_t ssid_len;
	uint8_t ssid[32];
} __attribute__((packed));

struct wcn_wmi_vdev_create_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	uint32_t vdev_type;
	uint32_t vdev_subtype;
	struct wcn_ath12k_wmi_mac_addr_params vdev_macaddr;
	uint32_t num_cfg_txrx_streams;
	uint32_t pdev_id;
	uint32_t mbssid_flags;
	uint32_t mbssid_tx_vdev_id;
	uint32_t vdev_stats_id_valid;
	uint32_t vdev_stats_id;
} __attribute__((packed));

struct wcn_ath12k_wmi_vdev_txrx_streams_params {
	uint32_t tlv_header;
	uint32_t band;
	uint32_t supported_tx_streams;
	uint32_t supported_rx_streams;
} __attribute__((packed));

struct wcn_ath12k_wmi_channel_params {
	uint32_t tlv_header;
	uint32_t mhz;
	uint32_t band_center_freq1;
	uint32_t band_center_freq2;
	uint32_t info;
	uint32_t reg_info_1;
	uint32_t reg_info_2;
} __attribute__((packed));

struct wcn_wmi_scan_chan_list_cmd {
	uint32_t tlv_header;
	uint32_t num_scan_chans;
	uint32_t flags;
	uint32_t pdev_id;
} __attribute__((packed));

struct  wcn_wmi_start_scan_cmd {
	uint32_t tlv_header;
	uint32_t scan_id;
	uint32_t scan_req_id;
	uint32_t vdev_id;
	uint32_t scan_priority;
	uint32_t notify_scan_events;
	uint32_t dwell_time_active;
	uint32_t dwell_time_passive;
	uint32_t min_rest_time;
	uint32_t max_rest_time;
	uint32_t repeat_probe_time;
	uint32_t probe_spacing_time;
	uint32_t idle_time;
	uint32_t max_scan_time;
	uint32_t probe_delay;
	uint32_t scan_ctrl_flags;
	uint32_t burst_duration;
	uint32_t num_chan;
	uint32_t num_bssid;
	uint32_t num_ssids;
	uint32_t ie_len;
	uint32_t n_probes;
	struct wcn_ath12k_wmi_mac_addr_params mac_addr;
	struct wcn_ath12k_wmi_mac_addr_params mac_mask;
	uint32_t ie_bitmap[8];
	uint32_t num_vendor_oui;
	uint32_t scan_ctrl_flags_ext;
	uint32_t dwell_time_active_2g;
	uint32_t dwell_time_active_6g;
	uint32_t dwell_time_passive_6g;
	uint32_t scan_start_offset;
} __attribute__((packed));

struct wcn_wmi_stop_scan_cmd {
	uint32_t tlv_header;
	uint32_t requestor;
	uint32_t scan_id;
	uint32_t req_type;
	uint32_t vdev_id;
	uint32_t pdev_id;
} __attribute__((packed));

struct wcn_wmi_scan_event {
	uint32_t event_type; /* %WMI_SCAN_EVENT_ */
	uint32_t reason; /* %WMI_SCAN_REASON_ */
	uint32_t channel_freq; /* only valid for WMI_SCAN_EVENT_FOREIGN_CHANNEL */
	uint32_t scan_req_id;
	uint32_t scan_id;
	uint32_t vdev_id;
	/* TSF Timestamp when the scan event (%WMI_SCAN_EVENT_) is completed
	 * In case of AP it is TSF of the AP vdev
	 * In case of STA connected state, this is the TSF of the AP
	 * In case of STA not connected, it will be the free running HW timer
	 */
	uint32_t tsf_timestamp;
} __attribute__((packed));

struct wcn_ath12k_wmi_mgmt_rx_params {
	uint32_t channel;
	uint32_t snr;
	uint32_t rate;
	uint32_t phy_mode;
	uint32_t buf_len;
	uint32_t status;
	uint32_t rssi_ctl[4];
	uint32_t flags;
	int32_t rssi;
	uint32_t tsf_delta;
	uint32_t rx_tsf_l32;
	uint32_t rx_tsf_u32;
	uint32_t pdev_id;
	uint32_t chan_freq;
} __attribute__((packed));

struct wcn_wmi_vdev_set_param_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	uint32_t param_id;
	uint32_t param_value;
} __attribute__((packed));

struct wcn_wmi_peer_create_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	struct wcn_ath12k_wmi_mac_addr_params peer_macaddr;
	uint32_t peer_type;
} __attribute__((packed));

struct wcn_wmi_peer_delete_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	struct wcn_ath12k_wmi_mac_addr_params peer_macaddr;
} __attribute__((packed));

struct wcn_wmi_peer_set_param_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	struct wcn_ath12k_wmi_mac_addr_params peer_macaddr;
	uint32_t param_id;
	uint32_t param_value;
} __attribute__((packed));

struct wcn_wmi_vdev_start_request_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	uint32_t requestor_id;
	uint32_t beacon_interval;
	uint32_t dtim_period;
	uint32_t flags;
	struct wcn_ath12k_wmi_ssid_params ssid;
	uint32_t bcn_tx_rate;
	uint32_t bcn_txpower;
	uint32_t num_noa_descriptors;
	uint32_t disable_hw_ack;
	uint32_t preferred_tx_streams;
	uint32_t preferred_rx_streams;
	uint32_t he_ops;
	uint32_t cac_duration_ms;
	uint32_t regdomain;
	uint32_t min_data_rate;
	uint32_t mbssid_flags; /* uses enum wmi_vdev_mbssid_flags */
	uint32_t mbssid_tx_vdev_id;
	uint32_t eht_ops;
	uint32_t punct_bitmap;
} __attribute__((packed));

struct wcn_wmi_vdev_up_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	uint32_t vdev_assoc_id;
	struct wcn_ath12k_wmi_mac_addr_params vdev_bssid;
	struct wcn_ath12k_wmi_mac_addr_params tx_vdev_bssid;
	uint32_t nontx_profile_idx;
	uint32_t nontx_profile_cnt;
} __attribute__((packed));

struct wcn_wmi_vdev_stop_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
} __attribute__((packed));

struct wcn_wmi_vdev_delete_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
} __attribute__((packed));

struct wcn_wmi_vdev_install_key_cmd {
	uint32_t tlv_header;
	uint32_t vdev_id;
	struct wcn_ath12k_wmi_mac_addr_params peer_macaddr;
	uint32_t key_idx;
	uint32_t key_flags;
	uint32_t key_cipher;
	uint64_t key_rsc_counter;
	uint64_t key_global_rsc_counter;
	uint64_t key_tsc_counter;
	uint8_t wpi_key_rsc_counter[16];
	uint8_t wpi_key_tsc_counter[16];
	uint32_t key_len;
	uint32_t key_txmic_len;
	uint32_t key_rxmic_len;
	uint32_t is_group_key_id_valid;
	uint32_t group_key_id;

	/* Followed by key_data containing key followed by
	 * tx mic and then rx mic
	 */
} __attribute__((packed));
struct wcn_ath12k_wmi_ppe_threshold_params {
	uint32_t numss_m1; /** NSS - 1*/
	uint32_t ru_info;
	uint32_t ppet16_ppet8_ru3_ru0[8];
} __attribute__((packed));

struct wcn_wmi_peer_assoc_complete_cmd {
	uint32_t tlv_header;
	struct wcn_ath12k_wmi_mac_addr_params peer_macaddr;
	uint32_t vdev_id;
	uint32_t peer_new_assoc;
	uint32_t peer_associd;
	uint32_t peer_flags;
	uint32_t peer_caps;
	uint32_t peer_listen_intval;
	uint32_t peer_ht_caps;
	uint32_t peer_max_mpdu;
	uint32_t peer_mpdu_density;
	uint32_t peer_rate_caps;
	uint32_t peer_nss;
	uint32_t peer_vht_caps;
	uint32_t peer_phymode;
	uint32_t peer_ht_info[2];
	uint32_t num_peer_legacy_rates;
	uint32_t num_peer_ht_rates;
	uint32_t peer_bw_rxnss_override;
	struct wcn_ath12k_wmi_ppe_threshold_params peer_ppet;
	uint32_t peer_he_cap_info;
	uint32_t peer_he_ops;
	uint32_t peer_he_cap_phy[3];
	uint32_t peer_he_mcs;
	uint32_t peer_he_cap_info_ext;
	uint32_t peer_he_cap_info_internal;
	uint32_t min_data_rate;
	uint32_t peer_he_caps_6ghz;
	uint32_t sta_type;
	uint32_t bss_max_idle_option;
	uint32_t auth_mode;
	uint32_t peer_flags_ext;
	uint32_t punct_bitmap;
	uint32_t peer_eht_cap_mac[2];
	uint32_t peer_eht_cap_phy[3];
	uint32_t peer_eht_ops;
	struct wcn_ath12k_wmi_ppe_threshold_params peer_eht_ppet;
} __attribute__((packed));

struct wcn_ath12k_wmi_vht_rate_set_params {
	uint32_t tlv_header;
	uint32_t rx_max_rate;
	/* MCS at which the peer can transmit */
	uint32_t rx_mcs_set;
	uint32_t tx_max_rate;
	/* MCS at which the peer can receive */
	uint32_t tx_mcs_set;
	uint32_t tx_max_mcs_nss;
} __attribute__((packed));

struct wcn_wmi_reg_chan_list_cc_ext_event {
	uint32_t status_code;
	uint32_t phy_id;
	uint32_t alpha2;
	uint32_t num_phy;
	uint32_t country_id;
	uint32_t domain_code;
	uint32_t dfs_region;
	uint32_t phybitmap;
	uint32_t min_bw_2g;
	uint32_t max_bw_2g;
	uint32_t min_bw_5g;
	uint32_t max_bw_5g;
	uint32_t num_2g_reg_rules;
	uint32_t num_5g_reg_rules;
	uint32_t client_type;
	uint32_t rnr_tpe_usable;
	uint32_t unspecified_ap_usable;
	uint32_t domain_code_6g_ap_lpi;
	uint32_t domain_code_6g_ap_sp;
	uint32_t domain_code_6g_ap_vlp;
	uint32_t domain_code_6g_client_lpi[4];
	uint32_t domain_code_6g_client_sp[4];
	uint32_t domain_code_6g_client_vlp[4];
	uint32_t domain_code_6g_super_id;
	uint32_t min_bw_6g_ap_sp;
	uint32_t max_bw_6g_ap_sp;
	uint32_t min_bw_6g_ap_lpi;
	uint32_t max_bw_6g_ap_lpi;
	uint32_t min_bw_6g_ap_vlp;
	uint32_t max_bw_6g_ap_vlp;
	uint32_t min_bw_6g_client_sp[4];
	uint32_t max_bw_6g_client_sp[4];
	uint32_t min_bw_6g_client_lpi[4];
	uint32_t max_bw_6g_client_lpi[4];
	uint32_t min_bw_6g_client_vlp[4];
	uint32_t max_bw_6g_client_vlp[4];
	uint32_t num_6g_reg_rules_ap_sp;
	uint32_t num_6g_reg_rules_ap_lpi;
	uint32_t num_6g_reg_rules_ap_vlp;
	uint32_t num_6g_reg_rules_cl_sp[4];
	uint32_t num_6g_reg_rules_cl_lpi[4];
	uint32_t num_6g_reg_rules_cl_vlp[4];
} __attribute__((packed));
#endif
