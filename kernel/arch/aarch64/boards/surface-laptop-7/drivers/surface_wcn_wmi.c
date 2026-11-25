/* SPDX-License-Identifier: Apache-2.0 */
/* WCN7850 WMI capability negotiation and INIT. Protocol order and resource
 * geometry follow Linux ath12k/wmi.c and wifi7/wmi.c. */
#include "core/errno.h"
#include "core/klog.h"
#include "core/string.h"
#include "surface_wcn_htc.h"
#include "surface_wcn_wmi.h"
#include "surface_wcn_wmi_wire.h"

#ifdef CONFIG_SURFACE_DRIVERS
#define EVENT_SERVICE_READY 1U
#define EVENT_READY 2U
#define EVENT_SERVICE_AVAILABLE 3U
#define EVENT_EXTENDED_READY 0x4009U
#define EVENT_EXTENDED2_READY 0x4022U
#define TAG_ARRAY_UINT32 16U
#define TAG_ARRAY_STRUCT 18U
#define TAG_SERVICE_READY 32U
#define TAG_READY 35U
#define TAG_EXTENDED_READY 428U
#define TAG_MAC_PHY 528U
#define TAG_HW_MODE 529U
#define TAG_SOC_MAC_PHY 530U
#define TAG_REG_PHY 531U
#define TAG_SOC_REG 532U
#define TAG_SERVICE_AVAILABLE 559U
#define TAG_EXTENDED2_READY 820U
#define TAG_INIT 74U
#define TAG_RESOURCE 75U

struct tlv_view {const uint8_t *data; size_t bytes; unsigned tag;};
struct tlv_cursor {const uint8_t *data; size_t bytes;};

static uint32_t get32(const void *buffer)
{
    const uint8_t *p = buffer;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t value)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = value >> (8 * i);
}

#define FIELD(p, type, member) get32((p) + __builtin_offsetof(struct type, member))

/* Returns 1 for an item, 0 at the exact end, or a negative error. WMI TLV
 * lengths already include any firmware padding; do not round twice. */
static int next_tlv(struct tlv_cursor *cursor, struct tlv_view *view)
{
    if (!cursor->bytes)
        return 0;
    if (cursor->bytes < 4)
        return -EPROTO;
    uint32_t header = get32(cursor->data);
    view->tag = header >> 16;
    view->bytes = header & 0xffffU;
    if (view->bytes > cursor->bytes - 4)
        return -EPROTO;
    view->data = cursor->data + 4;
    cursor->data += 4 + view->bytes;
    cursor->bytes -= 4 + view->bytes;
    return 1;
}

static int validate_nested(const struct tlv_view *view, unsigned depth)
{
    if (view->tag == TAG_ARRAY_UINT32 && view->bytes % 4)
        return -EPROTO;
    if (view->tag != TAG_ARRAY_STRUCT)
        return 0;
    if (depth == 2)
        return -E2BIG;
    struct tlv_cursor cursor = {view->data, view->bytes};
    struct tlv_view child;
    int rc;
    while ((rc = next_tlv(&cursor, &child)) > 0) {
        rc = validate_nested(&child, depth + 1);
        if (rc)
            return rc;
    }
    return rc;
}

bool surface_wcn_wmi_has_service(const struct surface_wcn_wmi *wmi, unsigned service)
{
    return service < 512 && (wmi->services[service / 32] & (1U << (service % 32)));
}

bool surface_wcn_wmi_capabilities_ready(const struct surface_wcn_wmi *wmi)
{
    return wmi->base_ready && wmi->extended_ready &&
           (!surface_wcn_wmi_has_service(wmi, SURFACE_WCN_WMI_SERVICE_EXT2) || wmi->extended2_ready);
}

