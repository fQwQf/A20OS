/* SPDX-License-Identifier: Apache-2.0 */
#ifndef A20_UAPI_WCN7850_H
#define A20_UAPI_WCN7850_H
/* Copy-only transport for the privileged userspace station driver.
 * All fields are fixed-width little endian; no addresses are exported. */
typedef __UINT32_TYPE__ a20_wcn_u32;
typedef __UINT16_TYPE__ a20_wcn_u16;
typedef __UINT8_TYPE__ a20_wcn_u8;
#define A20_WCN_ABI 1U
#define A20_WCN_INFO 0x5740U
#define A20_WCN_INFO_EXTENDED 0x5741U
#define A20_WCN_INFO_RADIO_BANDS 0x5742U
#define A20_WCN_PAYLOAD_MAX 4096U
struct a20_wcn_info {
    a20_wcn_u32 version, ready, rf_chains, htt_major, htt_minor;
    a20_wcn_u8 mac[6], ht20[2]; /* 2.4, 5 GHz; zero if unavailable. */
    a20_wcn_u32 services[16];
    a20_wcn_u32 vht5; /* subset of the selected PHY's VHT capability word */
    a20_wcn_u8 he[2]; /* HE PHY capabilities usable by the station. */
    a20_wcn_u8 rsvd[2];
    a20_wcn_u16 min_6ghz, max_6ghz; /* Selected PHY channel-center bounds in MHz. */
};
#define A20_WCN_VHT5_AVAILABLE (1U << 31)
#define A20_WCN_HE_AVAILABLE 1U
#define A20_WCN_HE_WIDE 2U
#define A20_WCN_HE_LDPC 4U
#define A20_WCN_HT20 1U
#define A20_WCN_HT20_SGI 2U
#define A20_WCN_HT20_LDPC 4U
struct a20_wcn_message {
    a20_wcn_u32 version, type, length, identifier;
    a20_wcn_u8 payload[];
};
/* Events: WMI includes its 32-bit event ID. RX retains the hardware's RX
 * metadata prefix, followed by the native-WiFi body. RESULT is a signed
 * errno (zero means the command was submitted, not acknowledged on air). */
#define A20_WCN_WMI_EVENT 1U
#define A20_WCN_RX_FRAME 2U
#define A20_WCN_TX_DONE 3U
#define A20_WCN_ETHERNET_TX 4U
#define A20_WCN_RESULT 5U
#define A20_WCN_ERROR 6U
#define A20_WCN_PEER_READY 7U
#define A20_WCN_WMI_SEND 16U
#define A20_WCN_TX_SEND 17U
#define A20_WCN_ETHERNET_RX 18U
#define A20_WCN_CARRIER 19U
#define A20_WCN_REORDER 20U
/* RX aggregation changes address only an announced peer lifetime. The
 * broker chooses the DMA queue; userspace never supplies an address. */
struct a20_wcn_reorder {
    a20_wcn_u32 generation;
    a20_wcn_u16 peer, window, ssn;
    a20_wcn_u8 vdev, tid, flags, reserved[3];
};
#define A20_WCN_REORDER_SET_SSN 1U
struct a20_wcn_tx {
    a20_wcn_u32 ast;
    a20_wcn_u16 frequency;
    a20_wcn_u8 vdev, pdev, mac, tid, hash, flags;
    a20_wcn_u8 frame[];
};
#define A20_WCN_TX_MANAGEMENT 1U
#define A20_WCN_TX_TO_FIRMWARE 2U
struct a20_wcn_peer {
    a20_wcn_u8 mac[6], vdev, flags;
    a20_wcn_u16 id, ast_index, ast_hash, reserved;
};
#define A20_WCN_PEER_AST_VALID 1U
struct a20_wcn_rx {
    a20_wcn_u16 payload_offset, payload_bytes, frequency, peer;
    a20_wcn_u8 decapsulation, tid, decrypted, flags;
    a20_wcn_u8 packet[];
};
/* RX_FRAME identifier is the per-ring MSDU sequence when VALID is set.
 * Number dropped MSDUs too, so a missing subframe invalidates the MPDU. */
#define A20_WCN_RX_MAX_MSDU 2304U
#define A20_WCN_RX_FIRST 1U
#define A20_WCN_RX_LAST 2U
#define A20_WCN_RX_RING_SHIFT 2U
#define A20_WCN_RX_RING_COUNT 8U
#define A20_WCN_RX_VALID 32U
#endif
