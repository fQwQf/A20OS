/* SPDX-License-Identifier: BSD-3-Clause */
/* Station WMI encoding follows Linux ath12k/wmi.c. This module is also used
 * by the userspace MLME adapter; it performs no I/O or allocation. */
#include "wcn7850_protocol.h"
#include "wcn7850_wire.h"
#include <errno.h>
#include <endian.h>
#include <string.h>

static uint32_t get32(const void *p)
{
    uint32_t v; memcpy(&v,p,4); return le32toh(v);
}
static void put32(void *p, uint32_t v)
{
    v=htole32(v); memcpy(p,&v,4);
}
static bool valid_mac(const uint8_t *mac)
{
    return mac && !(mac[0]&1) && (mac[0]|mac[1]|mac[2]|mac[3]|mac[4]|mac[5]);
}
static bool valid_channel(const struct wcn_channel *c)
{
    if (!c || c->frequency < 2300 || c->frequency > 7125 ||
        c->minimum_power > c->maximum_power || c->maximum_power > c->regulatory_power)
        return false;
    bool band5=c->frequency>=5000;
    unsigned offset=c->center>c->frequency ? c->center-c->frequency : c->frequency-c->center;
    if (c->mode<=3)
        return offset==0;
    if (wcn_frequency_is_6ghz(c->frequency))
        return !c->ht && !c->vht && c->he &&
               ((c->mode==WCN_MODE_HE20 && !offset) ||
                (c->mode==WCN_MODE_HE40 && offset==10) ||
                (c->mode==WCN_MODE_HE80 && (offset==10 || offset==30)));
    if (!c->ht)
        return false;
    switch(c->mode) {
    case WCN_MODE_11NA_HT20: return band5 && offset==0;
    case WCN_MODE_11NG_HT20: return !band5 && offset==0;
    case WCN_MODE_11NA_HT40: return band5 && offset==10;
    case WCN_MODE_11NG_HT40: return !band5 && offset==10;
    case WCN_MODE_VHT20: return band5 && c->vht && offset==0;
    case WCN_MODE_VHT40: return band5 && c->vht && offset==10;
    case WCN_MODE_VHT80: return band5 && c->vht && (offset==10 || offset==30);
    case WCN_MODE_HE20: return band5 && c->he && offset==0;
    case WCN_MODE_HE40: return band5 && c->he && offset==10;
    case WCN_MODE_HE80: return band5 && c->he && (offset==10 || offset==30);
    case WCN_MODE_HE20_2G: return !band5 && c->he && offset==0;
    case WCN_MODE_HE40_2G: return !band5 && c->he && offset==10;
    default: return false;
    }
}
static void *fixed(void *out, size_t capacity, unsigned command, unsigned tag, size_t bytes, size_t total)
{
    if (!out || total > capacity || total > 2040 || bytes < 4 || total < 4+bytes)
        return NULL;
    memset(out,0,total);
    put32(out,command); put32((uint8_t *)out+4,(tag<<16)|(bytes-4));
    return (uint8_t *)out+4;
}
static void channel(struct wcn_ath12k_wmi_channel_params *out, const struct wcn_channel *c)
{
    put32(&out->tlv_header,(80U<<16)|(sizeof(*out)-4));
    out->mhz=htole32(c->frequency); out->band_center_freq1=htole32(c->center);
    bool ht40plus=(c->mode==WCN_MODE_11NA_HT40 || c->mode==WCN_MODE_11NG_HT40 ||
                   c->mode==WCN_MODE_VHT40 || c->mode==WCN_MODE_HE40 ||
                   c->mode==WCN_MODE_HE40_2G) && c->center>c->frequency;
    out->info=htole32(c->mode | (ht40plus?1U<<6:0) | (c->passive?1U<<7:0) | (c->dfs?1U<<10:0) |
                      (c->ht?1U<<11:0) | (c->vht?1U<<12:0) | (c->he?1U<<17:0));
    out->reg_info_1=htole32(c->minimum_power | (uint32_t)c->maximum_power<<8 |
                           (uint32_t)c->regulatory_power<<16 | (uint32_t)c->regulatory_class<<24);
    out->reg_info_2=htole32(c->antenna | c->regulatory_power<<8);
}