static int base_ready(struct surface_wcn_wmi *next, struct tlv_cursor cursor)
{
    if (next->base_ready)
        return -EPROTO;
    struct tlv_view view;
    bool fixed = false, bitmap = false;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        rc = validate_nested(&view, 0);
        if (rc)
            return rc;
        const uint8_t *p = view.data;
        if (view.tag == TAG_SERVICE_READY) {
            if (fixed || view.bytes < sizeof(struct wcn_wmi_service_ready_event))
                return -EPROTO;
            fixed = true;
            next->build = FIELD(p, wcn_wmi_service_ready_event, fw_build_vers);
            next->rf_chains = FIELD(p, wcn_wmi_service_ready_event, num_rf_chains);
            next->phy_capability = FIELD(p, wcn_wmi_service_ready_event, phy_capability);
            next->ht = FIELD(p, wcn_wmi_service_ready_event, ht_cap_info);
            next->vht = FIELD(p, wcn_wmi_service_ready_event, vht_cap_info);
            next->vht_mcs = FIELD(p, wcn_wmi_service_ready_event, vht_supp_mcs);
            next->memory_requests = FIELD(p, wcn_wmi_service_ready_event, num_mem_reqs);
            next->maximum_scan_channels = FIELD(p, wcn_wmi_service_ready_event, max_num_scan_channels);
            next->maximum_macs = FIELD(p, wcn_wmi_service_ready_event, max_supported_macs);
            next->default_mode = FIELD(p, wcn_wmi_service_ready_event, default_dbs_hw_mode_index);
            next->maximum_msdu = FIELD(p, wcn_wmi_service_ready_event, num_msdu_desc);
            for (unsigned i = 0; i < 6; i++)
                next->abi[i] = get32(p + __builtin_offsetof(struct wcn_wmi_service_ready_event, fw_abi_vers) + i * 4);
            if (!next->rf_chains || next->rf_chains > 8 || next->memory_requests > 32)
                return -EPROTO;
        } else if (view.tag == TAG_ARRAY_UINT32 && !bitmap) {
            if (view.bytes < 128)
                return -EPROTO;
            bitmap = true;
            /* SERVICE_READY encodes just four service bits in each LE32. */
            for (unsigned i = 0; i < 4; i++)
                next->services[i] = 0;
            for (unsigned i = 0; i < 128; i++)
                if (get32(p + (i / 4) * 4) & (1U << (i % 4)))
                    next->services[i / 32] |= 1U << (i % 32);
        }
    }
    if (rc || !fixed || !bitmap)
        return rc ? rc : -EPROTO;
    next->base_ready = true;
    return 0;
}

static int services_available(struct surface_wcn_wmi *next, struct tlv_cursor cursor)
{
    struct tlv_view view;
    bool fixed = false, extended = false;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        if (validate_nested(&view, 0))
            return -EPROTO;
        const uint8_t *p = view.data;
        unsigned start, words;
        if (view.tag == TAG_SERVICE_AVAILABLE) {
            if (fixed || view.bytes < sizeof(struct wcn_wmi_service_available_event))
                return -EPROTO;
            fixed = true;
            /* Like Linux, the first segment maps services 128..255; the
             * offset field is not used to index arbitrary host memory. */
            start = 128; words = 4; p += 4;
        } else if (view.tag == TAG_ARRAY_UINT32) {
            if (extended)
                return -EPROTO;
            extended = true;
            start = 256; words = view.bytes / 4;
            if (words > 8)
                words = 8;
        } else {
            continue;
        }
        for (unsigned word = 0; word < words; word++)
            next->services[start / 32 + word] |= get32(p + word * 4);
    }
    if (rc || !fixed)
        return rc ? rc : -EPROTO;
    next->services_available = true;
    return 0;
}

static int modes(struct surface_wcn_wmi *next, const struct tlv_view *array)
{
    struct tlv_cursor cursor = {array->data, array->bytes};
    struct tlv_view view;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        unsigned i = next->mode_count;
        if (view.tag != TAG_HW_MODE || view.bytes < sizeof(struct wcn_ath12k_wmi_hw_mode_cap_params) - 4 ||
            i >= SURFACE_WCN_WMI_MODES)
            return -EPROTO;
        next->mode[i].id = get32(view.data);
        next->mode[i].phy_map = get32(view.data + 4);
        next->mode[i].configuration = get32(view.data + 8) & 0x0fffffffU;
        if (!next->mode[i].phy_map || next->mode[i].phy_map > 15)
            return -EPROTO;
        for (unsigned j = 0; j < i; j++)
            if (next->mode[j].id == next->mode[i].id)
                return -EPROTO;
        next->mode_count++;
    }
    return rc;
}

