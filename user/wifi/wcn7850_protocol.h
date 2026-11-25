/* SPDX-License-Identifier: BSD-3-Clause */
#ifndef A20_WCN7850_PROTOCOL_H
#define A20_WCN7850_PROTOCOL_H
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
/* ath12k merges both WCN7850 PHY capabilities into pdevs[0]. */
#define WCN_STATION_PDEV_ID 0U
#define WCN_MAX_CHANNELS 128
/* Maximum number of entries per WMI_SCAN_CHAN_LIST_CMDID (ath12k). */
#define WCN_SCAN_CHANNELS_PER_COMMAND 58
static inline bool wcn_frequency_is_6ghz(unsigned frequency)
{
    return frequency==5935 || (frequency>=5955 && frequency<=7115 && (frequency-5955)%20==0);
}
/* Regulatory limits come from firmware/country rules, never from a scan
 * result. Power fields use WMI's integer dBm units. */
struct wcn_channel_span {
    uint16_t center;
    uint8_t power, antenna;
    bool passive, dfs;
};
enum { WCN_40_MINUS, WCN_40_PLUS, WCN_80, WCN_WIDE_COUNT };
struct wcn_channel {
    uint16_t frequency, center;
    uint8_t mode, minimum_power, maximum_power, regulatory_power, antenna, regulatory_class;
    int8_t psd_power;
    bool passive, dfs, ht, vht, he, psd;
    struct wcn_channel_span wide[WCN_WIDE_COUNT];
};
struct wcn_scan_request {
    uint16_t identifier;
    uint8_t vdev;
    bool passive;
    const uint16_t *frequencies;
    size_t channels;
    const uint8_t *ssid;
    size_t ssid_length;
};
struct wcn_management_frame {
    const uint8_t *frame;
    size_t length;
    uint16_t frequency;
    int32_t signal;
    bool decrypted; /* Successful WMI protected management is HW-decrypted. */
};
enum { WCN_PDEV_DYNAMIC_BW = 10, WCN_PDEV_PMF_QOS = 34, WCN_PDEV_ARP_AC_OVERRIDE = 35 };
int wcn_pdev_parameter(void *, size_t, unsigned pdev, unsigned parameter, uint32_t value);
int wcn_vdev_create(void *, size_t, unsigned vdev, unsigned pdev, const uint8_t mac[6], unsigned chains);
int wcn_scan_channels(void *, size_t, unsigned pdev, const struct wcn_channel *, size_t, bool append);
int wcn_scan_start(void *, size_t, const struct wcn_scan_request *);
int wcn_scan_stop(void *, size_t, unsigned vdev, unsigned pdev, unsigned identifier);
int wcn_vdev_parameter(void *, size_t, unsigned vdev, unsigned parameter, uint32_t value);
struct wcn_wmm {uint16_t cwmin,cwmax,txop;uint8_t aifs;bool acm;};
/* Firmware order: BE, BK, VI, VO. */
int wcn_vdev_wmm(void *, size_t, unsigned vdev, const struct wcn_wmm parameters[4]);
int wcn_peer_create(void *, size_t, unsigned vdev, const uint8_t peer[6]);
int wcn_peer_delete(void *, size_t, unsigned vdev, const uint8_t peer[6]);
int wcn_peer_parameter(void *, size_t, unsigned vdev, const uint8_t peer[6], unsigned parameter, uint32_t value);
enum {
    WCN_MODE_11NA_HT20 = 4, WCN_MODE_11NG_HT20 = 5,
    WCN_MODE_11NA_HT40 = 6, WCN_MODE_11NG_HT40 = 7,
    WCN_MODE_VHT20 = 8, WCN_MODE_VHT40 = 9, WCN_MODE_VHT80 = 10,
    WCN_MODE_HE20 = 16, WCN_MODE_HE40 = 17, WCN_MODE_HE80 = 18,
    WCN_MODE_HE20_2G = 21, WCN_MODE_HE40_2G = 22,
};
struct wcn_association {
    uint8_t peer[6], vdev, mode;
    uint16_t aid, capability, listen_interval;
    uint8_t rates[16], rate_count;
    uint8_t ht_mcs, ampdu_factor, ampdu_density;
    uint16_t ht_cap;
    uint16_t vht_rx_mcs, vht_tx_mcs, vht_rx_rate, vht_tx_rate;
    uint32_t vht_cap;
    uint8_t he_mac[6], he_phy[11], he_ppe[25];
    uint16_t he_rx_mcs, he_tx_mcs, he_6ghz_cap;
    uint32_t he_operation;
    bool vht, band_6ghz;
    bool qos, protected, pmf;
};
int wcn_peer_associate(void *, size_t, const struct wcn_association *);
int wcn_vdev_start(void *, size_t, unsigned vdev, const struct wcn_channel *, unsigned chains, bool pmf);
struct wcn_tpc_power {
    uint16_t lowest_frequency;
    int8_t level[4], eirp;
    uint8_t count, ap_power_type;
    bool psd;
};
int wcn_vdev_tpc(void *, size_t, unsigned vdev, const struct wcn_tpc_power *);
int wcn_vdev_up(void *, size_t, unsigned vdev, unsigned aid, const uint8_t bssid[6]);
int wcn_vdev_down(void *, size_t, unsigned vdev);
int wcn_vdev_stop(void *, size_t, unsigned vdev);
int wcn_vdev_delete(void *, size_t, unsigned vdev);
int wcn_install_key(void *, size_t, unsigned vdev, const uint8_t peer[6], unsigned index,
                    bool group, unsigned cipher, const uint8_t *key, size_t key_length, uint64_t receive_pn);
/* Borrowed frame view. Valid only until the input packet is released. */
int wcn_management_receive(const void *, size_t, struct wcn_management_frame *);
#endif