int wcn_pdev_parameter(void *out, size_t capacity, unsigned pdev, unsigned parameter, uint32_t value)
{
    if (pdev > 2)
        return -EINVAL;
    uint8_t *cmd = fixed(out, capacity, 0x4003, 82, 16, 20);
    if (!cmd)
        return -ENOSPC;
    put32(cmd + 4, pdev);
    put32(cmd + 8, parameter);
    put32(cmd + 12, value);
    return 20;
}

int wcn_vdev_create(void *out,size_t capacity,unsigned vdev,unsigned pdev,const uint8_t mac[6],unsigned chains)
{
    if (vdev>=4 || pdev>2 || !valid_mac(mac) || !chains || chains>8)
        return -EINVAL;
    size_t array=2*sizeof(struct wcn_ath12k_wmi_vdev_txrx_streams_params);
    size_t bytes=4+sizeof(struct wcn_wmi_vdev_create_cmd)+4+array;
    struct wcn_wmi_vdev_create_cmd *c=fixed(out,capacity,0x5001,86,sizeof(*c),bytes);
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev); c->vdev_type=htole32(2); c->pdev_id=htole32(pdev);
    memcpy(c->vdev_macaddr.addr,mac,6);
    c->mbssid_flags=htole32(1); /* WMI_VDEV_MBSSID_FLAGS_NON_MBSSID_AP */
    c->num_cfg_txrx_streams=htole32(2); c->vdev_stats_id=htole32(255);
    uint8_t *p=(uint8_t *)(c+1); put32(p,(18U<<16)|array);
    for (unsigned i=0;i<2;i++) {
        struct wcn_ath12k_wmi_vdev_txrx_streams_params s={
            .tlv_header=htole32((411U<<16)|(sizeof(s)-4)),.band=htole32(i),
            .supported_tx_streams=htole32(chains),.supported_rx_streams=htole32(chains),
        };
        memcpy(p+4+i*sizeof(s),&s,sizeof(s));
    }
    return bytes;
}

int wcn_scan_channels(void *out,size_t capacity,unsigned pdev,const struct wcn_channel *list,size_t count,bool append)
{
    if (pdev>2 || !list || !count || count>WCN_SCAN_CHANNELS_PER_COMMAND)
        return -EINVAL;
    for (size_t i=0;i<count;i++) if (!valid_channel(&list[i])) return -EINVAL;
    size_t array=count*sizeof(struct wcn_ath12k_wmi_channel_params);
    size_t bytes=4+sizeof(struct wcn_wmi_scan_chan_list_cmd)+4+array;
    struct wcn_wmi_scan_chan_list_cmd *c=fixed(out,capacity,0x3003,79,sizeof(*c),bytes);
    if (!c) return -ENOSPC;
    c->num_scan_chans=htole32(count); c->flags=htole32(append?1:0); c->pdev_id=htole32(pdev);
    uint8_t *p=(uint8_t *)(c+1);
    /* Preserve ath12k's scan-channel ARRAY_STRUCT length convention: its
     * command-header helper subtracts four from the element-array size. */
    put32(p,(18U<<16)|(array-4));
    for (size_t i=0;i<count;i++) {
        /* Scan-channel powers and antenna gain are in half-dB units.
         * VDEV_START uses the channel's integer dB values unchanged. */
        struct wcn_channel scan=list[i];
        scan.minimum_power=scan.minimum_power>127?254:scan.minimum_power*2;
        scan.maximum_power=scan.maximum_power>127?254:scan.maximum_power*2;
        scan.regulatory_power=scan.regulatory_power>127?254:scan.regulatory_power*2;
        scan.antenna=scan.antenna>127?254:scan.antenna*2;
        scan.passive|=scan.dfs;
        struct wcn_ath12k_wmi_channel_params wire={0};
        channel(&wire,&scan);
        if (scan.frequency>=5975 && wcn_frequency_is_6ghz(scan.frequency) &&
            (scan.frequency-5975)%80==0)
            wire.info|=htole32(1U<<18); /* Preferred Scanning Channel */
        memcpy(p+4+i*sizeof(wire),&wire,sizeof(wire));
    }
    return bytes;
}