static int phys(struct surface_wcn_wmi *next, const struct tlv_view *array)
{
    struct tlv_cursor cursor = {array->data, array->bytes};
    struct tlv_view view;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        if (view.tag != TAG_MAC_PHY || view.bytes < sizeof(struct wcn_ath12k_wmi_mac_phy_caps_params) ||
            next->phy_count >= SURFACE_WCN_WMI_PHYS)
            return -EPROTO;
        const uint8_t *p = view.data;
        struct surface_wcn_wmi_phy *phy = &next->phy[next->phy_count++];
        phy->mode = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, hw_mode_id);
        phy->pdev = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, pdev_and_hw_link_ids) & 0xffffU;
        phy->phy = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, phy_id);
        phy->bands = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, supported_bands);
#define BAND(field, source) \
        phy->field[0] = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, source##_2g); \
        phy->field[1] = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, source##_5g)
        BAND(tx, tx_chain_mask); BAND(rx, rx_chain_mask); BAND(ht, ht_cap_info);
        BAND(vht, vht_cap_info); BAND(mcs, vht_supp_mcs); BAND(maximum_bw, max_bw_supported);
#undef BAND
        for (unsigned word=0;word<3;word++) {
            phy->he_phy[0][word]=get32(p+__builtin_offsetof(struct wcn_ath12k_wmi_mac_phy_caps_params,he_cap_phy_info_2g)+4*word);
            phy->he_phy[1][word]=get32(p+__builtin_offsetof(struct wcn_ath12k_wmi_mac_phy_caps_params,he_cap_phy_info_5g)+4*word);
        }
        phy->low[0] = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, low_2ghz_chan_freq);
        phy->high[0] = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, high_2ghz_chan_freq);
        phy->low[1] = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, low_5ghz_chan_freq);
        phy->high[1] = FIELD(p, wcn_ath12k_wmi_mac_phy_caps_params, high_5ghz_chan_freq);
        if (phy->phy >= SURFACE_WCN_WMI_REGS || !phy->bands || (phy->bands & ~3U))
            return -EPROTO;
    }
    return rc;
}

static int regulatory_caps(struct surface_wcn_wmi *next, const struct tlv_view *array)
{
    struct tlv_cursor cursor = {array->data, array->bytes};
    struct tlv_view view;
    unsigned seen = 0;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        if (view.tag != TAG_REG_PHY || view.bytes < sizeof(struct wcn_ath12k_wmi_hal_reg_caps_ext_params) - 4 ||
            next->reg_count >= SURFACE_WCN_WMI_REGS)
            return -EPROTO;
        const uint8_t *p = view.data;
        unsigned id = get32(p);
        if (id >= SURFACE_WCN_WMI_REGS || (seen & (1U << id)))
            return -EPROTO;
        seen |= 1U << id;
        struct surface_wcn_wmi_reg *reg = &next->reg[next->reg_count++];
        reg->phy = id;
        reg->domain = get32(p + 4); reg->domain_ext = get32(p + 8);
        reg->flags[0] = get32(p + 12); reg->flags[1] = get32(p + 16);
        reg->wireless_modes = get32(p + 20);
        reg->low[0] = get32(p + 24); reg->high[0] = get32(p + 28);
        reg->low[1] = get32(p + 32); reg->high[1] = get32(p + 36);
        for (unsigned band = 0; band < 2; band++)
            if (reg->low[band] > reg->high[band] || reg->high[band] > 8000)
                return -EPROTO;
    }
    return rc;
}

static int extended_ready(struct surface_wcn_wmi *next, struct tlv_cursor cursor)
{
    if (!next->base_ready || next->extended_ready)
        return -EPROTO;
    struct tlv_view view, arrays[3] = {0};
    unsigned array_count = 0, mode_count = 0, reg_count = 0;
    bool fixed = false, soc_phy = false, soc_reg = false;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        rc = validate_nested(&view, 0);
        if (rc)
            return rc;
        if (view.tag == TAG_EXTENDED_READY) {
            if (fixed || view.bytes < sizeof(struct wcn_wmi_service_ready_ext_event))
                return -EPROTO;
            fixed = true;
            next->build_ext = FIELD(view.data, wcn_wmi_service_ready_ext_event, fw_build_vers_ext);
        } else if (view.tag == TAG_SOC_MAC_PHY) {
            if (soc_phy || view.bytes < sizeof(struct wcn_ath12k_wmi_soc_mac_phy_hw_mode_caps_params))
                return -EPROTO;
            soc_phy = true;
            mode_count = get32(view.data);
        } else if (view.tag == TAG_SOC_REG) {
            if (soc_reg || view.bytes < sizeof(struct wcn_ath12k_wmi_soc_hal_reg_caps_params))
                return -EPROTO;
            soc_reg = true;
            reg_count = get32(view.data);
        } else if (view.tag == TAG_ARRAY_STRUCT && array_count < 3) {
            arrays[array_count++] = view;
        }
    }
    if (rc || !fixed || !soc_phy || !soc_reg || array_count != 3 ||
        !mode_count || mode_count > SURFACE_WCN_WMI_MODES || !reg_count || reg_count > SURFACE_WCN_WMI_REGS)
        return rc ? rc : -EPROTO;
    rc = modes(next, &arrays[0]);
    if (!rc)
        rc = phys(next, &arrays[1]);
    if (!rc)
        rc = regulatory_caps(next, &arrays[2]);
    if (rc || next->mode_count != mode_count || next->reg_count != reg_count)
        return rc ? rc : -EPROTO;
    unsigned expected = 0;
    for (unsigned i = 0; i < next->mode_count; i++) {
        unsigned seen = 0;
        for (unsigned j = 0; j < next->phy_count; j++) {
            const struct surface_wcn_wmi_phy *phy = &next->phy[j];
            if (phy->mode != next->mode[i].id)
                continue;
            unsigned bit = 1U << phy->phy;
            if (seen & bit)
                return -EPROTO;
            seen |= bit;
            expected++;
        }
        if (seen != next->mode[i].phy_map)
            return -EPROTO;
    }
    if (expected != next->phy_count)
        return -EPROTO;
    for (unsigned i = 0; i < next->phy_count; i++) {
        bool found = false;
        for (unsigned j = 0; j < next->reg_count; j++)
            found |= next->phy[i].phy == next->reg[j].phy;
        if (!found)
            return -EPROTO;
    }
    next->extended_ready = true;
    return 0;
}

static int extended2_ready(struct surface_wcn_wmi *next, struct tlv_cursor cursor)
{
    if (!next->extended_ready || next->extended2_ready)
        return -EPROTO;
    struct tlv_view view;
    bool fixed = false;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        rc = validate_nested(&view, 0);
        if (rc)
            return rc;
        if (view.tag == TAG_EXTENDED2_READY) {
            /* These two fields are in the original EXT2 prefix. Newer
             * firmware appends additional EHT/resource fields. */
            size_t minimum = __builtin_offsetof(struct wcn_wmi_service_ready_ext2_event, target_cap_flags) + 4;
            if (fixed || view.bytes < minimum)
                return -EPROTO;
            fixed = true;
            next->regdb_version = FIELD(view.data, wcn_wmi_service_ready_ext2_event, reg_db_version);
            next->target_cap_flags = FIELD(view.data, wcn_wmi_service_ready_ext2_event, target_cap_flags);
        }
    }
    if (rc || !fixed)
        return rc ? rc : -EPROTO;
    next->extended2_ready = true;
    return 0;
}