int wcn_scan_start(void *out,size_t capacity,const struct wcn_scan_request *request)
{
    if (!request || request->vdev>=4 || !request->channels || request->channels>WCN_MAX_CHANNELS ||
        !request->frequencies || request->ssid_length>32 || (request->ssid_length && !request->ssid))
        return -EINVAL;
    for (size_t i=0;i<request->channels;i++)
        if (request->frequencies[i]<2300 || request->frequencies[i]>7125) return -EINVAL;
    size_t ssid_bytes=request->ssid_length?sizeof(struct wcn_ath12k_wmi_ssid_params):0;
    size_t bytes=4+sizeof(struct wcn_wmi_start_scan_cmd)+16+request->channels*4+ssid_bytes+8;
    struct wcn_wmi_start_scan_cmd *c=fixed(out,capacity,0x3001,77,sizeof(*c),bytes);
    if (!c) return -ENOSPC;
    c->scan_id=htole32(0xa000U|(request->identifier&0xfffU)); c->scan_req_id=htole32(1);
    c->vdev_id=htole32(request->vdev); c->notify_scan_events=htole32(0x5f);
    c->dwell_time_active=htole32(50); c->dwell_time_passive=htole32(150);
    c->dwell_time_active_6g=htole32(70); c->dwell_time_passive_6g=htole32(70);
    c->min_rest_time=htole32(50); c->max_rest_time=htole32(500);
    c->max_scan_time=htole32(20000); c->probe_delay=htole32(5);
    c->scan_ctrl_flags=htole32(0x10|0x4|0x8|(request->passive?1:2));
    c->num_chan=htole32(request->channels); c->num_bssid=htole32(1);
    c->num_ssids=htole32(request->ssid_length?1:0);
    uint8_t *p=(uint8_t *)(c+1); put32(p,(16U<<16)|request->channels*4); p+=4;
    for (size_t i=0;i<request->channels;i++) {put32(p,request->frequencies[i]);p+=4;}
    put32(p,(19U<<16)|ssid_bytes);p+=4;
    if (ssid_bytes) {put32(p,request->ssid_length);memcpy(p+4,request->ssid,request->ssid_length);p+=ssid_bytes;}
    put32(p,(19U<<16)|8);memset(p+4,255,6);p+=12;
    put32(p,17U<<16); /* no extra probe IEs */
    return bytes;
}