static int unified_ready(struct surface_wcn_wmi *next, struct tlv_cursor cursor)
{
    if (!next->init_sent || next->ready)
        return -EPROTO;
    struct tlv_view view;
    bool fixed = false;
    int rc;
    while ((rc = next_tlv(&cursor, &view)) > 0) {
        rc = validate_nested(&view, 0);
        if (rc)
            return rc;
        if (view.tag == TAG_READY) {
            if (fixed || view.bytes < sizeof(struct wcn_ath12k_wmi_ready_event_min_params))
                return -EPROTO;
            fixed = true;
            if (FIELD(view.data, wcn_ath12k_wmi_ready_event_min_params, status))
                return -EIO;
            const uint8_t *mac = view.data + __builtin_offsetof(struct wcn_ath12k_wmi_ready_event_min_params, mac_addr);
            unsigned nonzero = 0;
            for (unsigned i = 0; i < 6; i++)
                nonzero |= mac[i];
            if (!nonzero || (mac[0] & 1U))
                return -EPROTO;
            memcpy(next->mac, mac, 6);
        }
    }
    if (rc || !fixed)
        return rc ? rc : -EPROTO;
    next->ready = true;
    next->timer_armed = false;
    return 0;
}

int surface_wcn_wmi_receive(struct surface_wcn_wmi *wmi, const void *packet, size_t bytes)
{
    if (!packet || bytes < 4 || bytes > 4096)
        return -EPROTO;
    unsigned event = get32(packet) & 0x00ffffffU;
    const uint8_t *p = packet;
    if (event == 0x1d001 && bytes == 12 && get32(p + 4) == ((54U << 16) | 4)) {
        uint32_t cookie = get32(p + 8);
        if (cookie >= 0xa2078501U && cookie <= 0xa2078509U) {
            wmi->echo_replies |= 1U << (cookie & 15U);
            kinfo("[SURFACE-WCN] WMI echo reply cookie=0x%x stage=%u\n", cookie, wmi->echo_stage);
        }
    }
    if (event == 0x4010 && bytes >= 12)
        kinfo("[SURFACE-WCN] WMI hardware-mode response tlv=0x%x first_word=0x%x\n",
              get32(p + 4), get32(p + 8));
    struct tlv_cursor cursor = {p + 4, bytes - 4};
    struct surface_wcn_wmi next = *wmi;
    int rc = 0;
    if (event == EVENT_SERVICE_READY)
        rc = base_ready(&next, cursor);
    else if (event == EVENT_SERVICE_AVAILABLE)
        rc = services_available(&next, cursor);
    else if (event == EVENT_EXTENDED_READY)
        rc = extended_ready(&next, cursor);
    else if (event == EVENT_EXTENDED2_READY)
        rc = extended2_ready(&next, cursor);
    else if (event == EVENT_READY)
        rc = unified_ready(&next, cursor);
    else {
        struct tlv_view view;
        while ((rc = next_tlv(&cursor, &view)) > 0)
            if ((rc = validate_nested(&view, 0)))
                return rc;
    }
    if (rc)
        return rc;
    /* A late service-map change cannot alter resources already advertised
     * in INIT. The normal firmware ordering sends this before INIT. */
    if (wmi->init_sent && memcmp(next.services, wmi->services, sizeof(next.services)))
        return -EPROTO;
    *wmi = next;
    if (event == EVENT_SERVICE_READY)
        kinfo("[SURFACE-WCN] WMI service-ready build=0x%x RF=%u memory=%u\n",
              wmi->build, wmi->rf_chains, wmi->memory_requests);
    else if (event == EVENT_EXTENDED_READY)
        kinfo("[SURFACE-WCN] WMI capabilities: modes=%u PHY=%u regulatory=%u\n",
              wmi->mode_count, wmi->phy_count, wmi->reg_count);
    else if (event == EVENT_EXTENDED2_READY)
        kinfo("[SURFACE-WCN] WMI extended2-ready regdb=0x%x metadata=%u\n",
              wmi->regdb_version, wmi->target_cap_flags & 3U);
    else if (event == EVENT_READY)
        kinfo("[SURFACE-WCN] WMI unified-ready, firmware MAC=%02x:%02x:%02x:%02x:%02x:%02x\n",
              wmi->mac[0], wmi->mac[1], wmi->mac[2], wmi->mac[3], wmi->mac[4], wmi->mac[5]);
    return 0;
}