int wcn_vdev_parameter(void *out,size_t capacity,unsigned vdev,unsigned parameter,uint32_t value)
{
    if (vdev>=4) return -EINVAL;
    struct wcn_wmi_vdev_set_param_cmd *c=fixed(out,capacity,0x5008,95,sizeof(*c),4+sizeof(*c));
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);c->param_id=htole32(parameter);c->param_value=htole32(value);
    return 4+sizeof(*c);
}
int wcn_peer_create(void *out,size_t capacity,unsigned vdev,const uint8_t peer[6])
{
    if (vdev>=4 || !valid_mac(peer)) return -EINVAL;
    struct wcn_wmi_peer_create_cmd *c=fixed(out,capacity,0x6001,97,sizeof(*c),4+sizeof(*c));
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);memcpy(c->peer_macaddr.addr,peer,6);
    return 4+sizeof(*c);
}
int wcn_vdev_wmm(void *out,size_t capacity,unsigned vdev,const struct wcn_wmm parameters[4])
{
    if(vdev>=4||!parameters)return -EINVAL;
    for(unsigned i=0;i<4;i++)
        if(parameters[i].cwmin>parameters[i].cwmax||parameters[i].cwmax>32767||parameters[i].aifs>15)return -EINVAL;
    uint8_t *p=fixed(out,capacity,0x500d,199,124,128);if(!p)return -ENOSPC;
    put32(p+4,vdev);
    for(unsigned i=0;i<4;i++) {
        uint8_t *ac=p+8+i*28;
        /* ath12k uses the VDEV_SET_WMM tag for these embedded entries too. */
        put32(ac,(199U<<16)|24);put32(ac+4,parameters[i].cwmin);put32(ac+8,parameters[i].cwmax);
        put32(ac+12,parameters[i].aifs);put32(ac+16,parameters[i].txop);put32(ac+20,parameters[i].acm?1:0);
    }
    return 128;
}
int wcn_peer_delete(void *out,size_t capacity,unsigned vdev,const uint8_t peer[6])
{
    if (vdev>=4 || !valid_mac(peer)) return -EINVAL;
    struct wcn_wmi_peer_delete_cmd *c=fixed(out,capacity,0x6002,98,sizeof(*c),4+sizeof(*c));
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);memcpy(c->peer_macaddr.addr,peer,6);
    return 4+sizeof(*c);
}
int wcn_peer_parameter(void *out,size_t capacity,unsigned vdev,const uint8_t peer[6],unsigned parameter,uint32_t value)
{
    if (vdev>=4 || !valid_mac(peer)) return -EINVAL;
    struct wcn_wmi_peer_set_param_cmd *c=fixed(out,capacity,0x6004,100,sizeof(*c),4+sizeof(*c));
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);memcpy(c->peer_macaddr.addr,peer,6);
    c->param_id=htole32(parameter);c->param_value=htole32(value);
    return 4+sizeof(*c);
}

static bool valid_single_stream(uint16_t mcs)
{
    return mcs>=0xfffcU && mcs!=0xffffU;
}

/* HE PPE fields are packed LSB first after a 7-bit header, NSS then RU. */
static void peer_he_ppe(struct wcn_wmi_peer_assoc_complete_cmd *cmd, const uint8_t *ppe)
{
    unsigned nss=(ppe[0]&7U)+1, ru_mask=(ppe[0]>>3)&15U, bit=7;
    cmd->peer_ppet.numss_m1=htole32(nss-1);
    cmd->peer_ppet.ru_info=htole32(ru_mask);
    for (unsigned stream=0;stream<nss;stream++) {
        unsigned thresholds=0;
        for (unsigned ru=0;ru<4;ru++) {
            if (!(ru_mask&(1U<<ru)))
                continue;
            unsigned value=0;
            for (unsigned j=0;j<6;j++,bit++)
                value|=((ppe[bit/8]>>(bit%8))&1U)<<j;
            thresholds|=value<<(ru*6);
        }
        cmd->peer_ppet.ppet16_ppet8_ru3_ru0[stream]=htole32(thresholds);
    }
}

int wcn_peer_associate(void *out,size_t capacity,const struct wcn_association *a)
{
    if (!a || a->vdev>=4 || !valid_mac(a->peer) || !a->aid || a->aid>2007 ||
        !a->listen_interval || a->rate_count>16)
        return -EINVAL;
    if (a->band_6ghz) {
        if (a->mode<WCN_MODE_HE20 || a->mode>WCN_MODE_HE80 || a->ht_mcs || a->vht ||
            !a->qos || !a->pmf || !a->protected)
            return -EINVAL;
    } else if (!a->rate_count ||
               (a->mode>3 ? !a->ht_mcs || !a->qos || a->ampdu_factor>3 || a->ampdu_density>7 : a->ht_mcs!=0))
        return -EINVAL;
    bool he=(a->mode>=WCN_MODE_HE20 && a->mode<=WCN_MODE_HE80) ||
            a->mode==WCN_MODE_HE20_2G || a->mode==WCN_MODE_HE40_2G;
    bool vht=(a->mode>=WCN_MODE_VHT20 && a->mode<=WCN_MODE_VHT80) || (he && a->vht);
    if ((!he && a->mode>WCN_MODE_VHT80) ||
        (vht && (!valid_single_stream(a->vht_rx_mcs) || !valid_single_stream(a->vht_tx_mcs))) ||
        (he && (!valid_single_stream(a->he_rx_mcs) || !valid_single_stream(a->he_tx_mcs))))
        return -EINVAL;
    bool width80=a->mode==WCN_MODE_VHT80 || a->mode==WCN_MODE_HE80;
    bool wide=width80 || a->mode==WCN_MODE_11NA_HT40 || a->mode==WCN_MODE_11NG_HT40 ||
              a->mode==WCN_MODE_VHT40 || a->mode==WCN_MODE_HE40 || a->mode==WCN_MODE_HE40_2G;
    size_t rates=(a->rate_count+3U)&~3U;
    unsigned ht_count=__builtin_popcount(a->ht_mcs);
    unsigned ht_bytes=(ht_count+3U)&~3U;
    size_t bytes=4+sizeof(struct wcn_wmi_peer_assoc_complete_cmd)+48+rates+ht_bytes+(he?12:0);
    struct wcn_wmi_peer_assoc_complete_cmd *c=fixed(out,capacity,0x6005,101,sizeof(*c),bytes);
    if (!c) return -ENOSPC;
    memcpy(c->peer_macaddr.addr,a->peer,6);c->vdev_id=htole32(a->vdev);
    c->peer_new_assoc=htole32(1);c->peer_associd=htole32(a->aid);
    unsigned flags=(a->protected?4U:1U)|(a->qos?2U:0)|(a->pmf?0x08000000U:0);
    if (ht_count) {
        static const uint8_t density_us[]={0,1,1,1,2,4,8,16};
        flags |= 0x1000U; /* WMI_PEER_HT */
        if (a->ht_cap & 1U)
            flags |= 0x10000U; /* WMI_PEER_LDPC */
        c->peer_ht_caps=htole32(a->ht_cap);
        unsigned exponent=a->ampdu_factor;
        unsigned vht_exponent=(a->vht_cap >> 23)&7U;
        if (vht && vht_exponent>exponent)
            exponent=vht_exponent;
        unsigned he_extension=(a->he_mac[3]>>3)&3U;
        if (he && he_extension)
            exponent=(vht?7:3)+he_extension;
        c->peer_max_mpdu=htole32((1U<<(13+exponent))-1);
        c->peer_mpdu_density=htole32(density_us[a->ampdu_density]);
        c->peer_rate_caps=htole32(8U|(wide?2U:0)|((a->ht_cap & ((1U<<5)|(1U<<6)))?4U:0));
        c->num_peer_ht_rates=htole32(ht_count);
    }
    if (wide) flags|=0x2000U;
    if (width80) flags|=0x04000000U;
    if (vht) {
        flags|=0x02000000U;
        if (a->vht_cap & 0x10U) flags|=0x10000U;
        c->peer_vht_caps=htole32(a->vht_cap);
    }
    if (he) {
        flags|=0x400U;
        c->peer_he_cap_info=htole32(get32(a->he_mac));
        c->peer_he_cap_info_ext=htole32(a->he_mac[4]|(unsigned)a->he_mac[5]<<8);
        c->peer_he_ops=htole32(a->he_operation&0xffffffU);
        c->peer_he_cap_phy[0]=htole32(get32(a->he_phy));
        c->peer_he_cap_phy[1]=htole32(get32(a->he_phy+4));
        c->peer_he_cap_phy[2]=htole32(a->he_phy[8]|(unsigned)a->he_phy[9]<<8|(unsigned)a->he_phy[10]<<16);
        c->peer_he_mcs=htole32(1);
        if (a->he_phy[6]&0x80U)
            peer_he_ppe(c,a->he_ppe);
        if (a->band_6ghz) {
            static const uint8_t density_us[]={0,1,1,1,2,4,8,16};
            unsigned exponent=((a->he_6ghz_cap>>3)&7U)+((a->he_mac[3]>>3)&3U);
            c->peer_he_caps_6ghz=htole32(a->he_6ghz_cap);
            c->peer_mpdu_density=htole32(density_us[a->he_6ghz_cap&7U]);
            c->peer_max_mpdu=htole32((1U<<(13+exponent))-1);
        }
    }
    c->peer_flags=htole32(flags);
    c->peer_caps=htole32(a->capability);c->peer_listen_intval=htole32(a->listen_interval);
    c->peer_nss=htole32(1);c->peer_phymode=htole32(a->mode);
    c->num_peer_legacy_rates=htole32(a->rate_count);
    uint8_t *p=(uint8_t *)(c+1);put32(p,(17U<<16)|rates);memcpy(p+4,a->rates,a->rate_count);p+=4+rates;
    put32(p,(17U<<16)|ht_bytes);
    unsigned rate=0;
    for (unsigned mcs=0;mcs<8;mcs++)
        if (a->ht_mcs & (1U<<mcs))
            p[4+rate++]=mcs;
    p+=4+ht_bytes;
    struct wcn_ath12k_wmi_vht_rate_set_params vht_rates={
        .tlv_header=htole32((102U<<16)|(sizeof(vht_rates)-4)),
    };
    if (vht) {
        /* WMI's TX direction is the local transmitter, so that field holds
         * the peer's RX capability. Match ath12k_wmi_send_peer_assoc_cmd(). */
        vht_rates.rx_max_rate=htole32(a->vht_tx_rate);
        vht_rates.tx_max_rate=htole32(a->vht_rx_rate);
        vht_rates.rx_mcs_set=htole32(a->vht_tx_mcs | (1U<<24)); /* Disable MCS 10/11. */
        vht_rates.tx_mcs_set=htole32(a->vht_rx_mcs);
        vht_rates.tx_max_mcs_nss=htole32(0xff);
    }
    memcpy(p,&vht_rates,sizeof(vht_rates));
    p+=sizeof(vht_rates);
    put32(p,(18U<<16)|(he?12:0));p+=4;
    if (he) {
        put32(p,(645U<<16)|8);
        put32(p+4,a->he_rx_mcs);put32(p+8,a->he_tx_mcs);
        p+=12;
    }
    for (unsigned i=0;i<3;i++) {put32(p,18U<<16);p+=4;} /* MLO, EHT, partner arrays */
    return bytes;
}
int wcn_vdev_start(void *out,size_t capacity,unsigned vdev,const struct wcn_channel *ch,unsigned chains,bool pmf)
{
    if (vdev>=4 || !valid_channel(ch) || !chains || chains>8) return -EINVAL;
    size_t bytes=4+sizeof(struct wcn_wmi_vdev_start_request_cmd)+sizeof(struct wcn_ath12k_wmi_channel_params)+4;
    struct wcn_wmi_vdev_start_request_cmd *c=fixed(out,capacity,0x5003,88,sizeof(*c),bytes);
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);c->beacon_interval=htole32(100);c->dtim_period=htole32(1);
    c->mbssid_flags=htole32(1); /* Same standalone station as VDEV_CREATE. */
    c->flags=htole32(8|(pmf?2:0));c->preferred_tx_streams=htole32(chains);c->preferred_rx_streams=htole32(chains);
    struct wcn_ath12k_wmi_channel_params wire={0};channel(&wire,ch);
    memcpy(c+1,&wire,sizeof(wire));put32((uint8_t *)(c+1)+sizeof(wire),18U<<16);
    return bytes;
}