int surface_wcn_wmi_encode_init(const struct surface_wcn_wmi *wmi, void *packet, size_t capacity)
{
    if (!surface_wcn_wmi_capabilities_ready(wmi) || !wmi->rf_chains || wmi->rf_chains > 8)
        return -ENODATA;
    if (wmi->memory_requests)
        return -EOPNOTSUPP; /* WCN7850 uses QMI allocations, not WMI chunks. */
    struct wcn_ath12k_wmi_resource_config_params cfg = {0};
    cfg.num_vdevs = 4; cfg.num_peers = 16; cfg.num_tids = 32;
    cfg.num_offload_peers = 3; cfg.num_offload_reorder_buffs = 3;
    cfg.num_peer_keys = 2; cfg.ast_skid_limit = 16;
    cfg.tx_chain_mask = cfg.rx_chain_mask = (1U << wmi->rf_chains) - 1;
    cfg.rx_timeout_pri[0] = cfg.rx_timeout_pri[1] = cfg.rx_timeout_pri[2] = 100;
    cfg.rx_timeout_pri[3] = 40;
    cfg.rx_decap_mode = 1; cfg.scan_max_pending_req = 4;
    cfg.bmiss_offload_max_vdev = cfg.roam_offload_max_vdev = 3;
    cfg.roam_offload_max_ap_profiles = 8;
    cfg.tx_dbg_log_size = 1024; cfg.gtk_offload_max_vdev = 2;
    cfg.num_msdu_desc = 0x400; cfg.max_frag_entries = 10;
    cfg.num_tdls_vdevs = 1; cfg.num_tdls_conn_table_entries = 8;
    cfg.beacon_tx_offload_max_vdev = 2; cfg.num_multicast_filter_entries = 32;
    cfg.num_wow_filters = 22; cfg.use_pdev_id = 1;
    cfg.peer_map_unmap_version = 1;
    cfg.flag1 = (1U << 5) | (1U << 18);
    unsigned metadata = surface_wcn_wmi_has_service(wmi, SURFACE_WCN_WMI_SERVICE_PEER_META) ?
                        2 : (wmi->target_cap_flags & 3U); /* Linux V1A / EXT2 */
    cfg.flags2 = metadata << 4 | (1U << 9) | (1U << 18);
    /* ath12k_wmi_cmd_init: request the extended regulatory event only when
     * firmware offers it. The station service parses both regulatory ABIs. */
    if (surface_wcn_wmi_has_service(wmi, 281))
        cfg.host_service_flags = 1U << 4;
    /* WDS NULL support remains unadvertised. */
    size_t length = 4 + sizeof(struct wcn_wmi_init_cmd) + sizeof(cfg) + 4;
    if (!packet || capacity < length)
        return -ENOSPC;
    uint8_t *p = packet;
    memset(p, 0, length);
    put32(p, 1); /* WMI_INIT_CMDID */
    put32(p + 4, TAG_INIT << 16 | (sizeof(struct wcn_wmi_init_cmd) - 4));
    /* Like Linux single_pdev_only, INIT has a zero host ABI, no host chunks
     * and no HW_MODE/band-to-MAC array. Hardware mode is selected later. */
    p += 4 + sizeof(struct wcn_wmi_init_cmd);
    cfg.tlv_header = TAG_RESOURCE << 16 | (sizeof(cfg) - 4);
    for (size_t offset = 0; offset < sizeof(cfg); offset += 4) {
        uint32_t value;
        memcpy(&value, (const uint8_t *)&cfg + offset, 4);
        put32(p + offset, value);
    }
    put32(p + sizeof(cfg), TAG_ARRAY_STRUCT << 16);
    return length;
}

/* A matched echo proves WMI command processing and CE2 return traffic. A
 * target without echo support can still start. Limit probing to bring-up. */