int wcn_vdev_tpc(void *out,size_t capacity,unsigned vdev,const struct wcn_tpc_power *power)
{
    if (vdev>=4 || !power || !power->count || power->ap_power_type>2)
        return -EINVAL;
    unsigned count=power->count, lowest_frequency=power->lowest_frequency;
    if (power->psd?(count!=1 && count!=2 && count!=4):count>3)
        return -EINVAL;
    unsigned segments=power->psd?count:1U<<(count-1);
    if (!wcn_frequency_is_6ghz(lowest_frequency) ||
        !wcn_frequency_is_6ghz(lowest_frequency+20*(segments-1)) ||
        (lowest_frequency==5935 && count!=1))
        return -EINVAL;
    size_t bytes=28+count*12;
    uint8_t *p=fixed(out,capacity,0x502b,0x3b5,20,bytes);
    if (!p)
        return -ENOSPC;
    put32(p+4,vdev);
    if (power->psd) {
        put32(p+8,1);
        put32(p+12,(uint32_t)(int32_t)power->eirp);
    }
    put32(p+16,power->ap_power_type);
    put32(p+20,(18U<<16)|(count*12));
    p+=24;
    for (unsigned i=0;i<count;i++,p+=12) {
        put32(p,(0x3b6U<<16)|8U);
        unsigned offset=power->psd?20*i:10*((1U<<i)-1);
        put32(p+4,lowest_frequency+offset);
        put32(p+8,(uint32_t)(int32_t)power->level[i]);
    }
    return bytes;
}
int wcn_vdev_up(void *out,size_t capacity,unsigned vdev,unsigned aid,const uint8_t bssid[6])
{
    if (vdev>=4 || !aid || aid>2007 || !valid_mac(bssid)) return -EINVAL;
    struct wcn_wmi_vdev_up_cmd *c=fixed(out,capacity,0x5005,92,sizeof(*c),4+sizeof(*c));
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);c->vdev_assoc_id=htole32(aid);memcpy(c->vdev_bssid.addr,bssid,6);
    return 4+sizeof(*c);
}
int wcn_vdev_stop(void *out,size_t capacity,unsigned vdev)
{
    if (vdev>=4) return -EINVAL;
    struct wcn_wmi_vdev_stop_cmd *c=fixed(out,capacity,0x5006,93,sizeof(*c),4+sizeof(*c));
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);return 4+sizeof(*c);
}
int wcn_vdev_down(void *out,size_t capacity,unsigned vdev)
{
    if (vdev>=4) return -EINVAL;
    uint8_t *p=fixed(out,capacity,0x5007,94,8,12);
    if (!p) return -ENOSPC;
    put32(p+4,vdev);return 12;
}
int wcn_vdev_delete(void *out,size_t capacity,unsigned vdev)
{
    if (vdev>=4) return -EINVAL;
    struct wcn_wmi_vdev_delete_cmd *c=fixed(out,capacity,0x5002,87,sizeof(*c),4+sizeof(*c));
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);return 4+sizeof(*c);
}
int wcn_scan_stop(void *out,size_t capacity,unsigned vdev,unsigned pdev,unsigned identifier)
{
    if(vdev>=4 || pdev>2 || identifier>0xffffU)return -EINVAL;
    struct wcn_wmi_stop_scan_cmd *c=fixed(out,capacity,0x3002,78,sizeof(*c),4+sizeof(*c));
    if(!c)return -ENOSPC;
    c->requestor=htole32(1);c->scan_id=htole32(0xa000U|(identifier&0xfffU));
    c->req_type=0; /* WMI_SCAN_STOP_ONE, not all pdev/vdev scans. */
    c->vdev_id=htole32(vdev);c->pdev_id=htole32(pdev);
    return 4+sizeof(*c);
}