bool surface_wcn_wmi_checkpoint(struct surface_wcn_wmi *wmi, unsigned stage, uint64_t now_ms)
{
    if (wmi->echo_stage != stage) {
        wmi->echo_stage = stage;
        wmi->echo_started = now_ms;
        wmi->echo_posted = false;
        wmi->echo_done = stage > 1 && !(wmi->echo_replies & (1U << (stage - 1)));
    }
    if (wmi->echo_done)
        return true;
    struct surface_wcn_htc *htc = wmi->htc;
    if (!wmi->echo_posted && htc->endpoint[htc->wmi_endpoint].credits) {
        uint8_t cmd[12];
        put32(cmd, 0x1d001); /* WMI_ECHO_CMDID */
        put32(cmd + 4, (149U << 16) | 4);
        put32(cmd + 8, 0xa2078500U | stage);
        int rc = surface_wcn_htc_send(htc, SURFACE_WCN_HTC_WMI, cmd, sizeof(cmd));
        if (rc != -EAGAIN) {
            wmi->echo_posted = !rc;
            wmi->echo_done = rc != 0;
            kinfo("[SURFACE-WCN] WMI echo stage=%u submit=%d\n", stage, rc);
        }
    }
    if (!wmi->echo_done && ((wmi->echo_replies & (1U << stage)) || now_ms - wmi->echo_started >= 200)) {
        wmi->echo_done = true;
        kinfo("[SURFACE-WCN] WMI checkpoint stage=%u posted=%u replies=0x%x credits=%u\n",
              stage, wmi->echo_posted, wmi->echo_replies, htc->endpoint[htc->wmi_endpoint].credits);
    }
    return wmi->echo_done;
}

int surface_wcn_wmi_step(struct surface_wcn_wmi *wmi, uint64_t now_ms)
{
    if (!wmi->htc || !wmi->htc->started)
        return 0;
    if (wmi->ready) {
        if (wmi->mode_sent)
            return 0;
        uint8_t packet[20] = {0};
        put32(packet, 0x401e); /* WMI_PDEV_SET_HW_MODE_CMDID */
        put32(packet+4, (515U << 16) | 12U);
        put32(packet+12, SURFACE_WCN_WMI_MODE_DBS); /* Linux single_pdev_only */
        int rc = surface_wcn_htc_send(wmi->htc, SURFACE_WCN_HTC_WMI, packet, sizeof(packet));
        if (!rc)
            wmi->mode_sent = true;
        return rc == -EAGAIN ? 0 : rc;
    }
    bool capabilities = surface_wcn_wmi_capabilities_ready(wmi);
    if (capabilities && !wmi->init_sent)
        wmi->timer_armed = false;
    if (wmi->timer_armed && now_ms - wmi->sent_at >= 10000)
        return -ETIMEDOUT;
    if (!capabilities) {
        if (!wmi->timer_armed) {
            wmi->timer_armed = true;
            wmi->sent_at = now_ms;
        }
        return 0;
    }
    if (!wmi->init_sent) {
        wmi->timer_armed = false;
        if (!wmi->data_path_prepared)
            return 0;
        uint8_t packet[512];
        int length = surface_wcn_wmi_encode_init(wmi, packet, sizeof(packet));
        if (length < 0)
            return length;
        int rc = surface_wcn_htc_send(wmi->htc, SURFACE_WCN_HTC_WMI, packet, length);
        if (rc == -EAGAIN)
            return 0;
        if (rc)
            return rc;
        wmi->init_sent = true;
        wmi->timer_armed = true;
        wmi->sent_at = now_ms;
        wmi->peer_metadata = surface_wcn_wmi_has_service(wmi, SURFACE_WCN_WMI_SERVICE_PEER_META) ?
                             2 : (wmi->target_cap_flags & 3U);
        kinfo("[SURFACE-WCN] WMI INIT sent: single pdev, 4 vdevs, 16 peers, metadata=%u\n", wmi->peer_metadata);
    }
    return 0;
}
#endif