int wcn_install_key(void *out,size_t capacity,unsigned vdev,const uint8_t peer[6],unsigned index,
                    bool group,unsigned cipher,const uint8_t *key,size_t length,uint64_t pn)
{
    bool mac_ok=valid_mac(peer) || (group && peer && (peer[0]&peer[1]&peer[2]&peer[3]&peer[4]&peer[5])==255);
    if (vdev>=4 || !mac_ok || index>7 || pn>>48 || length>32 || (length && !key) ||
        (!cipher && length) || (cipher && length!=16 && length!=32)) return -EINVAL;
    if (cipher && cipher!=4 && cipher!=7 && cipher!=9 && cipher!=10) return -EOPNOTSUPP;
    size_t bytes=4+sizeof(struct wcn_wmi_vdev_install_key_cmd)+4+length;
    struct wcn_wmi_vdev_install_key_cmd *c=fixed(out,capacity,0x5009,96,sizeof(*c),bytes);
    if (!c) return -ENOSPC;
    c->vdev_id=htole32(vdev);memcpy(c->peer_macaddr.addr,peer,6);c->key_idx=htole32(index);
    c->key_flags=htole32(group?1:0);c->key_cipher=htole32(cipher);c->key_rsc_counter=htole64(pn);
    c->key_len=htole32(length);put32(c+1,(17U<<16)|length);
    if (length) memcpy((uint8_t *)(c+1)+4,key,length);
    return bytes;
}

int wcn_management_receive(const void *packet,size_t bytes,struct wcn_management_frame *out)
{
    if (!packet || !out || bytes<4 || get32(packet)!=0x7001) return -EINVAL;
    const uint8_t *p=(const uint8_t *)packet+4,*header=NULL,*frame=NULL;
    size_t remaining=bytes-4,frame_bytes=0;
    while (remaining) {
        if (remaining<4) return -EPROTO;
        uint32_t tlv=get32(p);size_t n=tlv&0xffffU;
        if (n>remaining-4) return -EPROTO;
        if (tlv>>16==44) {
            if (header || n<sizeof(struct wcn_ath12k_wmi_mgmt_rx_params)) return -EPROTO;
            header=p+4;
        } else if (tlv>>16==17) {
            if (frame) return -EPROTO;
            frame=p+4;frame_bytes=n;
        }
        p+=4+n;remaining-=4+n;
    }
    if (!header || !frame) return -EPROTO;
    struct wcn_ath12k_wmi_mgmt_rx_params h;memcpy(&h,header,sizeof(h));
    size_t length=le32toh(h.buf_len);
    unsigned frequency=le32toh(h.chan_freq),number=le32toh(h.channel);
    /* Linux derives the 2.4/5 GHz frequency from channel; chan_freq is
     * authoritative for 6 GHz. Older firmware can leave chan_freq zero. */
    if (!wcn_frequency_is_6ghz(frequency)) {
        if (number>=1 && number<=14) frequency=number==14?2484:2407+number*5;
        else if (number>=36 && number<=177) frequency=5000+number*5;
        else return -EPROTO;
    }
    if (length<24 || length>frame_bytes || ((frame[0]>>2)&3U) || (frame[0]&3U)) return -EPROTO;
    if (le32toh(h.status)) return -EBADMSG;
    int32_t snr=(int32_t)le32toh(h.snr);
    /* Match ath12k's default noise floor until calibrated NF events are
     * implemented. The legacy header's rssi member is not the Linux value. */
    int32_t signal=snr>=0 && snr<=127?snr-95:-127;
    /* ath12k_mgmt_rx_event(): WMI delivers PMF frames decrypted, with the
     * Protected bit and (for robust management) the CCMP IV/MIC retained. */
    struct wcn_management_frame result={.frame=frame,.length=length,.frequency=frequency,
        .signal=signal,.decrypted=!!(frame[1]&0x40U)};
    *out=result;
    return 0;
}
